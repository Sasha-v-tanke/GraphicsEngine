import asyncio
import json
import sqlite3
from contextlib import closing
from datetime import UTC, datetime, timedelta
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
            "CREATE TABLE run_cases (run_id TEXT,case_key TEXT,outcome TEXT,"
            "PRIMARY KEY(run_id,case_key))"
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
        db.execute("CREATE INDEX run_tags_lookup_idx ON run_tags(key,value,run_id)")
        db.execute("CREATE INDEX run_cases_history_idx ON run_cases(run_id,case_key)")
        db.execute(
            "CREATE TABLE metric_descriptors (metric_id TEXT PRIMARY KEY,group_path TEXT NOT NULL,"
            "unit TEXT NOT NULL,optimization TEXT NOT NULL,allowed_aggregates TEXT NOT NULL)"
        )
        db.execute(
            "CREATE TABLE metric_samples (run_id TEXT NOT NULL,case_key TEXT NOT NULL,"
            "metric_id TEXT NOT NULL,repetition INTEGER NOT NULL,value REAL NOT NULL,"
            "PRIMARY KEY(run_id,case_key,metric_id,repetition))"
        )
        db.execute(
            "CREATE TABLE metric_aggregates (run_id TEXT NOT NULL,case_key TEXT NOT NULL,"
            "metric_id TEXT NOT NULL,aggregate_name TEXT NOT NULL,value REAL NOT NULL,"
            "PRIMARY KEY(run_id,case_key,metric_id,aggregate_name))"
        )
        db.execute(
            "CREATE TABLE artifacts (run_id TEXT NOT NULL,relative_path TEXT NOT NULL,"
            "content_hash TEXT NOT NULL,byte_size INTEGER NOT NULL,type TEXT NOT NULL,"
            "PRIMARY KEY(run_id,relative_path))"
        )
        db.execute(
            "INSERT INTO metric_descriptors VALUES "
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
            "INSERT INTO run_cases VALUES (?, ?, 'measured')",
            (run_ids[0], case_key),
        )
        skipped_case_key = json.dumps(["Skipped", "cpu"], separators=(",", ":"))
        db.execute(
            "INSERT INTO run_cases VALUES (?, ?, 'skipped')",
            (run_ids[0], skipped_case_key),
        )
        db.execute(
            "INSERT INTO metric_samples VALUES (?, ?, 'draw_calls', 0, 42)",
            (run_ids[0], case_key),
        )
        db.execute(
            "INSERT INTO metric_samples VALUES (?, ?, 'frame_time', 0, 16000)",
            (run_ids[0], case_key),
        )
        db.execute(
            "INSERT INTO metric_samples VALUES (?, ?, 'frame_time', 1, 17000)",
            (run_ids[0], case_key),
        )
        db.execute(
            "INSERT INTO metric_aggregates VALUES (?, ?, 'frame_time', 'mean', 16500)",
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
            "INSERT INTO artifacts VALUES (?, 'reports/report.json', ?, ?, 'benchmark-json')",
            (run_ids[0], f"fnv1a64:{artifact_hash:x}", len(artifact_bytes)),
        )
    return run_ids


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


def test_v2_run_detail_samples_and_registered_artifact_download(tmp_path: Path) -> None:
    data_root = tmp_path / "data"
    run_ids = _create_v2_database(data_root)
    repository_root = tmp_path / "repository"
    repository_root.mkdir()
    with TestClient(
        create_app(Settings(repository_root=repository_root, data_root=data_root)),
        base_url="http://localhost",
    ) as client:
        detail_response = client.get(f"/api/v2/runs/{run_ids[0]}")
        assert detail_response.status_code == 200, detail_response.text
        detail = detail_response.json()
        assert detail["run_id"] == run_ids[0]
        assert detail["status"] == "completed"
        assert detail["provenance"]["git_branch"] == "main"
        assert detail["cases"][0]["outcome"] == "measured"
        assert detail["cases"][0]["sample_count"] == 3
        assert detail["cases"][0]["metrics"][0]["unit"] == "count"

        case_id = json.dumps(["Scene", "cpu"], separators=(",", ":"))
        first_page = client.get(f"/api/v2/runs/{run_ids[0]}/cases/{case_id}/samples?limit=1")
        assert first_page.status_code == 200, first_page.text
        first = first_page.json()
        assert first["availability"] == "available"
        absent_case_id = json.dumps(["Skipped", "cpu"], separators=(",", ":"))
        absent_response = client.get(f"/api/v2/runs/{run_ids[0]}/cases/{absent_case_id}/samples")
        assert absent_response.status_code == 200
        assert absent_response.json()["availability"] == "absent"
        assert absent_response.json()["items"] == []
        assert first["items"][0]["metric_id"] == "draw_calls"
        second_page = client.get(
            f"/api/v2/runs/{run_ids[0]}/cases/{case_id}/samples",
            params={
                "limit": 1,
                "after_repetition": first["next_after_repetition"],
                "after_metric_id": first["next_after_metric_id"],
            },
        )
        assert second_page.status_code == 200, second_page.text
        assert second_page.json()["items"][0]["metric_id"] == "frame_time"

        inventory_response = client.get(f"/api/v2/runs/{run_ids[0]}/artifacts")
        assert inventory_response.status_code == 200, inventory_response.text
        inventory = inventory_response.json()
        artifact = inventory["items"][0]
        assert artifact["availability"] == "available"
        assert artifact["hash_algorithm"] == "FNV-1a-64"
        download = client.get(f"/api/v2/runs/{run_ids[0]}/artifacts/{artifact['artifact_id']}")
        assert download.status_code == 200
        assert download.content == b'{"run":"evidence"}'
        assert download.headers["x-artifact-hash-algorithm"] == "FNV-1a-64"
        artifact_path = data_root / "runs" / run_ids[0] / "reports" / "report.json"
        artifact_path.write_bytes(b'{"run":"evidencE"}')
        corrupt_inventory = client.get(f"/api/v2/runs/{run_ids[0]}/artifacts").json()
        assert corrupt_inventory["items"][0]["availability"] == "corrupt"
        corrupt_download = client.get(
            f"/api/v2/runs/{run_ids[0]}/artifacts/{artifact['artifact_id']}"
        )
        assert corrupt_download.status_code == 422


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


def test_v2_history_scales_to_ten_thousand_runs_and_uses_indexes(tmp_path: Path) -> None:
    data_root = tmp_path / "data"
    expected_ids = _create_v2_database(data_root, count=10_000)
    repository_root = tmp_path / "repository"
    repository_root.mkdir()
    with closing(sqlite3.connect(data_root / "performance-hub.sqlite3")) as db:
        history_plan = " ".join(
            str(row[3])
            for row in db.execute(
                "EXPLAIN QUERY PLAN SELECT run_id FROM runs "
                "ORDER BY started_at_utc DESC,history_seq DESC,run_id DESC LIMIT 100"
            )
        )
        case_plan = " ".join(
            str(row[3])
            for row in db.execute(
                "EXPLAIN QUERY PLAN SELECT run_id FROM run_cases WHERE run_id=? AND case_key=?",
                (expected_ids[0], '["Scene","cpu"]'),
            )
        )
        tag_plan = " ".join(
            str(row[3])
            for row in db.execute(
                "EXPLAIN QUERY PLAN SELECT run_id FROM run_tags WHERE key=? AND value=?",
                ("team", "graphics"),
            )
        )
    assert "runs_started_at_idx" in history_plan
    assert "SEARCH run_cases" in case_plan
    assert "SEARCH run_tags" in tag_plan

    app = create_app(Settings(repository_root=repository_root, data_root=data_root))
    seen: list[str] = []
    with TestClient(app, base_url="http://localhost") as client:
        response = client.get("/api/v2/runs?limit=100&sort=-started_at")
        assert response.status_code == 200, response.text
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
    assert set(seen) == set(expected_ids)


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
