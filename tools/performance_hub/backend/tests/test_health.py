from pathlib import Path

from fastapi.testclient import TestClient

from performance_hub.config import Settings
from performance_hub.main import create_app


def test_health_returns_ok(tmp_path: Path) -> None:
    settings = Settings(
        _env_file=None,
        repository_root=tmp_path,
        data_root=tmp_path / "data",
    )

    app = create_app(settings)

    with TestClient(app) as client:
        response = client.get("/health")

    assert response.status_code == 200
    assert response.json() == {"status": "ok"}


def test_health_is_in_openapi(tmp_path: Path) -> None:
    settings = Settings(
        _env_file=None,
        repository_root=tmp_path,
        data_root=tmp_path / "data",
    )

    app = create_app(settings)

    with TestClient(app) as client:
        response = client.get("/openapi.json")

    assert response.status_code == 200
    assert "get" in response.json()["paths"]["/health"]
