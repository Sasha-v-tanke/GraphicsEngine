#!/usr/bin/env python3
"""Run every ECS workload case in a fresh process, with separate allocation builds."""

import argparse
import hashlib
import itertools
import json
import platform
import re
import subprocess
from pathlib import Path


def run(command, **kwargs):
    return subprocess.check_output(command, text=True, **kwargs)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("output", type=Path)
    parser.add_argument("--repetitions", type=int, default=5)
    parser.add_argument("--min-time", default="0.1s")
    args = parser.parse_args()
    if args.repetitions < 2:
        parser.error("at least two repetitions required")
    root = Path(__file__).resolve().parents[3]
    output = args.output.resolve()
    output.mkdir(parents=True, exist_ok=False)
    sha = run(["git", "rev-parse", "HEAD"], cwd=root).strip()
    if run(["git", "status", "--porcelain", "--untracked-files=no"], cwd=root).strip():
        raise RuntimeError("tracked checkout must be clean")
    expected = set()
    for family, modes in (("Scan", (0, 1)), ("Mixed", (1, 2, 8)),
                          ("Structural", (0, 1)), ("Hierarchy", (None,))):
        for size, density, mix, mode in itertools.product(
            (1000, 10000, 100000, 1000000), range(3), (2, 4, 8), modes
        ):
            values = [size, density, mix] + ([] if mode is None else [mode])
            expected.add("BM_EcsWorkload" + family + "/" + "/".join(map(str, values)) + "/real_time")
    for config, instrumented in itertools.product(("Debug", "Release"), (False, True)):
        label = config + ("-alloc" if instrumented else "-timing")
        directory = output / label
        directory.mkdir()
        build = directory / "build"
        configure = ["cmake", "--preset", "benchmark", "-B", str(build),
                     "-DCMAKE_BUILD_TYPE=" + config]
        if instrumented:
            configure.append("-DCMAKE_CXX_FLAGS=-DGE_WORKLOAD_COUNT_NEW")
        build_command = ["cmake", "--build", str(build), "--target", "GraphicsEngineBenchmarks"]
        subprocess.run(configure, cwd=root, check=True)
        subprocess.run(build_command, cwd=root, check=True)
        binaries = [p for p in build.rglob("GraphicsEngineBenchmarks") if p.is_file()]
        if len(binaries) != 1:
            raise RuntimeError(f"expected one benchmark executable: {binaries}")
        binary = binaries[0]
        listing = [str(binary), "--benchmark_list_tests=true", "--benchmark_filter=^BM_EcsWorkload"]
        cases = set(run(listing).splitlines())
        if cases != expected:
            raise RuntimeError(f"matrix mismatch: missing={expected-cases}, extra={cases-expected}")
        metadata = {
            "sha": sha, "seed": 86, "configuration": config,
            "instrumented": instrumented, "machine": platform.uname()._asdict(),
            "configure": configure, "build": build_command, "list": listing,
            "cmake": run(["cmake", "--version"]),
            "binary_sha256": hashlib.sha256(binary.read_bytes()).hexdigest(),
            "repetitions": args.repetitions, "min_time": args.min_time,
        }
        for name in ("CMakeCache.txt", "compile_commands.json"):
            (directory / name).write_bytes((build / name).read_bytes())
        (directory / "metadata.json").write_text(json.dumps(metadata, indent=2))
        for index, case in enumerate(sorted(cases)):
            for repetition in range(args.repetitions):
                stem = directory / f"{index:03d}-{repetition:02d}"
                raw = stem.with_suffix(".json")
                command = [str(binary), "--benchmark_filter=^" + re.escape(case) + "$",
                           "--benchmark_repetitions=1", "--benchmark_min_time=" + args.min_time,
                           "--benchmark_out_format=json", "--benchmark_out=" + str(raw)]
                stem.with_suffix(".command.json").write_text(json.dumps(
                    {"case": case, "repetition": repetition, "command": command}, indent=2))
                subprocess.run(command, check=True)
                records = json.loads(raw.read_text())["benchmarks"]
                if len(records) != 1 or records[0].get("error_occurred"):
                    raise RuntimeError(f"invalid benchmark result: {raw}")
                if records[0].get("allocations_available") != int(instrumented):
                    raise RuntimeError(f"allocation instrumentation mismatch: {raw}")


if __name__ == "__main__":
    main()
