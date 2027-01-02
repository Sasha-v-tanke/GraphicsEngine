import json
import sqlite3
from uuid import uuid4

from fastapi.testclient import TestClient

from performance_hub.config import Settings
from performance_hub.main import create_app


def _client(tmp_path, run_ids):
    data_root = tmp_path / "data"
    data_root.mkdir()
    with sqlite3.connect(data_root / "performance-hub.sqlite3") as db:
        db.executescript(
            """
            CREATE TABLE runs(
                run_id TEXT PRIMARY KEY,
                status TEXT,
                source TEXT,
                run_config_json TEXT
            );
            CREATE TABLE run_cases(
                run_id TEXT,
                case_key TEXT,
                outcome TEXT,
                PRIMARY KEY(run_id,case_key)
            );
            CREATE TABLE metric_descriptors(
                metric_id TEXT PRIMARY KEY,
                group_path TEXT,
                unit TEXT,
                optimization TEXT,
                allowed_aggregates TEXT
            );
            CREATE TABLE metric_samples(
                run_id TEXT,
                case_key TEXT,
                metric_id TEXT,
                repetition INTEGER,
                value REAL
            );
            CREATE TABLE metric_aggregates(
                run_id TEXT,
                case_key TEXT,
                metric_id TEXT,
                aggregate_name TEXT,
                value REAL
            );
            """
        )
        group_path = '["Ecs","BM_Scene","BM_Scene/100","cpu","cpu_time"]'
        metadata = {"metric_snapshot": {"version": 1, "descriptors": {"m": ["time", "time"]}}}
        db.executemany(
            "INSERT INTO runs VALUES (?, 'completed', 'import', ?)",
            [(run_id, json.dumps(metadata)) for run_id in run_ids],
        )
        db.executemany(
            "INSERT INTO run_cases VALUES (?, ?, 'measured')",
            [(run_id, '["BM_Scene/100","cpu"]') for run_id in run_ids],
        )
        db.execute(
            "INSERT INTO metric_descriptors VALUES ('m', ?, 'ns', 'minimize', 'mean,median')",
            (group_path,),
        )
        sample_values = [
            (run_ids[0], '["BM_Scene/100","cpu"]', 0, 4.0),
            (run_ids[0], '["BM_Scene/100","cpu"]', 1, 6.0),
            (run_ids[1], '["BM_Scene/100","cpu"]', 0, 5.0),
        ]
        if len(run_ids) > 2:
            sample_values.append((run_ids[2], '["BM_Scene/100","cpu"]', 0, 5.0))
        db.executemany(
            "INSERT INTO metric_samples VALUES (?, ?, 'm', ?, ?)",
            sample_values,
        )
        db.execute(
            "INSERT INTO metric_aggregates VALUES (?, ?, 'm', 'mean', 5.0)",
            (run_ids[0], '["BM_Scene/100","cpu"]'),
        )
    repository_root = tmp_path / "repository"
    repository_root.mkdir()
    settings = Settings(repository_root=repository_root, data_root=data_root)
    return TestClient(create_app(settings), base_url="http://localhost"), data_root


def test_comparison_mean_uses_raw_repetitions_and_marks_all_ties(tmp_path):
    run_ids = [str(uuid4()) for _ in range(3)]
    client, _ = _client(tmp_path, run_ids)
    response = client.post("/api/v1/comparisons/query", json={"selected_run_ids": run_ids})
    assert response.status_code == 200, response.text
    result = response.json()
    assert result["run_ids"] == run_ids
    row = result["rows"][0]
    assert [column["value"] for column in row["columns"]] == [5.0, 5.0, 5.0]
    assert [column["is_winner"] for column in row["columns"]] == [True, True, True]
    assert [column["sample_count"] for column in row["columns"]] == [2, 1, 1]
    assert row["group_path"] == ["Ecs", "BM_Scene", "BM_Scene/100 [cpu]", "cpu_time"]


def test_comparison_zero_best_negative_values_and_missing_case(tmp_path):
    run_ids = [str(uuid4()) for _ in range(3)]
    client, data_root = _client(tmp_path, run_ids)
    with sqlite3.connect(data_root / "performance-hub.sqlite3") as db:
        db.execute("UPDATE metric_descriptors SET optimization='maximize'")
        db.execute("DELETE FROM metric_samples")
        db.executemany(
            "INSERT INTO metric_samples VALUES (?, ?, 'm', 0, ?)",
            [
                (run_ids[0], '["BM_Scene/100","cpu"]', 0.0),
                (run_ids[1], '["BM_Scene/100","cpu"]', -1.0),
            ],
        )
        db.execute("DELETE FROM run_cases WHERE run_id=?", (run_ids[2],))
    response = client.post("/api/v1/comparisons/query", json={"selected_run_ids": run_ids})
    assert response.status_code == 200, response.text
    columns = response.json()["rows"][0]["columns"]
    assert columns[0]["is_winner"] is True
    assert columns[1]["value"] == -1.0
    assert columns[1]["delta_absolute"] == -1.0
    assert columns[1]["delta_percent"] is None
    assert columns[2]["value"] is None
    assert columns[2]["status"] == "missing_case"


def test_comparison_rejects_duplicate_run_ids_and_unknown_runs(tmp_path):
    run_ids = [str(uuid4()) for _ in range(2)]
    client, _ = _client(tmp_path, run_ids)
    duplicate = client.post(
        "/api/v1/comparisons/query",
        json={"selected_run_ids": [run_ids[0], run_ids[0]]},
    )
    assert duplicate.status_code == 422
    missing = client.post(
        "/api/v1/comparisons/query",
        json={"selected_run_ids": [run_ids[0], str(uuid4())]},
    )
    assert missing.status_code == 404


def test_comparison_neutral_and_unsupported_aggregation(tmp_path):
    run_ids = [str(uuid4()) for _ in range(2)]
    client, data_root = _client(tmp_path, run_ids)
    with sqlite3.connect(data_root / "performance-hub.sqlite3") as db:
        db.execute(
            "UPDATE metric_descriptors SET optimization='neutral',allowed_aggregates='median'"
        )
    response = client.post("/api/v1/comparisons/query", json={"selected_run_ids": run_ids})
    assert response.status_code == 200, response.text
    row = response.json()["rows"][0]
    assert row["best_value"] is None
    assert all(not column["is_winner"] for column in row["columns"])
    assert all(column["status"] == "unsupported_aggregation" for column in row["columns"])


def test_aggregate_only_metric_is_not_treated_as_a_repetition(tmp_path):
    run_ids = [str(uuid4()) for _ in range(3)]
    client, data_root = _client(tmp_path, run_ids)
    with sqlite3.connect(data_root / "performance-hub.sqlite3") as db:
        db.execute("DELETE FROM metric_samples WHERE run_id=?", (run_ids[0],))
    response = client.post("/api/v1/comparisons/query", json={"selected_run_ids": run_ids})
    assert response.status_code == 200, response.text
    columns = response.json()["rows"][0]["columns"]
    assert columns[0]["value"] is None
    assert columns[0]["status"] == "no_repetitions"
    assert columns[1]["value"] == 5.0
