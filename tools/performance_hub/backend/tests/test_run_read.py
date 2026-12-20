import asyncio
import json
import sqlite3
from contextlib import closing
from pathlib import Path
from uuid import uuid4

import pytest
from fastapi.testclient import TestClient

from performance_hub.api.dependencies import get_jobs
from performance_hub.application.run_read import read_run
from performance_hub.config import Settings
from performance_hub.main import create_app


def test_read_saved_run_by_exact_id(tmp_path: Path) -> None:
    run_id = uuid4()
    config = {
        "schema_version": 1,
        "preset_id": str(uuid4()),
        "revision": 3,
        "build_profile": "benchmark",
        "cases": ["BM_Case[1]", "BM_Case[2]"],
        "exact_filter": "^(BM_Case\\[1\\]|BM_Case\\[2\\])$",
        "catalog_version": "catalog-v1",
        "binary_fingerprint": "sha256:test",
        "measurement": {
            "warmup_seconds": 0,
            "repetitions": 1,
            "min_time_seconds": 0.1,
            "flags": [],
        },
        "build_if_needed": False,
        "workload": None,
    }
    data_root = tmp_path / "data"
    data_root.mkdir()
    database = data_root / "performance-hub.sqlite3"
    with closing(sqlite3.connect(database)) as db, db:
        db.execute(
            "CREATE TABLE runs (run_id TEXT, source TEXT, status TEXT, run_config_json TEXT)"
        )
        db.execute(
            "INSERT INTO runs VALUES (?, 'import', 'completed', ?)",
            (
                str(run_id),
                json.dumps(
                    {
                        "origin": "google-benchmark-json",
                        "runner_snapshot": config,
                        "metric_snapshot": {
                            "version": 1,
                            "descriptors": {"time": ["benchmark", "time"]},
                            "original_units": [['["BM_Case[1]","cpu"]', "time", 0, "ns"]],
                        },
                    }
                ),
            ),
        )
        db.execute("CREATE TABLE metric_samples (run_id, case_key, metric_id, repetition, value)")
        db.execute(
            "CREATE TABLE metric_aggregates "
            "(run_id, case_key, metric_id, aggregate_name, value)"
        )
        db.execute(
            "CREATE TABLE metric_descriptors "
            "(metric_id, group_path, unit, optimization, allowed_aggregates)"
        )
        db.execute(
            "INSERT INTO metric_samples VALUES (?, ?, ?, 0, 12.5)",
            (str(run_id), '["BM_Case[1]","cpu"]', "time"),
        )
        db.execute("INSERT INTO metric_descriptors VALUES ('time', '[]', 'ns', 'minimize', 'mean')")
    result = read_run(data_root, run_id)
    assert result["run_id"] == run_id
    assert result["config"].model_dump(mode="json") == config
    assert len(result["metrics"]["samples"]) == 1
    assert result["metrics"]["samples"][0].value == 12.5

    class RunReader:
        async def get_run(self, value):
            return await asyncio.to_thread(read_run, data_root, value)

    service = RunReader()
    repository_root = tmp_path / "repository"
    repository_root.mkdir()
    settings = Settings(repository_root=repository_root, data_root=data_root)
    app = create_app(settings)
    app.dependency_overrides[get_jobs] = lambda: service
    with TestClient(app, base_url="http://localhost") as client:
        response = client.get(f"/api/v1/runs/{run_id}")
        assert response.status_code == 200, f"{response.status_code}: {response.text}"
        assert response.json()["run_id"] == str(run_id)
        assert response.json()["config"]["cases"] == config["cases"]
        assert len(response.json()["metrics"]["samples"]) == 1
    with pytest.raises(LookupError):
        read_run(data_root, uuid4())
