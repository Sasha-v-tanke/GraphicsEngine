import json
from pathlib import Path

from fastapi.testclient import TestClient

FIXTURES = Path(__file__).parents[1] / "contracts" / "fixtures.json"


def test_health_reports_missing_storage(client: TestClient) -> None:
    response = client.get("/health")
    assert response.status_code == 200
    assert response.json() == json.loads(FIXTURES.read_text())["health_degraded"]


def test_openapi_contract(client: TestClient) -> None:
    response = client.get("/openapi.json")
    assert response.status_code == 200
    schema = response.json()
    paths = schema["paths"]
    assert "get" in paths["/health"]
    assert "get" in paths["/api/v1/jobs"]
    assert "post" in paths["/api/v1/jobs"]
    assert "get" in paths["/api/v1/jobs/{job_id}"]
    assert "post" in paths["/api/v1/jobs/{job_id}/cancel"]
    assert "text/event-stream" in paths["/api/v1/jobs/events"]["get"]["responses"]["200"]["content"]
    assert (
        paths["/api/v1/jobs"]["post"]["responses"]["422"]["content"]["application/json"]["schema"]
        == {"$ref": "#/components/schemas/ErrorResponse"}
    )
