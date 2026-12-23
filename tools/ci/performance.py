"""Compare Google Benchmark median timings against an explicit baseline."""

import argparse
import json
import math
from pathlib import Path
from typing import Any

CONTEXT_KEYS = (
    "host_name",
    "num_cpus",
    "cpu_scaling_enabled",
    "caches",
    "library_build_type",
)
UNIT_NS = {"ns": 1, "us": 1000, "ms": 1000000, "s": 1000000000}


def medians(report: dict[str, Any]) -> dict[str, float]:
    cases = set()
    result = {}
    for row in report["benchmarks"]:
        if row.get("error_occurred"):
            raise ValueError("Benchmark reported an error")
        name = row["run_name"]
        cases.add(name)
        if row.get("aggregate_name") != "median":
            continue
        if name in result:
            raise ValueError(f"Duplicate median: {name}")
        value = row["real_time"] * UNIT_NS[row["time_unit"]]
        if not math.isfinite(value) or value <= 0:
            raise ValueError(f"Invalid timing: {name}")
        result[name] = value
    if not result:
        raise ValueError("No median timings; use repeated benchmarks")
    if missing := cases - result.keys():
        raise ValueError(f"Missing median: {', '.join(sorted(missing))}")
    return result


def compare(
    baseline: dict[str, Any], candidate: dict[str, Any], threshold: float
) -> dict[str, Any]:
    if not math.isfinite(threshold) or threshold < 0:
        raise ValueError("Threshold must be finite and non-negative")
    for key in CONTEXT_KEYS:
        left = baseline["context"]
        right = candidate["context"]
        if key not in left or key not in right or left[key] != right[key]:
            raise ValueError(f"Incompatible benchmark context: {key}")
    old = medians(baseline)
    new = medians(candidate)
    if old.keys() != new.keys():
        raise ValueError("Benchmark case inventory differs")
    rows = []
    for case in sorted(old):
        delta = (new[case] - old[case]) / old[case] * 100
        if not math.isfinite(delta):
            raise ValueError(f"Invalid delta: {case}")
        rows.append(
            {
                "case": case,
                "baseline_ns": old[case],
                "candidate_ns": new[case],
                "delta_percent": delta,
                "status": "FAIL" if delta > threshold else "PASS",
            }
        )
    return {
        "threshold_percent": threshold,
        "cases": rows,
        "status": "PASS" if all(row["status"] == "PASS" for row in rows) else "FAIL",
    }


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--baseline", required=True, type=Path)
    parser.add_argument("--candidate", required=True, type=Path)
    parser.add_argument("--threshold-percent", required=True, type=float)
    args = parser.parse_args()
    try:
        result = compare(
            json.loads(args.baseline.read_text()),
            json.loads(args.candidate.read_text()),
            args.threshold_percent,
        )
    except (OSError, KeyError, TypeError, ValueError) as error:
        print(json.dumps({"status": "BLOCKED", "reason": str(error)}, indent=2))
        return 2
    print(json.dumps(result, indent=2))
    return 0 if result["status"] == "PASS" else 1


if __name__ == "__main__":
    raise SystemExit(main())
