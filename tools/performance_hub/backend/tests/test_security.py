import asyncio
import json

import pytest
from fastapi.testclient import TestClient
from starlette.types import Message, Receive, Scope, Send

from performance_hub.api.security import LocalSecurityMiddleware
from performance_hub.config import Settings


@pytest.mark.parametrize(
    ("headers", "status", "code"),
    [
        ({"host": "untrusted.example"}, 400, "invalid_host"),
        ({"origin": "http://untrusted.example"}, 403, "invalid_origin"),
        ({"origin": "null"}, 403, "invalid_origin"),
        ({"content-length": "999"}, 413, "body_too_large"),
        ({"content-length": "-1"}, 400, "invalid_length"),
    ],
)
def test_rejected_requests(client: TestClient, headers: dict, status: int, code: str) -> None:
    response = client.get("/health", headers=headers)
    assert response.status_code == status
    assert response.json()["error"]["code"] == code


def test_allowed_origin_and_preflight(client: TestClient) -> None:
    origin = "http://localhost:5173"
    response = client.get("/health", headers={"origin": origin})
    assert response.headers["access-control-allow-origin"] == origin
    response = client.options(
        "/api/v1/jobs",
        headers={
            "origin": origin,
            "access-control-request-method": "POST",
            "access-control-request-headers": "content-type",
        },
    )
    assert response.status_code == 204
    assert response.headers["access-control-allow-origin"] == origin
    response = client.options(
        "/api/v1/jobs", headers={"origin": origin, "access-control-request-method": "DELETE"}
    )
    assert response.status_code == 403
    assert response.json()["error"]["code"] == "invalid_preflight"


@pytest.mark.parametrize("method", ["POST", "OPTIONS"])
def test_chunked_request_cannot_bypass_size_limit(settings: Settings, method: str) -> None:
    async def scenario() -> None:
        messages = iter(
            [
                {"type": "http.request", "body": b"a" * 200, "more_body": True},
                {"type": "http.request", "body": b"b" * 100, "more_body": False},
            ]
        )
        sent = []

        async def receive():
            return next(messages)

        async def send(message):
            sent.append(message)

        async def downstream(scope, receive, send):
            pytest.fail("Oversized body reached application")

        middleware = LocalSecurityMiddleware(downstream, settings)
        headers = [(b"host", b"localhost")]
        if method == "OPTIONS":
            headers.extend(
                [
                    (b"origin", b"http://localhost:5173"),
                    (b"access-control-request-method", b"POST"),
                ]
            )
        await middleware(
            {
                "type": "http",
                "scheme": "http",
                "method": method,
                "headers": headers,
            },
            receive,
            send,
        )
        assert sent[0]["status"] == 413
        assert json.loads(sent[1]["body"])["error"]["code"] == "body_too_large"

    asyncio.run(scenario())


def test_unknown_route_returns_typed_error(client: TestClient) -> None:
    response = client.get("/missing")
    assert response.status_code == 404
    assert response.json()["error"]["code"] == "http_404"


def test_body_deadline_and_request_slot_release(settings: Settings) -> None:
    async def scenario() -> None:
        configured = settings.model_copy(
            update={"request_body_timeout_seconds": 0.02, "max_active_requests": 1}
        )
        scope: Scope = {
            "type": "http",
            "method": "POST",
            "scheme": "http",
            "headers": [(b"host", b"localhost")],
        }
        receiving = asyncio.Event()
        pending = asyncio.Event()
        first_messages: list[Message] = []
        rejected: list[Message] = []
        completed: list[Message] = []

        async def stalled_receive() -> Message:
            receiving.set()
            await pending.wait()
            return {"type": "http.disconnect"}

        async def empty_receive() -> Message:
            return {"type": "http.request", "body": b"", "more_body": False}

        async def first_send(message: Message) -> None:
            first_messages.append(message)

        async def rejected_send(message: Message) -> None:
            rejected.append(message)

        async def completed_send(message: Message) -> None:
            completed.append(message)

        async def downstream(scope: Scope, receive: Receive, send: Send) -> None:
            await receive()
            await send({"type": "http.response.start", "status": 204, "headers": []})
            await send({"type": "http.response.body", "body": b""})

        middleware = LocalSecurityMiddleware(downstream, configured)
        first = asyncio.create_task(middleware(scope, stalled_receive, first_send))
        await asyncio.wait_for(receiving.wait(), timeout=1)
        await middleware(scope, empty_receive, rejected_send)
        assert rejected[0]["status"] == 503
        assert json.loads(rejected[1]["body"])["error"]["code"] == "server_busy"
        await asyncio.wait_for(first, timeout=1)
        assert first_messages[0]["status"] == 408
        assert json.loads(first_messages[1]["body"])["error"]["code"] == "request_timeout"
        await middleware(scope, empty_receive, completed_send)
        assert completed[0]["status"] == 204

    asyncio.run(scenario())
