from fastapi.testclient import TestClient

from performance_hub.config import Settings
from performance_hub.main import create_app


def test_built_frontend_serves_assets_and_direct_routes(settings: Settings) -> None:
    dist = settings.repository_root / "tools" / "performance_hub" / "frontend" / "dist"
    (dist / "assets").mkdir(parents=True)
    (dist / "index.html").write_text('<script src="/assets/app.js"></script>')
    (dist / "assets" / "app.js").write_text("const app = true;")

    with TestClient(create_app(settings), base_url="http://localhost") as client:
        for path in (
            "/",
            "/status",
            "/benchmarks",
            "/run-presets",
            "/runs",
            "/compare",
            "/metrics",
            "/dashboards",
            "/profiler",
        ):
            response = client.get(path)
            assert response.status_code == 200
            assert "/assets/app.js" in response.text
        assert client.get("/assets/app.js").text == "const app = true;"
        assert client.get("/api/v1/jobs").headers["content-type"].startswith("application/json")
        assert client.get("/unknown").status_code == 404
        assert client.get("/assets/../index.html").status_code == 404


def test_backend_without_frontend_keeps_api_available(settings: Settings) -> None:
    with TestClient(create_app(settings), base_url="http://localhost") as client:
        assert client.get("/health").status_code == 200
        assert client.get("/runs").status_code == 404
