"""Versioned runner state in its own SQLite database."""

import json
import sqlite3
from datetime import UTC, datetime
from pathlib import Path
from uuid import UUID, uuid4

from performance_hub.application.job_state import FailureStep, JobFailure, JobState
from performance_hub.application.jobs import (
    JobFailureRecord,
    JobKindFilter,
    JobRecord,
    JobSort,
    JobsSnapshot,
)
from performance_hub.application.presets import RunConfig


class JobStore:
    def __init__(self, directory: Path) -> None:
        path = directory / "jobs.sqlite3"
        if path.is_symlink():
            raise RuntimeError("Job database must not be a symlink")
        self._db = sqlite3.connect(path, timeout=1)
        self._db.row_factory = sqlite3.Row
        try:
            with self._db:
                self._db.execute("BEGIN IMMEDIATE")
                version = self._db.execute("PRAGMA user_version").fetchone()[0]
                if version == 1:
                    self._db.execute("ALTER TABLE jobs RENAME TO jobs_v1")
                if version in (0, 1):
                    self._db.execute(
                        """
                        CREATE TABLE jobs (
                            id TEXT NOT NULL UNIQUE,
                            created_at TEXT NOT NULL,
                            status TEXT NOT NULL,
                            snapshot TEXT NOT NULL,
                            kind TEXT NOT NULL DEFAULT 'measurement',
                            failure_step TEXT,
                            failure_message TEXT,
                            cancel_requested INTEGER NOT NULL DEFAULT 0,
                            run_id TEXT,
                            CHECK (kind IN ('measurement', 'build')),
                            CHECK ((status = 'completed' AND kind = 'measurement')
                                   = (run_id IS NOT NULL)),
                            CHECK (kind != 'build' OR status NOT IN ('running', 'importing')),
                            CHECK ((status = 'failed') = (failure_step IS NOT NULL))
                        )
                        """
                    )
                    if version == 1:
                        self._db.execute(
                            "INSERT INTO jobs(rowid, id, created_at, status, snapshot, "
                            "failure_step, failure_message, cancel_requested, run_id) "
                            "SELECT rowid, id, created_at, status, snapshot, failure_step, "
                            "failure_message, cancel_requested, run_id FROM jobs_v1"
                        )
                        self._db.execute("DROP TABLE jobs_v1")
                    self._db.execute("PRAGMA user_version = 2")
                    version = 2
                if version == 2:
                    self._db.execute("ALTER TABLE jobs ADD COLUMN run_link_id TEXT")
                    self._db.execute("ALTER TABLE jobs ADD COLUMN started_at TEXT")
                    self._db.execute("ALTER TABLE jobs ADD COLUMN ended_at TEXT")
                    rows = self._db.execute(
                        "SELECT id, kind, run_id FROM jobs ORDER BY rowid"
                    ).fetchall()
                    for row in rows:
                        if row["kind"] == "measurement":
                            link_id = row["run_id"] or str(uuid4())
                            self._db.execute(
                                "UPDATE jobs SET run_link_id=? WHERE id=?",
                                (link_id, row["id"]),
                            )
                    self._db.execute(
                        "CREATE UNIQUE INDEX jobs_run_link_id_idx "
                        "ON jobs(run_link_id) WHERE run_link_id IS NOT NULL"
                    )
                    self._db.execute(
                        "CREATE UNIQUE INDEX jobs_run_id_idx "
                        "ON jobs(run_id) WHERE run_id IS NOT NULL"
                    )
                    self._db.execute("PRAGMA user_version = 3")
                    version = 3
                if version == 3:
                    if not self._db.in_transaction:
                        self._db.execute("BEGIN IMMEDIATE")
                    self._db.execute("DROP INDEX IF EXISTS jobs_run_link_id_idx")
                    self._db.execute("DROP INDEX IF EXISTS jobs_run_id_idx")
                    self._db.execute("ALTER TABLE jobs RENAME TO jobs_v3")
                    self._db.execute(
                        """
                        CREATE TABLE jobs (
                            id TEXT NOT NULL UNIQUE,
                            created_at TEXT NOT NULL,
                            status TEXT NOT NULL,
                            snapshot TEXT NOT NULL,
                            kind TEXT NOT NULL DEFAULT 'measurement',
                            failure_step TEXT,
                            failure_message TEXT,
                            cancel_requested INTEGER NOT NULL DEFAULT 0,
                            run_id TEXT,
                            run_link_id TEXT,
                            started_at TEXT,
                            ended_at TEXT,
                            CHECK (kind IN ('measurement', 'build')),
                            CHECK (
                                status != 'completed'
                                OR (kind = 'measurement' AND run_id IS NOT NULL)
                                OR (kind = 'build' AND run_id IS NULL)
                            ),
                            CHECK (
                                run_id IS NULL
                                OR (
                                    kind = 'measurement'
                                    AND status IN (
                                        'completed', 'failed', 'interrupted', 'cancelled'
                                    )
                                )
                            ),
                            CHECK (kind != 'build' OR status NOT IN ('running', 'importing')),
                            CHECK ((status = 'failed') = (failure_step IS NOT NULL))
                        )
                        """
                    )
                    self._db.execute(
                        "INSERT INTO jobs(rowid,id,created_at,status,snapshot,kind,failure_step,"
                        "failure_message,cancel_requested,run_id,run_link_id,started_at,ended_at) "
                        "SELECT rowid,id,created_at,status,snapshot,kind,failure_step,"
                        "failure_message,"
                        "cancel_requested,run_id,run_link_id,started_at,ended_at FROM jobs_v3"
                    )
                    self._db.execute("DROP TABLE jobs_v3")
                    self._db.execute(
                        "CREATE UNIQUE INDEX jobs_run_link_id_idx "
                        "ON jobs(run_link_id) WHERE run_link_id IS NOT NULL"
                    )
                    self._db.execute(
                        "CREATE UNIQUE INDEX jobs_run_id_idx "
                        "ON jobs(run_id) WHERE run_id IS NOT NULL"
                    )
                    self._db.execute("PRAGMA user_version = 4")
                    version = 4
                if version != 4:
                    raise RuntimeError("Unsupported job database schema")
        except BaseException:
            self.close()
            raise

    def close(self) -> None:
        self._db.close()

    @staticmethod
    def record(row: sqlite3.Row) -> JobRecord:
        snapshot = json.loads(row["snapshot"])
        is_measurement = row["kind"] == "measurement"
        failure_step = row["failure_step"]
        failure_messages = {
            "configure": "Benchmark configuration failed",
            "build": "Benchmark build failed",
            "execution": "Benchmark execution failed",
            "import": "Run import failed",
        }
        failure = (
            JobFailureRecord(failure_step, failure_messages[failure_step])
            if failure_step is not None
            else None
        )
        return JobRecord(
            id=UUID(row["id"]),
            status=row["status"],
            created_at=datetime.fromisoformat(row["created_at"]),
            run_id=UUID(row["run_id"]) if row["run_id"] is not None else None,
            kind=row["kind"],
            build_profile=snapshot["build_profile"],
            preset_id=(
                UUID(snapshot["preset_id"])
                if is_measurement and snapshot.get("preset_id")
                else None
            ),
            revision=snapshot.get("revision") if is_measurement else None,
            failure=failure,
        )

    @staticmethod
    def state(row: sqlite3.Row) -> JobState:
        step = row["failure_step"]
        failure = JobFailure(FailureStep(step), row["failure_message"]) if step else None
        return JobState(row["status"], failure)

    def create(self, snapshot: RunConfig) -> JobRecord:
        record = JobRecord(
            uuid4(),
            "queued",
            datetime.now(UTC),
            build_profile=snapshot.build_profile,
            preset_id=snapshot.preset_id,
            revision=snapshot.revision,
        )
        with self._db:
            self._db.execute(
                "INSERT INTO jobs(id, created_at, status, snapshot, run_link_id) "
                "VALUES (?, ?, ?, ?, ?)",
                (
                    str(record.id),
                    record.created_at.isoformat(),
                    record.status,
                    snapshot.model_dump_json(),
                    str(uuid4()),
                ),
            )
        return record

    def create_build(self, build_profile: str) -> JobRecord:
        record = JobRecord(
            uuid4(), "queued", datetime.now(UTC), kind="build", build_profile=build_profile
        )
        with self._db:
            self._db.execute(
                "INSERT INTO jobs(id, created_at, status, snapshot, kind) VALUES (?, ?, ?, ?, ?)",
                (
                    str(record.id),
                    record.created_at.isoformat(),
                    record.status,
                    json.dumps({"build_profile": build_profile}),
                    record.kind,
                ),
            )
        return record

    def get(self, job_id: UUID) -> sqlite3.Row | None:
        return self._db.execute("SELECT * FROM jobs WHERE id=?", (str(job_id),)).fetchone()

    def list_jobs(
        self, offset: int, limit: int, sort: JobSort, kind: JobKindFilter = "measurement"
    ) -> JobsSnapshot:
        order = "DESC" if sort == "-created_at" else "ASC"
        where = " WHERE kind=?" if kind != "all" else ""
        params = (kind,) if kind != "all" else ()
        total = self._db.execute("SELECT COUNT(*) FROM jobs" + where, params).fetchone()[0]
        rows = self._db.execute(
            f"SELECT * FROM jobs{where} ORDER BY created_at {order}, "
            f"rowid {order} LIMIT ? OFFSET ?",
            (*params, limit, offset),
        )
        return JobsSnapshot(tuple(self.record(row) for row in rows), total)

    def next(self) -> sqlite3.Row | None:
        return self._db.execute(
            "SELECT * FROM jobs WHERE status IN ('queued', 'importing') ORDER BY rowid LIMIT 1"
        ).fetchone()

    def unfinished(self) -> list[sqlite3.Row]:
        return self._db.execute(
            "SELECT * FROM jobs WHERE status IN ('preparing', 'building', 'running')"
        ).fetchall()

    def update(
        self,
        job_id: UUID,
        state: JobState,
        run_id: str | None,
        *,
        end_observed: bool = True,
    ) -> None:
        failure = state.failure
        with self._db:
            row = self.get(job_id)
            if row is None:
                raise KeyError(job_id)
            if run_id is not None and run_id != row["run_link_id"]:
                raise ValueError("RunId does not match the reserved RunId")
            now = datetime.now(UTC).isoformat()
            started_at = now if state.status in ("running", "importing") else None
            ended_at = (
                now
                if end_observed
                and state.status in (
                    "completed", "failed", "interrupted", "cancelled", "unsupported"
                )
                else None
            )
            self._db.execute(
                "UPDATE jobs SET status=?, failure_step=?, failure_message=?, "
                "run_id=COALESCE(?,run_id), started_at=COALESCE(started_at,?), "
                "ended_at=COALESCE(ended_at,?) WHERE id=?",
                (
                    state.status,
                    failure.step if failure else None,
                    failure.message if failure else None,
                    run_id,
                    started_at,
                    ended_at,
                    str(job_id),
                ),
            )

    def measurement_reservations(self) -> list[sqlite3.Row]:
        return self._db.execute(
            "SELECT * FROM jobs WHERE kind='measurement' ORDER BY rowid"
        ).fetchall()

    def publish_run(self, job_id: UUID, run_id: str) -> None:
        if not run_id:
            raise ValueError("RunId is required")
        with self._db:
            row = self.get(job_id)
            if row is None:
                raise KeyError(job_id)
            if row["kind"] != "measurement" or row["status"] not in (
                "completed",
                "failed",
                "interrupted",
                "cancelled",
            ):
                raise ValueError("Only terminal measurement jobs can publish a Run")
            if row["run_id"] is not None and row["run_id"] != run_id:
                raise ValueError("Job already publishes a different RunId")
            if row["run_link_id"] != run_id:
                raise ValueError("RunId does not match the reserved RunId")
            self._db.execute(
                "UPDATE jobs SET run_id=? WHERE id=? AND (run_id IS NULL OR run_id=?)",
                (run_id, str(job_id), run_id),
            )

    def request_cancel(self, job_id: UUID) -> None:
        with self._db:
            self._db.execute("UPDATE jobs SET cancel_requested=1 WHERE id=?", (str(job_id),))
