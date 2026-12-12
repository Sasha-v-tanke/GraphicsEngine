import asyncio
import json
import os
from datetime import UTC, datetime
from pathlib import Path
from uuid import UUID, uuid4

import pytest
from fastapi import FastAPI
from fastapi.testclient import TestClient
from starlette.requests import ClientDisconnect

from performance_hub.api.contracts import JobLog, JobLogEnd, JobLogReset, TerminalJobStatus
from performance_hub.api.dependencies import get_jobs
from performance_hub.api.errors import ApiError
from performance_hub.api.job_logs import CHUNK_BYTES, JobLogTail
from performance_hub.api.routes import jobs as jobs_route
from performance_hub.application.jobs import JobRecord, JobsService

FIXTURES = Path(__file__).parents[1] / "contracts" / "fixtures.json"


def _directory(root: Path, job_id: UUID) -> Path:
    directory = root / "jobs" / str(job_id)
    directory.mkdir(parents=True)
    return directory


def test_partial_utf8_and_long_unsafe_lines(tmp_path: Path) -> None:
    job_id = uuid4()
    path = _directory(tmp_path, job_id) / "configure.stderr.log"
    path.write_bytes(b"first\ncaf\xc3")
    tail = JobLogTail(tmp_path, job_id)
    events, more = tail.read(False)
    assert more
    assert events[0].text == "first\n"
    assert tail.read(False) == ([], False)

    with path.open("ab") as log:
        log.write(b"\xa9\n" + b"X" * CHUNK_BYTES + b"password=hidden\n" + b"final \xff")
    events, more = tail.read(False)
    assert more and events[0].text == "café\n"
    assert (events[0].offset, events[0].next_offset) == (6, 12)
    discarded = []
    while more:
        events, more = tail.read(False)
        discarded.extend(events)
    assert len(discarded) == 2
    assert {event.text for event in discarded} == {"[line omitted]\n"}
    events, more = tail.read(True)
    assert not more and events[0].text == "final �"
    assert events[0].next_offset == path.stat().st_size
    assert events[0].offset == discarded[-1].next_offset
    assert tail.skipped


def test_source_reset_and_fixed_names(tmp_path: Path) -> None:
    job_id = uuid4()
    directory = _directory(tmp_path, job_id)
    path = directory / "build.stdout.log"
    path.write_bytes(b"original\n")
    (directory / "catalog.stdout.log").write_bytes(b"catalog-canary\n")
    (directory / "selection.stderr.log").write_bytes(b"selection-canary\n")
    (directory / "report.json").write_bytes(b"report-canary\n")
    tail = JobLogTail(tmp_path, job_id)
    events, more = tail.read(False)
    assert not more and len(events) == 1
    assert (events[0].source, events[0].stream, events[0].text) == (
        "build",
        "stdout",
        "original\n",
    )
    path.write_bytes(b"new\n")
    events, more = tail.read(False)
    assert not more
    assert events[0].reason == "source_reset"
    assert events[0].offset == 0
    assert events[1].text == "new\n"


def test_filters_multiline_osc_across_polls(tmp_path: Path) -> None:
    job_id = uuid4()
    path = _directory(tmp_path, job_id) / "benchmark.stdout.log"
    path.write_bytes(b"line \x1b]8;\n")
    tail = JobLogTail(tmp_path, job_id)
    events, _ = tail.read(False)
    assert events[0].text == "[redacted]\n"
    with path.open("ab") as log:
        log.write(b"osc continuation\nosc terminator\x1b\\\nvisible\n")
    events, _ = tail.read(False)
    assert events[0].text == "[redacted]\n[redacted]\nvisible\n"
    assert events[0].next_offset == path.stat().st_size


def test_filters_private_key_block(tmp_path: Path) -> None:
    job_id = uuid4()
    path = _directory(tmp_path, job_id) / "benchmark.stdout.log"
    path.write_bytes(b"-----BEGIN OPENSSH PRIVATE KEY-----\n")
    tail = JobLogTail(tmp_path, job_id)
    assert tail.read(False)[0][0].text == "[redacted]\n"
    with path.open("ab") as log:
        log.write(b"private-key-material\n-----END OPENSSH PRIVATE KEY-----\nvisible\n")
    events, _ = tail.read(False)
    assert events[0].text == "[redacted]\n[redacted]\nvisible\n"


@pytest.mark.parametrize("kind", ["file", "job_directory", "jobs_directory", "fifo", "hardlink"])
def test_unsafe_sources_produce_skip_without_reading(tmp_path: Path, kind: str) -> None:
    job_id = uuid4()
    directory = _directory(tmp_path, job_id)
    outside = tmp_path / "outside"
    outside.mkdir()
    log_name = "benchmark.stdout.log"
    secret = outside / log_name
    secret.write_text("sentinel\n")
    target = directory / log_name
    if kind == "file":
        target.symlink_to(secret)
    elif kind == "job_directory":
        directory.rmdir()
        directory.symlink_to(outside, target_is_directory=True)
    elif kind == "jobs_directory":
        directory.rmdir()
        directory.parent.rmdir()
        directory.parent.symlink_to(outside, target_is_directory=True)
    elif kind == "hardlink":
        os.link(secret, target)
    else:
        os.mkfifo(target)
    tail = JobLogTail(tmp_path, job_id)
    events, more = tail.read(True)
    assert events and all(isinstance(event, JobLogReset) for event in events)
    assert not more and tail.skipped


class _FinishedJobs(JobsService):
    available = True

    def __init__(self, root: Path, job_id: UUID, status: TerminalJobStatus) -> None:
        super().__init__(0.01, 1)
        self.root = root
        self.record = JobRecord(job_id, status, datetime.now(UTC))

    async def log_root(self, job_id: UUID) -> Path:
        await self.get_job(job_id)
        return self.root

    async def get_job(self, job_id: UUID) -> JobRecord:
        if job_id != self.record.id:
            raise ApiError(404, "job_not_found", "Job does not exist")
        return self.record


@pytest.mark.parametrize(
    "status", ["completed", "failed", "cancelled", "interrupted", "unsupported"]
)
def test_terminal_states_drain_before_log_end(
    app: FastAPI, tmp_path: Path, status: TerminalJobStatus
) -> None:
    job_id = uuid4()
    jobs = _FinishedJobs(tmp_path, job_id, status)
    app.dependency_overrides[get_jobs] = lambda: jobs
    path = _directory(tmp_path, job_id) / "build.stderr.log"
    path.write_text("final unterminated fragment")
    with TestClient(app, base_url="http://localhost") as client:
        response = client.get(f"/api/v1/jobs/events?job_id={job_id}")
        assert response.status_code == 200
        frames = [
            json.loads(line[6:]) for line in response.text.splitlines() if line.startswith("data: ")
        ]
        assert [frame["type"] for frame in frames] == ["refresh", "log_reset", "log", "log_end"]
        assert frames[2]["text"] == "final unterminated fragment"
        assert frames[3] == {
            "type": "log_end",
            "job_id": str(job_id),
            "status": status,
            "skipped": False,
        }
        assert jobs.active_clients == 0
        assert client.get(f"/api/v1/jobs/events?job_id={uuid4()}").json()["error"]["code"] == (
            "job_not_found"
        )
        assert client.get("/api/v1/jobs/events?job_id=../jobs").status_code == 422


def test_unavailable_runner_and_log_contract(client: TestClient) -> None:
    response = client.get(f"/api/v1/jobs/events?job_id={uuid4()}")
    assert response.status_code == 503
    assert response.json()["error"]["code"] == "runner_unavailable"
    spec = client.get("/openapi.json").json()["paths"]["/api/v1/jobs/events"]["get"]
    assert spec["parameters"][0]["name"] == "job_id"
    assert not spec["parameters"][0]["required"]
    schemas = spec["responses"]["200"]["content"]["text/event-stream"]
    assert set(schemas["x-refresh-event-schema"]["properties"]) == {
        "type",
        "timestamp",
        "available",
    }
    fixtures = json.loads(FIXTURES.read_bytes())
    for name, model in (("log_reset", JobLogReset), ("log", JobLog), ("log_end", JobLogEnd)):
        schema = schemas["x-log-event-schemas"][name]
        assert schema["properties"]["type"]["const"] == name
        assert set(schema["properties"]) == set(model.model_fields)
        assert (
            model.model_validate(fixtures[name]).model_dump(mode="json", exclude_none=True)
            == (fixtures[name])
        )
    assert JobLogReset.model_validate(fixtures["log_window_exceeded"]).offset == 65536


def test_send_deadline_releases_reserved_slot(monkeypatch: pytest.MonkeyPatch) -> None:
    monkeypatch.setattr(jobs_route, "SEND_SECONDS", 0.02)

    async def scenario() -> None:
        jobs = JobsService(15, 1)
        assert jobs.reserve()

        async def send(message):
            if message["type"] == "http.response.body":
                await asyncio.Event().wait()

        async def receive():
            await asyncio.Event().wait()

        with pytest.raises(ClientDisconnect):
            await jobs_route.EventResponse(jobs)(
                {"type": "http", "asgi": {"spec_version": "2.4"}}, receive, send
            )
        assert jobs.active_clients == 0

    asyncio.run(scenario())
