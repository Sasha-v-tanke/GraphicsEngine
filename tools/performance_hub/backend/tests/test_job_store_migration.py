import sqlite3
from contextlib import closing
from pathlib import Path
from uuid import UUID, uuid4

import pytest

from performance_hub.application.job_store import JobStore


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
        assert store.record(row).build_profile == "benchmark"
    finally:
        store.close()

    with closing(sqlite3.connect(database)) as db:
        assert db.execute("PRAGMA user_version").fetchone()[0] == 2
        migrated = db.execute(
            "SELECT rowid, id, status, run_id, kind FROM jobs WHERE id=?", (job_id,)
        ).fetchone()
        assert migrated == (original_rowid, job_id, "queued", None, "measurement")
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
