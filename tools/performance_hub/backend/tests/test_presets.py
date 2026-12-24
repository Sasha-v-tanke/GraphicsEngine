import json
import shutil
import sqlite3
from concurrent.futures import ThreadPoolExecutor
from contextlib import closing
from pathlib import Path
from uuid import UUID

import pytest
from fastapi.testclient import TestClient

from performance_hub.api.errors import ApiError
from performance_hub.api.routes.presets import revision_header
from performance_hub.application.presets import MAX_REVISION, PresetInput
from performance_hub.config import Settings
from performance_hub.main import create_app


@pytest.fixture
def preset_app(settings: Settings, tmp_path: Path):
    repository = tmp_path / "source"
    catalog = repository / "tools/performance_hub/benchmark_catalog.py"
    catalog.parent.mkdir(parents=True)
    shutil.copyfile(Path(__file__).parents[2] / "benchmark_catalog.py", catalog)
    (repository / "CMakePresets.json").write_text(
        json.dumps(
            {
                "configurePresets": [
                    {
                        "name": "benchmark",
                        "binaryDir": "${sourceDir}/build",
                        "cacheVariables": {"GRAPHICS_ENGINE_BUILD_BENCHMARKS": "ON"},
                    }
                ],
                "buildPresets": [{"name": "benchmark", "configurePreset": "benchmark"}],
            }
        )
    )
    binary = repository / "build/GraphicsEngineBenchmarks"
    binary.parent.mkdir()
    binary.write_text(
        "#!/usr/bin/env python3\nimport re, sys\n"
        "names = ['BM_A/1', 'BM_B/2']\n"
        "filters = [a.split('=', 1)[1] for a in sys.argv "
        "if a.startswith('--benchmark_filter=')]\n"
        "print('\\n'.join(n for n in names if not filters or re.fullmatch(filters[0], n)))\n"
    )
    binary.chmod(0o755)
    app = create_app(
        settings.model_copy(
            update={
                "repository_root": repository,
                "max_request_size": 4096,
            }
        )
    )
    return app, binary


@pytest.fixture
def preset_client(preset_app):
    app, binary = preset_app
    with TestClient(app, base_url="http://localhost") as client:
        yield client, binary


def preset_payload() -> dict:
    return {
        "name": "Standard",
        "cases": ["BM_A/1", "BM_B/2"],
        "build_profile": "benchmark",
        "measurement": {"repetitions": 3},
    }


def test_preset_revision_snapshot_survives_edit_delete_and_restart(preset_client):
    client, binary = preset_client
    created = client.post("/api/v1/presets", json=preset_payload())
    assert created.status_code == 201
    assert created.headers["etag"] == '"1"'
    preset_id = created.json()["preset_id"]
    original = client.get(f"/api/v1/presets/{preset_id}/revisions/1/resolve").json()
    assert original["cases"] == ["BM_A/1", "BM_B/2"]
    assert original["exact_filter"] == "^(BM_A/1|BM_B/2)$"

    edited = preset_payload() | {"name": "Quick", "cases": ["BM_A/1"]}
    updated = client.put(f"/api/v1/presets/{preset_id}", json=edited, headers={"If-Match": '"1"'})
    assert updated.status_code == 200
    assert updated.json()["revision"] == 2
    assert (
        client.put(f"/api/v1/presets/{preset_id}", json=edited, headers={"If-Match": '"1"'}).json()[
            "error"
        ]["code"]
        == "revision_conflict"
    )
    clone = client.post(f"/api/v1/presets/{preset_id}/clone")
    assert clone.status_code == 201
    assert clone.json()["preset_id"] != preset_id
    assert client.get("/api/v1/presets").json()["total"] == 2
    assert (
        client.delete(f"/api/v1/presets/{preset_id}", headers={"If-Match": '"2"'}).status_code
        == 204
    )
    assert client.get("/api/v1/presets").json()["total"] == 1
    binary.unlink()
    assert client.get(f"/api/v1/presets/{preset_id}/revisions/1/resolve").json() == original

    with TestClient(client.app, base_url="http://localhost") as restarted:
        assert restarted.get(f"/api/v1/presets/{preset_id}").status_code == 404
        assert restarted.get(f"/api/v1/presets/{preset_id}/revisions/1/resolve").json() == original


def test_rejects_bad_selection_flags_and_preconditions(preset_client):
    client, _ = preset_client
    for payload in (
        preset_payload() | {"cases": ["BM_Unknown"]},
        preset_payload() | {"cases": []},
        preset_payload() | {"build_profile": "unsupported"},
        preset_payload() | {"measurement": {"flags": ["--benchmark_out=/tmp/file"]}},
        preset_payload() | {"workload": "unknown@1"},
    ):
        assert client.post("/api/v1/presets", json=payload).status_code == 422
    created = client.post("/api/v1/presets", json=preset_payload()).json()
    uri = f"/api/v1/presets/{created['preset_id']}"
    assert client.put(uri, json=preset_payload()).status_code == 428
    assert client.delete(uri, headers={"If-Match": '"999"'}).status_code == 409
    assert client.get(f"{uri}/revisions/999/resolve").status_code == 404


@pytest.mark.parametrize(
    "revision",
    [
        '"²"',
        '"１"',
        '"0"',
        '"-1"',
        '"1.0"',
        '""',
        "1",
        f'"{MAX_REVISION + 1}"',
        '"' + "9" * 4300 + '"',
    ],
)
@pytest.mark.parametrize("method", ["put", "delete"])
def test_invalid_if_match_is_client_error(preset_client, revision, method):
    client, _ = preset_client
    created = client.post("/api/v1/presets", json=preset_payload()).json()
    uri = f"/api/v1/presets/{created['preset_id']}"
    request = getattr(client, method)
    kwargs = {"json": preset_payload()} if method == "put" else {}
    response = request(uri, headers={"If-Match": revision.encode("utf-8")}, **kwargs)
    assert response.status_code == 428
    assert response.json()["error"]["code"] == "revision_required"
    assert client.get(uri).json()["revision"] == 1


def test_unicode_digits_are_not_valid_revision_headers():
    for value in ('"²"', '"１"'):
        with pytest.raises(ApiError) as error:
            revision_header(value)
        assert error.value.code == "revision_required"


def test_revision_boundaries_for_header_and_resolve(preset_client):
    client, _ = preset_client
    created = client.post("/api/v1/presets", json=preset_payload()).json()
    uri = f"/api/v1/presets/{created['preset_id']}"
    for revision in (MAX_REVISION - 1, MAX_REVISION):
        response = client.delete(uri, headers={"If-Match": f'"{revision}"'})
        assert response.status_code == 409
        assert response.json()["error"]["code"] == "revision_conflict"
        assert client.get(f"{uri}/revisions/{revision}/resolve").status_code == 404
    for revision in (0, -1, MAX_REVISION + 1):
        response = client.get(f"{uri}/revisions/{revision}/resolve")
        assert response.status_code == 422
        assert response.json()["error"]["code"] == "invalid_revision"


def test_service_revision_validation_precedes_database_access(preset_client):
    client, _ = preset_client
    created = client.post("/api/v1/presets", json=preset_payload()).json()
    service = client.app.state.presets
    preset_id = UUID(created["preset_id"])
    value = PresetInput.model_validate(preset_payload())
    for revision in (0, -1, MAX_REVISION + 1):
        for method in ("update", "delete", "resolve"):
            args = (preset_id, revision, value) if method == "update" else (preset_id, revision)
            with pytest.raises(ApiError) as error:
                getattr(service, method)(*args)
            assert error.value.code == "invalid_revision"
    assert service.get(preset_id).revision == 1


def test_current_revision_at_sqlite_limit_cannot_be_incremented(preset_client):
    client, _ = preset_client
    created = client.post("/api/v1/presets", json=preset_payload()).json()
    service = client.app.state.presets
    preset_id = created["preset_id"]
    with sqlite3.connect(service._database) as db:
        db.execute(
            "UPDATE presets SET revision=? WHERE preset_id=? AND revision=1",
            (MAX_REVISION, preset_id),
        )
    uri = f"/api/v1/presets/{preset_id}"
    response = client.put(uri, json=preset_payload(), headers={"If-Match": f'"{MAX_REVISION}"'})
    assert response.status_code == 422
    assert response.json()["error"]["code"] == "invalid_revision"
    response = client.delete(uri, headers={"If-Match": f'"{MAX_REVISION}"'})
    assert response.status_code == 422
    assert response.json()["error"]["code"] == "invalid_revision"
    with sqlite3.connect(service._database) as db:
        assert (
            db.execute("SELECT COUNT(*) FROM presets WHERE preset_id=?", (preset_id,)).fetchone()[0]
            == 1
        )


def test_unsupported_schema_rejects_startup_and_preserves_v1_data(preset_app):
    app, _ = preset_app
    with TestClient(app, base_url="http://localhost") as client:
        created = client.post("/api/v1/presets", json=preset_payload())
        assert created.status_code == 201
        preset = created.json()
        assert preset["revision"] == 1
        preset_uri = f"/api/v1/presets/{preset['preset_id']}"
        resolve_uri = f"{preset_uri}/revisions/{preset['revision']}/resolve"
        resolved = client.get(resolve_uri)
        assert resolved.status_code == 200
        run_config = resolved.json()
        assert run_config["schema_version"] == 1
        assert run_config["revision"] == preset["revision"]
        path = client.app.state.presets._database

    with closing(sqlite3.connect(path)) as db, db:
        assert db.execute("SELECT version FROM preset_schema").fetchall() == [(1,)]
        rows = db.execute("SELECT * FROM presets").fetchall()
        assert len(rows) == 1
        db.execute("UPDATE preset_schema SET version=999")

    with pytest.raises(RuntimeError, match="Unsupported preset database schema"):
        with TestClient(create_app(app.state.settings), base_url="http://localhost"):
            pass

    with closing(sqlite3.connect(path)) as db, db:
        assert db.execute("SELECT version FROM preset_schema").fetchall() == [(999,)]
        assert db.execute("SELECT * FROM presets").fetchall() == rows
        # Restore the v1 marker after injecting the unsupported version above.
        db.execute("UPDATE preset_schema SET version=1")

    with TestClient(create_app(app.state.settings), base_url="http://localhost") as restarted:
        current = restarted.get(preset_uri)
        assert current.status_code == 200
        assert current.json() == preset
        resolved = restarted.get(resolve_uri)
        assert resolved.status_code == 200
        assert resolved.json() == run_config


def test_concurrent_updates_only_publish_one_revision(preset_client):
    client, _ = preset_client
    created = client.post("/api/v1/presets", json=preset_payload()).json()
    service = client.app.state.presets
    preset_id = UUID(created["preset_id"])
    value = PresetInput.model_validate(preset_payload())

    def update() -> int | str:
        try:
            return service.update(preset_id, 1, value).revision
        except ApiError as error:
            return error.code

    with ThreadPoolExecutor(max_workers=2) as pool:
        results = list(pool.map(lambda _: update(), range(2)))
    assert sorted(results, key=str) == [2, "revision_conflict"]
    assert service.get(preset_id).revision == 2


def test_starter_presets_appear_before_build_and_bind_once(preset_app):
    app, binary = preset_app
    repository = app.state.settings.repository_root
    manifest = Path(__file__).parents[2] / "starter_presets.json"
    shutil.copyfile(manifest, repository / "tools/performance_hub/starter_presets.json")
    binary.unlink()

    with TestClient(app, base_url="http://localhost") as client:
        items = client.get("/api/v1/presets").json()["items"]
        assert len(items) == 16
        expected = [PresetInput.model_validate(item) for item in json.loads(manifest.read_text())]
        by_name = {item["name"]: item for item in items}
        assert set(by_name) == {item.name for item in expected}
        for item in expected:
            assert item.model_dump() == {
                key: value
                for key, value in by_name[item.name].items()
                if key not in {"preset_id", "revision"}
            }
        smoke = by_name["Quick Smoke"]
        uri = f"/api/v1/presets/{smoke['preset_id']}"
        resolve = f"{uri}/revisions/1/resolve"
        assert client.get(resolve).json()["error"]["code"] == "catalog_not_ready"

        binary.write_text("#!/bin/sh\nprintf '%s\\n' BM_Smoke\n")
        binary.chmod(0o755)
        with ThreadPoolExecutor(max_workers=2) as executor:
            first, second = executor.map(lambda _: client.get(resolve), range(2))
        assert first.status_code == second.status_code == 200
        snapshot = first.json()
        assert second.json() == snapshot
        assert snapshot["cases"] == ["BM_Smoke"]
        assert snapshot["exact_filter"] == "^(BM_Smoke)$"
        assert snapshot["binary_fingerprint"].startswith("sha256:")
        binary.unlink()
        assert client.get(resolve).json() == snapshot
        assert client.delete(uri, headers={"If-Match": '"1"'}).status_code == 204

    with TestClient(app, base_url="http://localhost") as client:
        assert client.get("/api/v1/presets").json()["total"] == 15
        assert client.get(uri).status_code == 404
        assert client.get(resolve).json() == snapshot


def test_starter_presets_do_not_change_existing_database(preset_app):
    app, _ = preset_app
    with TestClient(app, base_url="http://localhost") as client:
        created = client.post("/api/v1/presets", json=preset_payload()).json()

    repository = app.state.settings.repository_root
    manifest = Path(__file__).parents[2] / "starter_presets.json"
    shutil.copyfile(manifest, repository / "tools/performance_hub/starter_presets.json")
    with TestClient(app, base_url="http://localhost") as client:
        assert client.get("/api/v1/presets").json()["items"] == [created]
