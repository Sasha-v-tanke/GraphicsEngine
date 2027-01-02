import asyncio
import json
import os
import shutil
import sqlite3
import subprocess
import time
from contextlib import closing
from datetime import UTC, datetime, timedelta
from pathlib import Path
from urllib.parse import quote
from uuid import UUID, uuid4

import pytest
from fastapi.testclient import TestClient

from performance_hub.api.dependencies import get_jobs
from performance_hub.api.errors import ApiError
from performance_hub.application import run_history
from performance_hub.application.import_service import import_report
from performance_hub.application.presets import PresetInput, PresetsService
from performance_hub.application.run_read import list_runs, read_run
from performance_hub.config import Settings
from performance_hub.main import create_app

CONFIG = {
    "schema_version": 1,
    "preset_id": str(UUID("11111111-1111-4111-8111-111111111111")),
    "revision": 3,
    "build_profile": "benchmark",
    "cases": ["BM_Case[1]", "BM_Case[2]", "BM_Case[3]", "BM_Case[4]"],
    "exact_filter": "^(BM_Case)$",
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


def _create_database(root: Path) -> list[UUID]:
    root.mkdir(parents=True, exist_ok=True)
    database = root / "performance-hub.sqlite3"
    run_ids = [UUID(f"00000000-0000-4000-8000-{index:012d}") for index in range(1, 5)]
    with closing(sqlite3.connect(database)) as db, db:
        db.execute(
            "CREATE TABLE runs (run_id TEXT PRIMARY KEY, status TEXT, source TEXT, "
            "started_at_utc TEXT, ended_at_utc TEXT, job_id TEXT, git_revision TEXT, "
            "environment_fingerprint TEXT, build_fingerprint TEXT, run_config_json TEXT, "
            "failure_reason TEXT)"
        )
        db.execute(
            "CREATE TABLE run_cases (run_id TEXT, case_key TEXT, outcome TEXT, "
            "PRIMARY KEY(run_id,case_key))"
        )
        db.execute(
            "CREATE TABLE metric_descriptors (metric_id TEXT PRIMARY KEY, group_path TEXT, "
            "unit TEXT, optimization TEXT, allowed_aggregates TEXT)"
        )
        db.execute(
            "CREATE TABLE metric_samples (run_id TEXT, case_key TEXT, metric_id TEXT, "
            "repetition INTEGER, value REAL, PRIMARY KEY(run_id,case_key,metric_id,repetition))"
        )
        db.execute(
            "CREATE TABLE metric_aggregates (run_id TEXT, case_key TEXT, metric_id TEXT, "
            "aggregate_name TEXT, value REAL, "
            "PRIMARY KEY(run_id,case_key,metric_id,aggregate_name))"
        )
        for metric_index in range(10):
            db.execute(
                "INSERT INTO metric_descriptors VALUES (?, '[]', 'ns', 'minimize', 'mean')",
                (f"metric-{metric_index:02d}",),
            )
        for run_id in run_ids:
            metadata = {
                "origin": "google-benchmark-json",
                "runner_snapshot": CONFIG,
                "metric_snapshot": {
                    "version": 1,
                    "descriptors": {f"metric-{i:02d}": ["benchmark", "time"] for i in range(10)},
                    "original_units": [
                        (
                            json.dumps(
                                [f"BM_Case[{case_index}]", "cpu"],
                                separators=(",", ":"),
                            ),
                            f"metric-{metric_index:02d}",
                            0,
                            "ns",
                        )
                        for case_index in range(1, 5)
                        for metric_index in range(10)
                    ]
                    + [
                        (
                            json.dumps(["BM_Case[1]", "cpu"], separators=(",", ":")),
                            "metric-00",
                            "mean",
                            "ns",
                        )
                    ],
                },
            }
            db.execute(
                "INSERT INTO runs VALUES (?, 'completed', 'import', '2026-01-01T00:00:00Z', "
                "'2026-01-01T00:00:01Z', ?, 'commit-abc', 'env', 'build', ?, NULL)",
                (str(run_id), str(uuid4()), json.dumps(metadata)),
            )
            for case_index in range(1, 5):
                case_key = json.dumps([f"BM_Case[{case_index}]", "cpu"], separators=(",", ":"))
                db.execute(
                    "INSERT INTO run_cases VALUES (?, ?, 'measured')", (str(run_id), case_key)
                )
                for metric_index in range(10):
                    db.execute(
                        "INSERT INTO metric_samples VALUES (?, ?, ?, 0, ?)",
                        (str(run_id), case_key, f"metric-{metric_index:02d}", metric_index + 0.5),
                    )
                if case_index == 1:
                    db.execute(
                        "INSERT INTO metric_aggregates VALUES (?, ?, 'metric-00', 'mean', 0.25)",
                        (str(run_id), case_key),
                    )
        # Offline imports without a runner snapshot are deliberately outside this R1 listing.
        offline_id = uuid4()
        db.execute(
            "INSERT INTO runs VALUES (?, 'completed', 'import', '2026-01-02T00:00:00Z', "
            "'2026-01-02T00:00:01Z', 'offline-digest', '', '', '', ?, NULL)",
            (
                str(offline_id),
                json.dumps({"origin": "google-benchmark-json", "metric_snapshot": {"version": 1}}),
            ),
        )
        db.execute(
            "INSERT INTO runs VALUES (?, 'staged', 'import', '2026-01-03T00:00:00Z', "
            "NULL, 'staged', '', '', '', '{}', NULL)",
            (str(uuid4()),),
        )
    return run_ids + [offline_id]


class RunReader:
    def __init__(self, root: Path) -> None:
        self.root = root

    async def list_runs(self, limit: int, cursor: str | None):
        return await asyncio.to_thread(list_runs, self.root, limit, cursor)

    async def get_run(self, run_id: UUID, case_limit: int, case_cursor: str | None):
        return await asyncio.to_thread(read_run, self.root, run_id, case_limit, case_cursor)


def _client(tmp_path: Path) -> tuple[TestClient, list[UUID]]:
    data_root = tmp_path / "data"
    run_ids = _create_database(data_root)
    repository_root = tmp_path / "repository"
    repository_root.mkdir()
    app = create_app(Settings(repository_root=repository_root, data_root=data_root))
    app.dependency_overrides[get_jobs] = lambda: RunReader(data_root)
    return TestClient(app, base_url="http://localhost"), run_ids


def test_run_listing_uses_bounded_keyset_cursor_without_duplicates(tmp_path: Path) -> None:
    client, run_ids = _client(tmp_path)
    with client:
        first = client.get("/api/v1/runs?limit=2")
        assert first.status_code == 200
        page_one = first.json()
        assert [item["run_id"] for item in page_one["items"]] == [
            str(run_ids[4]),
            str(run_ids[3]),
        ]
        offline = page_one["items"][0]
        assert offline["job_id"] is None
        assert offline["preset_id"] is None
        assert offline["revision"] is None
        assert offline["build_profile"] is None
        assert offline["git_commit"] is None
        assert page_one["next_cursor"]

        # A newly inserted, newer Run must not move or duplicate rows behind this cursor.
        with closing(sqlite3.connect(tmp_path / "data/performance-hub.sqlite3")) as db, db:
            metadata = json.dumps({"origin": "google-benchmark-json", "runner_snapshot": CONFIG})
            db.execute(
                "INSERT INTO runs VALUES (?, 'completed', 'import', '2026-01-02T00:00:00Z', "
                "'2026-01-02T00:00:01Z', ?, 'new', '', '', ?, NULL)",
                (str(uuid4()), str(uuid4()), metadata),
            )
        second = client.get(f"/api/v1/runs?limit=2&cursor={page_one['next_cursor']}")
        assert second.status_code == 200
        page_two = second.json()
        assert [item["run_id"] for item in page_two["items"]] == [
            str(run_ids[2]),
            str(run_ids[1]),
        ]
        assert not set(item["run_id"] for item in page_one["items"]) & set(
            item["run_id"] for item in page_two["items"]
        )
        assert page_two["next_cursor"]
        third = client.get(f"/api/v1/runs?limit=2&cursor={page_two['next_cursor']}")
        assert third.status_code == 200
        assert [item["run_id"] for item in third.json()["items"]] == [str(run_ids[0])]
        assert third.json()["next_cursor"] is None
        assert all(item["case_count"] == 4 for item in page_one["items"][1:])


@pytest.mark.parametrize(
    "query",
    [
        "limit=0",
        "limit=101",
        "cursor=not-a-cursor",
        "cursor=eyJ2IjoyLCJydW5faWQiOiIwMDAwMDAwMC0wMDAwLTQwMDAtODAwMC0wMDAwMDAwMDAwMDEiLCJzdGFydGVkX2F0IjoiMjAyNi0wMS0wMVQwMDowMDowMFoifQ",
    ],
)
def test_run_listing_rejects_invalid_limits_and_cursors(tmp_path: Path, query: str) -> None:
    client, _ = _client(tmp_path)
    with client:
        response = client.get(f"/api/v1/runs?{query}")
    assert response.status_code == 422
    if "cursor=" in query:
        assert response.json()["error"]["code"] == "invalid_cursor"


def test_offline_import_run_has_no_invented_job_or_config_provenance(tmp_path: Path) -> None:
    client, run_ids = _client(tmp_path)
    with client:
        response = client.get(f"/api/v1/runs/{run_ids[4]}")
    assert response.status_code == 200
    detail = response.json()
    assert detail["summary"]["job_id"] is None
    assert detail["summary"]["preset_id"] is None
    assert detail["summary"]["revision"] is None
    assert detail["summary"]["build_profile"] is None
    assert detail["config"] is None


def test_run_detail_keyset_cases_and_bounded_metric_overview(tmp_path: Path) -> None:
    client, run_ids = _client(tmp_path)
    with client:
        first = client.get(f"/api/v1/runs/{run_ids[0]}?case_limit=2")
        assert first.status_code == 200
        detail = first.json()
        assert detail["summary"]["run_id"] == str(run_ids[0])
        assert detail["summary"]["preset_id"] == CONFIG["preset_id"]
        assert detail["config"]["cases"] == CONFIG["cases"]
        assert [case["name"] for case in detail["cases"]] == ["BM_Case[1]", "BM_Case[2]"]
        assert len(detail["cases"][0]["metrics"]) == 8
        assert detail["cases"][0]["metrics_truncated"] is True
        assert detail["cases"][0]["metrics"][0]["value"] == 0.25
        assert detail["cases"][0]["metrics"][0]["kind"] == "aggregate"
        assert detail["cases"][0]["metrics"][0]["aggregate_name"] == "mean"
        assert detail["cases"][0]["metrics"][0]["original_unit"] == "ns"
        assert detail["cases"][0]["metrics"][1]["kind"] == "sample"
        assert detail["cases"][0]["metrics"][1]["repetition"] == 0
        assert len({metric["metric_id"] for metric in detail["cases"][0]["metrics"]}) == 8
        assert detail["next_case_cursor"]

        second = client.get(
            f"/api/v1/runs/{run_ids[0]}?case_limit=2&case_cursor={detail['next_case_cursor']}"
        )
        assert second.status_code == 200
        assert [case["name"] for case in second.json()["cases"]] == ["BM_Case[3]", "BM_Case[4]"]
        assert second.json()["next_case_cursor"] is None
        assert not {case["case_key"] for case in detail["cases"]} & {
            case["case_key"] for case in second.json()["cases"]
        }


@pytest.mark.parametrize("query", ["case_limit=0", "case_limit=101"])
def test_run_detail_rejects_out_of_range_case_limits(tmp_path: Path, query: str) -> None:
    client, run_ids = _client(tmp_path)
    with client:
        response = client.get(f"/api/v1/runs/{run_ids[0]}?{query}")
    assert response.status_code == 422
    assert response.json()["error"]["code"] == "validation_error"


@pytest.mark.parametrize(
    "cursor",
    [
        "not-a-cursor",
        "eyJjYXNlX2tleSI6Im5vdC1qc29uIiwicnVuX2lkIjoiMDAwMDAwMDAtMDAwMC00MDAwLTgwMDAtMDAwMDAwMDAwMDAxIiwidiI6MX0",
        "eyJjYXNlX2tleSI6WyJCTSIsImNwdSJdLCJydW5faWQiOiIwMDAwMDAwMC0wMDAwLTQwMDAtODAwMC0wMDAwMDAwMDAwMDIiLCJ2IjoxfQ",
    ],
)
def test_run_detail_rejects_invalid_case_cursor(tmp_path: Path, cursor: str) -> None:
    client, run_ids = _client(tmp_path)
    with client:
        response = client.get(f"/api/v1/runs/{run_ids[0]}?case_cursor={cursor}")
    assert response.status_code == 422
    assert response.json()["error"]["code"] == "invalid_cursor"


def test_run_config_remains_immutable_after_preset_edit_and_delete(tmp_path: Path) -> None:
    data_root = tmp_path / "data"
    data_root.mkdir()
    presets = PresetsService(data_root, tmp_path)
    presets.start()
    catalog = {
        "status": {"state": "ready"},
        "exactFilter": "^BM_Original$",
        "catalogVersion": "catalog-v1",
        "binary": {"fingerprint": "sha256:original"},
    }
    presets._catalog_call = lambda build_profile, cases: catalog
    original = PresetInput(name="Original", cases=["BM_Original"], build_profile="benchmark")
    preset = presets.create(original)
    snapshot = presets.resolve(preset.preset_id, preset.revision)
    run_id = uuid4()
    database = data_root / "performance-hub.sqlite3"
    metadata = {
        "origin": "google-benchmark-json",
        "runner_snapshot": snapshot.model_dump(mode="json"),
        "metric_snapshot": {"version": 1, "descriptors": {}, "original_units": []},
    }
    with closing(sqlite3.connect(database)) as db, db:
        db.execute(
            "CREATE TABLE runs (run_id TEXT PRIMARY KEY, status TEXT, source TEXT, "
            "started_at_utc TEXT, ended_at_utc TEXT, job_id TEXT, git_revision TEXT, "
            "environment_fingerprint TEXT, build_fingerprint TEXT, run_config_json TEXT, "
            "failure_reason TEXT)"
        )
        db.execute(
            "CREATE TABLE run_cases (run_id TEXT, case_key TEXT, outcome TEXT, "
            "PRIMARY KEY(run_id,case_key))"
        )
        db.execute(
            "INSERT INTO runs VALUES (?, 'completed', 'import', '2026-01-01T00:00:00Z', "
            "'2026-01-01T00:00:01Z', ?, 'commit-original', '', '', ?, NULL)",
            (str(run_id), str(uuid4()), json.dumps(metadata)),
        )
    edited = PresetInput(name="Edited", cases=["BM_Changed"], build_profile="benchmark")
    presets.update(preset.preset_id, 1, edited)
    presets.delete(preset.preset_id, 2)
    result = read_run(data_root, run_id)
    assert result["config"]["preset_id"] == str(preset.preset_id)
    assert result["config"]["revision"] == 1
    assert result["config"]["cases"] == ["BM_Original"]

    repository_root = tmp_path / "repository"
    repository_root.mkdir()
    app = create_app(Settings(repository_root=repository_root, data_root=data_root))
    app.dependency_overrides[get_jobs] = lambda: RunReader(data_root)
    with TestClient(app, base_url="http://localhost") as client:
        response = client.get(f"/api/v1/runs/{run_id}")
    assert response.status_code == 200
    assert response.json()["config"]["revision"] == 1
    assert response.json()["config"]["cases"] == ["BM_Original"]


def _create_v2_database(root: Path, count: int = 5) -> list[str]:
    root.mkdir(parents=True, exist_ok=True)
    database = root / "performance-hub.sqlite3"
    run_ids = [str(UUID(f"10000000-0000-4000-8000-{index:012d}")) for index in range(1, count + 1)]
    with closing(sqlite3.connect(database)) as db, db:
        db.execute(
            "CREATE TABLE runs ("
            "run_id TEXT PRIMARY KEY,status TEXT NOT NULL,source TEXT NOT NULL,"
            "started_at_utc TEXT,ended_at_utc TEXT,job_id TEXT NOT NULL,git_revision TEXT NOT NULL,"
            "environment_fingerprint TEXT NOT NULL,build_fingerprint TEXT NOT NULL,"
            "run_config_json TEXT NOT NULL,"
            "failure_reason TEXT,canonical_job_id TEXT,import_key TEXT,legacy_import_key TEXT,"
            "git_branch TEXT,"
            "git_dirty INTEGER,tags_json TEXT,build_profile TEXT,preset_id TEXT,"
            "preset_revision INTEGER,"
            "machine_name TEXT,os TEXT,architecture TEXT,compiler TEXT,cpu TEXT,gpu TEXT,"
            "history_seq INTEGER NOT NULL UNIQUE,created_at_utc TEXT)"
        )
        db.execute(
            "CREATE TABLE run_cases (case_row_id INTEGER PRIMARY KEY AUTOINCREMENT,run_id "
            "TEXT,case_key TEXT,outcome TEXT,"
            "UNIQUE(run_id,case_key))"
        )
        db.execute(
            "CREATE TABLE run_tags (key TEXT NOT NULL,value TEXT NOT NULL,run_id TEXT NOT NULL,"
            "PRIMARY KEY(key,value,run_id))"
        )
        db.execute("CREATE INDEX runs_history_seq_idx ON runs(history_seq DESC)")
        db.execute(
            "CREATE INDEX runs_started_at_idx "
            "ON runs(started_at_utc DESC,history_seq DESC,run_id DESC)"
        )
        db.execute("CREATE INDEX runs_status_source_idx ON runs(status,source,history_seq DESC)")
        db.execute(
            "CREATE INDEX runs_branch_revision_dirty_idx "
            "ON runs(git_branch,git_revision,git_dirty,history_seq DESC)"
        )
        db.execute("CREATE INDEX runs_build_profile_idx ON runs(build_profile,history_seq DESC)")
        db.execute(
            "CREATE INDEX runs_preset_idx ON runs(preset_id,preset_revision,history_seq DESC)"
        )
        db.execute(
            "CREATE INDEX runs_started_at_asc_sort_idx "
            "ON runs((started_at_utc IS NULL) ASC,started_at_utc ASC,history_seq DESC,run_id DESC)"
        )
        db.execute(
            "CREATE INDEX runs_started_at_desc_sort_idx "
            "ON runs((started_at_utc IS NULL) ASC,started_at_utc DESC,history_seq DESC,run_id DESC)"
        )
        db.execute(
            "CREATE INDEX runs_started_at_range_asc_idx "
            "ON runs(started_at_utc ASC,history_seq DESC,run_id DESC)"
        )
        db.execute(
            "CREATE INDEX runs_started_at_range_desc_idx "
            "ON runs(started_at_utc DESC,history_seq DESC,run_id DESC)"
        )
        db.execute(
            "CREATE INDEX runs_ended_at_asc_sort_idx "
            "ON runs((ended_at_utc IS NULL) ASC,ended_at_utc ASC,history_seq DESC,run_id DESC)"
        )
        db.execute(
            "CREATE INDEX runs_ended_at_desc_sort_idx "
            "ON runs((ended_at_utc IS NULL) ASC,ended_at_utc DESC,history_seq DESC,run_id DESC)"
        )
        db.execute(
            "CREATE INDEX runs_status_asc_sort_idx ON runs(status ASC,history_seq DESC,run_id DESC)"
        )
        db.execute(
            "CREATE INDEX runs_status_desc_sort_idx "
            "ON runs(status DESC,history_seq DESC,run_id DESC)"
        )
        db.execute(
            "CREATE INDEX runs_source_asc_sort_idx ON runs(source ASC,history_seq DESC,run_id DESC)"
        )
        db.execute(
            "CREATE INDEX runs_source_desc_sort_idx "
            "ON runs(source DESC,history_seq DESC,run_id DESC)"
        )
        db.execute("CREATE INDEX runs_status_history_idx ON runs(status,history_seq DESC)")
        db.execute("CREATE INDEX runs_source_history_idx ON runs(source,history_seq DESC)")
        db.execute("CREATE INDEX runs_git_branch_history_idx ON runs(git_branch,history_seq DESC)")
        db.execute(
            "CREATE INDEX runs_git_revision_history_idx ON runs(git_revision,history_seq DESC)"
        )
        db.execute("CREATE INDEX runs_git_dirty_history_idx ON runs(git_dirty,history_seq DESC)")
        db.execute("CREATE INDEX run_tags_lookup_idx ON run_tags(key,value,run_id)")
        db.execute("CREATE INDEX run_cases_history_idx ON run_cases(run_id,case_key)")
        db.execute(
            "CREATE TABLE metric_descriptors (descriptor_row_id INTEGER PRIMARY KEY "
            "AUTOINCREMENT,metric_id TEXT UNIQUE,group_path TEXT NOT NULL,"
            "unit TEXT NOT NULL,optimization TEXT NOT NULL,allowed_aggregates TEXT NOT NULL)"
        )
        db.execute(
            "CREATE TABLE metric_samples (sample_row_id INTEGER PRIMARY KEY "
            "AUTOINCREMENT,run_id TEXT NOT NULL,case_key TEXT NOT NULL,"
            "metric_id TEXT NOT NULL,repetition INTEGER NOT NULL,value REAL NOT NULL,"
            "UNIQUE(run_id,case_key,metric_id,repetition))"
        )
        db.execute(
            "CREATE TABLE metric_aggregates (aggregate_row_id INTEGER PRIMARY KEY "
            "AUTOINCREMENT,run_id TEXT NOT NULL,case_key TEXT NOT NULL,"
            "metric_id TEXT NOT NULL,aggregate_name TEXT NOT NULL,value REAL NOT NULL,"
            "UNIQUE(run_id,case_key,metric_id,aggregate_name))"
        )
        db.execute(
            "CREATE TABLE artifacts (artifact_row_id INTEGER PRIMARY KEY "
            "AUTOINCREMENT,run_id TEXT NOT NULL,relative_path TEXT NOT NULL,"
            "content_hash TEXT NOT NULL,byte_size INTEGER NOT NULL,type TEXT NOT NULL,"
            "UNIQUE(run_id,relative_path))"
        )
        db.execute(
            "INSERT INTO "
            "metric_descriptors(metric_id,group_path,unit,optimization,allowed_aggregates) VALUES "
            "('draw_calls','render','count','minimize','mean'),"
            "('frame_time','render','ns','minimize','mean')"
        )
        for index, run_id in enumerate(run_ids, 1):
            started_at = (
                (datetime(2026, 12, 27, tzinfo=UTC) + timedelta(minutes=index))
                .isoformat(timespec="microseconds")
                .replace("+00:00", "Z")
            )
            ended_at = (
                (datetime(2026, 12, 27, tzinfo=UTC) + timedelta(minutes=index, seconds=30))
                .isoformat(timespec="microseconds")
                .replace("+00:00", "Z")
                if index % 2 == 0
                else None
            )
            created_at = (
                (datetime(2026, 12, 27, tzinfo=UTC) + timedelta(minutes=index - 1))
                .isoformat(timespec="microseconds")
                .replace("+00:00", "Z")
            )
            db.execute(
                "INSERT INTO runs VALUES (?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?)",
                (
                    run_id,
                    (
                        "completed"
                        if index in (1, 2, 3, 5)
                        else "interrupted"
                        if index == 4
                        else "cancelled"
                        if index % 2 == 0
                        else "failed"
                    ),
                    "runner" if index % 2 else "import",
                    started_at,
                    ended_at,
                    f"job-{index}",
                    f"revision-{index}",
                    "env",
                    "build",
                    "{}",
                    None,
                    str(UUID(f"20000000-0000-4000-8000-{index:012d}")) if index % 2 else None,
                    None,
                    None,
                    "main" if index % 2 else None,
                    0 if index % 2 else None,
                    (
                        json.dumps({"team": ["engine", "graphics"], "host": ["linux"]})
                        if index % 2
                        else None
                    ),
                    "benchmark" if index % 2 else None,
                    None,
                    None,
                    "machine-a" if index % 2 else None,
                    "linux" if index % 2 else None,
                    "x86_64" if index % 2 else None,
                    "clang" if index % 2 else None,
                    "cpu-a" if index % 2 else None,
                    None,
                    index,
                    created_at,
                ),
            )
            if index % 2:
                db.execute("INSERT INTO run_tags VALUES ('team','graphics',?)", (run_id,))
                db.execute("INSERT INTO run_tags VALUES ('team','engine',?)", (run_id,))
                db.execute("INSERT INTO run_tags VALUES ('host','linux',?)", (run_id,))
        case_key = json.dumps(["Scene", "cpu"], separators=(",", ":"))
        db.execute(
            "INSERT INTO run_cases(run_id,case_key,outcome) VALUES (?, ?, 'measured')",
            (run_ids[0], case_key),
        )
        skipped_case_key = json.dumps(["Skipped", "cpu"], separators=(",", ":"))
        db.execute(
            "INSERT INTO run_cases(run_id,case_key,outcome) VALUES (?, ?, 'skipped')",
            (run_ids[0], skipped_case_key),
        )
        db.execute(
            "INSERT INTO metric_samples(run_id,case_key,metric_id,repetition,value) VALUES "
            "(?, ?, 'draw_calls', 0, 42)",
            (run_ids[0], case_key),
        )
        db.execute(
            "INSERT INTO metric_samples(run_id,case_key,metric_id,repetition,value) VALUES "
            "(?, ?, 'frame_time', 0, 16000)",
            (run_ids[0], case_key),
        )
        db.execute(
            "INSERT INTO metric_samples(run_id,case_key,metric_id,repetition,value) VALUES "
            "(?, ?, 'frame_time', 1, 17000)",
            (run_ids[0], case_key),
        )
        db.execute(
            "INSERT INTO metric_aggregates(run_id,case_key,metric_id,aggregate_name,value) "
            "VALUES (?, ?, 'frame_time', 'mean', 16500)",
            (run_ids[0], case_key),
        )
        artifact_bytes = b'{"run":"evidence"}'
        artifact_hash = 0xCBF29CE484222325
        for byte in artifact_bytes:
            artifact_hash = ((artifact_hash ^ byte) * 0x100000001B3) & 0xFFFFFFFFFFFFFFFF
        artifact_path = root / "runs" / run_ids[0] / "reports" / "report.json"
        artifact_path.parent.mkdir(parents=True)
        artifact_path.write_bytes(artifact_bytes)
        db.execute(
            "INSERT INTO artifacts(run_id,relative_path,content_hash,byte_size,type) "
            "VALUES (?, 'reports/report.json', ?, ?, 'benchmark-json')",
            (run_ids[0], f"fnv1a64:{artifact_hash:x}", len(artifact_bytes)),
        )
    return run_ids


@pytest.mark.parametrize(
    "kind", ["cases", "metrics", "aggregates", "samples", "sample_aggregates", "artifacts"]
)
@pytest.mark.parametrize("change", ["missing", "mismatched"])
def test_v2_collection_cursor_rejects_changed_logical_anchor(
    tmp_path: Path, kind: str, change: str
) -> None:
    root = tmp_path / "data"
    run_id = UUID(_create_v2_database(root)[0])
    case_id = json.dumps(["Scene", "cpu"], separators=(",", ":"))
    database = root / "performance-hub.sqlite3"
    with closing(sqlite3.connect(database)) as db, db:
        db.execute(
            "INSERT INTO metric_aggregates(run_id,case_key,metric_id,aggregate_name,value) "
            "VALUES (?, ?, 'frame_time', 'max', 17000)",
            (str(run_id), case_id),
        )
        db.execute(
            "INSERT INTO artifacts(run_id,relative_path,content_hash,byte_size,type) "
            "VALUES (?, 'reports/z.json', 'fnv1a64:0', 0, 'json')",
            (str(run_id),),
        )
    detail = run_history.read_run_v2(
        root, run_id, case_limit=1, metric_limit=1, aggregate_limit=1, artifact_limit=1
    )
    if kind in {"samples", "sample_aggregates"}:
        page = run_history.read_case_samples_v2(root, run_id, case_id, 1, None, 1, None)
        cursor = page["next_cursor"] if kind == "samples" else page["aggregates"]["next_cursor"]

        def call():
            return run_history.read_case_samples_v2(
                root,
                run_id,
                case_id,
                1,
                cursor if kind == "samples" else None,
                1,
                cursor if kind == "sample_aggregates" else None,
            )
    elif kind == "artifacts":
        cursor = run_history.read_artifacts_v2(root, run_id, 1, None)["next_cursor"]

        def call():
            return run_history.read_artifacts_v2(root, run_id, 1, cursor)
    else:
        cursor = detail[kind]["next_cursor"]

        def call():
            name = kind[:-1] if kind != "cases" else "case"
            return run_history.read_run_v2(
                root, run_id, **{f"{name}_limit": 1, f"{name}_cursor": cursor}
            )

    assert cursor
    table, identity, field = {
        "cases": ("run_cases", "case_row_id", "case_key"),
        "metrics": ("metric_descriptors", "descriptor_row_id", "metric_id"),
        "aggregates": ("metric_aggregates", "aggregate_row_id", "aggregate_name"),
        "samples": ("metric_samples", "sample_row_id", "repetition"),
        "sample_aggregates": ("metric_aggregates", "aggregate_row_id", "aggregate_name"),
        "artifacts": ("artifacts", "artifact_row_id", "relative_path"),
    }[kind]
    payload = run_history._decode_signed_token(root, cursor)
    row_id = payload["last"][-1]
    with closing(sqlite3.connect(database)) as db, db:
        if change == "missing":
            db.execute(f"DELETE FROM {table} WHERE {identity}=?", (row_id,))
        else:
            value = db.execute(
                f"SELECT {field} FROM {table} WHERE {identity}=?", (row_id,)
            ).fetchone()[0]
            db.execute(
                f"UPDATE {table} SET {field}=? WHERE {identity}=?",
                (str(value) + "-changed", row_id),
            )
    with pytest.raises(ApiError) as error:
        call()
    assert (error.value.status, error.value.code) == (409, "cursor_anchor_missing")


@pytest.mark.parametrize(
    ("field", "replacement"),
    [
        ("relative_path", "reports/renamed.json"),
        ("content_hash", "fnv1a64:changed"),
        ("byte_size", 99),
        ("type", "unsupported"),
    ],
)
def test_v2_artifact_token_binds_explicit_id_and_stored_metadata(
    tmp_path: Path, field: str, replacement: str | int
) -> None:
    root = tmp_path / "data"
    run_id = UUID(_create_v2_database(root)[0])
    token = run_history.read_artifacts_v2(root, run_id, 1, None)["items"][0]["artifact_id"]
    payload = run_history._decode_signed_token(root, token)
    wrong_id = dict(payload, row_id=payload["row_id"] + 100)
    tampered = token[:-1] + ("A" if token[-1] != "A" else "B")
    for candidate in (run_history._sign_cursor(root, wrong_id), tampered):
        with pytest.raises(ApiError) as error:
            run_history.download_artifact_v2(root, run_id, candidate)
        assert error.value.code == "artifact_not_found"
    database = root / "performance-hub.sqlite3"
    with closing(sqlite3.connect(database)) as db, db:
        db.execute(
            f"UPDATE artifacts SET {field}=? WHERE artifact_row_id=?",
            (replacement, payload["row_id"]),
        )
    with pytest.raises(ApiError) as error:
        run_history.download_artifact_v2(root, run_id, token)
    assert (error.value.status, error.value.code) == (404, "artifact_not_found")


def test_v2_cursor_rejects_signed_cross_run_and_fingerprint_changes(tmp_path: Path) -> None:
    root = tmp_path / "data"
    run_ids = _create_v2_database(root)
    run_id = UUID(run_ids[0])
    cursor = run_history.read_run_v2(root, run_id, case_limit=1)["cases"]["next_cursor"]
    assert cursor
    payload = run_history._decode_signed_token(root, cursor)
    with closing(sqlite3.connect(root / "performance-hub.sqlite3")) as db, db:
        db.execute(
            "INSERT INTO run_cases(run_id,case_key,outcome) VALUES (?, ?, 'measured')",
            (run_ids[1], '["Other","cpu"]'),
        )
        other_id = db.execute(
            "SELECT case_row_id FROM run_cases WHERE run_id=?", (run_ids[1],)
        ).fetchone()[0]
    for changed in (
        dict(payload, last=[other_id]),
        dict(payload, anchor_fingerprint="0" * 64),
    ):
        signed = run_history._sign_cursor(root, changed)
        with pytest.raises(ApiError) as error:
            run_history.read_run_v2(root, run_id, case_limit=1, case_cursor=signed)
        assert (error.value.status, error.value.code) == (409, "cursor_anchor_missing")


def test_v3_explicit_ids_survive_vacuum_and_logical_restore(tmp_path: Path) -> None:
    root = tmp_path / "data"
    run_id = _create_v2_database(root)[0]
    source = root / "performance-hub.sqlite3"
    identities = {
        "run_cases": "case_row_id",
        "metric_descriptors": "descriptor_row_id",
        "metric_samples": "sample_row_id",
        "metric_aggregates": "aggregate_row_id",
        "artifacts": "artifact_row_id",
    }
    with closing(sqlite3.connect(source)) as db, db:
        before = {
            table: db.execute(f"SELECT * FROM {table} ORDER BY {column}").fetchall()
            for table, column in identities.items()
        }
        deleted_id = before["metric_samples"][-1][0]
        db.execute(
            "DELETE FROM metric_samples WHERE sample_row_id="
            "(SELECT MAX(sample_row_id) FROM metric_samples)"
        )
        retained = dict(before, metric_samples=before["metric_samples"][:-1])
        high_water = dict(db.execute("SELECT name,seq FROM sqlite_sequence"))
        db.commit()
        db.execute("VACUUM")
        for table, column in identities.items():
            assert (
                db.execute(f"SELECT * FROM {table} ORDER BY {column}").fetchall() == retained[table]
            )
        assert dict(db.execute("SELECT name,seq FROM sqlite_sequence")) == high_water
        dump = "\n".join(db.iterdump())
    restored = tmp_path / "restored.sqlite3"
    with closing(sqlite3.connect(restored)) as db, db:
        db.executescript(dump)
        assert dict(db.execute("SELECT name,seq FROM sqlite_sequence")) == high_water
        for table, column in identities.items():
            assert (
                db.execute(f"SELECT * FROM {table} ORDER BY {column}").fetchall() == retained[table]
            )
        assert deleted_id not in {row[0] for row in retained["metric_samples"]}
        case_id = json.dumps(["Scene", "cpu"], separators=(",", ":"))
        inserts = {
            "run_cases": (
                "INSERT INTO run_cases(run_id,case_key,outcome) VALUES(?, ?, 'measured')",
                (run_id, '["Restored","cpu"]'),
            ),
            "metric_descriptors": (
                "INSERT INTO metric_descriptors(metric_id,group_path,unit,optimization,"
                "allowed_aggregates) VALUES('restored_metric','render','ns','neutral','mean')",
                (),
            ),
            "metric_samples": (
                "INSERT INTO metric_samples(run_id,case_key,metric_id,repetition,value) "
                "VALUES (?, ?, 'frame_time', 9, 1)",
                (run_id, case_id),
            ),
            "metric_aggregates": (
                "INSERT INTO metric_aggregates(run_id,case_key,metric_id,aggregate_name,value) "
                "VALUES (?, ?, 'frame_time', 'restored', 1)",
                (run_id, case_id),
            ),
            "artifacts": (
                "INSERT INTO artifacts(run_id,relative_path,content_hash,byte_size,type) "
                "VALUES (?, 'reports/restored.json', 'fnv1a64:cbf29ce484222325', 0, 'json')",
                (run_id,),
            ),
        }
        for table, column in identities.items():
            db.execute(*inserts[table])
            new_id = db.execute(f"SELECT MAX({column}) FROM {table}").fetchone()[0]
            assert new_id > high_water[table]
        assert deleted_id not in {
            row[0] for row in db.execute("SELECT sample_row_id FROM metric_samples")
        }


def test_native_storage_accepts_logical_restore_with_retained_ids(tmp_path: Path) -> None:
    importer = os.environ.get("HUB_TEST_BENCHMARK_IMPORT")
    probe = os.environ.get("HUB_TEST_STORAGE_PROBE")
    if not importer or not probe:
        pytest.skip("Native importer and storage probe are required for logical restore")
    source = tmp_path / "report.json"
    source.write_text(
        json.dumps(
            {
                "context": {"date": "2026-12-04", "host_name": "cpu"},
                "benchmarks": [
                    {
                        "name": "BM_Restore",
                        "iterations": 10,
                        "cpu_time": 1,
                        "real_time": 2,
                        "time_unit": "us",
                        "counters": {"calls": 3},
                    },
                    {
                        "name": "BM_Restore",
                        "run_type": "aggregate",
                        "aggregate_name": "mean",
                        "iterations": 10,
                        "cpu_time": 1,
                        "real_time": 2,
                        "time_unit": "us",
                    },
                ],
            }
        )
    )
    root = tmp_path / "native"
    outcome = import_report(source, root, Path(importer))
    tables = {
        "run_cases": "case_row_id",
        "metric_descriptors": "descriptor_row_id",
        "metric_samples": "sample_row_id",
        "metric_aggregates": "aggregate_row_id",
        "artifacts": "artifact_row_id",
    }
    with closing(sqlite3.connect(root / "performance-hub.sqlite3")) as db, db:
        db.execute(
            "DELETE FROM metric_samples WHERE sample_row_id="
            "(SELECT MAX(sample_row_id) FROM metric_samples)"
        )
        db.commit()
        db.execute("VACUUM")
        retained = {
            table: db.execute(f"SELECT * FROM {table} ORDER BY {column}").fetchall()
            for table, column in tables.items()
        }
        assert all(retained.values())
        high_water = dict(db.execute("SELECT name,seq FROM sqlite_sequence"))
        assert high_water["metric_samples"] > retained["metric_samples"][-1][0]
        dump = "\n".join(db.iterdump())
    restored_root = tmp_path / "native-restored"
    restored_root.mkdir()
    with closing(sqlite3.connect(restored_root / "performance-hub.sqlite3")) as db:
        db.executescript(dump)
    shutil.copytree(root / "runs", restored_root / "runs")
    opened = subprocess.run(
        [probe, str(restored_root)], capture_output=True, text=True, timeout=30, check=False
    )
    assert opened.returncode == 0, opened.stderr
    with closing(sqlite3.connect(restored_root / "performance-hub.sqlite3")) as db:
        assert db.execute(
            "SELECT status FROM runs WHERE run_id=?", (outcome.run_id,)
        ).fetchone() == ("completed",)
        assert dict(db.execute("SELECT name,seq FROM sqlite_sequence")) == high_water
        for table, column in tables.items():
            assert (
                db.execute(f"SELECT * FROM {table} ORDER BY {column}").fetchall() == retained[table]
            )


def test_v3_anchor_and_collection_queries_use_indexes(tmp_path: Path) -> None:
    root = tmp_path / "data"
    run_id = _create_v2_database(root)[0]
    with closing(sqlite3.connect(root / "performance-hub.sqlite3")) as db:
        for table, column in {
            "run_cases": "case_row_id",
            "metric_descriptors": "descriptor_row_id",
            "metric_samples": "sample_row_id",
            "metric_aggregates": "aggregate_row_id",
            "artifacts": "artifact_row_id",
        }.items():
            plan = db.execute(
                f"EXPLAIN QUERY PLAN SELECT * FROM {table} WHERE {column}=?", (1,)
            ).fetchall()
            assert any("USING INTEGER PRIMARY KEY" in row[3] for row in plan)
        for table, key in (("run_cases", "case_key"), ("artifacts", "relative_path")):
            plan = db.execute(
                f"EXPLAIN QUERY PLAN SELECT {key} FROM {table} "
                f"WHERE run_id=? AND {key}>? ORDER BY {key} LIMIT ?",
                (run_id, "", 1),
            ).fetchall()
            assert any("SEARCH" in row[3] and "INDEX" in row[3] for row in plan)


def test_v2_history_cursor_is_signed_query_bound_and_high_water_stable(tmp_path: Path) -> None:
    data_root = tmp_path / "data"
    run_ids = _create_v2_database(data_root)
    repository_root = tmp_path / "repository"
    repository_root.mkdir()
    with TestClient(
        create_app(Settings(repository_root=repository_root, data_root=data_root)),
        base_url="http://localhost",
    ) as client:
        first_response = client.get("/api/v2/runs?limit=2&sort=-started_at")
        assert first_response.status_code == 200, first_response.text
        first = first_response.json()
        assert [item["run_id"] for item in first["items"]] == [run_ids[4], run_ids[3]]
        cursor = first["next_cursor"]
        assert cursor and len(cursor) <= 2048

        with closing(sqlite3.connect(data_root / "performance-hub.sqlite3")) as db, db:
            new_id = str(uuid4())
            db.execute(
                "INSERT INTO runs VALUES (?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?)",
                (
                    new_id,
                    "completed",
                    "runner",
                    "2026-12-27T23:59:00Z",
                    None,
                    "job-new",
                    "revision-new",
                    "env",
                    "build",
                    "{}",
                    None,
                    str(uuid4()),
                    None,
                    None,
                    "main",
                    0,
                    "[]",
                    "benchmark",
                    None,
                    None,
                    "machine-a",
                    "linux",
                    "x86_64",
                    "clang",
                    "cpu-a",
                    None,
                    6,
                    "2026-12-27T23:00:00Z",
                ),
            )

        second_response = client.get(f"/api/v2/runs?limit=2&sort=-started_at&cursor={cursor}")
        assert second_response.status_code == 200, second_response.text
        second = second_response.json()
        assert [item["run_id"] for item in second["items"]] == [run_ids[2], run_ids[1]]
        assert new_id not in {item["run_id"] for item in first["items"] + second["items"]}

        tampered = cursor[:-1] + ("A" if cursor[-1] != "A" else "B")
        assert (
            client.get(f"/api/v2/runs?limit=2&sort=-started_at&cursor={tampered}").status_code
            == 422
        )
        assert (
            client.get(f"/api/v2/runs?limit=3&sort=-started_at&cursor={cursor}").status_code == 422
        )
        assert client.get(f"/api/v2/runs?limit=2&sort=source&cursor={cursor}").status_code == 422


def test_v2_history_sort_directions_and_null_ordering(tmp_path: Path) -> None:
    data_root = tmp_path / "data"
    run_ids = _create_v2_database(data_root)
    repository_root = tmp_path / "repository"
    repository_root.mkdir()
    with TestClient(
        create_app(Settings(repository_root=repository_root, data_root=data_root)),
        base_url="http://localhost",
    ) as client:
        ascending = client.get("/api/v2/runs?limit=5&sort=started_at")
        assert ascending.status_code == 200
        assert [item["run_id"] for item in ascending.json()["items"]] == run_ids
        ended_desc = client.get("/api/v2/runs?limit=5&sort=-ended_at")
        assert ended_desc.status_code == 200
        ended_items = ended_desc.json()["items"]
        assert [item["run_id"] for item in ended_items[:2]] == [run_ids[3], run_ids[1]]
        assert all(item["ended_at"] is None for item in ended_items[2:])
        interrupted = client.get(
            "/api/v2/runs", params={"filters": json.dumps({"status": "interrupted"})}
        )
        assert [item["run_id"] for item in interrupted.json()["items"]] == [run_ids[3]]


def test_v2_history_canonical_filters_and_tag_or_and_semantics(tmp_path: Path) -> None:
    data_root = tmp_path / "data"
    run_ids = _create_v2_database(data_root)
    repository_root = tmp_path / "repository"
    repository_root.mkdir()
    with TestClient(
        create_app(Settings(repository_root=repository_root, data_root=data_root)),
        base_url="http://localhost",
    ) as client:
        filters = {
            "started_at": {"from": "2026-12-27T00:01:00+00:00", "to": "2026-12-27T00:05:00Z"},
            "status": "completed",
            "git_dirty": False,
            "tags": [
                {"key": " TEAM ", "values": ["engine", "graphics", "graphics"]},
                {"key": "host", "values": ["linux"]},
            ],
        }
        response = client.get("/api/v2/runs", params={"filters": json.dumps(filters), "limit": 10})
        assert response.status_code == 200, response.text
        assert [item["run_id"] for item in response.json()["items"]] == [
            run_ids[4],
            run_ids[2],
            run_ids[0],
        ]
        assert all(
            item["tags"] == {"team": ["engine", "graphics"], "host": ["linux"]}
            for item in response.json()["items"]
        )

        invalid = filters | {
            "started_at": {
                "from": "2026-12-28T00:00:00Z",
                "to": "2026-12-27T00:00:00Z",
            }
        }
        assert (
            client.get("/api/v2/runs", params={"filters": json.dumps(invalid)}).status_code == 422
        )
        assert client.get("/api/v2/runs?filters=%7B%22unknown%22%3A1%7D").status_code == 422


@pytest.mark.parametrize(
    ("field", "value"),
    [
        ("from", "0001-01-01T00:00:00+23:00"),
        ("to", "9999-12-31T23:59:59-23:00"),
    ],
)
def test_v2_started_at_rejects_utc_normalization_outside_python_datetime(
    tmp_path: Path, field: str, value: str
) -> None:
    filters = {"started_at": {field: value}}
    with pytest.raises(ApiError) as error:
        run_history._canonical_filters(filters)
    assert (error.value.status, error.value.code) == (422, "invalid_filter")

    data_root = tmp_path / "data"
    _create_v2_database(data_root)
    repository_root = tmp_path / "repository"
    repository_root.mkdir()
    with TestClient(
        create_app(Settings(repository_root=repository_root, data_root=data_root)),
        base_url="http://localhost",
    ) as client:
        response = client.get("/api/v2/runs", params={"filters": json.dumps(filters)})
    assert response.status_code == 422
    assert response.json()["error"]["code"] == "invalid_filter"


@pytest.mark.parametrize(
    "value",
    [
        "0000-01-01T00:00:00Z",
        "2027-02-29T00:00:00Z",
        "2027-02-31T00:00:00Z",
        "2027-01-01T24:00:00Z",
        "2027-01-01T00:00:60Z",
        "2027-01-01T00:00:00+24:00",
        "2027-01-01T00:00:00+01:60",
        "2027-01-01T00:00:00+01:00:01",
        "2027-01-01T00:00:00",
    ],
)
def test_v2_started_at_rejects_invalid_calendar_and_timezone_inputs(value: str) -> None:
    with pytest.raises(ApiError) as error:
        run_history._canonical_filters({"started_at": {"from": value}})
    assert (error.value.status, error.value.code) == (422, "invalid_filter")


@pytest.mark.parametrize(
    ("started_at_from", "started_at_to"),
    [
        ("2026-12-27t00:02:00Z", "2026-12-27t00:04:00Z"),
        ("2026-12-27t01:02:00+01:00", "2026-12-27t01:04:00+01:00"),
        ("2026-12-27t01:02:00+0100", "2026-12-27t01:04:00+0100"),
        ("2026-12-26t19:02:00-0500", "2026-12-26t19:04:00-0500"),
        ("2026-12-27t00:02:00,000000Z", "2026-12-27t00:04:00,000000Z"),
        ("2026-12-27t00:02:00z", "2026-12-27t00:04:00z"),
        ("2026-12-27t00:02:00.000000Z", "2026-12-27t01:04:00.000000+01:00"),
    ],
)
def test_v2_started_at_accepts_legacy_rfc3339_timestamp_forms(
    tmp_path: Path, started_at_from: str, started_at_to: str
) -> None:
    data_root = tmp_path / "data"
    run_ids = _create_v2_database(data_root)
    repository_root = tmp_path / "repository"
    repository_root.mkdir()
    filters = {"started_at": {"from": started_at_from, "to": started_at_to}}
    canonical, _ = run_history._canonical_filters(filters)
    assert canonical["started_at"] == {
        "from": "2026-12-27T00:02:00.000000Z",
        "to": "2026-12-27T00:04:00.000000Z",
    }

    with TestClient(
        create_app(Settings(repository_root=repository_root, data_root=data_root)),
        base_url="http://localhost",
    ) as client:
        response = client.get("/api/v2/runs", params={"filters": json.dumps(filters), "limit": 10})
    assert response.status_code == 200, response.text
    assert [item["run_id"] for item in response.json()["items"]] == list(reversed(run_ids[1:4]))


def test_v2_started_at_accepts_exact_python_datetime_utc_boundaries_with_offsets(
    tmp_path: Path,
) -> None:
    filters = {
        "started_at": {
            "from": "0001-01-01T01:00:00+01:00",
            "to": "9999-12-31T22:59:59.999999-01:00",
        }
    }
    canonical, _ = run_history._canonical_filters(filters)
    assert canonical["started_at"] == {
        "from": "0001-01-01T00:00:00.000000Z",
        "to": "9999-12-31T23:59:59.999999Z",
    }

    data_root = tmp_path / "data"
    _create_v2_database(data_root)
    repository_root = tmp_path / "repository"
    repository_root.mkdir()
    with TestClient(
        create_app(Settings(repository_root=repository_root, data_root=data_root)),
        base_url="http://localhost",
    ) as client:
        response = client.get("/api/v2/runs", params={"filters": json.dumps(filters)})
    assert response.status_code == 200, response.text


def test_v2_run_detail_samples_and_registered_artifact_download(tmp_path: Path) -> None:
    data_root = tmp_path / "data"
    run_ids = _create_v2_database(data_root)
    repository_root = tmp_path / "repository"
    repository_root.mkdir()
    case_keys = [
        json.dumps(["Alpha", "cpu"], separators=(",", ":")),
        json.dumps(["Zulu", "cpu"], separators=(",", ":")),
    ]
    extra_artifacts = {
        "reports/a.json": b'{"artifact":"a"}',
        "reports/z.json": b'{"artifact":"z"}',
    }
    with closing(sqlite3.connect(data_root / "performance-hub.sqlite3")) as db, db:
        for case_key in case_keys:
            db.execute(
                "INSERT INTO run_cases(run_id,case_key,outcome) VALUES (?, ?, 'measured')",
                (run_ids[0], case_key),
            )
            db.execute(
                "INSERT INTO metric_samples(run_id,case_key,metric_id,repetition,value) "
                "VALUES (?, ?, 'draw_calls', 0, 7)",
                (run_ids[0], case_key),
            )
            db.execute(
                "INSERT INTO "
                "metric_aggregates(run_id,case_key,metric_id,aggregate_name,value) VALUES "
                "(?, ?, 'draw_calls', 'mean', 7)",
                (run_ids[0], case_key),
            )
        db.execute(
            "INSERT INTO metric_aggregates(run_id,case_key,metric_id,aggregate_name,value) "
            "VALUES (?, ?, 'frame_time', 'max', 17000)",
            (run_ids[0], json.dumps(["Scene", "cpu"], separators=(",", ":"))),
        )
        for relative, payload in extra_artifacts.items():
            value = 0xCBF29CE484222325
            for byte in payload:
                value = ((value ^ byte) * 0x100000001B3) & 0xFFFFFFFFFFFFFFFF
            artifact_path = data_root / "runs" / run_ids[0] / relative
            artifact_path.parent.mkdir(parents=True, exist_ok=True)
            artifact_path.write_bytes(payload)
            db.execute(
                "INSERT INTO artifacts(run_id,relative_path,content_hash,byte_size,type) "
                "VALUES (?, ?, ?, ?, 'benchmark-json')",
                (run_ids[0], relative, f"fnv1a64:{value:x}", len(payload)),
            )

    with TestClient(
        create_app(Settings(repository_root=repository_root, data_root=data_root)),
        base_url="http://localhost",
    ) as client:
        detail_response = client.get(
            f"/api/v2/runs/{run_ids[0]}",
            params={
                "case_limit": 1,
                "metric_limit": 1,
                "aggregate_limit": 1,
                "artifact_limit": 1,
            },
        )
        assert detail_response.status_code == 200, detail_response.text
        detail = detail_response.json()
        assert detail["run_id"] == run_ids[0]
        assert detail["status"] == "completed"
        assert detail["provenance"]["git_branch"] == "main"
        assert detail["cases"]["items"][0]["case_id"] == case_keys[0]
        assert detail["cases"]["next_cursor"]
        assert detail["metrics"]["items"][0]["case_key"] == case_keys[0]
        assert detail["metrics"]["next_cursor"]
        assert detail["aggregates"]["items"][0]["case_key"] == case_keys[0]
        assert detail["aggregates"]["next_cursor"]
        assert detail["artifacts"]["items"][0]["path"] == "reports/a.json"
        assert detail["artifacts"]["next_cursor"]
        assert len(detail_response.content) <= 1024 * 1024

        next_detail = client.get(
            f"/api/v2/runs/{run_ids[0]}",
            params={
                "case_limit": 1,
                "case_cursor": detail["cases"]["next_cursor"],
                "metric_limit": 1,
                "metric_cursor": detail["metrics"]["next_cursor"],
                "aggregate_limit": 1,
                "aggregate_cursor": detail["aggregates"]["next_cursor"],
                "artifact_limit": 1,
                "artifact_cursor": detail["artifacts"]["next_cursor"],
            },
        )
        assert next_detail.status_code == 200, next_detail.text
        second = next_detail.json()
        assert second["cases"]["items"][0]["case_id"] == json.dumps(
            ["Scene", "cpu"], separators=(",", ":")
        )
        assert second["metrics"]["items"][0]["case_key"] == json.dumps(
            ["Scene", "cpu"], separators=(",", ":")
        )
        assert second["artifacts"]["items"][0]["path"] == "reports/report.json"

        wrong_scope = client.get(
            f"/api/v2/runs/{run_ids[0]}",
            params={"case_limit": 1, "case_cursor": detail["metrics"]["next_cursor"]},
        )
        assert wrong_scope.status_code == 422
        wrong_run = client.get(
            f"/api/v2/runs/{run_ids[1]}",
            params={"case_limit": 1, "case_cursor": detail["cases"]["next_cursor"]},
        )
        assert wrong_run.status_code == 422

        case_id = json.dumps(["Scene", "cpu"], separators=(",", ":"))
        absent_case_id = json.dumps(["Skipped", "cpu"], separators=(",", ":"))
        first_page = client.get(
            f"/api/v2/runs/{run_ids[0]}/cases/{case_id}/samples?limit=1&aggregate_limit=1"
        )
        assert first_page.status_code == 200, first_page.text
        first = first_page.json()
        assert first["availability"] == "available"
        assert first["items"][0]["metric_id"] == "draw_calls"
        assert first["next_cursor"]
        assert first["aggregates"]["availability"] == "available"
        assert first["aggregates"]["next_cursor"]
        second_page = client.get(
            f"/api/v2/runs/{run_ids[0]}/cases/{case_id}/samples",
            params={
                "limit": 1,
                "cursor": first["next_cursor"],
                "aggregate_limit": 1,
                "aggregate_cursor": first["aggregates"]["next_cursor"],
            },
        )
        assert second_page.status_code == 200, second_page.text
        assert second_page.json()["items"][0]["metric_id"] == "frame_time"
        wrong_case_cursor = client.get(
            f"/api/v2/runs/{run_ids[0]}/cases/{absent_case_id}/samples",
            params={"limit": 1, "cursor": first["next_cursor"]},
        )
        assert wrong_case_cursor.status_code == 422
        assert (
            second_page.json()["aggregates"]["items"][0]["aggregate_name"]
            != (first["aggregates"]["items"][0]["aggregate_name"])
        )
        invalid_sample_cursor = client.get(
            f"/api/v2/runs/{run_ids[0]}/cases/{case_id}/samples",
            params={"limit": 2, "cursor": first["next_cursor"]},
        )
        assert invalid_sample_cursor.status_code == 422

        inventory_response = client.get(f"/api/v2/runs/{run_ids[0]}/artifacts?limit=1")
        assert inventory_response.status_code == 200, inventory_response.text
        inventory = inventory_response.json()
        artifact = inventory["items"][0]
        assert artifact["availability"] == "available"
        assert artifact["hash_algorithm"] == "FNV-1a-64"
        download = client.get(f"/api/v2/runs/{run_ids[0]}/artifacts/{artifact['artifact_id']}")
        assert download.status_code == 200
        assert download.content == extra_artifacts["reports/a.json"]
        assert download.headers["x-artifact-hash-algorithm"] == "FNV-1a-64"
        cross_run_download = client.get(
            f"/api/v2/runs/{run_ids[1]}/artifacts/{artifact['artifact_id']}"
        )
        assert cross_run_download.status_code == 404

        second_inventory = client.get(
            f"/api/v2/runs/{run_ids[0]}/artifacts",
            params={"limit": 1, "cursor": inventory["next_cursor"]},
        )
        assert second_inventory.status_code == 200
        assert second_inventory.json()["items"][0]["path"] == "reports/report.json"
        report_artifact = second_inventory.json()["items"][0]
        artifact_path = data_root / "runs" / run_ids[0] / "reports" / "report.json"
        artifact_path.write_bytes(b'{"run":"evidencE"}')
        corrupt_inventory = client.get(
            f"/api/v2/runs/{run_ids[0]}/artifacts",
            params={"limit": 1, "cursor": inventory["next_cursor"]},
        ).json()
        assert corrupt_inventory["items"][0]["availability"] == "corrupt"
        corrupt_download = client.get(
            f"/api/v2/runs/{run_ids[0]}/artifacts/{report_artifact['artifact_id']}"
        )
        assert corrupt_download.status_code == 422

        absent_response = client.get(f"/api/v2/runs/{run_ids[0]}/cases/{absent_case_id}/samples")
        assert absent_response.status_code == 200
        assert absent_response.json()["availability"] == "absent"
        assert absent_response.json()["items"] == []


def test_v2_run_artifact_download_rejects_symlink_and_unknown_id(tmp_path: Path) -> None:
    data_root = tmp_path / "data"
    run_ids = _create_v2_database(data_root)
    repository_root = tmp_path / "repository"
    repository_root.mkdir()
    run_directory = data_root / "runs" / run_ids[0]
    target = tmp_path / "outside.json"
    target.write_text("outside")
    artifact = run_directory / "reports" / "report.json"
    artifact.unlink()
    artifact.symlink_to(target)
    with TestClient(
        create_app(Settings(repository_root=repository_root, data_root=data_root)),
        base_url="http://localhost",
    ) as client:
        inventory = client.get(f"/api/v2/runs/{run_ids[0]}/artifacts").json()
        artifact_id = inventory["items"][0]["artifact_id"]
        response = client.get(f"/api/v2/runs/{run_ids[0]}/artifacts/{artifact_id}")
        assert response.status_code == 422
        missing = client.get(f"/api/v2/runs/{run_ids[0]}/artifacts/not-registered")
        assert missing.status_code == 404


def test_v2_detail_rejects_oversized_json_instead_of_truncating(tmp_path: Path) -> None:
    data_root = tmp_path / "data"
    run_ids = _create_v2_database(data_root)
    repository_root = tmp_path / "repository"
    repository_root.mkdir()
    with closing(sqlite3.connect(data_root / "performance-hub.sqlite3")) as db, db:
        db.execute(
            "UPDATE runs SET run_config_json=? WHERE run_id=?",
            (json.dumps({"large": "x" * (1024 * 1024)}), run_ids[0]),
        )
    with TestClient(
        create_app(Settings(repository_root=repository_root, data_root=data_root)),
        base_url="http://localhost",
    ) as client:
        response = client.get(f"/api/v2/runs/{run_ids[0]}")
    assert response.status_code == 413
    assert response.json()["error"]["code"] == "response_too_large"


def test_v1_completed_import_projection_is_unchanged_on_v2_schema(tmp_path: Path) -> None:
    data_root = tmp_path / "data"
    run_ids = _create_v2_database(data_root)
    repository_root = tmp_path / "repository"
    repository_root.mkdir()
    app = create_app(Settings(repository_root=repository_root, data_root=data_root))
    app.dependency_overrides[get_jobs] = lambda: RunReader(data_root)
    with TestClient(app, base_url="http://localhost") as client:
        response = client.get("/api/v1/runs")
        assert response.status_code == 200, response.text
        page = response.json()
        assert [item["run_id"] for item in page["items"]] == [run_ids[1]]
        item = page["items"][0]
        assert item["status"] == "completed"
        assert item["job_id"] is None
        assert item["preset_id"] is None
        assert item["revision"] is None
        assert item["build_profile"] is None
        assert item["git_commit"] == "revision-2"
        assert page["next_cursor"] is None


def test_v2_history_scales_to_ten_thousand_runs_and_uses_indexes(
    tmp_path: Path, monkeypatch: pytest.MonkeyPatch
) -> None:
    data_root = tmp_path / "data"
    _create_v2_database(data_root, count=10_000)
    repository_root = tmp_path / "repository"
    repository_root.mkdir()
    with closing(sqlite3.connect(data_root / "performance-hub.sqlite3")) as db:
        plans = {
            "started_at_asc": " ".join(
                str(row[3])
                for row in db.execute(
                    "EXPLAIN QUERY PLAN SELECT run_id FROM runs "
                    "INDEXED BY runs_started_at_asc_sort_idx "
                    "WHERE status IN ('completed','failed','interrupted','cancelled') "
                    "ORDER BY (started_at_utc IS NULL) ASC,started_at_utc ASC,"
                    "history_seq DESC,run_id DESC LIMIT 100"
                )
            ),
            "started_at_desc": " ".join(
                str(row[3])
                for row in db.execute(
                    "EXPLAIN QUERY PLAN SELECT run_id FROM runs "
                    "INDEXED BY runs_started_at_desc_sort_idx "
                    "WHERE status IN ('completed','failed','interrupted','cancelled') "
                    "ORDER BY (started_at_utc IS NULL) ASC,started_at_utc DESC,"
                    "history_seq DESC,run_id DESC LIMIT 100"
                )
            ),
            "ended_at_asc": " ".join(
                str(row[3])
                for row in db.execute(
                    "EXPLAIN QUERY PLAN SELECT run_id FROM runs "
                    "INDEXED BY runs_ended_at_asc_sort_idx "
                    "WHERE status IN ('completed','failed','interrupted','cancelled') "
                    "ORDER BY (ended_at_utc IS NULL) ASC,ended_at_utc ASC,"
                    "history_seq DESC,run_id DESC LIMIT 100"
                )
            ),
            "ended_at_desc": " ".join(
                str(row[3])
                for row in db.execute(
                    "EXPLAIN QUERY PLAN SELECT run_id FROM runs "
                    "INDEXED BY runs_ended_at_desc_sort_idx "
                    "WHERE status IN ('completed','failed','interrupted','cancelled') "
                    "ORDER BY (ended_at_utc IS NULL) ASC,ended_at_utc DESC,"
                    "history_seq DESC,run_id DESC LIMIT 100"
                )
            ),
            "status_asc": " ".join(
                str(row[3])
                for row in db.execute(
                    "EXPLAIN QUERY PLAN SELECT run_id FROM runs "
                    "INDEXED BY runs_status_asc_sort_idx "
                    "WHERE status IN ('completed','failed','interrupted','cancelled') "
                    "ORDER BY status ASC,history_seq DESC,run_id DESC LIMIT 100"
                )
            ),
            "status_desc": " ".join(
                str(row[3])
                for row in db.execute(
                    "EXPLAIN QUERY PLAN SELECT run_id FROM runs "
                    "INDEXED BY runs_status_desc_sort_idx "
                    "WHERE status IN ('completed','failed','interrupted','cancelled') "
                    "ORDER BY status DESC,history_seq DESC,run_id DESC LIMIT 100"
                )
            ),
            "source_asc": " ".join(
                str(row[3])
                for row in db.execute(
                    "EXPLAIN QUERY PLAN SELECT run_id FROM runs "
                    "INDEXED BY runs_source_asc_sort_idx "
                    "WHERE status IN ('completed','failed','interrupted','cancelled') "
                    "ORDER BY source ASC,history_seq DESC,run_id DESC LIMIT 100"
                )
            ),
            "source_desc": " ".join(
                str(row[3])
                for row in db.execute(
                    "EXPLAIN QUERY PLAN SELECT run_id FROM runs "
                    "INDEXED BY runs_source_desc_sort_idx "
                    "WHERE status IN ('completed','failed','interrupted','cancelled') "
                    "ORDER BY source DESC,history_seq DESC,run_id DESC LIMIT 100"
                )
            ),
            "started_at_range": " ".join(
                str(row[3])
                for row in db.execute(
                    "EXPLAIN QUERY PLAN SELECT run_id FROM runs "
                    "INDEXED BY runs_started_at_range_desc_idx "
                    "WHERE status IN ('completed','failed','interrupted','cancelled') "
                    "AND started_at_utc>=? AND started_at_utc<=? "
                    "ORDER BY started_at_utc DESC,history_seq DESC,run_id DESC LIMIT 100",
                    ("2026-12-27T00:00:00Z", "2026-12-27T23:59:59Z"),
                )
            ),
            "started_at_range_asc": " ".join(
                str(row[3])
                for row in db.execute(
                    "EXPLAIN QUERY PLAN SELECT run_id FROM runs "
                    "INDEXED BY runs_started_at_range_asc_idx "
                    "WHERE status IN ('completed','failed','interrupted','cancelled') "
                    "AND started_at_utc>=? AND started_at_utc<=? "
                    "ORDER BY started_at_utc ASC,history_seq DESC,run_id DESC LIMIT 100",
                    ("2026-12-27T00:00:00Z", "2026-12-27T23:59:59Z"),
                )
            ),
            "status_filter": " ".join(
                str(row[3])
                for row in db.execute(
                    "EXPLAIN QUERY PLAN SELECT run_id FROM runs INDEXED BY runs_status_history_idx "
                    "WHERE status IN ('completed','failed','interrupted','cancelled') AND status=? "
                    "ORDER BY history_seq DESC LIMIT 100",
                    ("completed",),
                )
            ),
            "source_filter": " ".join(
                str(row[3])
                for row in db.execute(
                    "EXPLAIN QUERY PLAN SELECT run_id FROM runs INDEXED BY runs_source_history_idx "
                    "WHERE status IN ('completed','failed','interrupted','cancelled') AND source=? "
                    "ORDER BY history_seq DESC LIMIT 100",
                    ("runner",),
                )
            ),
            "branch_filter": " ".join(
                str(row[3])
                for row in db.execute(
                    "EXPLAIN QUERY PLAN SELECT run_id FROM runs "
                    "INDEXED BY runs_git_branch_history_idx "
                    "WHERE status IN ('completed','failed','interrupted','cancelled') "
                    "AND git_branch=? "
                    "ORDER BY history_seq DESC LIMIT 100",
                    ("main",),
                )
            ),
            "revision_filter": " ".join(
                str(row[3])
                for row in db.execute(
                    "EXPLAIN QUERY PLAN SELECT run_id FROM runs "
                    "INDEXED BY runs_git_revision_history_idx "
                    "WHERE status IN ('completed','failed','interrupted','cancelled') "
                    "AND git_revision=? "
                    "ORDER BY history_seq DESC LIMIT 100",
                    ("revision-1",),
                )
            ),
            "dirty_filter": " ".join(
                str(row[3])
                for row in db.execute(
                    "EXPLAIN QUERY PLAN SELECT run_id FROM runs "
                    "INDEXED BY runs_git_dirty_history_idx "
                    "WHERE status IN ('completed','failed','interrupted','cancelled') "
                    "AND git_dirty IS NULL "
                    "ORDER BY history_seq DESC LIMIT 100"
                )
            ),
            "status_source": " ".join(
                str(row[3])
                for row in db.execute(
                    "EXPLAIN QUERY PLAN SELECT run_id FROM runs INDEXED BY runs_status_source_idx "
                    "WHERE status IN ('completed','failed','interrupted','cancelled') "
                    "AND status=? AND source=? ORDER BY history_seq DESC LIMIT 100",
                    ("completed", "runner"),
                )
            ),
            "branch_revision_dirty": " ".join(
                str(row[3])
                for row in db.execute(
                    "EXPLAIN QUERY PLAN SELECT run_id FROM runs "
                    "INDEXED BY runs_branch_revision_dirty_idx "
                    "WHERE git_branch=? AND git_revision=? AND git_dirty=? "
                    "ORDER BY history_seq DESC LIMIT 100",
                    ("main", "revision-1", 0),
                )
            ),
            "build_profile": " ".join(
                str(row[3])
                for row in db.execute(
                    "EXPLAIN QUERY PLAN SELECT run_id FROM runs INDEXED BY runs_build_profile_idx "
                    "WHERE status IN ('completed','failed','interrupted','cancelled') "
                    "AND build_profile=? "
                    "ORDER BY history_seq DESC LIMIT 100",
                    ("benchmark",),
                )
            ),
            "preset_identity": " ".join(
                str(row[3])
                for row in db.execute(
                    "EXPLAIN QUERY PLAN SELECT run_id FROM runs INDEXED BY runs_preset_idx "
                    "WHERE status IN ('completed','failed','interrupted','cancelled') "
                    "AND preset_id=? AND preset_revision=? ORDER BY history_seq DESC LIMIT 100",
                    ("11111111-1111-4111-8111-111111111111", 3),
                )
            ),
            "case": " ".join(
                str(row[3])
                for row in db.execute(
                    "EXPLAIN QUERY PLAN SELECT r.run_id FROM runs r "
                    "WHERE r.status IN ('completed','failed','interrupted','cancelled') "
                    "AND EXISTS (SELECT 1 FROM run_cases c INDEXED BY run_cases_history_idx "
                    "WHERE c.run_id=r.run_id AND c.case_key=?)",
                    ('["Scene","cpu"]',),
                )
            ),
            "tags": " ".join(
                str(row[3])
                for row in db.execute(
                    "EXPLAIN QUERY PLAN SELECT r.run_id FROM runs r "
                    "WHERE r.status IN ('completed','failed','interrupted','cancelled') "
                    "AND EXISTS (SELECT 1 FROM run_tags t INDEXED BY run_tags_lookup_idx "
                    "WHERE t.run_id=r.run_id AND t.key=? AND t.value IN (?))",
                    ("team", "graphics"),
                )
            ),
        }
    expected_indexes = {
        "started_at_asc": "runs_started_at_asc_sort_idx",
        "started_at_desc": "runs_started_at_desc_sort_idx",
        "ended_at_asc": "runs_ended_at_asc_sort_idx",
        "ended_at_desc": "runs_ended_at_desc_sort_idx",
        "status_asc": "runs_status_asc_sort_idx",
        "status_desc": "runs_status_desc_sort_idx",
        "source_asc": "runs_source_asc_sort_idx",
        "source_desc": "runs_source_desc_sort_idx",
        "started_at_range": "runs_started_at_range_desc_idx",
        "started_at_range_asc": "runs_started_at_range_asc_idx",
        "status_filter": "runs_status_history_idx",
        "source_filter": "runs_source_history_idx",
        "branch_filter": "runs_git_branch_history_idx",
        "revision_filter": "runs_git_revision_history_idx",
        "dirty_filter": "runs_git_dirty_history_idx",
        "status_source": "runs_status_source_idx",
        "branch_revision_dirty": "runs_branch_revision_dirty_idx",
        "build_profile": "runs_build_profile_idx",
        "preset_identity": "runs_preset_idx",
        "case": "run_cases_history_idx",
        "tags": "run_tags_lookup_idx",
    }
    for family, index_name in expected_indexes.items():
        assert index_name in plans[family], (family, plans[family])

    app = create_app(Settings(repository_root=repository_root, data_root=data_root))
    seen: list[str] = []
    queries: list[str] = []
    from performance_hub.application import run_history

    original_connect = run_history.sqlite3.connect

    def traced_connect(*args, **kwargs):
        connection = original_connect(*args, **kwargs)
        connection.set_trace_callback(queries.append)
        return connection

    monkeypatch.setattr(run_history.sqlite3, "connect", traced_connect)
    with TestClient(app, base_url="http://localhost") as client:
        queries.clear()
        started = time.perf_counter()
        response = client.get("/api/v2/runs?limit=100&sort=-started_at")
        latency_ms = (time.perf_counter() - started) * 1000
        assert response.status_code == 200, response.text
        assert latency_ms < 2000
        assert len(response.content) <= 1024 * 1024
        assert len(queries) <= 4
        first_page_query_count = len(queries)
        first_page_response_bytes = len(response.content)
        monkeypatch.setattr(run_history.sqlite3, "connect", original_connect)
        page = response.json()
        seen.extend(item["run_id"] for item in page["items"])
        cursor = page["next_cursor"]
        assert cursor is not None

        with closing(sqlite3.connect(data_root / "performance-hub.sqlite3")) as db, db:
            new_id = str(uuid4())
            db.execute(
                "INSERT INTO runs VALUES (?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?)",
                (
                    new_id,
                    "completed",
                    "runner",
                    "2027-01-01T00:00:00Z",
                    None,
                    "job-new",
                    "revision-new",
                    "env",
                    "build",
                    "{}",
                    None,
                    str(uuid4()),
                    None,
                    None,
                    "main",
                    0,
                    "[]",
                    "benchmark",
                    None,
                    None,
                    "machine-a",
                    "linux",
                    "x86_64",
                    "clang",
                    "cpu-a",
                    None,
                    10_001,
                    "2026-12-31T23:59:00Z",
                ),
            )

        while cursor is not None:
            response = client.get(
                "/api/v2/runs",
                params={"limit": 100, "sort": "-started_at", "cursor": cursor},
            )
            assert response.status_code == 200, response.text
            page = response.json()
            seen.extend(item["run_id"] for item in page["items"])
            cursor = page["next_cursor"]

    assert len(seen) == 10_000
    assert len(set(seen)) == 10_000
    print(
        json.dumps(
            {
                "synthetic_runs": 10_000,
                "page_limit": 100,
                "first_page_latency_ms": round(latency_ms, 3),
                "first_page_sql_statement_count": first_page_query_count,
                "first_page_response_bytes": first_page_response_bytes,
                "plan_families": sorted(plans),
            },
            sort_keys=True,
        )
    )


def test_v2_artifact_missing_and_unsupported_states_are_typed(tmp_path: Path) -> None:
    data_root = tmp_path / "data"
    run_ids = _create_v2_database(data_root)
    repository_root = tmp_path / "repository"
    repository_root.mkdir()
    artifact_path = data_root / "runs" / run_ids[0] / "reports" / "report.json"
    with TestClient(
        create_app(Settings(repository_root=repository_root, data_root=data_root)),
        base_url="http://localhost",
    ) as client:
        artifact_path.unlink()
        inventory = client.get(f"/api/v2/runs/{run_ids[0]}/artifacts").json()
        artifact = inventory["items"][0]
        assert artifact["availability"] == "missing"
        missing = client.get(f"/api/v2/runs/{run_ids[0]}/artifacts/{artifact['artifact_id']}")
        assert missing.status_code == 404

        artifact_path.write_bytes(b'{"run":"evidence"}')
        with closing(sqlite3.connect(data_root / "performance-hub.sqlite3")) as db, db:
            db.execute(
                "UPDATE artifacts SET type='archive' WHERE run_id=?",
                (run_ids[0],),
            )
        unsupported_inventory = client.get(f"/api/v2/runs/{run_ids[0]}/artifacts").json()
        unsupported = unsupported_inventory["items"][0]
        assert unsupported["availability"] == "unsupported"
        response = client.get(f"/api/v2/runs/{run_ids[0]}/artifacts/{unsupported['artifact_id']}")
        assert response.status_code == 422


def test_v2_long_immutable_identifiers_use_compact_collection_cursors(tmp_path: Path) -> None:
    data_root = tmp_path / "data"
    run_ids = _create_v2_database(data_root)
    repository_root = tmp_path / "repository"
    repository_root.mkdir()
    long_case = json.dumps(["A" * 2010, "cpu"], separators=(",", ":"))
    second_case = json.dumps(["z", "cpu"], separators=(",", ":"))
    metric_a = "metric-" + "a" * 2000
    metric_b = "metric-" + "b" * 2000
    aggregate_a = "aggregate-" + "a" * 2000
    aggregate_b = "aggregate-" + "b" * 2000
    relative_a = "reports/" + "/".join(f"d{index}-" + "x" * 175 for index in range(12)) + "/a.json"
    relative_b = relative_a[:-6] + "z.json"
    database = data_root / "performance-hub.sqlite3"

    def write_artifact(relative: str, payload: bytes) -> None:
        value = 0xCBF29CE484222325
        for byte in payload:
            value = ((value ^ byte) * 0x100000001B3) & 0xFFFFFFFFFFFFFFFF
        path = data_root / "runs" / run_ids[0] / relative
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_bytes(payload)
        with closing(sqlite3.connect(database)) as db, db:
            db.execute(
                "INSERT INTO artifacts(run_id,relative_path,content_hash,byte_size,type) "
                "VALUES (?, ?, ?, ?, 'text')",
                (run_ids[0], relative, f"fnv1a64:{value:x}", len(payload)),
            )

    with closing(sqlite3.connect(database)) as db, db:
        db.execute(
            "INSERT INTO run_cases(run_id,case_key,outcome) VALUES (?, ?, 'measured')",
            (run_ids[0], long_case),
        )
        db.execute(
            "INSERT INTO run_cases(run_id,case_key,outcome) VALUES (?, ?, 'measured')",
            (run_ids[0], second_case),
        )
        db.executemany(
            "INSERT INTO "
            "metric_descriptors(metric_id,group_path,unit,optimization,allowed_aggregates) "
            "VALUES (?, 'long', 'count', 'neutral', 'mean')",
            [(metric_a,), (metric_b,)],
        )
        for metric in (metric_a, metric_b):
            db.execute(
                "INSERT INTO metric_samples(run_id,case_key,metric_id,repetition,value) "
                "VALUES (?, ?, ?, 0, 7)",
                (run_ids[0], long_case, metric),
            )
        db.executemany(
            "INSERT INTO metric_aggregates(run_id,case_key,metric_id,aggregate_name,value) "
            "VALUES (?, ?, ?, ?, 7)",
            [
                (run_ids[0], long_case, metric_a, aggregate_a),
                (run_ids[0], long_case, metric_a, aggregate_b),
            ],
        )
    write_artifact(relative_a, b"long-artifact-a")
    write_artifact(relative_b, b"long-artifact-b")

    with TestClient(
        create_app(Settings(repository_root=repository_root, data_root=data_root)),
        base_url="http://localhost",
    ) as client:
        detail = client.get(
            f"/api/v2/runs/{run_ids[0]}",
            params={"case_limit": 1, "metric_limit": 1, "aggregate_limit": 1, "artifact_limit": 1},
        )
        assert detail.status_code == 200, detail.text
        first = detail.json()
        for key in ("cases", "metrics", "aggregates", "artifacts"):
            assert first[key]["next_cursor"]
            assert len(first[key]["next_cursor"]) < 512
        assert first["cases"]["items"][0]["case_id"] == long_case
        assert first["metrics"]["items"][0]["metric_id"] == metric_a
        assert first["aggregates"]["items"][0]["aggregate_name"] == aggregate_a
        assert "cursor_rowid" not in first["cases"]["items"][0]
        assert "case_cursor_rowid" not in first["metrics"]["items"][0]
        assert "metric_cursor_rowid" not in first["metrics"]["items"][0]
        assert "cursor_rowid" not in first["aggregates"]["items"][0]

        case_ids = [first["cases"]["items"][0]["case_id"]]
        cursor = first["cases"]["next_cursor"]
        while cursor is not None:
            case_page = client.get(
                f"/api/v2/runs/{run_ids[0]}",
                params={"case_limit": 1, "case_cursor": cursor},
            )
            assert case_page.status_code == 200, case_page.text
            page = case_page.json()["cases"]
            case_ids.extend(item["case_id"] for item in page["items"])
            cursor = page["next_cursor"]
        assert case_ids == [
            long_case,
            json.dumps(["Scene", "cpu"], separators=(",", ":")),
            json.dumps(["Skipped", "cpu"], separators=(",", ":")),
            second_case,
        ]
        assert (
            client.get(
                f"/api/v2/runs/{run_ids[1]}",
                params={"case_limit": 1, "case_cursor": first["cases"]["next_cursor"]},
            ).status_code
            == 422
        )

        metric_items = list(first["metrics"]["items"])
        cursor = first["metrics"]["next_cursor"]
        while cursor is not None:
            metric_page = client.get(
                f"/api/v2/runs/{run_ids[0]}",
                params={"metric_limit": 1, "metric_cursor": cursor},
            )
            assert metric_page.status_code == 200, metric_page.text
            page = metric_page.json()["metrics"]
            metric_items.extend(page["items"])
            cursor = page["next_cursor"]
        long_metric_ids = {
            item["metric_id"] for item in metric_items if item["case_key"] == long_case
        }
        assert long_metric_ids == {metric_a, metric_b}

        aggregate_items = list(first["aggregates"]["items"])
        cursor = first["aggregates"]["next_cursor"]
        while cursor is not None:
            aggregate_page = client.get(
                f"/api/v2/runs/{run_ids[0]}",
                params={"aggregate_limit": 1, "aggregate_cursor": cursor},
            )
            assert aggregate_page.status_code == 200, aggregate_page.text
            page = aggregate_page.json()["aggregates"]
            aggregate_items.extend(page["items"])
            cursor = page["next_cursor"]
        long_aggregate_names = {
            item["aggregate_name"] for item in aggregate_items if item["case_key"] == long_case
        }
        assert long_aggregate_names == {aggregate_a, aggregate_b}

        encoded_case = quote(long_case, safe="")
        samples = client.get(
            f"/api/v2/runs/{run_ids[0]}/cases/{encoded_case}/samples?limit=1&aggregate_limit=1"
        )
        assert samples.status_code == 200, samples.text
        sample_first = samples.json()
        assert sample_first["items"][0]["metric_id"] == metric_a
        assert "cursor_rowid" not in sample_first["items"][0]
        assert sample_first["next_cursor"] and len(sample_first["next_cursor"]) < 512
        assert sample_first["aggregates"]["next_cursor"]
        assert len(sample_first["aggregates"]["next_cursor"]) < 512
        sample_second = client.get(
            f"/api/v2/runs/{run_ids[0]}/cases/{encoded_case}/samples",
            params={
                "limit": 1,
                "cursor": sample_first["next_cursor"],
                "aggregate_limit": 1,
                "aggregate_cursor": sample_first["aggregates"]["next_cursor"],
            },
        )
        assert sample_second.status_code == 200, sample_second.text
        assert sample_second.json()["items"][0]["metric_id"] == metric_b
        assert sample_second.json()["aggregates"]["items"][0]["aggregate_name"] == aggregate_b
        assert sample_second.json()["next_cursor"] is None
        assert sample_second.json()["aggregates"]["next_cursor"] is None
        tampered = sample_first["next_cursor"][:-1] + (
            "A" if sample_first["next_cursor"][-1] != "A" else "B"
        )
        assert (
            client.get(
                f"/api/v2/runs/{run_ids[0]}/cases/{encoded_case}/samples",
                params={"cursor": tampered},
            ).status_code
            == 422
        )

        artifact_page = client.get(f"/api/v2/runs/{run_ids[0]}/artifacts?limit=1")
        assert artifact_page.status_code == 200, artifact_page.text
        artifact_items = list(artifact_page.json()["items"])
        cursor = artifact_page.json()["next_cursor"]
        while cursor is not None:
            assert len(cursor) < 512
            next_page = client.get(
                f"/api/v2/runs/{run_ids[0]}/artifacts",
                params={"limit": 1, "cursor": cursor},
            )
            assert next_page.status_code == 200, next_page.text
            page = next_page.json()
            artifact_items.extend(page["items"])
            cursor = page["next_cursor"]
        long_items = [item for item in artifact_items if item["path"] in (relative_a, relative_b)]
        assert [item["path"] for item in long_items] == [relative_a, relative_b]
        assert all(len(item["artifact_id"]) < 512 for item in long_items)
        expected_payloads = (b"long-artifact-a", b"long-artifact-b")
        for item, expected in zip(long_items, expected_payloads, strict=True):
            download = client.get(f"/api/v2/runs/{run_ids[0]}/artifacts/{item['artifact_id']}")
            assert download.status_code == 200, download.text
            assert download.content == expected
        assert (
            client.get(
                f"/api/v2/runs/{run_ids[1]}/artifacts/{long_items[0]['artifact_id']}"
            ).status_code
            == 404
        )


def test_v2_machine_name_filter_is_exact_optional_and_cursor_scoped(tmp_path: Path) -> None:
    data_root = tmp_path / "data"
    run_ids = _create_v2_database(data_root)
    repository_root = tmp_path / "repository"
    repository_root.mkdir()

    with TestClient(
        create_app(Settings(repository_root=repository_root, data_root=data_root)),
        base_url="http://localhost",
    ) as client:
        unfiltered = client.get("/api/v2/runs", params={"limit": 10})
        assert unfiltered.status_code == 200, unfiltered.text
        assert [item["run_id"] for item in unfiltered.json()["items"]] == list(reversed(run_ids))

        filters = json.dumps({"machine_name": "machine-a"}, separators=(",", ":"))
        first = client.get("/api/v2/runs", params={"limit": 1, "filters": filters})
        assert first.status_code == 200, first.text
        page = first.json()
        assert page["items"][0]["machine_name"] == "machine-a"
        assert page["items"][0]["run_id"] == run_ids[4]
        assert page["next_cursor"]

        second = client.get(
            "/api/v2/runs",
            params={"limit": 1, "filters": filters, "cursor": page["next_cursor"]},
        )
        assert second.status_code == 200, second.text
        assert second.json()["items"][0]["run_id"] == run_ids[2]
        assert second.json()["items"][0]["machine_name"] == "machine-a"

        mismatched = client.get(
            "/api/v2/runs",
            params={
                "limit": 1,
                "filters": json.dumps({"machine_name": "other-machine"}),
                "cursor": page["next_cursor"],
            },
        )
        assert mismatched.status_code == 422
        assert mismatched.json()["error"]["code"] == "cursor_mismatch"

        combined = client.get(
            "/api/v2/runs",
            params={
                "limit": 10,
                "filters": json.dumps(
                    {"machine_name": "machine-a", "git_branch": "main"},
                    separators=(",", ":"),
                ),
            },
        )
        assert combined.status_code == 200, combined.text
        assert [item["run_id"] for item in combined.json()["items"]] == [
            run_ids[4],
            run_ids[2],
            run_ids[0],
        ]

        injection_like = client.get(
            "/api/v2/runs",
            params={
                "limit": 10,
                "filters": json.dumps({"machine_name": "machine-a' OR 1=1 --"}),
            },
        )
        assert injection_like.status_code == 200, injection_like.text
        assert injection_like.json()["items"] == []


@pytest.mark.parametrize("machine_name", ["", "x" * 257])
def test_v2_machine_name_filter_rejects_empty_or_oversized_values(
    tmp_path: Path, machine_name: str
) -> None:
    data_root = tmp_path / "data"
    _create_v2_database(data_root)
    repository_root = tmp_path / "repository"
    repository_root.mkdir()

    with TestClient(
        create_app(Settings(repository_root=repository_root, data_root=data_root)),
        base_url="http://localhost",
    ) as client:
        response = client.get(
            "/api/v2/runs",
            params={"filters": json.dumps({"machine_name": machine_name})},
        )
    assert response.status_code == 422
    assert response.json()["error"]["code"] == "invalid_filter"


def test_v2_machine_name_filter_accepts_256_character_value(tmp_path: Path) -> None:
    data_root = tmp_path / "data"
    _create_v2_database(data_root)
    repository_root = tmp_path / "repository"
    repository_root.mkdir()
    machine_name = "x" * 256

    with TestClient(
        create_app(Settings(repository_root=repository_root, data_root=data_root)),
        base_url="http://localhost",
    ) as client:
        response = client.get(
            "/api/v2/runs",
            params={"filters": json.dumps({"machine_name": machine_name})},
        )
    assert response.status_code == 200, response.text
    assert response.json()["items"] == []
