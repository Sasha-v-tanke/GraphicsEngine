import asyncio
import json
import sqlite3
from contextlib import closing
from pathlib import Path
from uuid import UUID, uuid4

import pytest
from fastapi.testclient import TestClient

from performance_hub.api.dependencies import get_jobs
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
        third = client.get(
            f"/api/v1/runs?limit=2&cursor={page_two['next_cursor']}"
        )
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
