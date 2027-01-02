import json
import math
import sqlite3
from uuid import uuid4

import pytest
from fastapi.testclient import TestClient

from performance_hub.application import comparisons
from performance_hub.config import Settings
from performance_hub.main import create_app

_DEFAULT_CASE = '["BM_Scene/100","cpu"]'
_GROUP_PATH = '["Ecs","BM_Scene","BM_Scene/100","cpu","cpu_time"]'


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
                case_row_id INTEGER PRIMARY KEY AUTOINCREMENT,
                run_id TEXT NOT NULL,
                case_key TEXT NOT NULL,
                outcome TEXT NOT NULL,
                UNIQUE(run_id,case_key)
            );
            CREATE INDEX run_cases_lookup_idx ON run_cases(run_id,case_key);
            CREATE TABLE metric_descriptors(
                descriptor_row_id INTEGER PRIMARY KEY AUTOINCREMENT,
                metric_id TEXT UNIQUE,
                group_path TEXT NOT NULL,
                unit TEXT NOT NULL,
                optimization TEXT NOT NULL,
                allowed_aggregates TEXT NOT NULL
            );
            CREATE TABLE metric_samples(
                sample_row_id INTEGER PRIMARY KEY AUTOINCREMENT,
                run_id TEXT NOT NULL,
                case_key TEXT NOT NULL,
                metric_id TEXT NOT NULL,
                repetition INTEGER NOT NULL,
                value REAL NOT NULL,
                UNIQUE(run_id,case_key,metric_id,repetition)
            );
            CREATE INDEX metric_samples_lookup_idx
                ON metric_samples(run_id,case_key,metric_id);
            CREATE TABLE metric_aggregates(
                aggregate_row_id INTEGER PRIMARY KEY AUTOINCREMENT,
                run_id TEXT NOT NULL,
                case_key TEXT NOT NULL,
                metric_id TEXT NOT NULL,
                aggregate_name TEXT NOT NULL,
                value REAL NOT NULL,
                UNIQUE(run_id,case_key,metric_id,aggregate_name)
            );
            """
        )
        metadata = {
            "metric_snapshot": {
                "version": 1,
                "descriptors": {"m": ["time", "time"]},
            }
        }
        db.executemany(
            "INSERT INTO runs VALUES (?, 'completed', 'import', ?)",
            [(run_id, json.dumps(metadata)) for run_id in run_ids],
        )
        db.executemany(
            "INSERT INTO run_cases(run_id,case_key,outcome) VALUES (?, ?, 'measured')",
            [(run_id, _DEFAULT_CASE) for run_id in run_ids],
        )
        db.execute(
            "INSERT INTO metric_descriptors(metric_id,group_path,unit,"
            "optimization,allowed_aggregates) "
            "VALUES ('m', ?, 'ns', 'minimize', 'mean,median')",
            (_GROUP_PATH,),
        )
        sample_values = [
            (run_ids[0], _DEFAULT_CASE, "m", 0, 4.0),
            (run_ids[0], _DEFAULT_CASE, "m", 1, 6.0),
            (run_ids[1], _DEFAULT_CASE, "m", 0, 5.0),
        ]
        if len(run_ids) > 2:
            sample_values.append((run_ids[2], _DEFAULT_CASE, "m", 0, 5.0))
        db.executemany(
            "INSERT INTO metric_samples(run_id,case_key,metric_id,repetition,value) "
            "VALUES (?, ?, ?, ?, ?)",
            sample_values,
        )
        db.execute(
            "INSERT INTO metric_aggregates(run_id,case_key,metric_id,aggregate_name,value) "
            "VALUES (?, ?, 'm', 'mean', 5.0)",
            (run_ids[0], _DEFAULT_CASE),
        )
    repository_root = tmp_path / "repository"
    repository_root.mkdir()
    settings = Settings(repository_root=repository_root, data_root=data_root)
    return TestClient(create_app(settings), base_url="http://localhost"), data_root


def _query(client, run_ids, **filters):
    return client.post(
        "/api/v1/comparisons/query",
        json={"selected_run_ids": run_ids, **filters},
    )


def test_comparison_mean_preserves_run_order_and_all_exact_ties_across_environments(tmp_path):
    run_ids = [str(uuid4()) for _ in range(3)]
    client, data_root = _client(tmp_path, run_ids)
    with sqlite3.connect(data_root / "performance-hub.sqlite3") as db:
        for index, run_id in enumerate(run_ids):
            metadata = {
                "metric_snapshot": {"version": 1, "descriptors": {"m": ["time", "time"]}},
                "platform": f"platform-{index}",
                "build": f"build-{index}",
            }
            db.execute(
                "UPDATE runs SET run_config_json=? WHERE run_id=?",
                (json.dumps(metadata), run_id),
            )

    response = _query(client, run_ids)
    assert response.status_code == 200, response.text
    result = response.json()
    assert result["run_ids"] == run_ids
    row = result["rows"][0]
    assert [column["value"] for column in row["columns"]] == [5.0, 5.0, 5.0]
    assert [column["is_winner"] for column in row["columns"]] == [True, True, True]
    assert [column["sample_count"] for column in row["columns"]] == [2, 1, 1]
    assert row["group_path"] == ["Ecs", "BM_Scene", "BM_Scene/100 [cpu]", "cpu_time"]


def test_minimize_highlights_4_20_over_4_21_without_significance_threshold(tmp_path):
    run_ids = [str(uuid4()) for _ in range(2)]
    client, data_root = _client(tmp_path, run_ids)
    with sqlite3.connect(data_root / "performance-hub.sqlite3") as db:
        db.execute("DELETE FROM metric_samples")
        db.executemany(
            "INSERT INTO metric_samples(run_id,case_key,metric_id,repetition,value) "
            "VALUES (?, ?, 'm', 0, ?)",
            [(run_ids[0], _DEFAULT_CASE, 4.20), (run_ids[1], _DEFAULT_CASE, 4.21)],
        )
    response = _query(client, run_ids)
    assert response.status_code == 200, response.text
    columns = response.json()["rows"][0]["columns"]
    assert [column["is_winner"] for column in columns] == [True, False]
    assert columns[1]["delta_absolute"] == pytest.approx(0.01)
    assert columns[1]["delta_percent"] == pytest.approx(0.01 / 4.20 * 100)


def test_maximize_negative_values_and_signed_percentages(tmp_path):
    run_ids = [str(uuid4()) for _ in range(3)]
    client, data_root = _client(tmp_path, run_ids)
    with sqlite3.connect(data_root / "performance-hub.sqlite3") as db:
        db.execute("UPDATE metric_descriptors SET optimization='maximize'")
        db.execute("DELETE FROM metric_samples")
        db.executemany(
            "INSERT INTO metric_samples(run_id,case_key,metric_id,repetition,value) "
            "VALUES (?, ?, 'm', 0, ?)",
            [
                (run_ids[0], _DEFAULT_CASE, -2.0),
                (run_ids[1], _DEFAULT_CASE, -4.0),
                (run_ids[2], _DEFAULT_CASE, -2.0),
            ],
        )
    response = _query(client, run_ids)
    assert response.status_code == 200, response.text
    columns = response.json()["rows"][0]["columns"]
    assert [column["is_winner"] for column in columns] == [True, False, True]
    assert columns[1]["delta_absolute"] == -2.0
    assert columns[1]["delta_percent"] == pytest.approx(-100.0)


def test_zero_best_keeps_absolute_delta_and_undefined_percentage(tmp_path):
    run_ids = [str(uuid4()) for _ in range(2)]
    client, data_root = _client(tmp_path, run_ids)
    with sqlite3.connect(data_root / "performance-hub.sqlite3") as db:
        db.execute("UPDATE metric_descriptors SET optimization='maximize'")
        db.execute("DELETE FROM metric_samples")
        db.executemany(
            "INSERT INTO metric_samples(run_id,case_key,metric_id,repetition,value) "
            "VALUES (?, ?, 'm', 0, ?)",
            [(run_ids[0], _DEFAULT_CASE, 0.0), (run_ids[1], _DEFAULT_CASE, -1.0)],
        )
    response = _query(client, run_ids)
    assert response.status_code == 200, response.text
    columns = response.json()["rows"][0]["columns"]
    assert columns[0]["is_winner"] is True
    assert columns[1]["delta_absolute"] == -1.0
    assert columns[1]["delta_percent"] is None


def test_status_precedence_distinguishes_case_metric_and_aggregation_absence(tmp_path):
    run_ids = [str(uuid4()) for _ in range(6)]
    client, data_root = _client(tmp_path, run_ids)
    with sqlite3.connect(data_root / "performance-hub.sqlite3") as db:
        db.execute("UPDATE metric_descriptors SET allowed_aggregates='median'")
        db.execute("DELETE FROM metric_samples WHERE run_id=?", (run_ids[0],))
        db.execute(
            "INSERT INTO metric_samples(run_id,case_key,metric_id,repetition,value) "
            "VALUES (?, ?, 'm', 0, 3.0)",
            (run_ids[0], _DEFAULT_CASE),
        )
        db.execute("DELETE FROM run_cases WHERE run_id=?", (run_ids[1],))
        db.execute(
            "UPDATE run_cases SET outcome='skipped' WHERE run_id=?",
            (run_ids[2],),
        )
        db.execute(
            "DELETE FROM metric_samples WHERE run_id=?",
            (run_ids[3],),
        )
        db.execute(
            "DELETE FROM metric_aggregates WHERE run_id=?",
            (run_ids[0],),
        )
        db.execute(
            "INSERT INTO metric_aggregates(run_id,case_key,metric_id,aggregate_name,value) "
            "VALUES (?, ?, 'm', 'median', 3.0)",
            (run_ids[4], _DEFAULT_CASE),
        )
        db.execute(
            "UPDATE run_cases SET outcome='error' WHERE run_id=?",
            (run_ids[3],),
        )
        db.execute(
            "DELETE FROM metric_samples WHERE run_id=?",
            (run_ids[4],),
        )
        db.execute(
            "DELETE FROM metric_samples WHERE run_id=?",
            (run_ids[5],),
        )
        db.execute(
            "DELETE FROM metric_aggregates WHERE run_id=?",
            (run_ids[5],),
        )
    response = _query(client, run_ids)
    assert response.status_code == 200, response.text
    columns = response.json()["rows"][0]["columns"]
    assert [column["status"] for column in columns] == [
        "unsupported_aggregation",
        "missing_case",
        "case_not_measured",
        "case_not_measured",
        "no_repetitions",
        "missing_metric",
    ]
    assert all(column["value"] is None for column in columns)


def test_neutral_metric_has_no_winner_and_filtering_is_applied(tmp_path):
    run_ids = [str(uuid4()) for _ in range(2)]
    client, data_root = _client(tmp_path, run_ids)
    with sqlite3.connect(data_root / "performance-hub.sqlite3") as db:
        db.execute("UPDATE metric_descriptors SET optimization='neutral'")
    response = _query(
        client,
        run_ids,
        case_keys=[_DEFAULT_CASE],
        metric_ids=["m"],
    )
    assert response.status_code == 200, response.text
    row = response.json()["rows"][0]
    assert row["best_value"] is None
    assert all(not column["is_winner"] for column in row["columns"])
    assert _query(client, run_ids, metric_ids=["not-present"]).json()["rows"] == []


def test_different_case_workload_and_metric_methodology_do_not_merge(tmp_path):
    run_ids = [str(uuid4()) for _ in range(2)]
    client, data_root = _client(tmp_path, run_ids)
    other_case = '["BM_Scene/200","cpu"]'
    with sqlite3.connect(data_root / "performance-hub.sqlite3") as db:
        db.execute(
            "INSERT INTO run_cases(run_id,case_key,outcome) VALUES (?, ?, 'measured')",
            (run_ids[1], other_case),
        )
        db.execute(
            "INSERT INTO metric_descriptors(metric_id,group_path,unit,"
            "optimization,allowed_aggregates) "
            "VALUES ('cycles', ?, 'cycles', 'maximize', 'mean')",
            (_GROUP_PATH,),
        )
        db.execute(
            "INSERT INTO metric_samples(run_id,case_key,metric_id,repetition,value) "
            "VALUES (?, ?, 'cycles', 0, 100.0)",
            (run_ids[1], other_case),
        )
        metadata = {
            "metric_snapshot": {
                "version": 1,
                "descriptors": {
                    "m": ["time", "time"],
                    "cycles": ["hardware", "cycles"],
                },
            }
        }
        db.execute(
            "UPDATE runs SET run_config_json=? WHERE run_id=?",
            (json.dumps(metadata), run_ids[1]),
        )
    response = _query(client, run_ids)
    assert response.status_code == 200, response.text
    rows = response.json()["rows"]
    assert len(rows) == 2
    assert {row["case_key"] for row in rows} == {_DEFAULT_CASE, other_case}
    cycles = next(row for row in rows if row["metric_id"] == "cycles")
    assert cycles["unit"] == "cycles"
    assert cycles["source"] == "hardware"
    assert cycles["dimension"] == "cycles"
    assert [column["status"] for column in cycles["columns"]] == [
        "missing_case",
        "measured",
    ]


def test_source_and_dimension_snapshots_create_distinct_rows(tmp_path):
    run_ids = [str(uuid4()) for _ in range(2)]
    client, data_root = _client(tmp_path, run_ids)
    with sqlite3.connect(data_root / "performance-hub.sqlite3") as db:
        metadata = {
            "metric_snapshot": {
                "version": 1,
                "descriptors": {"m": ["wall", "duration"]},
            }
        }
        db.execute(
            "UPDATE runs SET run_config_json=? WHERE run_id=?",
            (json.dumps(metadata), run_ids[1]),
        )
    response = _query(client, run_ids)
    assert response.status_code == 200, response.text
    rows = response.json()["rows"]
    assert {(row["source"], row["dimension"]) for row in rows} == {
        ("time", "time"),
        ("wall", "duration"),
    }
    assert all(len(row["columns"]) == 2 for row in rows)
    assert all(
        sum(column["status"] == "measured" for column in row["columns"]) == 1 for row in rows
    )


def test_result_is_deterministic_across_physical_sample_insertion_order(tmp_path):
    run_ids = [str(uuid4()) for _ in range(2)]
    client, data_root = _client(tmp_path, run_ids)
    with sqlite3.connect(data_root / "performance-hub.sqlite3") as db:
        db.execute("DELETE FROM metric_samples")
        db.executemany(
            "INSERT INTO metric_samples(run_id,case_key,metric_id,repetition,value) "
            "VALUES (?, ?, 'm', ?, ?)",
            [
                (run_ids[0], _DEFAULT_CASE, 2, 0.1),
                (run_ids[0], _DEFAULT_CASE, 0, 0.2),
                (run_ids[0], _DEFAULT_CASE, 1, 0.3),
                (run_ids[1], _DEFAULT_CASE, 0, 0.2),
            ],
        )
    first = _query(client, run_ids).json()
    with sqlite3.connect(data_root / "performance-hub.sqlite3") as db:
        db.execute("DELETE FROM metric_samples")
        db.executemany(
            "INSERT INTO metric_samples(run_id,case_key,metric_id,repetition,value) "
            "VALUES (?, ?, 'm', ?, ?)",
            [
                (run_ids[1], _DEFAULT_CASE, 0, 0.2),
                (run_ids[0], _DEFAULT_CASE, 1, 0.3),
                (run_ids[0], _DEFAULT_CASE, 0, 0.2),
                (run_ids[0], _DEFAULT_CASE, 2, 0.1),
            ],
        )
    second = _query(client, run_ids).json()
    assert first == second


def test_query_plan_uses_lookup_index_without_temporary_sort(tmp_path):
    run_ids = [str(uuid4()) for _ in range(2)]
    _, data_root = _client(tmp_path, run_ids)
    with sqlite3.connect(data_root / "performance-hub.sqlite3") as db:
        plan = db.execute(
            "EXPLAIN QUERY PLAN "
            "SELECT s.run_id,s.case_key,s.metric_id,s.repetition,s.value "
            "FROM metric_samples AS s INDEXED BY metric_samples_lookup_idx "
            "CROSS JOIN run_cases AS c ON c.run_id=s.run_id AND c.case_key=s.case_key "
            "CROSS JOIN metric_descriptors AS d ON d.metric_id=s.metric_id "
            "WHERE s.run_id IN (?,?) AND c.outcome='measured' LIMIT 50001",
            run_ids,
        ).fetchall()
        details = " ".join(row[3] for row in plan).upper()
        assert "METRIC_SAMPLES_LOOKUP_IDX" in details
        assert "USE TEMP B-TREE" not in details
        aggregate_plan = db.execute(
            "EXPLAIN QUERY PLAN "
            "SELECT a.run_id,a.case_key,a.metric_id "
            "FROM metric_aggregates AS a "
            "CROSS JOIN run_cases AS c ON c.run_id=a.run_id AND c.case_key=a.case_key "
            "CROSS JOIN metric_descriptors AS d ON d.metric_id=a.metric_id "
            "WHERE a.run_id IN (?,?) AND c.outcome='measured' LIMIT 5001",
            run_ids,
        ).fetchall()
        aggregate_details = " ".join(row[3] for row in aggregate_plan).upper()
        assert "SQLITE_AUTOINDEX_METRIC_AGGREGATES" in aggregate_details
        assert "USE TEMP B-TREE" not in aggregate_details
        vm_operations = 0

        def count_vm():
            nonlocal vm_operations
            vm_operations += 1
            return 0

        db.set_progress_handler(count_vm, 1)
        db.execute(
            "SELECT s.sample_row_id FROM metric_samples AS s "
            "INDEXED BY metric_samples_lookup_idx WHERE s.run_id IN (?,?) LIMIT 50001",
            run_ids,
        ).fetchall()
        db.set_progress_handler(None, 0)
        assert vm_operations > 0


def test_more_than_50000_raw_repetitions_is_rejected_without_full_fetch(tmp_path):
    run_ids = [str(uuid4()) for _ in range(2)]
    client, data_root = _client(tmp_path, run_ids)
    with sqlite3.connect(data_root / "performance-hub.sqlite3") as db:
        db.executemany(
            "INSERT INTO metric_samples(run_id,case_key,metric_id,repetition,value) "
            "VALUES (?, ?, 'm', ?, 1.0)",
            [(run_ids[0], _DEFAULT_CASE, repetition) for repetition in range(2, 50_002)],
        )
    response = _query(client, run_ids)
    assert response.status_code == 413
    assert response.json()["error"]["code"] == "comparison_too_large"


def test_sparse_rejected_metric_filter_is_limited_by_sqlite_vm_budget(tmp_path, monkeypatch):
    run_ids = [str(uuid4()) for _ in range(2)]
    client, data_root = _client(tmp_path, run_ids)
    with sqlite3.connect(data_root / "performance-hub.sqlite3") as db:
        db.executemany(
            "INSERT INTO metric_samples(run_id,case_key,metric_id,repetition,value) "
            "VALUES (?, ?, 'm', ?, 1.0)",
            [(run_ids[0], _DEFAULT_CASE, repetition) for repetition in range(2, 20_002)],
        )
    monkeypatch.setattr(comparisons, "_MAX_SQLITE_VM_OPS", 2_000)
    response = _query(client, run_ids, metric_ids=["absent"])
    assert response.status_code == 413
    assert response.json()["error"]["code"] == "comparison_too_expensive"


def test_case_inventory_limit_is_enforced(tmp_path):
    run_ids = [str(uuid4()) for _ in range(2)]
    client, data_root = _client(tmp_path, run_ids)
    with sqlite3.connect(data_root / "performance-hub.sqlite3") as db:
        db.executemany(
            "INSERT INTO run_cases(run_id,case_key,outcome) VALUES (?, ?, 'skipped')",
            [
                (run_ids[0], json.dumps([f"BM_{index}", "cpu"], separators=(",", ":")))
                for index in range(50_001)
            ],
        )
    response = _query(client, run_ids)
    assert response.status_code == 413
    assert response.json()["error"]["code"] == "comparison_too_large"


def test_response_byte_limit_is_enforced(tmp_path, monkeypatch):
    run_ids = [str(uuid4()) for _ in range(2)]
    client, _ = _client(tmp_path, run_ids)
    monkeypatch.setattr(comparisons, "_MAX_RESPONSE_BYTES", 128)
    response = _query(client, run_ids)
    assert response.status_code == 413
    assert response.json()["error"]["code"] == "comparison_too_large"


def test_duplicate_ids_unknown_runs_and_invalid_filters_are_rejected(tmp_path):
    run_ids = [str(uuid4()) for _ in range(2)]
    client, _ = _client(tmp_path, run_ids)
    assert _query(client, [run_ids[0], run_ids[0]]).status_code == 422
    assert _query(client, [run_ids[0], str(uuid4())]).status_code == 404
    assert _query(client, run_ids, case_keys=["not-canonical"]).status_code == 422
    assert _query(client, run_ids, metric_ids=[""]).status_code == 422
    assert _query(client, run_ids, metric_ids=["m", "m"]).status_code == 422


def test_comparison_database_is_read_only(tmp_path):
    run_ids = [str(uuid4()) for _ in range(2)]
    client, data_root = _client(tmp_path, run_ids)
    with sqlite3.connect(data_root / "performance-hub.sqlite3") as db:
        before = db.execute("PRAGMA user_version").fetchone()[0]
        before_count = db.execute("SELECT COUNT(*) FROM metric_samples").fetchone()[0]
    response = _query(client, run_ids)
    assert response.status_code == 200, response.text
    with sqlite3.connect(data_root / "performance-hub.sqlite3") as db:
        assert db.execute("PRAGMA user_version").fetchone()[0] == before
        assert db.execute("SELECT COUNT(*) FROM metric_samples").fetchone()[0] == before_count


def test_more_than_5000_result_rows_is_rejected(tmp_path):
    run_ids = [str(uuid4()) for _ in range(2)]
    client, data_root = _client(tmp_path, run_ids)
    metric_ids = [f"metric-{index:04d}" for index in range(5_001)]
    with sqlite3.connect(data_root / "performance-hub.sqlite3") as db:
        db.executemany(
            "INSERT INTO metric_descriptors(metric_id,group_path,unit,"
            "optimization,allowed_aggregates) "
            "VALUES (?, ?, 'ns', 'minimize', 'mean')",
            [(metric_id, _GROUP_PATH) for metric_id in metric_ids],
        )
        db.executemany(
            "INSERT INTO metric_samples(run_id,case_key,metric_id,repetition,value) "
            "VALUES (?, ?, ?, 0, 1.0)",
            [(run_ids[0], _DEFAULT_CASE, metric_id) for metric_id in metric_ids],
        )
    response = _query(client, run_ids)
    assert response.status_code == 413
    assert response.json()["error"]["code"] == "comparison_too_large"


def test_sparse_rejected_aggregate_filter_is_limited_by_sqlite_vm_budget(tmp_path, monkeypatch):
    run_ids = [str(uuid4()) for _ in range(2)]
    client, data_root = _client(tmp_path, run_ids)
    metric_ids = [f"aggregate-{index:05d}" for index in range(20_000)]
    with sqlite3.connect(data_root / "performance-hub.sqlite3") as db:
        db.execute("DELETE FROM metric_samples")
        db.executemany(
            "INSERT INTO metric_descriptors(metric_id,group_path,unit,"
            "optimization,allowed_aggregates) "
            "VALUES (?, ?, 'ns', 'minimize', 'median')",
            [(metric_id, _GROUP_PATH) for metric_id in metric_ids],
        )
        db.executemany(
            "INSERT INTO metric_aggregates(run_id,case_key,metric_id,aggregate_name,value) "
            "VALUES (?, ?, ?, 'median', 1.0)",
            [(run_ids[0], _DEFAULT_CASE, metric_id) for metric_id in metric_ids],
        )
    monkeypatch.setattr(comparisons, "_MAX_SQLITE_VM_OPS", 2_000)
    response = _query(client, run_ids, metric_ids=["absent"])
    assert response.status_code == 413
    assert response.json()["error"]["code"] == "comparison_too_expensive"


def test_more_than_5000_aggregate_rows_is_rejected(tmp_path):
    run_ids = [str(uuid4()) for _ in range(2)]
    client, data_root = _client(tmp_path, run_ids)
    metric_ids = [f"aggregate-{index:04d}" for index in range(5_001)]
    with sqlite3.connect(data_root / "performance-hub.sqlite3") as db:
        db.executemany(
            "INSERT INTO metric_descriptors(metric_id,group_path,unit,"
            "optimization,allowed_aggregates) "
            "VALUES (?, ?, 'ns', 'minimize', 'median')",
            [(metric_id, _GROUP_PATH) for metric_id in metric_ids],
        )
        db.executemany(
            "INSERT INTO metric_aggregates(run_id,case_key,metric_id,aggregate_name,value) "
            "VALUES (?, ?, ?, 'median', 1.0)",
            [(run_ids[0], _DEFAULT_CASE, metric_id) for metric_id in metric_ids],
        )
    response = _query(client, run_ids)
    assert response.status_code == 413
    assert response.json()["error"]["code"] == "comparison_too_large"


def _replace_samples(data_root, run_ids, values, optimization="minimize"):
    with sqlite3.connect(data_root / "performance-hub.sqlite3") as db:
        db.execute(
            "UPDATE metric_descriptors SET optimization=?",
            (optimization,),
        )
        db.execute("DELETE FROM metric_samples")
        db.executemany(
            "INSERT INTO metric_samples(run_id,case_key,metric_id,repetition,value) "
            "VALUES (?, ?, 'm', ?, ?)",
            [
                (run_id, _DEFAULT_CASE, repetition, value)
                for run_id, repetitions in zip(run_ids, values, strict=True)
                for repetition, value in enumerate(repetitions)
            ],
        )


def test_exact_mean_avoids_overflow_and_preserves_cancellation_and_subnormals(tmp_path):
    run_ids = [str(uuid4()) for _ in range(2)]
    client, data_root = _client(tmp_path, run_ids)

    _replace_samples(data_root, run_ids, [[1e308, 1e308], [1e308]])
    response = _query(client, run_ids)
    assert response.status_code == 200, response.text
    assert response.json()["rows"][0]["columns"][0]["value"] == 1e308

    _replace_samples(data_root, run_ids, [[1e308, 1.0, -1e308], [0.0]])
    response = _query(client, run_ids)
    assert response.status_code == 200, response.text
    mean = response.json()["rows"][0]["columns"][0]["value"]
    assert mean == pytest.approx(1.0 / 3.0, rel=0, abs=0)
    json.dumps(response.json(), allow_nan=False)

    smallest_subnormal = math.ulp(0.0)
    _replace_samples(
        data_root,
        run_ids,
        [[smallest_subnormal, smallest_subnormal, smallest_subnormal], [0.0]],
    )
    response = _query(client, run_ids)
    assert response.status_code == 200, response.text
    result = response.json()["rows"][0]["columns"][0]
    assert result["value"] == smallest_subnormal
    assert result["delta_absolute"] == smallest_subnormal
    assert result["delta_percent"] is None
    json.dumps(response.json(), allow_nan=False)


def test_unrepresentable_absolute_delta_returns_typed_numeric_range_error(tmp_path):
    run_ids = [str(uuid4()) for _ in range(2)]
    client, data_root = _client(tmp_path, run_ids)
    _replace_samples(data_root, run_ids, [[-1e308], [1e308]])

    response = _query(client, run_ids)
    assert response.status_code == 422
    assert response.json()["error"]["code"] == "comparison_numeric_range"
    assert "absolute delta" in response.json()["error"]["message"].lower()
    assert b"Infinity" not in response.content
    assert b"NaN" not in response.content


def test_unrepresentable_percentage_returns_typed_numeric_range_error(tmp_path):
    run_ids = [str(uuid4()) for _ in range(2)]
    client, data_root = _client(tmp_path, run_ids)
    _replace_samples(data_root, run_ids, [[1e-300], [1e100]])

    response = _query(client, run_ids)
    assert response.status_code == 422
    assert response.json()["error"]["code"] == "comparison_numeric_range"
    assert "percentage delta" in response.json()["error"]["message"].lower()
    assert b"Infinity" not in response.content
    assert b"NaN" not in response.content


def test_exact_percentage_handles_extreme_negative_and_mixed_magnitudes(tmp_path):
    run_ids = [str(uuid4()) for _ in range(2)]
    client, data_root = _client(tmp_path, run_ids)
    _replace_samples(data_root, run_ids, [[-1e308], [0.0]])

    response = _query(client, run_ids)
    assert response.status_code == 200, response.text
    columns = response.json()["rows"][0]["columns"]
    assert columns[0]["value"] == -1e308
    assert columns[1]["delta_absolute"] == 1e308
    assert columns[1]["delta_percent"] == 100.0
    json.dumps(response.json(), allow_nan=False)

    adjacent = math.nextafter(1e308, math.inf)
    _replace_samples(data_root, run_ids, [[1e308], [adjacent]])
    response = _query(client, run_ids)
    assert response.status_code == 200, response.text
    columns = response.json()["rows"][0]["columns"]
    assert columns[1]["delta_absolute"] == adjacent - 1e308
    assert columns[1]["delta_percent"] > 0.0
    assert math.isfinite(columns[1]["delta_percent"])
    json.dumps(response.json(), allow_nan=False)


def test_exact_mean_is_independent_of_physical_insertion_order(tmp_path):
    run_ids = [str(uuid4()) for _ in range(2)]
    client, data_root = _client(tmp_path, run_ids)
    first_values = [1e308, 1.0, -1e308, 3.0]
    _replace_samples(data_root, run_ids, [first_values, [0.0]])
    first = _query(client, run_ids).json()

    _replace_samples(data_root, run_ids, [list(reversed(first_values)), [0.0]])
    second = _query(client, run_ids).json()
    assert first == second
    assert first["rows"][0]["columns"][0]["value"] == 1.0
    json.dumps(first, allow_nan=False)
