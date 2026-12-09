import asyncio
import json
import os
import shutil
import sqlite3
import subprocess
import sys
import time
from contextlib import closing
from pathlib import Path
from uuid import UUID

import pytest
from fastapi.testclient import TestClient

from performance_hub.api.routes.jobs import event_stream
from performance_hub.application.job_process import supported
from performance_hub.application.presets import PresetInput, PresetsService
from performance_hub.config import Settings
from performance_hub.main import create_app

pytestmark = pytest.mark.skipif(not supported(), reason="Runner needs POSIX process supervision")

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
        "import pathlib,sys,uuid\n"
        "sys.stdin.buffer.read()\n"
        "if (pathlib.Path(sys.argv[1]) / 'fail-import').exists(): sys.exit(2)\n"
        "print(uuid.uuid4())\n",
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
        assert row["run_id"] is None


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


def test_backend_crash_terminates_process_group_before_restart(runner_settings: Settings) -> None:
    settings = runner_settings
    preset_id, revision = _preset(settings)
    (settings.repository_root / "slow").touch()
    program = """
import asyncio, sys
from pathlib import Path
from uuid import UUID
from performance_hub.config import Settings
from performance_hub.main import create_app
async def main():
    settings = Settings.model_validate_json(sys.argv[1])
    app = create_app(settings)
    async with app.router.lifespan_context(app):
        record = await app.state.jobs.create_job(UUID(sys.argv[2]), int(sys.argv[3]))
        (settings.repository_root / 'job-id').write_text(str(record.id))
        await asyncio.Event().wait()
asyncio.run(main())
"""
    with subprocess.Popen(
        [sys.executable, "-c", program, settings.model_dump_json(), str(preset_id), str(revision)]
    ) as backend:
        try:
            root = settings.repository_root
            _wait((root / "benchmark-started").is_file)
            child = int((root / "benchmark-started").read_text())
            job_id = (root / "job-id").read_text()
        finally:
            backend.kill()
            backend.wait(timeout=5)
    with TestClient(create_app(settings), base_url="http://localhost") as client:
        assert _status(client, job_id) == "interrupted"
        assert not _running_process(child)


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
        assert db.execute("SELECT COUNT(*) FROM runs").fetchone() == (1,)
