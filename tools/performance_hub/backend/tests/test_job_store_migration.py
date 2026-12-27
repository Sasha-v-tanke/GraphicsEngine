import json
import sqlite3
from contextlib import closing
from pathlib import Path
from uuid import UUID, uuid4

import pytest

from performance_hub.application.job_state import FailureStep, JobFailure, JobState
from performance_hub.application.job_store import JobStore
from performance_hub.application.presets import RunConfig


def _legacy_database(directory: Path) -> tuple[Path, str]:
    database = directory / "jobs.sqlite3"
    job_id = str(uuid4())
    with closing(sqlite3.connect(database)) as db, db:
        db.execute(
            """
            CREATE TABLE jobs (
                id TEXT NOT NULL UNIQUE,
                created_at TEXT NOT NULL,
                status TEXT NOT NULL,
                snapshot TEXT NOT NULL,
                failure_step TEXT,
                failure_message TEXT,
                cancel_requested INTEGER NOT NULL DEFAULT 0,
                run_id TEXT,
                CHECK ((status = 'completed') = (run_id IS NOT NULL)),
                CHECK ((status = 'failed') = (failure_step IS NOT NULL))
            )
            """
        )
        db.execute(
            "INSERT INTO jobs(id, created_at, status, snapshot) VALUES (?, ?, 'queued', ?)",
            (job_id, "2026-01-01T00:00:00+00:00", '{"build_profile":"benchmark"}'),
        )
        db.execute("PRAGMA user_version = 1")
    return database, job_id


def test_v1_jobs_migrate_as_measurements_and_preserve_rowid(tmp_path: Path) -> None:
    database, job_id = _legacy_database(tmp_path)
    with closing(sqlite3.connect(database)) as db:
        original_rowid = db.execute("SELECT rowid FROM jobs WHERE id=?", (job_id,)).fetchone()[0]

    store = JobStore(tmp_path)
    try:
        row = store.get(UUID(job_id))
        assert row is not None
        assert row["kind"] == "measurement"
        migrated_record = store.record(row)
        assert migrated_record.build_profile == "benchmark"
        assert migrated_record.preset_id is None
        assert migrated_record.revision is None
    finally:
        store.close()

    with closing(sqlite3.connect(database)) as db:
        assert db.execute("PRAGMA user_version").fetchone()[0] == 4
        migrated = db.execute(
            "SELECT rowid, id, status, run_id, kind, run_link_id, started_at, ended_at "
            "FROM jobs WHERE id=?",
            (job_id,),
        ).fetchone()
        assert migrated[:5] == (original_rowid, job_id, "queued", None, "measurement")
        assert UUID(migrated[5])
        assert migrated[6:] == (None, None)
        assert (
            db.execute(
                "SELECT name FROM sqlite_master WHERE type='table' AND name='jobs_v1'"
            ).fetchone()
            is None
        )


def test_failed_v1_migration_rolls_back_rename_and_version(tmp_path: Path) -> None:
    database, job_id = _legacy_database(tmp_path)
    with closing(sqlite3.connect(database)) as db, db:
        db.execute("CREATE TABLE jobs_v1 (sentinel TEXT)")
        db.execute("INSERT INTO jobs_v1 VALUES ('keep')")
    with pytest.raises(sqlite3.OperationalError):
        JobStore(tmp_path)
    with closing(sqlite3.connect(database)) as db:
        assert db.execute("PRAGMA user_version").fetchone()[0] == 1
        assert db.execute("SELECT id FROM jobs").fetchone() == (job_id,)
        assert db.execute("SELECT sentinel FROM jobs_v1").fetchone() == ("keep",)


def test_v2_jobs_migrate_to_stable_reservations(tmp_path: Path) -> None:
    database = tmp_path / "jobs.sqlite3"
    job_id = str(uuid4())
    with closing(sqlite3.connect(database)) as db, db:
        db.execute(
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
                CHECK ((status = 'completed' AND kind = 'measurement') = (run_id IS NOT NULL)),
                CHECK (kind != 'build' OR status NOT IN ('running', 'importing')),
                CHECK ((status = 'failed') = (failure_step IS NOT NULL))
            )
            """
        )
        db.execute(
            "INSERT INTO jobs(id,created_at,status,snapshot) VALUES(?,?,'queued',?)",
            (job_id, "2026-02-03T04:05:06+00:00", '{"build_profile":"benchmark"}'),
        )
        db.execute("PRAGMA user_version=2")
    store = JobStore(tmp_path)
    try:
        row = store.get(UUID(job_id))
        assert row is not None
        assert UUID(row["run_link_id"])
        assert row["started_at"] is None
        assert row["ended_at"] is None
        from performance_hub.application.job_state import JobState

        store.update(UUID(job_id), JobState("running"), None)
        running = store.get(UUID(job_id))
        assert running is not None
        assert running["started_at"] is not None
        assert running["ended_at"] is None
        with pytest.raises(ValueError, match="reserved RunId"):
            store.update(UUID(job_id), JobState("completed"), str(uuid4()))
        store.update(UUID(job_id), JobState("completed"), running["run_link_id"])
        completed = store.get(UUID(job_id))
        assert completed is not None
        assert completed["started_at"] == running["started_at"]
        assert completed["ended_at"] is not None
    finally:
        store.close()
    with closing(sqlite3.connect(database)) as db:
        assert db.execute("PRAGMA user_version").fetchone()[0] == 4
        assert db.execute("SELECT COUNT(DISTINCT run_link_id) FROM jobs").fetchone()[0] == 1


def test_v3_schema_allows_terminal_run_publication_without_rewriting_history(
    tmp_path: Path,
) -> None:
    database = tmp_path / "jobs.sqlite3"
    job_id = str(uuid4())
    run_link_id = str(uuid4())
    with closing(sqlite3.connect(database)) as db, db:
        db.execute(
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
                CHECK ((status = 'completed' AND kind = 'measurement') = (run_id IS NOT NULL)),
                CHECK (kind != 'build' OR status NOT IN ('running', 'importing')),
                CHECK ((status = 'failed') = (failure_step IS NOT NULL))
            )
            """
        )
        db.execute(
            "INSERT INTO jobs(id,created_at,status,snapshot,failure_step,failure_message,"
            "run_link_id) "
            "VALUES(?,?,'failed',?,'execution','observed failure',?)",
            (job_id, "2026-03-04T05:06:07+00:00", '{"build_profile":"benchmark"}', run_link_id),
        )
        db.execute("CREATE UNIQUE INDEX jobs_run_link_id_idx ON jobs(run_link_id)")
        db.execute("PRAGMA user_version=3")
    store = JobStore(tmp_path)
    try:
        row = store.get(UUID(job_id))
        assert row is not None
        assert row["run_id"] is None
        assert row["ended_at"] is None
        with pytest.raises(ValueError, match="reserved RunId"):
            store.publish_run(UUID(job_id), str(uuid4()))
        store.publish_run(UUID(job_id), run_link_id)
        published = store.get(UUID(job_id))
        assert published is not None
        assert published["status"] == "failed"
        assert published["run_id"] == run_link_id
        with pytest.raises(ValueError, match="different RunId"):
            store.publish_run(UUID(job_id), str(uuid4()))
    finally:
        store.close()
    with closing(sqlite3.connect(database)) as db:
        assert db.execute("PRAGMA user_version").fetchone()[0] == 4


def test_job_record_exposes_preset_identity_and_safe_structured_failure(tmp_path: Path) -> None:
    from performance_hub.application.job_state import FailureStep, JobFailure, JobState
    from performance_hub.application.presets import RunConfig

    store = JobStore(tmp_path)
    try:
        config = RunConfig(
            preset_id=UUID("11111111-1111-4111-8111-111111111111"),
            revision=7,
            build_profile="benchmark",
            cases=["BM_A"],
            exact_filter="^BM_A$",
            catalog_version="catalog-v1",
            binary_fingerprint="sha256:test",
            measurement={"warmup_seconds": 0, "repetitions": 1, "min_time_seconds": 0.1},
            build_if_needed=False,
            workload=None,
        )
        created = store.create(config)
        assert created.preset_id == config.preset_id
        assert created.revision == 7
        row = store.get(created.id)
        assert row is not None
        store.update(
            created.id,
            JobState("failed", JobFailure(FailureStep.BUILD, "/private/path")),
            None,
        )
        failed = store.record(store.get(created.id))
        assert failed.preset_id == config.preset_id
        assert failed.revision == 7
        assert failed.failure is not None
        assert failed.failure.step == "build"
        assert failed.failure.message == "Benchmark build failed"

        build = store.create_build("benchmark")
        build_record = store.record(store.get(build.id))
        assert build_record.preset_id is None
        assert build_record.revision is None
        assert build_record.failure is None
    finally:
        store.close()


def test_ten_thousand_measurement_jobs_keep_reservations_and_terminal_matrix(
    tmp_path: Path,
) -> None:
    snapshot = RunConfig(
        preset_id=uuid4(),
        revision=1,
        build_profile="benchmark",
        cases=["case"],
        exact_filter="case",
        catalog_version="test",
        binary_fingerprint="test",
        measurement={},
        build_if_needed=False,
        workload=None,
    )
    snapshot_json = snapshot.model_dump_json()
    snapshot_fields = json.loads(snapshot_json)
    store = JobStore(tmp_path)
    try:
        for _ in range(10_000):
            store.create(snapshot)
        rows = store.measurement_reservations()
        assert len(rows) == 10_000
        links = [row["run_link_id"] for row in rows]
        job_ids = [row["id"] for row in rows]
        assert len(set(links)) == 10_000
        assert len(set(job_ids)) == 10_000
        unknown_fields = {
            "git_revision",
            "git_branch",
            "machine_name",
            "os",
            "architecture",
            "compiler",
            "cpu",
            "gpu",
            "tags",
        }
        assert unknown_fields.isdisjoint(snapshot_fields)

        terminal_rows = rows[:4]
        completed, failed, interrupted, cancelled = terminal_rows
        unsupported = rows[4]
        with pytest.raises(ValueError, match="reserved RunId"):
            store.update(UUID(completed["id"]), JobState("completed"), str(uuid4()))
        store.update(UUID(completed["id"]), JobState("completed"), completed["run_link_id"])
        store.update(
            UUID(failed["id"]),
            JobState("failed", JobFailure(FailureStep.EXECUTION, "observed failure")),
            None,
        )
        with pytest.raises(ValueError, match="reserved RunId"):
            store.publish_run(UUID(failed["id"]), str(uuid4()))
        store.publish_run(UUID(failed["id"]), failed["run_link_id"])
        store.update(UUID(interrupted["id"]), JobState("interrupted"), None)
        store.publish_run(UUID(interrupted["id"]), interrupted["run_link_id"])
        store.update(UUID(cancelled["id"]), JobState("cancelled"), None)
        store.publish_run(UUID(cancelled["id"]), cancelled["run_link_id"])
        store.update(UUID(unsupported["id"]), JobState("unsupported"), None)
        with pytest.raises(ValueError, match="different RunId"):
            store.publish_run(UUID(failed["id"]), str(uuid4()))

        counts = dict(
            store._db.execute("SELECT status,COUNT(*) FROM jobs GROUP BY status").fetchall()
        )
        assert counts == {
            "queued": 9_995,
            "unsupported": 1,
            "completed": 1,
            "failed": 1,
            "interrupted": 1,
            "cancelled": 1,
        }
        assert tuple(
            store._db.execute(
                "SELECT COUNT(DISTINCT run_link_id),COUNT(DISTINCT run_id) FROM jobs"
            ).fetchone()
        ) == (10_000, 4)
        for index, row in enumerate(rows):
            current = store.get(UUID(row["id"]))
            assert current is not None
            assert current["run_link_id"] == row["run_link_id"]
            assert current["snapshot"] == snapshot_json
            assert current["started_at"] is None
            if index < 4:
                assert current["run_id"] == current["run_link_id"]
                assert current["ended_at"] is not None
            elif index == 4:
                assert current["status"] == "unsupported"
                assert current["run_id"] is None
                assert current["ended_at"] is not None
            else:
                assert current["status"] == "queued"
                assert current["run_id"] is None
                assert current["ended_at"] is None
            assert current["failure_step"] == (
                "execution" if current["status"] == "failed" else None
            )

        build = store.create_build("benchmark")
        store.update(build.id, JobState("unsupported"), None)
        build_row = store.get(build.id)
        assert build_row is not None
        assert build_row["kind"] == "build"
        assert build_row["run_link_id"] is None
        assert build_row["run_id"] is None
        assert build_row["started_at"] is None
        assert build_row["ended_at"] is not None
        assert not (tmp_path / "performance-hub.sqlite3").exists()
    finally:
        store.close()


