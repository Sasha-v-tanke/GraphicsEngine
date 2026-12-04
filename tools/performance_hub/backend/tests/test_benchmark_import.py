import json
import os
import sqlite3
from contextlib import closing
from pathlib import Path

import pytest

from performance_hub.application.benchmark_report import ReportError
from performance_hub.application.import_service import (
    ImportServiceError,
    import_report,
    read_import_snapshot,
)


@pytest.fixture
def native_import() -> Path:
    value = os.environ.get("HUB_TEST_BENCHMARK_IMPORT")
    if value is None:
        pytest.skip("Set HUB_TEST_BENCHMARK_IMPORT to the native import executable")
    return Path(value)


def report(path: Path, *, case: str = "BM_Ecs/100", unit: str = "us") -> bytes:
    rows = [
        {
            "name": case,
            "iterations": 10,
            "cpu_time": 1 + index,
            "real_time": 2 + index,
            "time_unit": unit,
            "counters": {"unknown_counter": 5 + index},
        }
        for index in range(3)
    ]
    rows += [
        {
            "name": case + "_" + name,
            "run_type": "aggregate",
            "aggregate_name": name,
            "iterations": 10,
            "cpu_time": 2,
            "real_time": 3,
            "time_unit": unit,
        }
        for name in ("mean", "median")
    ]
    data = json.dumps(
        {"context": {"date": "2026-12-04", "host_name": "cpu"}, "benchmarks": rows}
    ).encode()
    path.write_bytes(data)
    return data


def test_native_import_roundtrip_and_idempotency(tmp_path: Path, native_import: Path) -> None:
    source = tmp_path / "source.json"
    raw = report(source)
    root = tmp_path / "storage"
    first = import_report(source, root, native_import)
    assert not first.already_imported
    second = import_report(source, root, native_import)
    assert second.already_imported
    assert second.run_id == first.run_id
    with closing(sqlite3.connect(root / "performance-hub.sqlite3")) as db:
        assert db.execute("SELECT status FROM runs WHERE run_id=?", (first.run_id,)).fetchone() == (
            "completed",
        )
        assert db.execute("SELECT count(*) FROM runs WHERE source='import'").fetchone() == (1,)
        assert db.execute("SELECT count(*) FROM run_cases").fetchone() == (1,)
        assert db.execute("SELECT count(*) FROM metric_samples").fetchone() == (9,)
        assert db.execute("SELECT count(*) FROM metric_aggregates").fetchone() == (4,)
        assert db.execute(
            "SELECT value FROM metric_samples WHERE metric_id LIKE '%/cpu_time' ORDER BY repetition"
        ).fetchall() == [(1000,), (2000,), (3000,)]
        assert db.execute(
            "SELECT optimization FROM metric_descriptors WHERE metric_id LIKE '%/unknown_counter'"
        ).fetchone() == ("neutral",)
    assert (root / "runs" / first.run_id / "reports" / "google-benchmark.json").read_bytes() == raw


def test_invalid_report_does_not_create_run(tmp_path: Path, native_import: Path) -> None:
    source = tmp_path / "broken.json"
    source.write_bytes(b'{"benchmarks":[')
    root = tmp_path / "storage"
    with pytest.raises(ReportError) as error:
        import_report(source, root, native_import)
    assert error.value.code == "invalid_json"
    assert not root.exists()


def test_relative_storage_root_reuses_run_and_supports_snapshot(
    tmp_path: Path, native_import: Path, monkeypatch: pytest.MonkeyPatch
) -> None:
    monkeypatch.chdir(tmp_path)
    source = Path("source.json")
    report(source)
    root = Path("storage #1")
    first = import_report(source, root, native_import)
    second = import_report(source, root, native_import)
    assert not first.already_imported
    assert second.already_imported and second.run_id == first.run_id
    assert read_import_snapshot(root, first.run_id) is not None
    alias = Path("alias")
    alias.symlink_to(root, target_is_directory=True)
    with pytest.raises(ImportServiceError, match="Storage root is not a directory"):
        import_report(source, alias, native_import)
    with pytest.raises(ImportServiceError, match="Storage root is not a directory"):
        read_import_snapshot(alias, first.run_id)


def test_second_report_reuses_metric_identity(tmp_path: Path, native_import: Path) -> None:
    root = tmp_path / "storage"
    first_path = tmp_path / "first.json"
    report(first_path)
    first = import_report(first_path, root, native_import)
    second_path = tmp_path / "second.json"
    value = json.loads(first_path.read_bytes())
    value["benchmarks"][0]["cpu_time"] = 100
    second_path.write_text(json.dumps(value))
    second = import_report(second_path, root, native_import)
    assert first.run_id != second.run_id
    with closing(sqlite3.connect(root / "performance-hub.sqlite3")) as db:
        assert db.execute("SELECT count(*) FROM runs WHERE status='completed'").fetchone() == (2,)
        assert db.execute("SELECT count(*) FROM metric_descriptors").fetchone() == (3,)


def test_descriptor_conflict_rolls_back_completion(tmp_path: Path, native_import: Path) -> None:
    root = tmp_path / "storage"
    first_path = tmp_path / "first.json"
    report(first_path)
    first = import_report(first_path, root, native_import)
    second_path = tmp_path / "second.json"
    report(second_path, unit="ms")
    # A conflicting descriptor must not expose a partially completed run.
    with closing(sqlite3.connect(root / "performance-hub.sqlite3")) as db, db:
        db.execute("UPDATE metric_descriptors SET unit='bad' WHERE metric_id LIKE '%/cpu_time'")
    with pytest.raises(ImportServiceError) as error:
        import_report(second_path, root, native_import)
    assert error.value.code == "import_failed"
    with closing(sqlite3.connect(root / "performance-hub.sqlite3")) as db:
        assert db.execute("SELECT count(*) FROM runs WHERE status='completed'").fetchone() == (1,)
        assert db.execute("SELECT count(*) FROM run_cases").fetchone() == (1,)
    assert (root / "runs" / first.run_id / "reports" / "google-benchmark.json").is_file()


def test_metric_snapshot_reopens_with_exact_units_and_case_filter(
    tmp_path: Path, native_import: Path
) -> None:
    source = tmp_path / "source.json"
    root = tmp_path / "storage"
    document = json.loads(report(source))
    rows = document["benchmarks"]
    rows[1]["time_unit"] = "ms"
    rows[3]["time_unit"] = "ns"
    rows.append({**rows[0], "name": "BM_Ecs/200", "bytes_per_second": 42})
    source.write_text(json.dumps(document))
    result = import_report(source, root, native_import)
    first = read_import_snapshot(root, result.run_id, case_key='["BM_Ecs/100","cpu"]')
    assert first is not None
    cpu = next(item for item in first.descriptors if item.metric_id.endswith("/cpu_time"))
    mystery = next(
        item for item in first.descriptors if item.metric_id.endswith("/unknown_counter")
    )
    assert (cpu.source, cpu.dimension, cpu.unit, cpu.direction) == (
        "time",
        "time",
        "ns",
        "minimize",
    )
    assert (mystery.source, mystery.dimension, mystery.direction) == (
        "counter",
        "unspecified",
        "neutral",
    )
    assert [
        (item.value, item.original_unit)
        for item in first.samples
        if item.metric_id == cpu.metric_id
    ] == [(1000, "us"), (2000000, "ms"), (3000, "us")]
    assert [
        (item.aggregate_name, item.value, item.original_unit)
        for item in first.aggregates
        if item.metric_id == cpu.metric_id
    ] == [("mean", 2, "ns"), ("median", 2000, "us")]
    second = read_import_snapshot(root, result.run_id, case_key='["BM_Ecs/200","cpu"]')
    assert second is not None and len(second.samples) == 4
    throughput = next(
        item for item in second.descriptors if item.metric_id.endswith("/bytes_per_second")
    )
    assert (throughput.dimension, throughput.unit, throughput.direction) == (
        "data_rate",
        "bytes/s",
        "maximize",
    )
    assert import_report(source, root, native_import).run_id == result.run_id
    with closing(sqlite3.connect(root / "performance-hub.sqlite3")) as db:
        assert db.execute("SELECT MAX(version) FROM schema_migrations").fetchone() == (1,)
