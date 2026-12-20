import asyncio
import json
from datetime import UTC, datetime, timedelta, timezone
from pathlib import Path
from uuid import uuid4

import pytest
from fastapi import FastAPI
from fastapi.testclient import TestClient
from starlette.requests import ClientDisconnect
from starlette.types import Message, Scope

from performance_hub.api.contracts import Job
from performance_hub.api.dependencies import get_jobs
from performance_hub.api.routes.jobs import EventResponse, event_stream
from performance_hub.application.jobs import (
    JobKindFilter,
    JobRecord,
    JobSort,
    JobsService,
    JobsSnapshot,
)

FIXTURES = Path(__file__).parents[1] / "contracts" / "fixtures.json"


def test_catalog_unavailable(client: TestClient) -> None:
    response = client.get("/api/v1/catalog?build_profile=benchmark")
    assert response.status_code == 503
    assert response.json()["error"]["code"] == "catalog_unavailable"


def test_stub_list_and_pagination(client: TestClient) -> None:
    response = client.get("/api/v1/jobs")
    assert response.status_code == 200
    assert response.json() == json.loads(FIXTURES.read_text())["jobs_unavailable"]
    page = client.get("/api/v1/jobs?offset=5&limit=2&sort=created_at").json()
    assert page["offset"] == 5
    assert page["limit"] == 2


@pytest.mark.parametrize("query", ["limit=0", "limit=101", "offset=-1", "sort=unknown"])
def test_invalid_pagination(client: TestClient, query: str) -> None:
    response = client.get(f"/api/v1/jobs?{query}")
    assert response.status_code == 422
    assert response.json()["error"]["code"] == "validation_error"


def test_runner_unavailable(client: TestClient) -> None:
    job_id = str(uuid4())
    requests = [
        client.get(f"/api/v1/jobs/{job_id}"),
        client.post(f"/api/v1/jobs/{job_id}/cancel"),
        client.post("/api/v1/jobs", json={"preset_id": job_id, "revision": 1}),
    ]
    for response in requests:
        assert response.status_code == 503
        assert response.json() == json.loads(FIXTURES.read_text())["runner_unavailable"]


def test_job_input_rejects_paths_and_commands(client: TestClient) -> None:
    for field in ("path", "command", "args"):
        response = client.post(
            "/api/v1/jobs", json={"preset_id": str(uuid4()), "revision": 1, field: "../outside"}
        )
        assert response.status_code == 422


def test_completed_job_contract() -> None:
    fixture = json.loads(FIXTURES.read_text())["job_completed"]
    assert Job.model_validate(fixture).model_dump(mode="json") == fixture
    assert fixture["preset_id"] is not None
    assert fixture["revision"] == 3
    assert fixture["failure"] is None


def test_job_timestamps_are_utc() -> None:
    job = Job(
        id=uuid4(),
        status="queued",
        created_at=datetime(2026, 1, 1, 12, tzinfo=timezone(timedelta(hours=2))),
    )
    assert job.created_at == datetime(2026, 1, 1, 10, tzinfo=UTC)


def test_reconnect_refresh_and_heartbeat() -> None:
    async def scenario() -> None:
        jobs = JobsService(heartbeat_seconds=0.01, max_clients=1)
        for _ in range(2):
            assert jobs.reserve()
            assert not jobs.reserve()
            stream = event_stream(jobs)
            refresh = await anext(stream)
            payload = json.loads(refresh.split("data: ", 1)[1])
            assert payload["type"] == "refresh"
            assert payload["available"] is False
            assert datetime.fromisoformat(payload["timestamp"]).utcoffset() == timedelta(0)
            assert await asyncio.wait_for(anext(stream), 1) == ": heartbeat\n\n"
            await stream.aclose()
            jobs.release()
        jobs.close()
        assert jobs.active_clients == 0
        assert not jobs.reserve()

    asyncio.run(scenario())


def test_sse_disconnect_releases_slot() -> None:
    async def scenario() -> None:
        jobs = JobsService(heartbeat_seconds=0.01, max_clients=1)
        assert jobs.reserve()

        async def receive():
            return {"type": "http.disconnect"}

        async def send(message):
            if message["type"] == "http.response.body":
                raise OSError("disconnected")

        response = EventResponse(jobs)
        with pytest.raises(ClientDisconnect):
            await response({"type": "http", "asgi": {"spec_version": "2.4"}}, receive, send)
        assert jobs.active_clients == 0
        assert jobs.reserve()
        jobs.release()

    asyncio.run(scenario())


def test_asgi_reconnect_refreshes_snapshot(app: FastAPI) -> None:
    async def connect(reconnect: bool) -> None:
        disconnect = asyncio.Event()
        messages: list[Message] = []
        first_request = True

        async def receive() -> Message:
            nonlocal first_request
            if first_request:
                first_request = False
                return {"type": "http.request", "body": b"", "more_body": False}
            await disconnect.wait()
            return {"type": "http.disconnect"}

        async def send(message: Message) -> None:
            messages.append(message)
            if message.get("body") == b": heartbeat\n\n":
                disconnect.set()

        headers = [(b"host", b"localhost")]
        if reconnect:
            headers.append((b"last-event-id", b"old-session:3"))
        scope: Scope = {
            "type": "http",
            "asgi": {"spec_version": "2.3"},
            "http_version": "1.1",
            "method": "GET",
            "scheme": "http",
            "path": "/api/v1/jobs/events",
            "raw_path": b"/api/v1/jobs/events",
            "root_path": "",
            "query_string": b"",
            "headers": headers,
            "client": ("127.0.0.1", 1234),
            "server": ("localhost", 8000),
        }
        await asyncio.wait_for(app(scope, receive, send), 2)
        assert messages[0]["status"] == 200
        body = b"".join(message.get("body", b"") for message in messages)
        assert b"event: refresh" in body
        assert b'"available":false' in body
        assert b": heartbeat\n\n" in body
        assert app.state.jobs.active_clients == 0

    async def scenario() -> None:
        async with app.router.lifespan_context(app):
            await connect(False)
            await connect(True)

    asyncio.run(scenario())


def test_jobs_route_uses_injected_service(app: FastAPI) -> None:
    record = JobRecord(
        id=uuid4(),
        status="completed",
        created_at=datetime.now(UTC),
        preset_id=uuid4(),
        revision=3,
    )

    class FakeJobs(JobsService):
        available = True

        async def list_jobs(
            self, offset: int, limit: int, sort: JobSort, kind: JobKindFilter = "measurement"
        ) -> JobsSnapshot:
            assert kind == "measurement"
            assert (offset, limit, sort) == (3, 5, "created_at")
            return JobsSnapshot(items=(record,), total=4)

    app.dependency_overrides[get_jobs] = lambda: FakeJobs(0.01, 1)
    with TestClient(app, base_url="http://localhost") as client:
        response = client.get("/api/v1/jobs?offset=3&limit=5&sort=created_at")
    assert response.status_code == 200
    assert response.json()["available"] is True
    assert response.json()["items"][0]["id"] == str(record.id)
    assert response.json()["items"][0]["preset_id"] == str(record.preset_id)
    assert response.json()["items"][0]["revision"] == 3
    assert response.json()["items"][0]["failure"] is None
    assert response.json()["total"] == 4



def test_failed_job_has_structured_safe_failure() -> None:
    fixture = json.loads(FIXTURES.read_text())["job_failed"]
    job = Job.model_validate(fixture)
    assert job.failure is not None
    assert job.failure.step == "build"
    assert job.failure.message == "Benchmark build failed"
    assert job.preset_id is not None
    assert job.revision == 3


def test_build_job_has_no_preset_identity() -> None:
    job = Job(
        id=uuid4(),
        status="completed",
        created_at=datetime.now(UTC),
        kind="build",
        build_profile="benchmark",
    )
    assert job.preset_id is None
    assert job.revision is None
    assert job.failure is None
