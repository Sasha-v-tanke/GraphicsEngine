"""Read immutable imported Runs from the canonical native SQLite repository."""

import json
import sqlite3
from contextlib import closing
from pathlib import Path
from uuid import UUID

from performance_hub.application.import_service import read_import_snapshot
from performance_hub.application.presets import RunConfig


def read_run(root: Path, run_id: UUID) -> dict:
    database = root / "performance-hub.sqlite3"
    if database.is_symlink() or not database.is_file():
        raise OSError("Run storage is unavailable")
    try:
        with closing(sqlite3.connect(database.as_uri() + "?mode=ro", uri=True, timeout=1)) as db:
            db.execute("BEGIN")
            row = db.execute(
                "SELECT run_config_json FROM runs "
                "WHERE run_id=? AND source='import' AND status='completed'",
                (str(run_id),),
            ).fetchone()
        if row is None:
            raise LookupError(run_id)
        stored = json.loads(row[0])
        if stored.get("origin") != "google-benchmark-json":
            raise LookupError(run_id)
        config = RunConfig.model_validate(stored["runner_snapshot"])
        snapshot = read_import_snapshot(root, str(run_id))
        if snapshot is None:
            raise LookupError(run_id)
        return {
            "run_id": run_id,
            "config": config,
            "metrics": {
                "descriptors": snapshot.descriptors,
                "samples": snapshot.samples,
                "aggregates": snapshot.aggregates,
            },
        }
    except (sqlite3.Error, KeyError, TypeError, ValueError) as error:
        raise OSError("Run storage is unavailable") from error
