import asyncio
import errno
import fcntl
import hashlib
import json
import os
import shutil
import signal
import socket
import sqlite3
import subprocess
import sys
import threading
import time
from contextlib import closing, contextmanager
from http.client import HTTPConnection, HTTPResponse
from pathlib import Path
from types import SimpleNamespace
from unittest.mock import Mock
from uuid import UUID

import pytest
from fastapi.testclient import TestClient

from performance_hub.api.errors import ApiError
from performance_hub.api.job_logs import CHUNK_BYTES, FRAME_BYTES, TAIL_BYTES
from performance_hub.api.routes.jobs import event_stream
from performance_hub.application import job_process
from performance_hub.application.import_service import JobImport, finalize_job_run
from performance_hub.application.presets import PresetInput, PresetsService
from performance_hub.config import Settings
from performance_hub.main import create_app
from performance_hub.server import create_server

pytestmark = pytest.mark.skipif(
    not job_process.supported(), reason="Runner needs POSIX process supervision"
)


@pytest.mark.parametrize(
    ("platform", "exited", "ignored"),
    [("darwin", True, True), ("darwin", False, False), ("linux", True, False)],
)
def test_process_group_permission_error_requires_an_exited_darwin_leader(
    monkeypatch: pytest.MonkeyPatch, platform: str, exited: bool, ignored: bool
) -> None:
    pid = 1234
    error = PermissionError(errno.EPERM, "Operation not permitted")
    killpg = Mock(side_effect=error)
    waitid = Mock(return_value=object() if exited else None)
    monkeypatch.setattr(job_process, "sys", SimpleNamespace(platform=platform))
    monkeypatch.setattr(job_process.os, "killpg", killpg)
    monkeypatch.setattr(job_process.os, "waitid", waitid)

    if ignored:
        job_process._signal_group(pid, signal.SIGKILL)
    else:
        with pytest.raises(PermissionError) as raised:
            job_process._signal_group(pid, signal.SIGKILL)
        assert raised.value is error

    killpg.assert_called_once_with(pid, signal.SIGKILL)
    if platform == "darwin":
        waitid.assert_called_once_with(os.P_PID, pid, os.WEXITED | os.WNOHANG | os.WNOWAIT)
    else:
        waitid.assert_not_called()


REPOSITORY = Path(__file__).resolve().parents[4]
CASES = ["BM_Case[1]", "BM_Case[2]"]
FAKE = """
import json, pathlib, re, subprocess, sys, time
root = pathlib.Path.cwd()
options = dict(arg.split("=", 1) for arg in sys.argv[1:] if "=" in arg)
names = ["BM_Case[1]", "BM_Case[2]", "BM_Case[10]"]
selected = [name for name in names if re.search(options.get("--benchmark_filter", ".*"), name)]
if "--benchmark_list_tests" in sys.argv:
    print("\\n".join(selected))
    raise SystemExit(0)
if (root / "slow").exists():
    child = subprocess.Popen([sys.executable, "-c",
        "import signal,time; signal.signal(signal.SIGTERM, signal.SIG_IGN); time.sleep(60)"])
    (root / "benchmark-started").write_text(str(child.pid))
    time.sleep(60)
if (root / "exit").exists():
    raise SystemExit(7)
if (root / "extra").exists():
    selected.append(names[-1])
print("measurement stdout", flush=True)
print("measurement stderr", file=sys.stderr, flush=True)
job = options["--benchmark_context"].split("=", 1)[1]
pathlib.Path(options["--benchmark_out"]).write_text(json.dumps({
    "context": {"performance_hub_job_id": job},
    "benchmarks": [
        {"name": name, "cpu_time": 2, "real_time": 3, "time_unit": "ns", "iterations": 1}
        for name in selected
    ],
}))
"""


def _script(path: Path, content: str) -> None:
    path.write_text(f"#!{sys.executable}\n{content}", encoding="utf-8")
    path.chmod(0o700)


@pytest.fixture
def runner_settings(tmp_path: Path) -> Settings:
    repository = tmp_path / "repository"
    catalog = repository / "tools/performance_hub/benchmark_catalog.py"
    catalog.parent.mkdir(parents=True)
    shutil.copyfile(REPOSITORY / "tools/performance_hub/benchmark_catalog.py", catalog)
    build = repository / "build"
    build.mkdir()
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
        ),
        encoding="utf-8",
    )
    _script(build / "GraphicsEngineBenchmarks", FAKE)
    native = tmp_path / "native-import"
    _script(
        native,
        "import pathlib,sqlite3,sys,uuid\n"
        "fields=sys.stdin.buffer.read().split(b'\\0')\n"
        "def connect(root):\n"
        "    db=sqlite3.connect(root / 'performance-hub.sqlite3')\n"
        "    db.execute('CREATE TABLE IF NOT EXISTS runs("
        "run_id TEXT PRIMARY KEY,job_id TEXT,canonical_job_id TEXT,run_config_json TEXT,"
        "status TEXT,source TEXT,failure_reason TEXT)')\n"
        "    return db\n"
        "if sys.argv[1] == '--open-v2':\n"
        "    root=pathlib.Path(sys.argv[2])\n"
        "    with connect(root): pass\n"
        "elif sys.argv[1] == '--reconcile-v2':\n"
        "    root=pathlib.Path(sys.argv[2])\n"
        "    with connect(root) as db: db.execute('UPDATE runs SET canonical_job_id=? "
        "WHERE run_id=? AND job_id=?',(sys.argv[3],sys.argv[4],sys.argv[3]))\n"
        "elif sys.argv[1] == '--finalize-existing-v2':\n"
        "    root=pathlib.Path(sys.argv[2])\n"
        "    with connect(root) as db: db.execute('UPDATE runs SET status=?,failure_reason=? "
        "WHERE run_id=? AND job_id=?',(sys.argv[5],sys.argv[6],sys.argv[4],sys.argv[3]))\n"
        "    with connect(root) as db: row=db.execute('SELECT status,failure_reason "
        "FROM runs WHERE run_id=?',(sys.argv[4],)).fetchone()\n"
        "    print(sys.argv[4]+'\\n'+row[0]+'\\n'+(row[1] or ''))\n"
        "elif sys.argv[1] == '--terminal-v2':\n"
        "    root=pathlib.Path(sys.argv[2]); job_id=sys.argv[3]; run_id=sys.argv[4]\n"
        "    status=sys.argv[5]; reason=sys.argv[8]; source='runner'\n"
        "    with connect(root) as db: db.execute('INSERT OR IGNORE INTO runs "
        "VALUES(?,?,?,?,?,?,?)',(run_id,job_id,job_id,fields[1].decode(),status,source,reason))\n"
        "    print(run_id+'\\n'+status+'\\n'+(reason or ''))\n"
        "else:\n"
        "    root=pathlib.Path(sys.argv[1]); config=fields[1].decode(); "
        "job_id=fields[2].decode(); run_id=sys.argv[3] if len(sys.argv)>3 else str(uuid.uuid4())\n"
        "    if (root / 'fail-import').exists(): sys.exit(2)\n"
        "    with connect(root) as db: db.execute('INSERT OR IGNORE INTO runs "
        "VALUES(?,?,?,?,?,?,?)',(run_id,job_id,job_id,config,'completed','import',None))\n"
        "    print(run_id)\n",
    )
    return Settings(
        repository_root=repository,
        data_root=tmp_path / "data",
        native_import=native,
        heartbeat_seconds=0.05,
        job_timeout_seconds=8,
    )


def _preset(
    settings: Settings, cases: list[str] = CASES, *, build: bool = False
) -> tuple[UUID, int]:
    settings.data_root.mkdir(exist_ok=True)
    presets = PresetsService(settings.data_root, settings.repository_root)
    presets.start()
    preset = presets.create(
        PresetInput(name="Tests", cases=cases, build_profile="benchmark", build_if_needed=build)
    )
    return preset.preset_id, preset.revision


def _create(client: TestClient, preset_id: UUID, revision: int) -> str:
    response = client.post("/api/v1/jobs", json={"preset_id": str(preset_id), "revision": revision})
    assert response.status_code == 202
    assert response.json()["status"] == "queued"
    assert response.json()["run_id"] is None
    return response.json()["id"]


def _wait(predicate, *, timeout: float = 10):
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        result = predicate()
        if result:
            return result
        time.sleep(0.02)
    pytest.fail("Timed out waiting for runner")


def _status(client: TestClient, job_id: str) -> str:
    return client.get(f"/api/v1/jobs/{job_id}").json()["status"]


def _stored(settings: Settings, job_id: str) -> sqlite3.Row:
    with closing(sqlite3.connect(settings.data_root / "jobs.sqlite3")) as db:
        db.row_factory = sqlite3.Row
        return db.execute("SELECT * FROM jobs WHERE id=?", (job_id,)).fetchone()


def _running_process(pid: int) -> bool:
    try:
        if sys.platform == "linux":
            # A zombie has exited and can no longer run, even if PID 1 has not reaped it.
            return Path(f"/proc/{pid}/stat").read_text().rsplit(")", 1)[1].split()[0] != "Z"
        os.kill(pid, 0)
    except (FileNotFoundError, ProcessLookupError):
        return False
    return True


def test_http_catalog_without_build(runner_settings: Settings) -> None:
    settings = runner_settings
    with TestClient(create_app(settings), base_url="http://localhost") as client:
        endpoint = "/api/v1/catalog?build_profile=benchmark"
        response = client.get(endpoint)
        assert response.status_code == 200
        catalog = response.json()
        assert catalog["status"] == "ready"
        assert {case["name"] for case in catalog["cases"]} == {*CASES, "BM_Case[10]"}
        assert catalog["binary_fingerprint"]
        (settings.repository_root / "build/GraphicsEngineBenchmarks").unlink()
        profiles = client.get("/api/v1/build-profiles")
        assert profiles.status_code == 200
        assert any(
            item["id"] == "benchmark" and item["supported"] for item in profiles.json()["items"]
        )
        missing = client.get(endpoint).json()
        assert missing["status"] == "not_built"
        assert missing["cases"] == []
        assert missing["binary_fingerprint"] is None
        assert client.get("/api/v1/catalog?build_profile=unknown").json()["status"] == "unsupported"
        assert client.get("/api/v1/jobs").json()["total"] == 0


def test_catalog_validation_shares_admission_with_running_job(runner_settings: Settings) -> None:
    settings = runner_settings
    preset_id, revision = _preset(settings)
    (settings.repository_root / "slow").touch()
    with TestClient(create_app(settings), base_url="http://localhost") as client:
        job_id = _create(client, preset_id, revision)
        _wait((settings.repository_root / "benchmark-started").is_file)
        payload = PresetInput(name="Concurrent", cases=CASES, build_profile="benchmark").model_dump(
            mode="json"
        )
        assert client.get(f"/api/v1/presets/{preset_id}").status_code == 200
        busy_responses = [
            client.get("/api/v1/catalog?build_profile=benchmark"),
            client.get("/api/v1/build-profiles"),
            client.post("/api/v1/presets/validate", json=payload),
            client.post("/api/v1/presets", json=payload),
            client.put(f"/api/v1/presets/{preset_id}", json=payload, headers={"If-Match": '"1"'}),
            client.post(f"/api/v1/presets/{preset_id}/clone"),
        ]
        assert all(response.status_code == 409 for response in busy_responses)
        assert all(response.json()["error"]["code"] == "runner_busy" for response in busy_responses)
        assert client.post(f"/api/v1/jobs/{job_id}/cancel").status_code == 200
        _wait(lambda: _status(client, job_id) == "cancelled")
        accepted = client.post(
            "/api/v1/presets",
            json=PresetInput(
                name="After execution", cases=CASES, build_profile="benchmark"
            ).model_dump(mode="json"),
        )
        assert accepted.status_code == 201


def test_catalog_admission_is_single_and_released_after_exception(
    runner_settings: Settings,
) -> None:
    settings = runner_settings

    async def scenario() -> None:
        app = create_app(settings)
        async with app.router.lifespan_context(app):
            runner = app.state.jobs
            entered = threading.Event()
            release = threading.Event()

            def blocked() -> str:
                entered.set()
                assert release.wait(timeout=5)
                raise RuntimeError("catalog probe failed")

            first = asyncio.create_task(runner.run_catalog_operation(blocked))
            assert await asyncio.to_thread(entered.wait, 5)
            with pytest.raises(ApiError) as busy:
                await runner.run_catalog_operation(lambda: "second admission")
            assert getattr(busy.value, "code", None) == "runner_busy"
            release.set()
            with pytest.raises(RuntimeError, match="catalog probe failed"):
                await first
            assert await runner.run_catalog_operation(lambda: "released") == "released"

    asyncio.run(asyncio.wait_for(scenario(), 10))


def test_exact_selection_snapshot_and_unique_artifacts(runner_settings: Settings) -> None:
    settings = runner_settings
    preset_id, revision = _preset(settings, build=True)
    presets = PresetsService(settings.data_root, settings.repository_root)
    presets.update(
        preset_id,
        revision,
        PresetInput(name="Later revision", cases=["BM_Case[10]"], build_profile="benchmark"),
    )
    with TestClient(create_app(settings), base_url="http://localhost") as client:
        first = _create(client, preset_id, revision)
        second = _create(client, preset_id, revision)
        _wait(lambda: _status(client, second) == "completed")
        assert _status(client, first) == "completed"
        assert client.get("/api/v1/jobs").json()["total"] == 2
    rows = [_stored(settings, job_id) for job_id in (first, second)]
    assert rows[0]["run_id"] != rows[1]["run_id"]
    for job_id, row in zip((first, second), rows, strict=True):
        directory = settings.data_root / "jobs" / job_id
        assert not (directory / "build.stdout.log").exists()
        result = json.loads((directory / "report.json").read_bytes())
        assert [record["name"] for record in result["benchmarks"]] == CASES
        assert result["context"]["performance_hub_job_id"] == job_id
        assert json.loads(row["snapshot"])["revision"] == revision
        assert (directory / "benchmark.stdout.log").read_text() == "measurement stdout\n"
        assert (directory / "benchmark.stderr.log").read_text() == "measurement stderr\n"
    with TestClient(create_app(settings), base_url="http://localhost") as client:
        assert _status(client, first) == "completed"
        assert _status(client, second) == "completed"
        expected = {first: rows[0]["run_id"], second: rows[1]["run_id"]}
        for job_id, run_id in expected.items():
            assert client.get(f"/api/v1/jobs/{job_id}").json()["run_id"] == run_id
        items = client.get("/api/v1/jobs").json()["items"]
        assert {item["id"]: item["run_id"] for item in items} == expected


@pytest.mark.parametrize(
    ("failure", "step"), [("extra", "execution"), ("exit", "execution"), ("fail-import", "import")]
)
def test_failures_never_complete(runner_settings: Settings, failure: str, step: str) -> None:
    settings = runner_settings
    preset_id, revision = _preset(settings)
    marker_root = settings.data_root if failure == "fail-import" else settings.repository_root
    (marker_root / failure).touch()
    with TestClient(create_app(settings), base_url="http://localhost") as client:
        job_id = _create(client, preset_id, revision)
        _wait(lambda: _status(client, job_id) == "failed")
        row = _stored(settings, job_id)
        assert row["failure_step"] == step
        assert row["failure_message"]
        assert row["run_id"] == row["run_link_id"]
        assert client.get(f"/api/v1/jobs/{job_id}").json()["run_id"] == row["run_link_id"]


def test_queued_measurement_cancel_publishes_terminal_run(runner_settings: Settings) -> None:
    settings = runner_settings
    preset_id, revision = _preset(settings)
    (settings.repository_root / "slow").touch()
    with TestClient(create_app(settings), base_url="http://localhost") as client:
        active_id = _create(client, preset_id, revision)
        _wait((settings.repository_root / "benchmark-started").is_file)
        queued_id = _create(client, preset_id, revision)
        assert _status(client, queued_id) == "queued"
        assert client.post(f"/api/v1/jobs/{queued_id}/cancel").status_code == 200
        _wait(lambda: _status(client, queued_id) == "cancelled")
        queued = _stored(settings, queued_id)
        assert queued["run_id"] == queued["run_link_id"]
        with closing(sqlite3.connect(settings.data_root / "performance-hub.sqlite3")) as db:
            native = db.execute(
                "SELECT job_id,canonical_job_id,status FROM runs WHERE run_id=?",
                (queued["run_id"],),
            ).fetchone()
        assert native == (queued_id, queued_id, "cancelled")
        assert client.post(f"/api/v1/jobs/{active_id}/cancel").status_code == 200
        _wait(lambda: _status(client, active_id) == "cancelled")


def test_completed_legacy_run_link_reconciles_only_with_exact_snapshot(
    runner_settings: Settings,
) -> None:
    settings = runner_settings
    preset_id, revision = _preset(settings)
    with TestClient(create_app(settings), base_url="http://localhost") as client:
        job_id = _create(client, preset_id, revision)
        _wait(lambda: _status(client, job_id) == "completed")
        completed = _stored(settings, job_id)
        run_id = completed["run_id"]
        assert run_id == completed["run_link_id"]
    with closing(sqlite3.connect(settings.data_root / "performance-hub.sqlite3")) as db, db:
        db.execute("UPDATE runs SET canonical_job_id=NULL WHERE run_id=?", (run_id,))
    with TestClient(create_app(settings), base_url="http://localhost") as client:
        assert _status(client, job_id) == "completed"
        assert client.get(f"/api/v1/jobs/{job_id}").json()["run_id"] == run_id
    with closing(sqlite3.connect(settings.data_root / "performance-hub.sqlite3")) as db:
        assert db.execute(
            "SELECT canonical_job_id FROM runs WHERE run_id=?", (run_id,)
        ).fetchone() == (job_id,)


def test_legacy_run_with_mismatched_snapshot_fails_startup_closed(
    runner_settings: Settings,
) -> None:
    settings = runner_settings
    preset_id, revision = _preset(settings)
    with TestClient(create_app(settings), base_url="http://localhost") as client:
        job_id = _create(client, preset_id, revision)
        _wait(lambda: _status(client, job_id) == "completed")
        run_id = _stored(settings, job_id)["run_id"]
    with closing(sqlite3.connect(settings.data_root / "performance-hub.sqlite3")) as db, db:
        db.execute(
            "UPDATE runs SET canonical_job_id=NULL,run_config_json='{}' WHERE run_id=?",
            (run_id,),
        )
    with pytest.raises(RuntimeError, match="immutable lifecycle evidence"):
        with TestClient(create_app(settings), base_url="http://localhost"):
            pass


@pytest.mark.parametrize("cancel", [True, False])
def test_cleanup_releases_worker_and_serializes_jobs(
    runner_settings: Settings, cancel: bool
) -> None:
    settings = (
        runner_settings if cancel else runner_settings.model_copy(update={"job_timeout_seconds": 2})
    )
    preset_id, revision = _preset(settings)
    root = settings.repository_root
    (root / "slow").touch()
    with TestClient(create_app(settings), base_url="http://localhost") as client:
        first = _create(client, preset_id, revision)
        _wait((root / "benchmark-started").is_file)
        child = int((root / "benchmark-started").read_text())
        second = _create(client, preset_id, revision)
        assert _status(client, first) == "running"
        assert _status(client, second) == "queued"
        (root / "slow").unlink()
        if cancel:
            assert client.post(f"/api/v1/jobs/{first}/cancel").status_code == 200
        _wait(lambda: _status(client, second) == "completed")
        assert _status(client, first) == ("cancelled" if cancel else "failed")
        assert not _running_process(child)
        if not cancel:
            assert "timed out" in _stored(settings, first)["failure_message"]


def test_service_emits_refresh_after_committed_state(runner_settings: Settings) -> None:
    settings = runner_settings
    preset_id, revision = _preset(settings)

    async def scenario() -> None:
        app = create_app(settings)
        async with app.router.lifespan_context(app):
            runner = app.state.jobs
            events = event_stream(runner)
            try:
                assert (await anext(events)).startswith("event: refresh\n")
                queued = await runner.create_job(preset_id, revision)
                assert (await asyncio.wait_for(anext(events), 2)).startswith("event: refresh\n")
                assert (await runner.get_job(queued.id)).status != "completed"
                while True:
                    event = await asyncio.wait_for(anext(events), 3)
                    if (
                        event.startswith("event: refresh\n")
                        and (await runner.get_job(queued.id)).status == "completed"
                    ):
                        break
            finally:
                await events.aclose()

    asyncio.run(asyncio.wait_for(scenario(), 10))


@contextmanager
def _backend_until_crash(
    settings: Settings, preset_id: UUID, revision: int, *, import_timeout: float | None = None
):
    program = """
import asyncio, sys
from pathlib import Path
from uuid import UUID
from performance_hub.application import import_service
from performance_hub.config import Settings
from performance_hub.main import create_app
async def main():
    if sys.argv[4]:
        import_service._IMPORT_TIMEOUT_SECONDS = float(sys.argv[4])
    settings = Settings.model_validate_json(sys.argv[1])
    app = create_app(settings)
    async with app.router.lifespan_context(app):
        record = await app.state.jobs.create_job(UUID(sys.argv[2]), int(sys.argv[3]))
        (settings.repository_root / 'job-id').write_text(str(record.id))
        await asyncio.Event().wait()
asyncio.run(main())
"""
    with subprocess.Popen(
        [
            sys.executable,
            "-c",
            program,
            settings.model_dump_json(),
            str(preset_id),
            str(revision),
            "" if import_timeout is None else str(import_timeout),
        ]
    ) as backend:
        try:
            yield backend
        finally:
            backend.kill()
            backend.wait(timeout=5)


@pytest.mark.parametrize("native_status", ["failed", "interrupted"])
def test_backend_crash_terminates_process_group_before_restart(
    runner_settings: Settings, native_status: str
) -> None:
    settings = runner_settings
    preset_id, revision = _preset(settings)
    root = settings.repository_root
    (root / "slow").touch()
    with _backend_until_crash(settings, preset_id, revision):
        _wait((root / "benchmark-started").is_file)
        child = int((root / "benchmark-started").read_text())
        job_id = (root / "job-id").read_text()
    row = _stored(settings, job_id)
    assert row["status"] == "running"
    assert settings.native_import is not None
    outcome = finalize_job_run(
        settings.data_root,
        settings.native_import,
        JobImport(
            UUID(job_id),
            json.loads(row["snapshot"]),
            UUID(row["run_link_id"]),
            row["created_at"],
            row["started_at"],
        ),
        native_status,
        "execution: simulated crash after native terminal commit",
    )
    assert outcome.status == native_status
    with TestClient(create_app(settings), base_url="http://localhost") as client:
        assert _status(client, job_id) == native_status
        row = _stored(settings, job_id)
        assert row["run_id"] == row["run_link_id"]
        with closing(sqlite3.connect(settings.data_root / "performance-hub.sqlite3")) as db:
            assert db.execute(
                "SELECT job_id,canonical_job_id,status FROM runs WHERE run_id=?",
                (row["run_id"],),
            ).fetchone() == (job_id, job_id, native_status)
        assert not _running_process(child)


def _install_crash_importer(settings: Settings, commit_before_crash: bool) -> None:
    root = settings.data_root
    if commit_before_crash:
        (root / "commit-first").touch()
    assert settings.native_import is not None
    _script(
        settings.native_import,
        r"""
import json, os, pathlib, shutil, signal, sqlite3, subprocess, sys, time, uuid
from contextlib import closing

if sys.argv[1] == "--open-v2":
    root = pathlib.Path(sys.argv[2])
    root.mkdir(parents=True, exist_ok=True)
    with closing(sqlite3.connect(root / "performance-hub.sqlite3")) as db, db:
        db.execute(
            "CREATE TABLE IF NOT EXISTS runs (run_id TEXT PRIMARY KEY, job_id TEXT, "
            "canonical_job_id TEXT, import_key TEXT, source TEXT, status TEXT, "
            "run_config_json TEXT, failure_reason TEXT)"
        )
    raise SystemExit(0)

if sys.argv[1] == "--terminal-v2":
    root = pathlib.Path(sys.argv[2])
    job_id = sys.argv[3]
    run_id = sys.argv[4]
    status = sys.argv[5]
    reason = sys.argv[8]
    fields = sys.stdin.buffer.read().split(b"\0")
    with closing(sqlite3.connect(root / "performance-hub.sqlite3")) as db, db:
        db.execute(
            "CREATE TABLE IF NOT EXISTS runs (run_id TEXT PRIMARY KEY, job_id TEXT, "
            "canonical_job_id TEXT, import_key TEXT, source TEXT, status TEXT, "
            "run_config_json TEXT, "
            "failure_reason TEXT)"
        )
        db.execute(
            "INSERT INTO runs VALUES (?, ?, ?, ?, 'runner', ?, ?, ?)",
            (run_id, job_id, job_id, job_id, status, fields[1].decode(), reason),
        )
    sys.stdout.write(run_id + "\n" + status + "\n" + reason)
    raise SystemExit(0)

root, snapshot = map(pathlib.Path, sys.argv[1:3])
reserved_run_id = sys.argv[3] if len(sys.argv) > 3 else None
fields = sys.stdin.buffer.read().split(b"\0")
metadata = fields[1].decode()
job_id = fields[2].decode()
run_id = reserved_run_id or str(uuid.uuid4())
attempts = root / "import-attempts"
first = not attempts.exists()
with attempts.open("a") as log:
    log.write(json.dumps([os.getpid(), job_id, run_id]) + "\n")

def publish():
    terminal_status = next(
        (
            status
            for status in ("failed", "interrupted", "cancelled")
            if (root / f"terminal-{status}").exists()
        ),
        "completed",
    )
    report = root / "runs" / run_id / "reports" / "google-benchmark.json"
    report.parent.mkdir(parents=True)
    shutil.copyfile(snapshot, report)
    with closing(sqlite3.connect(root / "performance-hub.sqlite3")) as db, db:
        db.execute(
            "CREATE TABLE IF NOT EXISTS runs (run_id TEXT PRIMARY KEY, job_id TEXT, "
            "canonical_job_id TEXT, import_key TEXT, source TEXT, status TEXT, "
            "run_config_json TEXT, failure_reason TEXT)"
        )
        db.execute(
            "INSERT INTO runs VALUES (?, ?, ?, ?, 'import', ?, ?, NULL)",
            (run_id, job_id, job_id, job_id, terminal_status, metadata),
        )

hang = first and (root / "hang-first").exists()
commit_first = first and (root / "commit-first").exists()
if commit_first:
    publish()
if hang:
    signal.signal(signal.SIGTERM, signal.SIG_IGN)
    child = subprocess.Popen([sys.executable, "-c", "import time; time.sleep(60)"])
    (root / "import-processes").write_text(json.dumps([os.getppid(), os.getpid(), child.pid]))
if first:
    (root / "import-ready").touch()
    deadline = time.monotonic() + 30
    while not (root / "release-importer").exists():
        if time.monotonic() >= deadline:
            raise SystemExit(3)
        time.sleep(0.02)
if not commit_first:
    publish()
try:
    os.write(1, (run_id + "\n").encode())
except BrokenPipeError:
    pass
""",
    )


@pytest.mark.parametrize("commit_before_crash", [False, True])
def test_backend_crash_during_import_keeps_one_published_run(
    runner_settings: Settings, monkeypatch: pytest.MonkeyPatch, commit_before_crash: bool
) -> None:
    settings = runner_settings
    preset_id, revision = _preset(settings)
    root = settings.data_root
    release = root / "release-importer"
    _install_crash_importer(settings, commit_before_crash)
    try:
        with _backend_until_crash(settings, preset_id, revision) as backend:
            _wait((root / "import-ready").is_file)
            pid, job_id, expected_run = json.loads((root / "import-attempts").read_text())
            assert (settings.repository_root / "job-id").read_text() == job_id
            assert _stored(settings, job_id)["status"] == "importing"
            assert (root / "runs" / expected_run).exists() == commit_before_crash

        assert backend.poll() is not None and _running_process(pid)
        lock_path = root / ".benchmark-import.lock"
        with lock_path.open("rb") as lock, pytest.raises(BlockingIOError):
            # The original attempt still holds the lock after SIGKILL of the backend.
            fcntl.flock(lock, fcntl.LOCK_EX | fcntl.LOCK_NB)

        retry_waiting = threading.Event()
        real_flock = fcntl.flock

        def observe_import_lock(fd: int, operation: int) -> None:
            if operation == fcntl.LOCK_EX and os.path.samestat(os.fstat(fd), lock_path.stat()):
                retry_waiting.set()
            real_flock(fd, operation)

        monkeypatch.setattr(fcntl, "flock", observe_import_lock)
        with TestClient(create_app(settings), base_url="http://localhost") as client:
            try:
                assert retry_waiting.wait(timeout=5)
                assert _status(client, job_id) == "importing"
                assert _running_process(pid)
                assert len((root / "import-attempts").read_text().splitlines()) == 1
            finally:
                release.touch()
            _wait(lambda: _status(client, job_id) == "completed")
            assert _stored(settings, job_id)["run_id"] == expected_run
        with closing(sqlite3.connect(root / "performance-hub.sqlite3")) as db:
            assert db.execute("SELECT job_id, run_id, status FROM runs").fetchall() == [
                (job_id, expected_run, "completed")
            ]
        assert [p.name for p in (root / "runs").iterdir()] == [expected_run]
        assert len((root / "import-attempts").read_text().splitlines()) == 1
        _wait(lambda: not _running_process(pid))
    finally:
        release.touch()


@pytest.mark.parametrize("terminal_status", ["failed", "interrupted", "cancelled"])
def test_import_recovery_preserves_native_terminal_outcome(
    runner_settings: Settings, terminal_status: str
) -> None:
    settings = runner_settings
    preset_id, revision = _preset(settings)
    root = settings.data_root
    (root / "hang-first").touch()
    (root / f"terminal-{terminal_status}").touch()
    release = root / "release-importer"
    child: int | None = None
    _install_crash_importer(settings, commit_before_crash=True)
    try:
        with _backend_until_crash(settings, preset_id, revision):
            _wait((root / "import-ready").is_file)
            pid, job_id, expected_run = json.loads((root / "import-attempts").read_text())
            child = json.loads((root / "import-processes").read_text())[2]
            assert _stored(settings, job_id)["status"] == "importing"
            assert (root / "runs" / expected_run).exists()
        release.touch()
        _wait(lambda: not _running_process(pid))
        with TestClient(create_app(settings), base_url="http://localhost") as client:
            _wait(lambda: _status(client, job_id) == terminal_status)
            row = _stored(settings, job_id)
            assert row["run_id"] == expected_run
            with closing(sqlite3.connect(root / "performance-hub.sqlite3")) as db:
                assert db.execute(
                    "SELECT job_id,run_id,status FROM runs WHERE run_id=?", (expected_run,)
                ).fetchone() == (job_id, expected_run, terminal_status)
                assert db.execute("SELECT COUNT(*) FROM runs").fetchone() == (1,)
            assert [path.name for path in (root / "runs").iterdir()] == [expected_run]
    finally:
        release.touch()
        if child is not None and _running_process(child):
            os.kill(child, signal.SIGKILL)


@pytest.mark.parametrize("commit_before_crash", [False, True])
def test_hung_import_cannot_block_queue_recovery(
    runner_settings: Settings, commit_before_crash: bool
) -> None:
    settings = runner_settings
    preset_id, revision = _preset(settings)
    root = settings.data_root
    (root / "hang-first").touch()
    _install_crash_importer(settings, commit_before_crash)
    processes = []

    def cleanup() -> None:
        (root / "release-importer").touch()
        for pid in reversed(processes):
            if _running_process(pid):
                os.kill(pid, signal.SIGKILL)
        processes.clear()

    try:
        with _backend_until_crash(settings, preset_id, revision, import_timeout=3):
            _wait((root / "import-ready").is_file)
            old_pid, job_id, old_run_id = json.loads((root / "import-attempts").read_text())
            processes = json.loads((root / "import-processes").read_text())
            assert _stored(settings, job_id)["status"] == "importing"
        assert _running_process(old_pid)
        recovery_deadline = time.monotonic() + 9
        with TestClient(create_app(settings), base_url="http://localhost") as client:
            try:
                next_id = _create(client, preset_id, revision)
                assert _status(client, job_id) == "importing"
                assert _status(client, next_id) == "queued"
                _wait(
                    lambda: _status(client, next_id) == "completed",
                    timeout=max(0, recovery_deadline - time.monotonic()),
                )
                recovered = _stored(settings, job_id)
                following = _stored(settings, next_id)
                assert recovered["status"] == "completed"
                # The durable reservation fixes RunId before the native commit.
                # A pre-commit crash retries publication with the same identity.
                assert recovered["run_id"] == old_run_id
                with closing(sqlite3.connect(root / "performance-hub.sqlite3")) as db:
                    assert sorted(db.execute("SELECT job_id, run_id, status FROM runs")) == sorted(
                        [
                            (job_id, recovered["run_id"], "completed"),
                            (next_id, following["run_id"], "completed"),
                        ]
                    )
                assert {path.name for path in (root / "runs").iterdir()} == {
                    recovered["run_id"],
                    following["run_id"],
                }
                attempts = [
                    json.loads(line) for line in (root / "import-attempts").read_text().splitlines()
                ]
                assert [attempt[1] for attempt in attempts] == (
                    [job_id, next_id] if commit_before_crash else [job_id, job_id, next_id]
                )
                assert recovered["run_id"] == attempts[0 if commit_before_crash else 1][2]
                assert {attempt[2] for attempt in attempts if attempt[1] == job_id} == {old_run_id}
                assert following["run_id"] == attempts[-1][2]
                _wait(
                    lambda: (
                        not any(_running_process(pid) for pid in processes)
                        and not any(_running_process(attempt[0]) for attempt in attempts)
                    ),
                    timeout=max(0, recovery_deadline - time.monotonic()),
                )
            finally:
                cleanup()
    finally:
        cleanup()


def test_backend_instances_share_the_host_lock(runner_settings: Settings) -> None:
    other = runner_settings.model_copy(
        update={"data_root": runner_settings.data_root.with_name("other-data")}
    )
    with TestClient(create_app(runner_settings), base_url="http://localhost"):
        with (
            pytest.raises(RuntimeError, match="Another local Performance Hub runner"),
            TestClient(create_app(other), base_url="http://localhost"),
        ):
            pytest.fail("A second runner acquired the host lock")
    with TestClient(create_app(other), base_url="http://localhost") as client:
        assert client.get("/api/v1/jobs").json()["available"]


@contextmanager
def _live_http(settings: Settings):
    server = create_server(settings)
    server.config.log_config = None
    with socket.socket() as listener:
        listener.bind(("127.0.0.1", 0))
        port = listener.getsockname()[1]
        thread = threading.Thread(target=server.run, kwargs={"sockets": [listener]}, daemon=True)
        thread.start()
        try:
            _wait(lambda: server.started)
            yield port, server
        finally:
            server.should_exit = True
            thread.join(timeout=7)
            assert not thread.is_alive()


def _http(port: int, method: str, path: str, payload=None):
    with closing(HTTPConnection("127.0.0.1", port, timeout=5)) as connection:
        connection.request(
            method,
            path,
            json.dumps(payload) if payload else None,
            headers={"Content-Type": "application/json"} if payload else {},
        )
        with connection.getresponse() as response:
            return response.status, json.loads(response.read())


def _sse(response: HTTPResponse):
    while first := response.readline():
        if first.startswith(b":"):
            assert response.readline() == b"\n"
            yield "heartbeat", {}
            continue
        assert first.startswith(b"event: ")
        second = response.readline()
        assert second.startswith(b"data: ")
        assert response.readline() == b"\n"
        assert len(first) + len(second) + 1 <= FRAME_BYTES
        name = first.removeprefix(b"event: ").decode().strip()
        payload = json.loads(second.removeprefix(b"data: "))
        assert name == payload["type"]
        yield name, payload


def test_live_http_logs_reconnect_overflow_and_terminal_drain(
    runner_settings: Settings, monkeypatch: pytest.MonkeyPatch
) -> None:
    settings = runner_settings.model_copy(
        update={"job_timeout_seconds": 30, "max_event_clients": 1}
    )
    root = settings.repository_root
    monkeypatch.setenv("SSE_TEST_SECRET", "opaque-test-canary")
    gate_code = r"""
import os
print("café", flush=True)
print("stderr-live", file=sys.stderr, flush=True)
print("minimal=" + str("SSE_TEST_SECRET" not in os.environ), flush=True)
print("Authorization: Bearer obscure-test-value", flush=True)
print("opaque-test-canary", flush=True)
print("local path " + str(root), flush=True)
print("\x1b]0;osc-test-canary\x07", flush=True)
print("begin café", end="", flush=True)
(root / "awaiting-burst").touch()
while not (root / "burst").exists():
    time.sleep(0.02)
print(" end", flush=True)
print("X" * (72 * 1024), flush=True)
print("tail-visible", flush=True)
while not (root / "finish").exists():
    time.sleep(0.02)
os.write(sys.stdout.fileno(), b"final-partial-\xf0\x9f\x92\xa1")
"""
    # The injected code runs only for measurement, after the list-tests exit.
    _script(
        root / "build/GraphicsEngineBenchmarks",
        FAKE.replace('if (root / "slow").exists():', gate_code + '\nif (root / "slow").exists():'),
    )
    preset_id, revision = _preset(settings)
    body = {"preset_id": str(preset_id), "revision": revision}
    with _live_http(settings) as (port, server):
        status, job = _http(port, "POST", "/api/v1/jobs", body)
        assert status == 202
        job_id = job["id"]
        endpoint = f"/api/v1/jobs/events?job_id={job_id}"
        _wait((root / "awaiting-burst").is_file)
        with closing(HTTPConnection("127.0.0.1", port, timeout=6)) as connection:
            connection.request("GET", endpoint)
            with connection.getresponse() as response:
                assert response.status == 200
                events = _sse(response)
                assert next(events)[0] == "refresh"
                assert next(events) == (
                    "log_reset",
                    {"type": "log_reset", "job_id": job_id, "reason": "reconnect"},
                )
                found = {}
                while len(found) < 2:
                    name, payload = next(events)
                    if name == "log":
                        found[payload["stream"]] = payload
                assert found["stdout"]["text"] == "café\nminimal=True\n" + "[redacted]\n" * 4
                assert found["stdout"]["next_offset"] > len(found["stdout"]["text"].encode())
                assert found["stderr"]["text"] == "stderr-live\n"
                assert {payload["offset"] for payload in found.values()} == {0}
                assert {payload["source"] for payload in found.values()} == {"benchmark"}
                assert _http(port, "GET", "/api/v1/jobs/events")[0] == 503
                assert _http(port, "GET", f"/api/v1/jobs/{job_id}")[1]["status"] == "running"
        _wait(lambda: server._app.state.jobs.active_clients == 0)

        status, second = _http(port, "POST", "/api/v1/jobs", body)
        assert status == 202 and second["id"] != job_id
        second_id = second["id"]
        assert _http(port, "POST", f"/api/v1/jobs/{second_id}/cancel")[1]["status"] == "cancelled"
        with closing(HTTPConnection("127.0.0.1", port, timeout=6)) as connection:
            connection.request("GET", f"/api/v1/jobs/events?job_id={second_id}")
            with connection.getresponse() as response:
                isolated = list(_sse(response))
            assert [name for name, _ in isolated] == ["refresh", "log_reset", "log_end"]
            assert isolated[-1][1] == {
                "type": "log_end",
                "job_id": second_id,
                "status": "cancelled",
                "skipped": False,
            }

        with closing(HTTPConnection("127.0.0.1", port, timeout=6)) as connection:
            connection.request("GET", endpoint, headers={"Last-Event-ID": "benchmark:999999999"})
            with connection.getresponse() as response:
                events = _sse(response)
                assert next(events)[0] == "refresh"
                assert next(events)[1]["reason"] == "reconnect"
                offsets = {}
                saw_tail = False
                saw_window = False
                text = []
                for name, payload in events:
                    if name == "log_reset":
                        key = payload["source"], payload["stream"]
                        offsets[key] = payload["offset"]
                        assert payload["reason"] == "window_exceeded"
                        assert payload["offset"] > 0
                        saw_window = True
                    elif name == "log":
                        assert payload["job_id"] == job_id
                        key = payload["source"], payload["stream"]
                        assert payload["offset"] == offsets.get(key, 0)
                        assert 0 < payload["next_offset"] - payload["offset"] <= CHUNK_BYTES
                        offsets[key] = payload["next_offset"]
                        text.append(payload["text"])
                        if "minimal=True" in payload["text"]:
                            assert payload["offset"] == 0
                            (root / "burst").touch()
                        if "tail-visible" in payload["text"]:
                            saw_tail = True
                            (root / "finish").touch()
                    elif name == "log_end":
                        assert payload["job_id"] == job_id
                        assert payload["status"] == "completed"
                        assert payload["skipped"]
                        break
                assert saw_window and saw_tail
                assert "final-partial-💡" in "".join(text)
                assert "X" * 32 not in "".join(text)
                assert response.read() == b""
        _wait(lambda: server._app.state.jobs.active_clients == 0)
        path = settings.data_root / "jobs" / job_id / "benchmark.stdout.log"
        assert offsets["benchmark", "stdout"] == path.stat().st_size

    # Restart the server and establish a fresh bounded view of the completed job.
    with (
        _live_http(settings) as (port, _),
        closing(HTTPConnection("127.0.0.1", port, timeout=6)) as connection,
    ):
        connection.request("GET", endpoint, headers={"Last-Event-ID": "ignored"})
        with connection.getresponse() as response:
            events = list(_sse(response))
        assert [name for name, _ in events[:2]] == ["refresh", "log_reset"]
        assert events[2][1]["offset"] == path.stat().st_size - TAIL_BYTES
        assert events[-1][1] == {
            "type": "log_end",
            "job_id": job_id,
            "status": "completed",
            "skipped": True,
        }


def test_live_selected_subscription_closes_on_shutdown(runner_settings: Settings) -> None:
    settings = runner_settings.model_copy(update={"job_timeout_seconds": 30})
    (settings.repository_root / "slow").touch()
    preset_id, revision = _preset(settings)
    with _live_http(settings) as (port, server):
        status, job = _http(
            port, "POST", "/api/v1/jobs", {"preset_id": str(preset_id), "revision": revision}
        )
        assert status == 202
        job_id = job["id"]
        marker = settings.repository_root / "benchmark-started"
        _wait(marker.is_file)
        with closing(HTTPConnection("127.0.0.1", port, timeout=5)) as connection:
            connection.request("GET", f"/api/v1/jobs/events?job_id={job_id}")
            with connection.getresponse() as response:
                events = _sse(response)
                assert next(events)[0] == "refresh"
                assert next(events)[0] == "log_reset"
                server.should_exit = True
                assert all(name != "log_end" for name, _ in events)
        _wait(lambda: server._app.state.jobs.active_clients == 0)
    assert _stored(settings, job_id)["status"] == "interrupted"
    assert not _running_process(int(marker.read_text()))


@pytest.mark.parametrize("mode", ["success", "cancel", "configure_error", "changed_fingerprint"])
def test_build_requires_opt_in_and_preserves_fingerprint(
    runner_settings: Settings, monkeypatch: pytest.MonkeyPatch, mode: str
) -> None:
    settings = runner_settings
    root = settings.repository_root
    preset_id, revision = _preset(settings, build=True)
    ready_id, ready_revision = _preset(settings)
    binary = root / "build/GraphicsEngineBenchmarks"
    binary.rename(root / "cached-binary")
    (root / mode).touch()
    _script(
        root / "cmake",
        """
import os, pathlib, shutil, subprocess, sys, time
root = pathlib.Path.cwd()
if sys.argv[1:] == ["--preset=benchmark"]:
    if (root / "configure_error").exists():
        raise SystemExit(1)
elif sys.argv[1:] == ["--build", "--preset=benchmark", "--target", "GraphicsEngineBenchmarks"]:
    if (root / "cancel").exists():
        child = subprocess.Popen([sys.executable, "-c", "import time; time.sleep(60)"])
        (root / "build-child").write_text(str(child.pid))
        time.sleep(60)
    restored = root / "build/GraphicsEngineBenchmarks"
    shutil.copy(root / "cached-binary", restored)
    if (root / "changed_fingerprint").exists():
        with restored.open("a") as file:
            file.write("# different binary")
else:
    raise SystemExit(2)
""",
    )
    monkeypatch.setenv("PATH", str(root) + os.pathsep + os.environ["PATH"])
    with TestClient(create_app(settings), base_url="http://localhost") as client:
        no_build = _create(client, ready_id, ready_revision)
        _wait(lambda: _status(client, no_build) == "unsupported")
        assert not (settings.data_root / "jobs" / no_build / "configure.stdout.log").exists()
        job_id = _create(client, preset_id, revision)
        if mode == "cancel":
            _wait((root / "build-child").is_file)
            child = int((root / "build-child").read_text())
            assert _status(client, job_id) == "building"
            assert client.post(f"/api/v1/jobs/{job_id}/cancel").status_code == 200
            _wait(lambda: _status(client, job_id) == "cancelled")
            assert not _running_process(child)
        elif mode == "success":
            _wait(lambda: _status(client, job_id) == "completed")
        else:
            _wait(lambda: _status(client, job_id) == "failed")
            expected_step = "configure" if mode == "configure_error" else "build"
            assert _stored(settings, job_id)["failure_step"] == expected_step


@pytest.mark.skipif(
    not os.environ.get("HUB_TEST_RUNNER_IMPORT"), reason="Set HUB_TEST_RUNNER_IMPORT to native CLI"
)
def test_real_graphicsengine_runner_and_native_import(tmp_path: Path) -> None:
    settings = Settings(
        repository_root=REPOSITORY,
        data_root=tmp_path / "data",
        native_import=Path(os.environ["HUB_TEST_RUNNER_IMPORT"]),
    )
    cases = json.loads(os.environ["HUB_TEST_RUNNER_CASES"])
    preset_id, revision = _preset(settings, cases)
    with TestClient(create_app(settings), base_url="http://localhost") as client:
        job_id = _create(client, preset_id, revision)
        _wait(lambda: _status(client, job_id) in ("completed", "failed", "unsupported"), timeout=30)
        row = _stored(settings, job_id)
        assert row["status"] == "completed", row["failure_message"]
    directory = settings.data_root / "jobs" / job_id
    report = json.loads((directory / "report.json").read_bytes())
    assert {record["run_name"] for record in report["benchmarks"]} == set(cases)
    assert report["context"]["performance_hub_job_id"] == job_id
    assert sorted((directory / "selection.stdout.log").read_text().splitlines()) == sorted(cases)
    with closing(sqlite3.connect(settings.data_root / "performance-hub.sqlite3")) as db:
        status, saved_job_id, run_config = db.execute(
            "SELECT status, job_id, run_config_json FROM runs WHERE run_id=?", (row["run_id"],)
        ).fetchone()
        assert (status, saved_job_id) == ("completed", job_id)
        assert json.loads(run_config)["runner_snapshot"] == json.loads(row["snapshot"])
    imported = settings.data_root / "runs" / row["run_id"] / "reports/google-benchmark.json"
    assert imported.read_bytes() == (directory / "report.json").read_bytes()

    # Model a backend exit after the native commit and before the job commit.
    with closing(sqlite3.connect(settings.data_root / "jobs.sqlite3")) as db, db:
        db.execute("UPDATE jobs SET status='importing', run_id=NULL WHERE id=?", (job_id,))
    with TestClient(create_app(settings), base_url="http://localhost") as client:
        _wait(lambda: _status(client, job_id) == "completed", timeout=30)
        assert _stored(settings, job_id)["run_id"] == row["run_id"]
    with closing(sqlite3.connect(settings.data_root / "performance-hub.sqlite3")) as db:
        assert db.execute("SELECT job_id, run_id, status FROM runs").fetchall() == [
            (job_id, row["run_id"], "completed")
        ]
        imported_cases = db.execute(
            "SELECT case_key FROM run_cases WHERE run_id=?", (row["run_id"],)
        ).fetchall()
        assert sorted(json.loads(key)[0] for (key,) in imported_cases) == sorted(cases)
    print(
        json.dumps(
            {
                "cases": sorted({record["run_name"] for record in report["benchmarks"]}),
                "job_id": job_id,
                "run_id": row["run_id"],
                "recovered_run_id": _stored(settings, job_id)["run_id"],
                "report_sha256": hashlib.sha256(imported.read_bytes()).hexdigest(),
                "published_runs": 1,
            },
            sort_keys=True,
        )
    )

    _real_http_build_measurement_and_run_survive_restart(tmp_path / "http-acceptance")


def _assert_native_sse(
    client: TestClient, job_id: str, expected_status: str, expected_source: str
) -> None:
    for _ in range(2):
        response = client.get(f"/api/v1/jobs/events?job_id={job_id}")
        assert response.status_code == 200
        frames = []
        for block in response.text.split("\n\n"):
            event_name = None
            payload = None
            for line in block.splitlines():
                if line.startswith("event: "):
                    event_name = line.removeprefix("event: ")
                elif line.startswith("data: "):
                    payload = json.loads(line.removeprefix("data: "))
            if event_name is not None and payload is not None:
                assert event_name == payload["type"]
                frames.append(payload)
        assert frames[0]["type"] == "refresh"
        assert frames[1]["type"] == "log_reset"
        assert frames[1]["reason"] == "reconnect"
        log_frames = [frame for frame in frames if frame["type"] == "log"]
        assert any(frame["source"] == expected_source for frame in log_frames)
        assert frames[-1]["type"] == "log_end"
        assert frames[-1]["job_id"] == job_id
        assert frames[-1]["status"] == expected_status


def _real_http_build_measurement_and_run_survive_restart(tmp_path: Path) -> None:
    tmp_path.mkdir(parents=True, exist_ok=True)
    settings = Settings(
        repository_root=REPOSITORY,
        data_root=tmp_path / "data",
        native_import=Path(os.environ["HUB_TEST_RUNNER_IMPORT"]),
    )
    cases = json.loads(os.environ["HUB_TEST_RUNNER_CASES"])
    assert len(cases) == 2 and len(set(cases)) == 2
    binary = REPOSITORY / "cmake-build-benchmark" / "GraphicsEngineBenchmarks"
    assert binary.is_file()
    backup = tmp_path / "GraphicsEngineBenchmarks.backup"
    shutil.copy2(binary, backup)
    try:
        with _live_http(settings) as (port, server):
            catalog_status, catalog = _http(port, "GET", "/api/v1/catalog?build_profile=benchmark")
            assert catalog_status == 200
            assert catalog["status"] == "ready"
            payload = PresetInput(
                name="HTTP native acceptance",
                cases=cases,
                build_profile="benchmark",
                build_if_needed=False,
            ).model_dump(mode="json")
            preset_status, created = _http(port, "POST", "/api/v1/presets", payload)
            assert preset_status == 201
            preset_id = created["preset_id"]

            # A saved measurement preset must not silently compile a missing binary.
            binary.unlink()
            no_build_status, no_build = _http(
                port,
                "POST",
                "/api/v1/jobs",
                {"preset_id": preset_id, "revision": created["revision"]},
            )
            assert no_build_status == 202
            no_build_id = no_build["id"]
            _wait(
                lambda: (
                    _http(port, "GET", f"/api/v1/jobs/{no_build_id}")[1]["status"] == "unsupported"
                ),
                timeout=30,
            )
            assert not binary.exists()
            assert not (settings.data_root / "jobs" / no_build_id / "build.stdout.log").exists()

            build_status, build = _http(
                port, "POST", "/api/v1/builds", {"build_profile": "benchmark"}
            )
            assert build_status == 202
            build_job_id = build["id"]
            assert build["kind"] == "build"

            endpoint = f"/api/v1/jobs/events?job_id={build_job_id}"
            with closing(HTTPConnection("127.0.0.1", port, timeout=6)) as connection:
                connection.request("GET", endpoint)
                with connection.getresponse() as response:
                    assert response.status == 200
                    events = _sse(response)
                    live_refresh = next(events)
                    assert live_refresh[0] == "refresh"
                    live_reset = next(events)
                    assert live_reset == (
                        "log_reset",
                        {"type": "log_reset", "job_id": build_job_id, "reason": "reconnect"},
                    )
                    active_status = _wait(
                        lambda: (
                            status
                            if (
                                status := _http(port, "GET", f"/api/v1/jobs/{build_job_id}")[1][
                                    "status"
                                ]
                            )
                            in {"preparing", "building"}
                            else None
                        ),
                        timeout=15,
                    )
                    assert active_status in {"preparing", "building"}
                    live_log_frames = []
                    live_terminal = None
                    for event_name, event in events:
                        if event_name == "log":
                            live_log_frames.append(event)
                        elif event_name == "log_end":
                            live_terminal = event
                            break
                    assert live_terminal == {
                        "type": "log_end",
                        "job_id": build_job_id,
                        "status": "completed",
                        "skipped": False,
                    }
                    assert {frame["source"] for frame in live_log_frames} >= {
                        "configure",
                        "build",
                    }
                    assert all(frame["text"] for frame in live_log_frames)

            _wait(lambda: server._app.state.jobs.active_clients == 0)

            # Reconnect to the same live job; the stream must replay its real configure/build tail.
            with closing(HTTPConnection("127.0.0.1", port, timeout=6)) as connection:
                connection.request("GET", endpoint)
                with connection.getresponse() as response:
                    assert response.status == 200
                    events = _sse(response)
                    reconnect_refresh = next(events)
                    assert reconnect_refresh[0] == "refresh"
                    reconnect_reset = next(events)
                    assert reconnect_reset == (
                        "log_reset",
                        {"type": "log_reset", "job_id": build_job_id, "reason": "reconnect"},
                    )
                    log_frames = []
                    terminal = None
                    for event_name, event in events:
                        if event_name == "log":
                            log_frames.append(event)
                        elif event_name == "log_end":
                            terminal = event
                            break
                    assert terminal == {
                        "type": "log_end",
                        "job_id": build_job_id,
                        "status": "completed",
                        "skipped": False,
                    }
                    assert log_frames
                    assert {frame["source"] for frame in log_frames} >= {"configure", "build"}
                    assert all(frame["text"] for frame in log_frames)
            build_job_status, build_job = _http(port, "GET", f"/api/v1/jobs/{build_job_id}")
            assert build_job_status == 200
            assert build_job["status"] == "completed"
            assert build_job["kind"] == "build"
            assert build_job["run_id"] is None
            assert build_job["preset_id"] is None
            assert build_job["revision"] is None
            assert build_job["failure"] is None
            assert (settings.data_root / "jobs" / build_job_id / "build.stdout.log").is_file()
            catalog_status, catalog = _http(port, "GET", "/api/v1/catalog?build_profile=benchmark")
            assert catalog_status == 200
            assert catalog["status"] == "ready"

        with TestClient(create_app(settings), base_url="http://localhost") as client:
            refreshed = client.post("/api/v1/presets", json=payload)
            assert refreshed.status_code == 201
            preset_id = refreshed.json()["preset_id"]
            first_revision = refreshed.json()["revision"]
            first_job_id = _create(client, UUID(preset_id), first_revision)
            _assert_native_sse(client, first_job_id, "completed", "benchmark")
            first_job = client.get(f"/api/v1/jobs/{first_job_id}").json()
            assert first_job["status"] == "completed"
            assert first_job["preset_id"] == preset_id
            assert first_job["revision"] == first_revision
            assert first_job["failure"] is None
            first_run_id = first_job["run_id"]
            assert first_run_id

            edited_payload = payload | {"name": "HTTP native acceptance edited"}
            edited = client.put(
                f"/api/v1/presets/{preset_id}",
                json=edited_payload,
                headers={"If-Match": f'"{first_revision}"'},
            )
            assert edited.status_code == 200
            second_revision = edited.json()["revision"]
            assert second_revision == first_revision + 1
            second_job_id = _create(client, UUID(preset_id), second_revision)
            _assert_native_sse(client, second_job_id, "completed", "benchmark")
            second_job = client.get(f"/api/v1/jobs/{second_job_id}").json()
            assert second_job["status"] == "completed"
            assert second_job["preset_id"] == preset_id
            assert second_job["revision"] == second_revision
            assert second_job["failure"] is None
            second_run_id = second_job["run_id"]
            assert second_run_id
            assert first_job_id != second_job_id
            assert first_run_id != second_run_id

            # Delete the live preset only after both immutable snapshots exist.
            deleted = client.delete(
                f"/api/v1/presets/{preset_id}",
                headers={"If-Match": f'"{second_revision}"'},
            )
            assert deleted.status_code == 204

        # Recreate the application against the same data_root and read only via HTTP.
        with TestClient(create_app(settings), base_url="http://localhost") as restarted:
            listing = restarted.get("/api/v1/runs?limit=100")
            assert listing.status_code == 200
            listed = {item["run_id"]: item for item in listing.json()["items"]}
            assert {first_run_id, second_run_id} <= set(listed)
            assert listed[first_run_id]["job_id"] == first_job_id
            assert listed[second_run_id]["job_id"] == second_job_id
            assert listed[first_run_id]["revision"] == first_revision
            assert listed[second_run_id]["revision"] == second_revision

            for run_id, job_id, revision in (
                (first_run_id, first_job_id, first_revision),
                (second_run_id, second_job_id, second_revision),
            ):
                response = restarted.get(f"/api/v1/runs/{run_id}")
                assert response.status_code == 200
                saved = response.json()
                assert saved["summary"]["run_id"] == run_id
                assert saved["summary"]["job_id"] == job_id
                assert saved["summary"]["preset_id"] == preset_id
                assert saved["summary"]["revision"] == revision
                assert saved["summary"]["case_count"] == len(cases)
                assert saved["config"]["preset_id"] == preset_id
                assert saved["config"]["revision"] == revision
                assert saved["config"]["cases"] == cases
                assert {case["name"] for case in saved["cases"]} == set(cases)
                assert all(case["outcome"] == "measured" for case in saved["cases"])
                assert all(case["time_source"] == "cpu" for case in saved["cases"])
                assert all(case["metrics"] for case in saved["cases"])
                assert all(
                    metric["kind"] in ("sample", "aggregate")
                    for case in saved["cases"]
                    for metric in case["metrics"]
                )

            assert restarted.get(f"/api/v1/presets/{preset_id}").status_code == 404
            print(
                json.dumps(
                    {
                        "cases": sorted(cases),
                        "build_job_id": build_job_id,
                        "measurement_job_ids": [first_job_id, second_job_id],
                        "run_ids": [first_run_id, second_run_id],
                        "preset_id": preset_id,
                        "preset_revisions": [first_revision, second_revision],
                        "no_implicit_build_status": "unsupported",
                        "restart_list_status": listing.status_code,
                        "restart_run_statuses": [200, 200],
                        "preset_deleted": True,
                        "build_sse": {
                            "job_id": build_job_id,
                            "run_id": build_job["run_id"],
                            "connected_while": active_status,
                            "refresh": live_refresh[0],
                            "reconnect_refresh": reconnect_refresh[0],
                            "reconnect_reset": reconnect_reset[1]["reason"],
                            "live_log_sources": sorted(
                                {frame["source"] for frame in live_log_frames}
                            ),
                            "log_sources": sorted({frame["source"] for frame in log_frames}),
                            "terminal": terminal["type"],
                            "terminal_status": terminal["status"],
                        },
                        "measurement_sse": "live terminal drain and reconnect verified",
                    },
                    sort_keys=True,
                )
            )
    finally:
        if not binary.exists():
            shutil.copy2(backup, binary)


def test_explicit_build(runner_settings: Settings, monkeypatch: pytest.MonkeyPatch) -> None:
    settings = runner_settings
    root = settings.repository_root
    binary = root / "build/GraphicsEngineBenchmarks"
    binary.rename(root / "cached-binary")
    _script(
        root / "cmake",
        "import shutil, sys\n"
        "if sys.argv[1] == '--build':\n"
        "    shutil.copy('cached-binary', 'build/GraphicsEngineBenchmarks')\n",
    )
    monkeypatch.setenv("PATH", str(root) + os.pathsep + os.environ["PATH"])
    with TestClient(create_app(settings), base_url="http://localhost") as client:
        response = client.post("/api/v1/builds", json={"build_profile": "benchmark"})
        assert response.status_code == 202
        job = response.json()
        job_id = job["id"]
        assert job["kind"] == "build"
        _wait(lambda: _status(client, job_id) == "completed")
        assert client.get(f"/api/v1/jobs/{job_id}").json()["run_id"] is None
        assert client.get("/api/v1/jobs").json()["total"] == 0
        assert client.get("/api/v1/jobs?kind=all").json()["total"] == 1
        assert client.get("/api/v1/jobs?kind=build").json()["total"] == 1
        assert client.get("/api/v1/catalog?build_profile=benchmark").json()["status"] == "ready"
        assert not (settings.data_root / "jobs" / job_id / "report.json").exists()
        invalid = client.post("/api/v1/builds", json={"build_profile": "benchmark", "args": []})
        assert invalid.status_code == 422
    with TestClient(create_app(settings), base_url="http://localhost") as client:
        saved = client.get(f"/api/v1/jobs/{job_id}").json()
        assert saved["kind"] == "build"
        assert saved["status"] == "completed"
        assert saved["run_id"] is None
