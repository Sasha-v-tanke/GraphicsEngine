"""Validate Google Benchmark JSON without conflating samples and aggregate rows."""

import json
import math
from dataclasses import dataclass
from decimal import Decimal, InvalidOperation
from pathlib import Path
from typing import Any, Literal
from urllib.parse import quote

MAX_REPORT_BYTES = 64 * 1024 * 1024
TIME_TO_NS = {
    "ns": Decimal(1),
    "us": Decimal(1000),
    "ms": Decimal(1000000),
    "s": Decimal(1000000000),
}
CONTEXT_FIELDS = (
    "date",
    "git",
    "build",
    "host_name",
    "num_cpus",
    "mhz_per_cpu",
    "library_build_type",
    "compiler",
    "git_commit",
    "git_branch",
    "git_dirty",
    "build_type",
    "os",
    "os_release",
    "architecture",
    "build_profile",
    "cpu",
    "gpu",
    "machine_name",
    "tags",
)
COUNTER_UNITS = {
    "bytes_per_second": ("bytes/s", "data_rate"),
    "items_per_second": ("items/s", "item_rate"),
}


class ReportError(ValueError):
    def __init__(
        self, code: Literal["invalid_json", "invalid_schema", "invalid_value"], detail: str
    ):
        self.code = code
        super().__init__(detail)


@dataclass(frozen=True)
class MetricDescriptor:
    metric_id: str
    group_path: str
    unit: str
    direction: Literal["minimize", "maximize", "neutral"]
    source: str
    dimension: str
    aggregates: tuple[str, ...]


@dataclass(frozen=True)
class MetricValue:
    case_key: str
    metric_id: str
    value: float
    original_unit: str
    repetition: int | None = None
    aggregate_name: str | None = None


@dataclass(frozen=True)
class RunCase:
    case_key: str
    name: str
    time_source: str
    outcome: Literal["measured", "skipped", "error"]
    error_message: str | None


@dataclass(frozen=True)
class ParsedReport:
    context: dict[str, Any]
    cases: tuple[RunCase, ...]
    descriptors: tuple[MetricDescriptor, ...]
    samples: tuple[MetricValue, ...]
    aggregates: tuple[MetricValue, ...]
    raw: bytes


def _finite(value: Any, label: str) -> float:
    if isinstance(value, bool) or not isinstance(value, (int, float)):
        raise ReportError("invalid_value", f"{label} must be a finite number")
    try:
        number = float(Decimal(str(value)))
    except (InvalidOperation, OverflowError, ValueError):
        raise ReportError("invalid_value", f"{label} must be a finite number") from None
    if not math.isfinite(number):
        raise ReportError("invalid_value", f"{label} must be a finite number")
    return number


def _time(value: Any, unit: str, label: str) -> float:
    if unit not in TIME_TO_NS:
        raise ReportError("invalid_schema", f"Unsupported time unit: {unit}")
    number = _finite(value, label)
    try:
        canonical = float(Decimal(str(number)) * TIME_TO_NS[unit])
    except (InvalidOperation, OverflowError, ValueError):
        raise ReportError("invalid_value", f"{label} cannot be converted to ns") from None
    return _finite(canonical, label)


def parse_report(raw: bytes) -> ParsedReport:
    if not raw or len(raw) > MAX_REPORT_BYTES:
        raise ReportError("invalid_schema", "Report is empty or exceeds 64 MiB")
    try:
        document = json.loads(
            raw, parse_constant=lambda value: (_ for _ in ()).throw(ValueError(value))
        )
    except (UnicodeDecodeError, json.JSONDecodeError, ValueError):
        raise ReportError("invalid_json", "Report is not valid JSON") from None
    if not isinstance(document, dict) or not isinstance(document.get("benchmarks"), list):
        raise ReportError("invalid_schema", "Expected a Google Benchmark benchmarks array")
    context = document.get("context", {})
    if not isinstance(context, dict):
        raise ReportError("invalid_schema", "context must be an object")
    if context.get("json_schema_version", 1) != 1:
        raise ReportError("invalid_schema", "Unsupported Google Benchmark JSON schema version")
    known_context = {key: context[key] for key in CONTEXT_FIELDS if key in context}
    cases: dict[str, RunCase] = {}
    descriptors: dict[str, MetricDescriptor] = {}
    samples: list[MetricValue] = []
    aggregates: list[MetricValue] = []
    repetitions: dict[tuple[str, str], int] = {}
    used_repetitions: set[tuple[str, str, int]] = set()
    for row_index, row in enumerate(document["benchmarks"]):
        if not isinstance(row, dict):
            raise ReportError("invalid_schema", f"benchmarks[{row_index}] must be an object")
        name = row.get("run_name", row.get("name"))
        if not isinstance(name, str) or not name or "\0" in name:
            raise ReportError("invalid_schema", f"benchmarks[{row_index}] has no name")
        run_type = row.get("run_type", "iteration")
        if run_type not in ("iteration", "aggregate"):
            raise ReportError("invalid_schema", f"Unknown run_type: {run_type}")
        aggregate_name = row.get("aggregate_name")
        if run_type == "aggregate":
            if not isinstance(aggregate_name, str) or not aggregate_name:
                raise ReportError("invalid_schema", "Aggregate row has no aggregate_name")
            if "run_name" not in row and name.endswith("_" + aggregate_name):
                name = name[: -len(aggregate_name) - 1]
        elif aggregate_name is not None:
            raise ReportError("invalid_schema", "Iteration row has aggregate_name")
        if aggregate_name is not None and aggregate_name not in ("mean", "median", "stddev", "cv"):
            raise ReportError("invalid_schema", f"Unsupported aggregate: {aggregate_name}")
        aggregate_unit = row.get("aggregate_unit", "time")
        if run_type == "aggregate" and aggregate_unit not in ("time", "percentage"):
            raise ReportError("invalid_schema", f"Unsupported aggregate unit: {aggregate_unit}")
        if aggregate_unit == "percentage" and aggregate_name != "cv":
            raise ReportError("invalid_schema", "Percentage aggregate must be cv")
        time_source = row.get("time_source", "cpu")
        if time_source not in ("cpu", "real", "manual"):
            raise ReportError("invalid_schema", f"Unknown time_source: {time_source}")
        case_key = json.dumps([name, time_source], separators=(",", ":"), ensure_ascii=False)
        skipped = row.get("skipped", False)
        if skipped not in (False, True):
            raise ReportError("invalid_schema", "skipped must be a boolean")
        error_message = row.get("error_occurred", False)
        if error_message not in (False, True):
            raise ReportError("invalid_schema", "error_occurred must be a boolean")
        outcome = "error" if error_message else "skipped" if skipped else "measured"
        message = row.get("error_message")
        if message is not None and not isinstance(message, str):
            raise ReportError("invalid_schema", "error_message must be a string")
        previous = cases.get(case_key)
        if previous is not None and previous.outcome != outcome:
            raise ReportError("invalid_schema", "Mixed outcomes for one benchmark case")
        cases[case_key] = RunCase(case_key, name, time_source, outcome, message)
        if outcome != "measured":
            continue
        unit = row.get("time_unit")
        if not isinstance(unit, str) or unit not in TIME_TO_NS:
            raise ReportError("invalid_schema", "Measured row has no supported time_unit")
        for field in ("cpu_time", "real_time"):
            if field not in row:
                raise ReportError("invalid_schema", f"Measured row has no {field}")
        if "iterations" not in row or type(row["iterations"]) is not int or row["iterations"] < 1:
            raise ReportError("invalid_schema", "Measured row has invalid iterations")
        counters = row.get("counters", {})
        if not isinstance(counters, dict):
            raise ReportError("invalid_schema", "counters must be an object")
        reserved = {
            "name",
            "run_name",
            "run_type",
            "aggregate_name",
            "time_source",
            "skipped",
            "error_occurred",
            "error_message",
            "time_unit",
            "iterations",
            "repetitions",
            "threads",
            "family_index",
            "per_family_instance_index",
            "repetition_index",
            "cpu_time",
            "real_time",
            "counters",
            "label",
            "aggregate_unit",
            "complexity",
        }
        flat_counters = {
            key: value
            for key, value in row.items()
            if key not in reserved and (key in COUNTER_UNITS or type(value) in (int, float))
        }
        if counters.keys() & (reserved | flat_counters.keys()):
            raise ReportError("invalid_schema", "Counter collides with a report field")
        metrics = {
            "cpu_time": row["cpu_time"],
            "real_time": row["real_time"],
            **flat_counters,
            **counters,
        }
        for field, raw_value in metrics.items():
            if not isinstance(field, str) or not field:
                raise ReportError("invalid_schema", "Invalid counter name")
            is_time = field in ("cpu_time", "real_time")
            is_cv = aggregate_name == "cv"
            field_id = quote(field, safe="")
            # A literal counter called x.cv must not share identity with the CV of x.
            if field_id.endswith(".cv"):
                field_id = field_id[:-3] + "%2Ecv"
            metric_id = (
                "google-benchmark.v1/" + case_key + "/" + field_id + (".cv" if is_cv else "")
            )
            value = (
                _time(raw_value, unit, field)
                if is_time and not is_cv
                else _finite(raw_value, field)
            )
            direction = (
                "minimize"
                if is_time and not is_cv
                else "maximize"
                if field in COUNTER_UNITS and not is_cv
                else "neutral"
            )
            canonical_unit, dimension = (
                ("1", "ratio")
                if is_cv
                else ("ns", "time")
                if is_time
                else COUNTER_UNITS.get(field, ("1", "unspecified"))
            )
            source = "time" if is_time else "counter"
            benchmark = name.split("/", 1)[0]
            subsystem = benchmark.removeprefix("BM_").split("_", 1)[0]
            group_path = json.dumps(
                [subsystem, benchmark, name, time_source, field_id + (".cv" if is_cv else "")],
                separators=(",", ":"),
                ensure_ascii=False,
            )
            descriptor = MetricDescriptor(
                metric_id,
                group_path,
                canonical_unit,
                direction,
                source,
                dimension,
                ("cv",) if is_cv else ("mean", "median", "stddev"),
            )
            old = descriptors.get(metric_id)
            if old is not None and old != descriptor:
                raise ReportError("invalid_schema", "Conflicting metric descriptor")
            descriptors[metric_id] = descriptor
            if run_type == "aggregate":
                aggregates.append(
                    MetricValue(
                        case_key,
                        metric_id,
                        value,
                        "ratio" if is_cv else unit if is_time else canonical_unit,
                        aggregate_name=aggregate_name,
                    )
                )
            else:
                key = (case_key, metric_id)
                repetition = row.get("repetition_index", repetitions.get(key, 0))
                if type(repetition) is not int or repetition < 0 or repetition > 2147483647:
                    raise ReportError("invalid_schema", "Invalid repetition_index")
                if (case_key, metric_id, repetition) in used_repetitions:
                    raise ReportError("invalid_schema", "Duplicate repetition_index")
                used_repetitions.add((case_key, metric_id, repetition))
                repetitions[key] = repetition + 1
                samples.append(
                    MetricValue(
                        case_key,
                        metric_id,
                        value,
                        unit if is_time else canonical_unit,
                        repetition=repetition,
                    )
                )
    return ParsedReport(
        known_context,
        tuple(cases.values()),
        tuple(descriptors.values()),
        tuple(samples),
        tuple(aggregates),
        raw,
    )


def parse_file(path: Path) -> ParsedReport:
    with path.open("rb") as file:
        raw = file.read(MAX_REPORT_BYTES + 1)
    return parse_report(raw)
