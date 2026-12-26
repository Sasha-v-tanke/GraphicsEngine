"""Host-only Job Runner behind the existing jobs service."""

import asyncio
import fcntl
import json
import logging
import os
import sqlite3
import stat
from collections.abc import Callable
from pathlib import Path
from typing import TypeVar
from uuid import UUID

from performance_hub.api.errors import ApiError
from performance_hub.application.import_service import JobImport, import_report
from performance_hub.application.job_execution import (
    StepFailed,
    UnsupportedJob,
    build,
    measure,
    prepare,
)
from performance_hub.application.job_process import JobStopped, run_command
from performance_hub.application.job_state import FailureStep, JobEvent, JobFailure, transition_job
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
            self._artifacts.mkdir(mode=0o700, exist_ok=True)
            if self._artifacts.is_symlink():
                raise RuntimeError("Job artifacts directory must not be a symlink")
            self._store = JobStore(self._settings.data_root)
            try:
                for row in self._store.unfinished():
                    event = JobEvent.CANCELLED if row["cancel_requested"] else JobEvent.INTERRUPTED
                    self._advance(UUID(row["id"]), event)
            except BaseException:
                self._store.close()
                raise
        except BaseException:
            os.close(lock_fd)
            raise
        self._lock_fd = lock_fd
        self._worker = asyncio.create_task(self._work())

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
                job=JobImport(
                    job_id,
                    json.loads(current_row["snapshot"]),
                    UUID(current_row["run_link_id"]),
                    current_row["created_at"],
                    current_row["started_at"],
                ),
            )
        except JobStopped:
            event = (
                JobEvent.CANCELLED
                if self._job(job_id)["cancel_requested"]
                else JobEvent.INTERRUPTED
            )
            self._advance(job_id, event)
        except UnsupportedJob:
            self._advance(job_id, JobEvent.UNSUPPORTED)
        except Exception as error:
            if isinstance(error, StepFailed):
                step = error.step
            logger.exception("Job %s failed during %s", job_id, step)
            self._advance(job_id, JobFailure(step, str(error)[:4096]))
        else:
            self._advance(job_id, JobEvent.IMPORT_SUCCEEDED, outcome.run_id)
