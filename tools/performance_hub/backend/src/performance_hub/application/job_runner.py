"""Host-only Job Runner behind the existing jobs service."""

import asyncio
import fcntl
import json
import logging
import os
import sqlite3
import stat
from collections.abc import Callable
from contextlib import closing
from pathlib import Path
from typing import TypeVar
from uuid import UUID

from performance_hub.api.errors import ApiError
from performance_hub.application.import_service import (
    JobImport,
    TerminalOutcome,
    finalize_job_run,
    import_report,
    open_native_storage,
    read_legacy_runner_links,
    reconcile_legacy_job_link,
)
from performance_hub.application.job_execution import (
    StepFailed,
    UnsupportedJob,
    build,
    measure,
    prepare,
)
from performance_hub.application.job_process import JobStopped, run_command
from performance_hub.application.job_state import (
    FailureStep,
    JobEvent,
    JobFailure,
    JobState,
    transition_job,
)
from performance_hub.application.job_store import JobStore
from performance_hub.application.jobs import (
    JobKindFilter,
    JobRecord,
    JobSort,
    JobsService,
    JobsSnapshot,
)
from performance_hub.application.presets import PresetsService, RunConfig
from performance_hub.application.run_read import list_runs, read_run
from performance_hub.config import Settings

T = TypeVar("T")

logger = logging.getLogger(__name__)
_ACTIVE = ("preparing", "building", "running")


def _open_host_lock() -> int:
    path = Path("/tmp/graphicsengine-performance-hub-runner.lock")
    flags = os.O_NOFOLLOW | os.O_NONBLOCK
    try:
        fd = os.open(path, flags | os.O_CREAT | os.O_EXCL | os.O_RDWR, 0o444)
    except FileExistsError:
        # Open without O_CREAT so users can share the lock in a sticky directory.
        fd = os.open(path, flags | os.O_RDONLY)
    else:
        # A restrictive umask must not make the newly created lock account-local.
        try:
            os.fchmod(fd, 0o444)
        except OSError:
            os.close(fd)
            raise
    if not stat.S_ISREG(os.fstat(fd).st_mode):
        os.close(fd)
        raise PermissionError("Performance Hub host lock must be a regular file")
    return fd


class JobRunner(JobsService):
    available = True

    def __init__(self, settings: Settings, presets: PresetsService, native_import: Path) -> None:
        super().__init__(settings.heartbeat_seconds, settings.max_event_clients)
        self._settings = settings
        self._presets = presets
        self._native_import = native_import
        self._artifacts = settings.data_root / "jobs"
        self._wake = asyncio.Event()
        self._active_job: UUID | None = None
        self._catalog_active = False
        self._stop = asyncio.Event()
        self._worker: asyncio.Task[None] | None = None
        self._lock_fd: int
        self._store: JobStore

    async def start(self) -> None:
        lock_fd = _open_host_lock()
        try:
            # A supervisor from a crashed backend can still be terminating its group.
            deadline = asyncio.get_running_loop().time() + 2
            while True:
                try:
                    fcntl.flock(lock_fd, fcntl.LOCK_EX | fcntl.LOCK_NB)
                    break
                except BlockingIOError as error:
                    if asyncio.get_running_loop().time() >= deadline:
                        raise RuntimeError(
                            "Another local Performance Hub runner is active"
                        ) from error
                    await asyncio.sleep(0.05)
            await asyncio.to_thread(
                open_native_storage, self._settings.data_root, self._native_import
            )
            self._artifacts.mkdir(mode=0o700, exist_ok=True)
            if self._artifacts.is_symlink():
                raise RuntimeError("Job artifacts directory must not be a symlink")
            self._store = JobStore(self._settings.data_root)
            try:
                await self._reconcile_startup()
            except BaseException:
                self._store.close()
                raise
        except BaseException:
            os.close(lock_fd)
            raise
        self._lock_fd = lock_fd
        self._worker = asyncio.create_task(self._work())

    def _job_import(self, row: sqlite3.Row) -> JobImport:
        if row["run_link_id"] is None:
            raise RuntimeError("Measurement Job has no durable Run reservation")
        return JobImport(
            UUID(row["id"]),
            json.loads(row["snapshot"]),
            UUID(row["run_link_id"]),
            row["created_at"],
            row["started_at"],
        )

    def _verify_native_run(self, row: sqlite3.Row) -> None:
        database = self._settings.data_root / "performance-hub.sqlite3"
        if database.is_symlink() or not database.is_file():
            raise RuntimeError("Native Run database is unavailable during startup reconciliation")
        with closing(sqlite3.connect(database.as_uri() + "?mode=ro", uri=True, timeout=5)) as db:
            db.row_factory = sqlite3.Row
            native = db.execute(
                "SELECT run_id,job_id,canonical_job_id,run_config_json,status,source "
                "FROM runs WHERE run_id=?",
                (row["run_id"],),
            ).fetchone()
        if native is None:
            raise RuntimeError("JobStore publishes a RunId that does not exist in native storage")
        snapshot = json.loads(native["run_config_json"]).get("runner_snapshot")
        if (
            native["job_id"] != row["id"]
            or native["canonical_job_id"] != row["id"]
            or native["source"] not in ("runner", "import")
            or snapshot != json.loads(row["snapshot"])
            or native["status"] != row["status"]
        ):
            raise RuntimeError("JobStore and native Run disagree on immutable lifecycle evidence")

    async def _finish_measurement(
        self,
        job_id: UUID,
        state: JobState,
        reason: str,
        *,
        end_observed: bool = True,
    ) -> JobRecord:
        row = self._job(job_id)
        if state.status not in ("failed", "interrupted", "cancelled"):
            raise ValueError(
                "Only failed, interrupted or cancelled Jobs need terminal Run creation"
            )
        job = self._job_import(row)
        requested_reason = (
            f"{state.failure.step.value}: {state.failure.message}"
            if state.status == "failed" and state.failure is not None
            else reason
        )
        outcome = await asyncio.to_thread(
            finalize_job_run,
            self._settings.data_root,
            self._native_import,
            job,
            state.status,
            requested_reason,
        )
        if outcome.run_id != str(job.run_link_id):
            raise RuntimeError("Native terminal publication changed the reserved RunId")
        if outcome.status == "failed":
            stored_reason = outcome.failure_reason or requested_reason
            step_name, separator, message = stored_reason.partition(":")
            try:
                failure_step = (
                    FailureStep(step_name)
                    if separator
                    else (
                        state.failure.step if state.failure is not None else FailureStep.EXECUTION
                    )
                )
            except ValueError:
                failure_step = (
                    state.failure.step if state.failure is not None else FailureStep.EXECUTION
                )
            effective = JobState(
                "failed",
                JobFailure(failure_step, message.strip() if separator else stored_reason),
            )
        elif outcome.status == "completed":
            effective = JobState("completed")
        else:
            effective = JobState(outcome.status)
        if row["status"] in ("completed", "failed", "interrupted", "cancelled"):
            if row["status"] != effective.status:
                raise RuntimeError(
                    "Terminal Job status conflicts with its already-published native Run"
                )
            self._store.publish_run(job_id, outcome.run_id)
        else:
            self._store.update(job_id, effective, outcome.run_id, end_observed=end_observed)
        self._refresh()
        return self._store.record(self._job(job_id))

    async def _reconcile_startup(self) -> None:
        rows = self._store.measurement_reservations()
        jobs_by_id = {row["id"]: row for row in rows}
        legacy_links = await asyncio.to_thread(read_legacy_runner_links, self._settings.data_root)
        seen_jobs: set[str] = set()
        seen_runs: set[str] = set()
        for native in legacy_links:
            canonical_job_id = native["canonical_job_id"]
            job_id = native["job_id"]
            row = jobs_by_id.get(job_id)
            if canonical_job_id is None and row is None:
                if native["source"] == "runner":
                    raise RuntimeError("Orphaned runner Run has no matching JobStore record")
                if native["source"] != "import":
                    continue
                try:
                    UUID(job_id)
                except ValueError:
                    pass
                else:
                    raise RuntimeError("Orphaned runner import has no matching JobStore record")
            try:
                config = json.loads(native["run_config_json"])
            except (TypeError, ValueError) as error:
                if canonical_job_id is None and row is None and native["source"] == "import":
                    continue
                raise RuntimeError("Run has invalid immutable config JSON") from error
            snapshot = config.get("runner_snapshot")
            if snapshot is None:
                if canonical_job_id is not None or row is not None or native["source"] == "runner":
                    raise RuntimeError(
                        "JobStore and native Run disagree on immutable lifecycle evidence: "
                        "legacy Job Run is missing its immutable runner snapshot"
                    )
                continue
            if row is None:
                raise RuntimeError("Runner-backed Run has no matching JobStore record")
            if native["source"] not in ("runner", "import"):
                raise RuntimeError("Job Run has an unsupported native source")
            run_id = native["run_id"]
            if (
                row["kind"] != "measurement"
                or row["run_link_id"] != run_id
                or native["source"] not in ("runner", "import")
                or snapshot != json.loads(row["snapshot"])
                or (row["run_id"] is not None and row["run_id"] != run_id)
                or native["status"]
                not in (
                    "staged",
                    "completed",
                    "failed",
                    "interrupted",
                    "cancelled",
                )
            ):
                raise RuntimeError(
                    "JobId-to-RunId reservation or immutable snapshot is inconsistent"
                )
            if canonical_job_id is None:
                if (
                    job_id in seen_jobs
                    or run_id in seen_runs
                    or native["source"] != "import"
                    or row["status"] != native["status"]
                    or row["status"] not in ("completed", "failed")
                ):
                    raise RuntimeError(
                        "Legacy JobId-to-RunId evidence is ambiguous or inconsistent"
                    )
                seen_jobs.add(job_id)
                seen_runs.add(run_id)
                await asyncio.to_thread(
                    reconcile_legacy_job_link,
                    self._settings.data_root,
                    self._native_import,
                    UUID(job_id),
                    run_id,
                    native["run_config_json"],
                )
                if row["run_id"] is None:
                    self._store.publish_run(UUID(job_id), run_id)
            else:
                if canonical_job_id != job_id:
                    raise RuntimeError("Native Run is canonically linked to a different Job")
                if row["status"] in ("completed", "failed", "interrupted", "cancelled"):
                    if row["status"] != native["status"]:
                        raise RuntimeError(
                            "Terminal Job status conflicts with its canonical native Run"
                        )
                elif row["status"] not in ("preparing", "building", "running", "importing"):
                    raise RuntimeError("Canonical Run is attached to a non-runnable Job state")
        for row in rows:
            job_id = UUID(row["id"])
            status = row["status"]
            if status in ("preparing", "building", "running"):
                event = JobEvent.CANCELLED if row["cancel_requested"] else JobEvent.INTERRUPTED
                recovered = transition_job(self._store.state(row), event, row["kind"])
                await self._finish_measurement(
                    job_id,
                    recovered,
                    "cancelled while backend was unavailable"
                    if recovered.status == "cancelled"
                    else "interrupted while backend was unavailable",
                    end_observed=False,
                )
            elif status in ("failed", "interrupted", "cancelled"):
                if row["run_id"] is None:
                    await self._finish_measurement(
                        job_id,
                        self._store.state(row),
                        "terminal Job recovered during startup",
                        end_observed=False,
                    )
                else:
                    self._verify_native_run(row)
            elif status == "completed":
                if row["run_id"] is None:
                    raise RuntimeError("Completed measurement Job has no published RunId")
                self._verify_native_run(row)

    async def shutdown(self) -> None:
        self.close()
        if self._worker is not None:
            try:
                await self._worker
            finally:
                self._worker = None
                self._store.close()
                os.close(self._lock_fd)

    def close(self) -> None:
        super().close()
        self._stop.set()
        self._wake.set()

    def _job(self, job_id: UUID) -> sqlite3.Row:
        row = self._store.get(job_id)
        if row is None:
            raise ApiError(404, "job_not_found", "Job does not exist")
        return row

    def _advance(
        self, job_id: UUID, event: JobEvent | JobFailure, run_id: str | None = None
    ) -> JobRecord:
        row = self._job(job_id)
        next_state = transition_job(self._store.state(row), event, row["kind"])
        self._store.update(job_id, next_state, run_id)
        self._refresh()
        return self._store.record(self._job(job_id))

    async def _discover(self, operation: Callable[[], T]) -> T:
        if self._active_job is not None or self._catalog_active:
            raise ApiError(409, "runner_busy", "Benchmark execution domain is busy")
        self._catalog_active = True
        try:
            task = asyncio.create_task(asyncio.to_thread(operation))
            try:
                return await asyncio.shield(task)
            except asyncio.CancelledError:
                await task
                raise
        finally:
            self._catalog_active = False
            self._wake.set()

    async def run_catalog_operation(self, operation: Callable[[], T]) -> T:
        return await self._discover(operation)

    async def catalog(self, build_profile: str) -> dict:
        return await self._discover(lambda: self._presets.catalog(build_profile))

    async def build_profiles(self) -> list[dict]:
        return await self._discover(self._presets.build_profiles)

    async def list_runs(self, limit: int, cursor: str | None) -> dict:
        try:
            return await asyncio.to_thread(list_runs, self._settings.data_root, limit, cursor)
        except ApiError:
            raise
        except OSError as error:
            logger.exception("Run history listing failed")
            raise ApiError(503, "storage_unavailable", "Run storage is unavailable") from error

    async def get_run(self, run_id: UUID, case_limit: int, case_cursor: str | None) -> dict:
        try:
            return await asyncio.to_thread(
                read_run, self._settings.data_root, run_id, case_limit, case_cursor
            )
        except LookupError as error:
            raise ApiError(404, "run_not_found", "Run does not exist") from error
        except ApiError:
            raise
        except OSError as error:
            raise ApiError(503, "storage_unavailable", "Run storage is unavailable") from error

    async def create_build(self, build_profile: str) -> JobRecord:
        record = self._store.create_build(build_profile)
        self._wake.set()
        self._refresh()
        return record

    async def list_jobs(
        self, offset: int, limit: int, sort: JobSort, kind: JobKindFilter = "measurement"
    ) -> JobsSnapshot:
        return self._store.list_jobs(min(offset, (1 << 63) - 1), limit, sort, kind)

    async def get_job(self, job_id: UUID) -> JobRecord:
        return self._store.record(self._job(job_id))

    async def log_root(self, job_id: UUID) -> Path:
        self._job(job_id)
        return self._settings.data_root

    async def create_job(self, preset_id: UUID, revision: int) -> JobRecord:
        snapshot = await self._presets.resolve_for_run(preset_id, revision, self)
        record = self._store.create(snapshot)
        self._wake.set()
        self._refresh()
        return record

    async def cancel_job(self, job_id: UUID) -> JobRecord:
        row = self._job(job_id)
        if row["status"] == "queued":
            if row["kind"] == "measurement":
                return await self._finish_measurement(
                    job_id,
                    JobState("cancelled"),
                    "cancelled before execution",
                )
            return self._advance(job_id, JobEvent.CANCELLED)
        if row["status"] == "importing":
            raise ApiError(409, "job_importing", "Job is publishing its Run")
        if row["status"] in _ACTIVE:
            self._store.request_cancel(job_id)
            if job_id == self._active_job:
                self._stop.set()
        return self._store.record(row)

    async def _work(self) -> None:
        while not self._closed.is_set():
            if self._catalog_active:
                self._wake.clear()
                await self._wake.wait()
                continue
            row = self._store.next()
            if row is None:
                self._wake.clear()
                await self._wake.wait()
                continue
            job_id = UUID(row["id"])
            self._active_job = job_id
            self._stop = asyncio.Event()
            try:
                await self._execute(job_id, row)
            finally:
                self._active_job = None

    async def _execute(self, job_id: UUID, row: sqlite3.Row) -> None:
        artifacts = self._artifacts / str(job_id)
        report = artifacts / "report.json"
        step = FailureStep.IMPORT if row["status"] == "importing" else FailureStep.CONFIGURE

        async def command(argv: list[str], label: str) -> Path:
            return await run_command(
                argv,
                self._settings.repository_root,
                artifacts,
                label,
                self._settings.job_timeout_seconds,
                self._stop,
                self._lock_fd,
            )

        try:
            if row["status"] == "queued":
                self._advance(job_id, JobEvent.START_PREPARING)
                artifacts.mkdir(mode=0o700)
                if row["kind"] == "build":
                    await build(
                        self._settings.repository_root,
                        json.loads(row["snapshot"])["build_profile"],
                        command,
                        lambda: self._advance(job_id, JobEvent.START_BUILDING),
                    )
                    self._advance(job_id, JobEvent.BUILD_SUCCEEDED)
                    return
                config = RunConfig.model_validate_json(row["snapshot"])
                executable = await prepare(
                    self._settings.repository_root,
                    config,
                    command,
                    lambda: self._advance(job_id, JobEvent.START_BUILDING),
                )
                self._advance(job_id, JobEvent.START_RUNNING)
                step = FailureStep.EXECUTION
                await measure(executable, config, job_id, report, command)
                self._advance(job_id, JobEvent.START_IMPORTING)
                step = FailureStep.IMPORT
            # An interrupted backend can replay this step against the same report.
            # The importer resolves already committed bytes to the original RunId.
            current_row = self._job(job_id)
            outcome = await asyncio.to_thread(
                import_report,
                report,
                self._settings.data_root,
                self._native_import,
                job=self._job_import(current_row),
            )
        except JobStopped:
            event = (
                JobEvent.CANCELLED
                if self._job(job_id)["cancel_requested"]
                else JobEvent.INTERRUPTED
            )
            if self._job(job_id)["kind"] == "measurement":
                await self._finish_measurement(
                    job_id,
                    JobState("cancelled" if event == JobEvent.CANCELLED else "interrupted"),
                    "cancelled by request"
                    if event == JobEvent.CANCELLED
                    else "execution interrupted",
                )
            else:
                self._advance(job_id, event)
        except UnsupportedJob:
            self._advance(job_id, JobEvent.UNSUPPORTED)
        except Exception as error:
            if isinstance(error, StepFailed):
                step = error.step
            logger.exception("Job %s failed during %s", job_id, step)
            failure = JobFailure(step, str(error)[:4096])
            if self._job(job_id)["kind"] == "measurement":
                await self._finish_measurement(
                    job_id,
                    JobState("failed", failure),
                    f"{step.value}: {failure.message}",
                )
            else:
                self._advance(job_id, failure)
        else:
            if not isinstance(outcome, TerminalOutcome):
                self._advance(job_id, JobEvent.IMPORT_SUCCEEDED, outcome.run_id)
            elif outcome.status == "completed":
                self._advance(job_id, JobEvent.IMPORT_SUCCEEDED, outcome.run_id)
            elif outcome.status == "failed":
                reason = outcome.failure_reason or "Native Run was already failed"
                await self._finish_measurement(
                    job_id,
                    JobState("failed", JobFailure(FailureStep.IMPORT, reason)),
                    reason,
                )
            elif outcome.status == "interrupted":
                await self._finish_measurement(
                    job_id,
                    JobState("interrupted"),
                    outcome.failure_reason or "Native Run was already interrupted",
                )
            elif outcome.status == "cancelled":
                await self._finish_measurement(
                    job_id,
                    JobState("cancelled"),
                    outcome.failure_reason or "Native Run was already cancelled",
                )
