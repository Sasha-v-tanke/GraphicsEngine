#!/usr/bin/env python3
"""Run every ECS workload case in a fresh process, with separate allocation builds."""

import argparse
import hashlib
import itertools
import json
import math
import sys
import platform
import re
import subprocess
from pathlib import Path


def run(command, **kwargs):
    return subprocess.check_output(command, text=True, **kwargs)


def validate_identity(document, case):
    def require(condition, field):
        if not condition:
            raise ValueError(f"{case}: invalid {field}")

    require(isinstance(document, dict), "document")
    records = document.get("benchmarks")
    require(isinstance(records, list) and len(records) == 1, "benchmarks")
    record = records[0]
    require(isinstance(record, dict), "record")
    require(record.get("name") == case and record.get("run_name") == case, "identity")
    require(record.get("run_type") == "iteration", "run_type")
    require(record.get("error_occurred", False) is False, "error_occurred")
    require(type(record.get("iterations")) is int and record["iterations"] > 0, "iterations")
    return record


def validate_probe(document):
    return validate_identity(document, "BM_EcsAllocationProbe")


def validate_record(document, case, instrumented):
    record = validate_identity(document, case)

    def require(condition, field):
        if not condition:
            raise ValueError(f"{case}: invalid {field}")

    def number(record, field, positive=False):
        value = record.get(field)
        require(type(value) in (int, float) and math.isfinite(value)
                and (value > 0 if positive else value >= 0), field)

    require(record.get("time_unit") in ("ns", "us", "ms", "s"), "time_unit")
    number(record, "real_time", positive=True)
    number(record, "items_per_second", positive=True)
    number(record, "process_peak_rss_available")
    require(record["process_peak_rss_available"] == 1, "RSS availability")
    number(record, "process_peak_rss_bytes", positive=True)
    number(record, "allocations_available")
    require(record["allocations_available"] == int(instrumented), "allocation availability")
    if instrumented:
        number(record, "cpp_new_calls_per_iteration")
    else:
        require("cpp_new_calls_per_iteration" not in record, "unexpected allocation metric")
    return record


def write_manifest(output, sha, smoke, expected, actual):
    if not actual <= expected:
        raise ValueError("unexpected completed record")
    manifest = {
        "sha": sha, "mode": "smoke" if smoke else "full",
        "complete": actual == expected,
        "expected_count": len(expected), "actual_count": len(actual),
        "expected_records": sorted(expected), "actual_records": sorted(actual),
    }
    temporary = output / "completion.tmp"
    temporary.write_text(json.dumps(manifest, indent=2))
    temporary.replace(output / "completion.json")
    return manifest["complete"]


def machine_details(cache):
    compiler = re.search(r"^CMAKE_CXX_COMPILER:[^=]+=(.+)$", cache, re.MULTILINE)
    if compiler is None:
        raise RuntimeError("C++ compiler missing from CMake cache")
    commands = {"compiler": [compiler.group(1), "--version"]}
    if sys.platform.startswith("linux"):
        commands.update(cpu=["lscpu"], ram=["cat", "/proc/meminfo"])
    elif sys.platform == "darwin":
        commands.update(cpu=["sysctl", "hw.model", "hw.physicalcpu", "hw.logicalcpu"],
                        ram=["sysctl", "hw.memsize"])
    else:
        raise RuntimeError("baseline supports Linux and macOS")
    return {key: {"command": command, "output": run(command)}
            for key, command in commands.items()}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("output", type=Path)
    parser.add_argument("--repetitions", type=int, default=5)
    parser.add_argument("--min-time", default="0.1s")
    parser.add_argument("--smoke", action="store_true")
    args = parser.parse_args()
    if args.repetitions < (1 if args.smoke else 2):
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
    selected = expected
    if args.smoke:
        selected = {
            "BM_EcsWorkloadScan/1000/2/8/0/real_time",
            "BM_EcsWorkloadScan/1000/1/4/1/real_time",
            "BM_EcsWorkloadScan/1000000/2/8/1/real_time",
            "BM_EcsWorkloadMixed/1000/2/8/1/real_time",
            "BM_EcsWorkloadMixed/1000/2/8/2/real_time",
            "BM_EcsWorkloadMixed/1000/2/8/8/real_time",
            "BM_EcsWorkloadStructural/1000/1/8/0/real_time",
            "BM_EcsWorkloadStructural/1000/2/8/1/real_time",
            "BM_EcsWorkloadHierarchy/1000/2/8/real_time",
        }
    planned = set()
    completed = set()
    for config, instrumented in itertools.product(("Debug", "Release"), (False, True)):
        label = config + ("-alloc" if instrumented else "-timing")
        if instrumented:
            planned.add(label + "/allocation-probe.json")
        for index, case in enumerate(sorted(selected)):
            for repetition in range(args.repetitions):
                planned.add(f"{label}/{index:03d}-{repetition:02d}.json")
    write_manifest(output, sha, args.smoke, planned, completed)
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
            "smoke": args.smoke,
            "hardware": machine_details((build / "CMakeCache.txt").read_text()),
        }
        for name in ("CMakeCache.txt", "compile_commands.json"):
            (directory / name).write_bytes((build / name).read_bytes())
        (directory / "metadata.json").write_text(json.dumps(metadata, indent=2))
        if instrumented:
            probe = [str(binary), "--benchmark_filter=^BM_EcsAllocationProbe$",
                     "--benchmark_min_time=0.01s", "--benchmark_out_format=json",
                     "--benchmark_out=" + str(directory / "allocation-probe.json")]
            (directory / "allocation-probe-command.json").write_text(json.dumps(probe))
            subprocess.run(probe, check=True)
            validate_probe(json.loads((directory / "allocation-probe.json").read_text()))
            completed.add(label + "/allocation-probe.json")
            write_manifest(output, sha, args.smoke, planned, completed)
        cases = selected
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
                validate_record(json.loads(raw.read_text()), case, instrumented)
                completed.add(str(raw.relative_to(output)))
                write_manifest(output, sha, args.smoke, planned, completed)
    if not write_manifest(output, sha, args.smoke, planned, completed):
        raise RuntimeError("incomplete baseline")


if __name__ == "__main__":
    main()
