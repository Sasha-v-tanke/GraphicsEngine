import json
import shutil
import sqlite3
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path
from uuid import UUID

import pytest
from fastapi.testclient import TestClient

from performance_hub.api.errors import ApiError
from performance_hub.application.presets import PresetInput
from performance_hub.config import Settings
from performance_hub.main import create_app


@pytest.fixture
def preset_client(settings: Settings, tmp_path: Path):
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


def test_unsupported_schema_rejects_startup(preset_client):
    client, _ = preset_client
    path = client.app.state.presets._database
    with sqlite3.connect(path) as db:
        db.execute("UPDATE preset_schema SET version=999")
    with pytest.raises(RuntimeError, match="Unsupported preset database schema"):
        with TestClient(client.app, base_url="http://localhost"):
            pass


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
