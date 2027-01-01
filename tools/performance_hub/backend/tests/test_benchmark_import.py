import json
import os
import sqlite3
import subprocess
import sys
from contextlib import closing
from datetime import UTC, datetime
from pathlib import Path
from uuid import UUID, uuid4

import pytest

from performance_hub.application.benchmark_report import ReportError
from performance_hub.application.import_service import (
    ImportServiceError,
    JobImport,
    finalize_job_run,
    import_report,
    read_import_snapshot,
)
from performance_hub.application.job_state import FailureStep, JobFailure, JobState
from performance_hub.application.job_store import JobStore
from performance_hub.application.presets import MeasurementProfile, RunConfig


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


def test_native_import_persists_report_provenance_and_normalized_tags(
    tmp_path: Path, native_import: Path
) -> None:
    source = tmp_path / "source.json"
    report(source)
    document = json.loads(source.read_bytes())
    document["context"].update(
        {
            "git_commit": "revision-123",
            "git_branch": "feature/provenance",
            "git_dirty": True,
            "build_profile": "optimized",
            "os": "Linux",
            "architecture": "x86_64",
            "compiler": "clang",
            "cpu": "test-cpu",
            "gpu": "test-gpu",
            "tags": {
                "Team": "graphics",
                " team ": " graphics ",
                " Host ": " ci ",
                "label": "Cafe\u0301",
            },
        }
    )
    source.write_text(json.dumps(document))
    root = tmp_path / "storage"
    result = import_report(source, root, native_import)
    with closing(sqlite3.connect(root / "performance-hub.sqlite3")) as db:
        row = db.execute(
            "SELECT git_revision,git_branch,git_dirty,build_profile,machine_name,os,architecture,"
            "compiler,cpu,gpu,tags_json FROM runs WHERE run_id=?",
            (result.run_id,),
        ).fetchone()
        assert row == (
            "revision-123",
            "feature/provenance",
            1,
            "optimized",
            "cpu",
            "Linux",
            "x86_64",
            "clang",
            "test-cpu",
            "test-gpu",
            '{"host":["ci"],"label":["Café"],"team":["graphics"]}',
        )
        assert db.execute(
            "SELECT key,value FROM run_tags WHERE run_id=? ORDER BY key,value",
            (result.run_id,),
        ).fetchall() == [("host", "ci"), ("label", "Café"), ("team", "graphics")]


def test_native_import_preserves_explicit_empty_tags(tmp_path: Path, native_import: Path) -> None:
    source = tmp_path / "source.json"
    report(source)
    document = json.loads(source.read_bytes())
    document["context"]["tags"] = {}
    source.write_text(json.dumps(document))
    root = tmp_path / "storage"
    result = import_report(source, root, native_import)
    with closing(sqlite3.connect(root / "performance-hub.sqlite3")) as db:
        assert db.execute(
            "SELECT tags_json FROM runs WHERE run_id=?", (result.run_id,)
        ).fetchone() == ("[]",)
        assert db.execute(
            "SELECT COUNT(*) FROM run_tags WHERE run_id=?", (result.run_id,)
        ).fetchone() == (0,)


def test_native_terminal_job_run_is_reserved_idempotent_and_has_no_synthetic_data(
    tmp_path: Path, native_import: Path
) -> None:
    job_id = uuid4()
    run_id = uuid4()
    preset_id = uuid4()
    job = JobImport(
        job_id,
        {
            "build_profile": "benchmark",
            "preset_id": str(preset_id),
            "revision": 7,
        },
        run_id,
        datetime(2026, 12, 27, tzinfo=UTC).isoformat(),
        None,
    )
    root = tmp_path / "storage"
    first = finalize_job_run(
        root, native_import, job, "failed", "execution: process exited with code 7"
    )
    assert (first.run_id, first.status) == (str(run_id), "failed")
    repeated = finalize_job_run(root, native_import, job, "interrupted", "later recovery")
    assert (repeated.run_id, repeated.status) == (str(run_id), "failed")
    with closing(sqlite3.connect(root / "performance-hub.sqlite3")) as db:
        row = db.execute(
            "SELECT status,source,job_id,canonical_job_id,started_at_utc,created_at_utc,"
            "ended_at_utc,failure_reason,build_profile,preset_id,preset_revision,git_revision,"
            "git_branch,git_dirty,tags_json FROM runs WHERE run_id=?",
            (str(run_id),),
        ).fetchone()
        assert row[:6] == (
            "failed",
            "runner",
            str(job_id),
            str(job_id),
            None,
            job.created_at,
        )
        assert row[6] is not None
        assert row[7:] == (
            "execution: process exited with code 7",
            "benchmark",
            str(preset_id),
            7,
            "",
            None,
            None,
            None,
        )
        assert db.execute(
            "SELECT count(*) FROM metric_samples WHERE run_id=?", (str(run_id),)
        ).fetchone() == (0,)
        assert db.execute(
            "SELECT count(*) FROM metric_aggregates WHERE run_id=?", (str(run_id),)
        ).fetchone() == (0,)
        assert db.execute(
            "SELECT count(*) FROM artifacts WHERE run_id=?", (str(run_id),)
        ).fetchone() == (0,)
        assert db.execute(
            "SELECT count(*) FROM run_cases WHERE run_id=?", (str(run_id),)
        ).fetchone() == (0,)


def test_native_import_rejects_unknown_wire_protocol(tmp_path: Path, native_import: Path) -> None:
    source = tmp_path / "source.json"
    report(source)
    root = tmp_path / "storage"
    process = subprocess.run(
        [str(native_import), str(root), str(source)],
        input=b"1\0",
        capture_output=True,
        check=False,
    )
    assert process.returncode == 2
    assert not (root / "performance-hub.sqlite3").exists()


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
        assert db.execute("SELECT MAX(version) FROM schema_migrations").fetchone() == (3,)


def _reservation_snapshot() -> RunConfig:
    return RunConfig(
        preset_id=uuid4(),
        revision=1,
        build_profile="benchmark",
        cases=["BM_Ecs/100"],
        exact_filter="^BM_Ecs/100$",
        catalog_version="cpu-test-catalog",
        binary_fingerprint="sha256:cpu-test-binary",
        measurement=MeasurementProfile(),
        build_if_needed=False,
        workload=None,
    )


def _reserved_job(root: Path, status: str) -> tuple[JobStore, JobImport]:
    root.mkdir(parents=True, exist_ok=True)
    store = JobStore(root)
    record = store.create(_reservation_snapshot())
    store.update(record.id, JobState(status), None)
    row = store.get(record.id)
    assert row is not None
    job = JobImport(
        record.id,
        json.loads(row["snapshot"]),
        UUID(row["run_link_id"]),
        row["created_at"],
        row["started_at"],
    )
    return store, job


_RESERVATION_PROCESS = """
import json
import os
import sys
from pathlib import Path
from uuid import UUID

from performance_hub.application.import_service import JobImport, finalize_job_run
from performance_hub.application.job_state import FailureStep, JobFailure, JobState
from performance_hub.application.job_store import JobStore
from performance_hub.application.presets import RunConfig

phase, root, native_import, job_id, snapshot, reason = sys.argv[1:]
root = Path(root)
root.mkdir(parents=True, exist_ok=True)
store = JobStore(root)
if phase == 'reserve':
    record = store.create(RunConfig.model_validate_json(snapshot))
    store.update(record.id, JobState('running'), None)
    row = store.get(record.id)
    assert row is not None and row['run_link_id'] and row['run_id'] is None
    print(json.dumps({'job_id': str(record.id), 'run_id': row['run_link_id']}), flush=True)
    os._exit(86)

row = store.get(UUID(job_id))
assert row is not None and row['run_id'] is None
job = JobImport(
    UUID(job_id), json.loads(row['snapshot']), UUID(row['run_link_id']),
    row['created_at'], row['started_at'],
)
outcome = finalize_job_run(root, Path(native_import), job, 'failed', reason)
store.update(job.job_id, JobState('failed', JobFailure(FailureStep.EXECUTION, reason)), None)
store.publish_run(job.job_id, outcome.run_id)
print(json.dumps({'run_id': outcome.run_id, 'status': outcome.status,
                  'failure_reason': outcome.failure_reason}), flush=True)
store.close()
"""


def _reservation_child(
    phase: str, root: Path, native_import: Path, job_id: str, reason: str
) -> subprocess.CompletedProcess[str]:
    environment = os.environ.copy()
    source = str(Path(__file__).resolve().parents[1] / "src")
    environment["PYTHONPATH"] = os.pathsep.join(
        part for part in (source, environment.get("PYTHONPATH", "")) if part
    )
    return subprocess.run(
        [
            sys.executable,
            "-c",
            _RESERVATION_PROCESS,
            phase,
            str(root),
            str(native_import),
            job_id,
            _reservation_snapshot().model_dump_json(),
            reason,
        ],
        env=environment,
        capture_output=True,
        text=True,
        timeout=30,
        check=False,
    )


@pytest.mark.parametrize(
    "crash_point",
    ["reservation-before-ensure", "after-ensure", "after-terminal-commit"],
)
def test_real_native_terminal_lifecycle_recovers_each_crash_window(
    tmp_path: Path, native_import: Path, monkeypatch: pytest.MonkeyPatch, crash_point: str
) -> None:
    native_import = native_import.with_name(
        "GraphicsEngineBenchmarkImportTest" + native_import.suffix
    )
    assert native_import.is_file()
    root = tmp_path / "storage"
    reason = "execution: process exited during native lifecycle test"

    if crash_point == "reservation-before-ensure":
        reserved = _reservation_child("reserve", root, native_import, "", reason)
        assert reserved.returncode == 86, reserved.stderr
        identity = json.loads(reserved.stdout)
        assert not (root / "performance-hub.sqlite3").exists()
        recovered = _reservation_child("recover", root, native_import, identity["job_id"], reason)
        assert recovered.returncode == 0, recovered.stderr
        assert json.loads(recovered.stdout) == {
            "run_id": identity["run_id"],
            "status": "failed",
            "failure_reason": reason,
        }
        with closing(sqlite3.connect(root / "jobs.sqlite3")) as db:
            assert db.execute(
                "SELECT run_link_id,run_id,status FROM jobs WHERE id=?", (identity["job_id"],)
            ).fetchone() == (identity["run_id"], identity["run_id"], "failed")
        with closing(sqlite3.connect(root / "performance-hub.sqlite3")) as db:
            assert db.execute(
                "SELECT run_id,status,failure_reason,canonical_job_id FROM runs"
            ).fetchall() == [(identity["run_id"], "failed", reason, identity["job_id"])]
        return

    store, job = _reserved_job(root, "running")
    monkeypatch.setenv("GRAPHICS_ENGINE_PERFORMANCE_HUB_TEST_CRASH_AFTER", crash_point)
    with pytest.raises(ImportServiceError):
        finalize_job_run(root, native_import, job, "failed", reason)
    monkeypatch.delenv("GRAPHICS_ENGINE_PERFORMANCE_HUB_TEST_CRASH_AFTER")

    outcome = finalize_job_run(root, native_import, job, "failed", reason)
    assert (outcome.run_id, outcome.status, outcome.failure_reason) == (
        str(job.run_link_id),
        "failed",
        reason,
    )
    store.update(
        job.job_id,
        JobState("failed", JobFailure(FailureStep.EXECUTION, reason)),
        None,
    )
    store.publish_run(job.job_id, outcome.run_id)
    row = store.get(job.job_id)
    assert row is not None
    assert (row["run_id"], row["run_link_id"], row["status"]) == (
        str(job.run_link_id),
        str(job.run_link_id),
        "failed",
    )
    with closing(sqlite3.connect(root / "performance-hub.sqlite3")) as db:
        assert db.execute(
            "SELECT run_id,status,failure_reason,canonical_job_id FROM runs"
        ).fetchall() == [(str(job.run_link_id), "failed", reason, str(job.job_id))]
        assert db.execute(
            "SELECT (SELECT COUNT(*) FROM run_cases),(SELECT COUNT(*) FROM metric_samples),"
            "(SELECT COUNT(*) FROM metric_aggregates),(SELECT COUNT(*) FROM artifacts)"
        ).fetchone() == (0, 0, 0, 0)
    store.close()


@pytest.mark.parametrize(
    "crash_point",
    ["after-artifact-rename", "before-completion-commit", "after-completion-commit"],
)
def test_real_native_import_artifact_crash_and_job_link_recovery(
    tmp_path: Path,
    native_import: Path,
    monkeypatch: pytest.MonkeyPatch,
    crash_point: str,
) -> None:
    native_import = native_import.with_name(
        "GraphicsEngineBenchmarkImportTest" + native_import.suffix
    )
    assert native_import.is_file()
    root = tmp_path / "storage"
    store, job = _reserved_job(root, "importing")
    source = tmp_path / "report.json"
    raw = report(source)
    monkeypatch.setenv("GRAPHICS_ENGINE_PERFORMANCE_HUB_TEST_CRASH_AFTER", crash_point)

    if crash_point == "after-completion-commit":
        first = import_report(source, root, native_import, job=job)
        assert first.run_id == str(job.run_link_id)
        assert first.already_imported
    else:
        with pytest.raises(ImportServiceError):
            import_report(source, root, native_import, job=job)
        with closing(sqlite3.connect(root / "performance-hub.sqlite3")) as db:
            assert db.execute("SELECT run_id,status FROM runs").fetchall() == [
                (str(job.run_link_id), "staged")
            ]
            assert db.execute(
                "SELECT COUNT(*) FROM artifacts WHERE run_id=?", (str(job.run_link_id),)
            ).fetchone() == (0,)

    monkeypatch.delenv("GRAPHICS_ENGINE_PERFORMANCE_HUB_TEST_CRASH_AFTER")
    recovered = import_report(source, root, native_import, job=job)
    assert recovered.run_id == str(job.run_link_id)
    assert recovered.already_imported is (crash_point == "after-completion-commit")
    imported_report = root / "runs" / recovered.run_id / "reports" / "google-benchmark.json"
    assert imported_report.read_bytes() == raw
    immutable = finalize_job_run(
        root, native_import, job, "failed", "must not downgrade completed Run"
    )
    assert (immutable.run_id, immutable.status) == (str(job.run_link_id), "completed")
    with closing(sqlite3.connect(root / "performance-hub.sqlite3")) as db:
        assert db.execute("SELECT run_id,status,canonical_job_id FROM runs").fetchall() == [
            (str(job.run_link_id), "completed", str(job.job_id))
        ]
        assert db.execute(
            "SELECT COUNT(*) FROM run_cases WHERE run_id=?", (str(job.run_link_id),)
        ).fetchone() == (1,)
        assert db.execute(
            "SELECT COUNT(*) FROM metric_samples WHERE run_id=?", (str(job.run_link_id),)
        ).fetchone() == (9,)
        assert db.execute(
            "SELECT COUNT(*) FROM metric_aggregates WHERE run_id=?", (str(job.run_link_id),)
        ).fetchone() == (4,)
        assert db.execute(
            "SELECT COUNT(*) FROM artifacts WHERE run_id=?", (str(job.run_link_id),)
        ).fetchone() == (1,)

    store.update(job.job_id, JobState("completed"), recovered.run_id)
    store.publish_run(job.job_id, recovered.run_id)
    row = store.get(job.job_id)
    assert row is not None
    assert (row["run_id"], row["run_link_id"], row["status"]) == (
        str(job.run_link_id),
        str(job.run_link_id),
        "completed",
    )
    store.close()


def test_production_import_ignores_crash_environment(
    tmp_path: Path, native_import: Path, monkeypatch: pytest.MonkeyPatch
) -> None:
    root = tmp_path / "storage"
    store, job = _reserved_job(root, "running")
    try:
        monkeypatch.setenv("GRAPHICS_ENGINE_PERFORMANCE_HUB_TEST_CRASH_AFTER", "after-ensure")
        outcome = finalize_job_run(root, native_import, job, "failed", "production test")
        assert (outcome.run_id, outcome.status) == (str(job.run_link_id), "failed")
    finally:
        store.close()
