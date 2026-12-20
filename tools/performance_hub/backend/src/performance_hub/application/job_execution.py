"""Resolve and execute only catalog-approved host benchmark commands."""

import json
import shutil
import sys
from collections.abc import Awaitable, Callable
from pathlib import Path
from uuid import UUID

from performance_hub.application.benchmark_report import parse_file
from performance_hub.application.job_state import FailureStep
from performance_hub.application.presets import RunConfig

RunCommand = Callable[[list[str], str], Awaitable[Path]]
BeginBuild = Callable[[], None]


class UnsupportedJob(RuntimeError):
    pass


class StepFailed(RuntimeError):
    def __init__(self, step: FailureStep, message: str) -> None:
        super().__init__(message)
        self.step = step


def _read_log(path: Path) -> str:
    with path.open(encoding="utf-8") as stream:
        content = stream.read(1024 * 1024 + 1)
    if len(content) > 1024 * 1024:
        raise ValueError("Catalog output exceeds size limit")
    return content


async def _catalog(repository: Path, build_profile: str, command: RunCommand, label: str) -> dict:
    path = await command(
        [
            sys.executable,
            str(repository / "tools/performance_hub/benchmark_catalog.py"),
            "--repo",
            str(repository),
            "--build-preset=" + build_profile,
        ],
        label,
    )
    return json.loads(_read_log(path))


async def build(
    repository: Path, build_profile: str, command: RunCommand, begin_build: BeginBuild
) -> None:
    catalog = await _catalog(repository, build_profile, command, "catalog")
    if catalog["status"]["state"] not in ("ready", "not_built", "stale"):
        raise UnsupportedJob("Build profile is unavailable")
    cmake = shutil.which("cmake")
    if cmake is None:
        raise UnsupportedJob("CMake is unavailable on this host")
    profile = catalog["profile"]
    begin_build()
    await command([cmake, "--preset=" + profile["configurePreset"]], "configure")
    try:
        await command(
            [
                cmake,
                "--build",
                "--preset=" + profile["buildPreset"],
                "--target",
                "GraphicsEngineBenchmarks",
            ],
            "build",
        )
        catalog = await _catalog(repository, build_profile, command, "catalog-after-build")
        if catalog["status"]["state"] != "ready":
            raise RuntimeError("Built benchmark catalog is not ready")
    except (OSError, ValueError, RuntimeError, KeyError, TypeError) as error:
        raise StepFailed(FailureStep.BUILD, str(error)) from error


async def prepare(
    repository: Path, config: RunConfig, command: RunCommand, begin_build: BeginBuild
) -> Path:
    catalog = await _catalog(repository, config.build_profile, command, "catalog")
    status = catalog["status"]
    if status["state"] == "unsupported":
        raise UnsupportedJob(status["diagnostic"]["message"])
    rebuildable = status["state"] in ("not_built", "stale")
    if rebuildable and not config.build_if_needed:
        raise UnsupportedJob("The preset requires a ready benchmark binary")
    if rebuildable:
        cmake = shutil.which("cmake")
        if cmake is None:
            raise UnsupportedJob("CMake is unavailable on this host")
        profile = catalog["profile"]
        begin_build()
        await command([cmake, "--preset=" + profile["configurePreset"]], "configure")
        try:
            await command(
                [
                    cmake,
                    "--build",
                    "--preset=" + profile["buildPreset"],
                    "--target",
                    "GraphicsEngineBenchmarks",
                ],
                "build",
            )
            catalog = await _catalog(
                repository, config.build_profile, command, "catalog-after-build"
            )
            return await _validated_binary(repository, config, command, catalog)
        except (OSError, ValueError, RuntimeError, KeyError, TypeError) as error:
            raise StepFailed(FailureStep.BUILD, str(error)) from error
    if status["state"] == "ready" and catalog["binary"]["fingerprint"] != config.binary_fingerprint:
        raise UnsupportedJob("Benchmark binary no longer matches the saved preset revision")
    return await _validated_binary(repository, config, command, catalog)


async def _validated_binary(
    repository: Path, config: RunConfig, command: RunCommand, catalog: dict
) -> Path:
    if catalog["status"]["state"] != "ready":
        raise RuntimeError(catalog["status"]["diagnostic"]["message"])
    if catalog["binary"]["fingerprint"] != config.binary_fingerprint:
        raise RuntimeError("Rebuilt binary does not match the saved preset revision")
    path = Path(catalog["binary"]["path"])
    if path.name != "GraphicsEngineBenchmarks" or not path.resolve().is_relative_to(repository):
        raise RuntimeError("Benchmark executable is outside the approved build profile")
    output = await command(
        [str(path), "--benchmark_list_tests", "--benchmark_filter=" + config.exact_filter],
        "selection",
    )
    names = _read_log(output).splitlines()
    if len(names) != len(config.cases) or set(names) != set(config.cases):
        raise RuntimeError("Benchmark filter did not select exactly the saved cases")
    return path


async def measure(
    binary: Path, config: RunConfig, job_id: UUID, report: Path, command: RunCommand
) -> None:
    profile = config.measurement
    await command(
        [
            str(binary),
            "--benchmark_filter=" + config.exact_filter,
            f"--benchmark_min_time={profile.min_time_seconds}s",
            f"--benchmark_min_warmup_time={profile.warmup_seconds}",
            f"--benchmark_repetitions={profile.repetitions}",
            f"--benchmark_context=performance_hub_job_id={job_id}",
            "--benchmark_out_format=json",
            f"--benchmark_out={report}",
        ],
        "benchmark",
    )
    parsed = parse_file(report)
    if {case.name for case in parsed.cases} != set(config.cases):
        raise RuntimeError("Benchmark report did not contain exactly the saved cases")
    if any(case.outcome != "measured" for case in parsed.cases):
        raise RuntimeError("One or more benchmark cases did not complete measurement")
    # The importer deduplicates raw bytes. The unique JobId must be in the raw report.
    raw_context = json.loads(parsed.raw)["context"]
    if raw_context.get("performance_hub_job_id") != str(job_id):
        raise RuntimeError("Benchmark report is missing its job identity")
