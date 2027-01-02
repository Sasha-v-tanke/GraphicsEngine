"""Bounded read-only numeric comparisons over immutable native Run history."""

import json
import math
import sqlite3
from collections import defaultdict
from contextlib import closing
from pathlib import Path
from typing import Any
from uuid import UUID

from performance_hub.api.errors import ApiError

_MAX_RUNS = 10
_MAX_FILTER_ITEMS = 100
_MAX_SAMPLE_ROWS = 50_000
_MAX_RESULT_ROWS = 5_000
_MAX_RESPONSE_BYTES = 1024 * 1024


def _database(root: Path) -> Path:
    path = root.absolute()
    if path.is_symlink() or not path.is_dir():
        raise OSError("Run storage root is unavailable")
    database = path / "performance-hub.sqlite3"
    if database.is_symlink() or not database.is_file():
        raise OSError("Run database is unavailable")
    return database


def _group_path(raw: str) -> tuple[str, ...]:
    try:
        value = json.loads(raw)
    except (TypeError, ValueError):
        raise ApiError(
            503, "invalid_metric_descriptor", "Stored metric descriptor is invalid"
        ) from None
    if (
        not isinstance(value, list)
        or len(value) < 4
        or any(not isinstance(part, str) or not part for part in value)
    ):
        raise ApiError(503, "invalid_metric_descriptor", "Stored metric descriptor is invalid")
    if len(value) == 5:
        return value[0], value[1], f"{value[2]} [{value[3]}]", value[4]
    return tuple(value)


def query_comparisons(
    root: Path,
    run_ids: tuple[UUID, ...],
    case_keys: tuple[str, ...] = (),
    metric_ids: tuple[str, ...] = (),
) -> dict[str, Any]:
    """Compare arithmetic means of raw repetitions; persisted aggregates are never samples."""
    if not 2 <= len(run_ids) <= _MAX_RUNS:
        raise ApiError(422, "invalid_run_selection", "Select between 2 and 10 Runs")
    normalized_ids = tuple(str(run_id) for run_id in run_ids)
    if len(set(normalized_ids)) != len(normalized_ids):
        raise ApiError(422, "duplicate_run_id", "RunIds must be unique and retain input order")
    if len(case_keys) > _MAX_FILTER_ITEMS or len(metric_ids) > _MAX_FILTER_ITEMS:
        raise ApiError(422, "filter_too_large", "Comparison filters are limited to 100 values")
    if len(set(case_keys)) != len(case_keys) or len(set(metric_ids)) != len(metric_ids):
        raise ApiError(422, "duplicate_filter_value", "Comparison filter values must be unique")
    for key in case_keys:
        try:
            case = json.loads(key)
            is_canonical = (
                isinstance(case, list)
                and len(case) == 2
                and isinstance(case[0], str)
                and case[1] in ("cpu", "real", "manual")
                and json.dumps(case, separators=(",", ":"), ensure_ascii=False) == key
                and len(key.encode("utf-8")) <= 1024
            )
        except (TypeError, ValueError):
            is_canonical = False
        if not is_canonical:
            raise ApiError(
                422, "invalid_case_filter", "Case keys must be canonical benchmark identities"
            )
    if any(not metric or len(metric.encode("utf-8")) > 512 for metric in metric_ids):
        raise ApiError(422, "invalid_metric_filter", "Metric IDs must be non-empty and bounded")

    database = _database(root)
    placeholders = ",".join("?" for _ in normalized_ids)
    try:
        with closing(sqlite3.connect(database.as_uri() + "?mode=ro", uri=True, timeout=5)) as db:
            db.row_factory = sqlite3.Row
            db.execute("PRAGMA query_only=ON")
            db.execute("BEGIN")
            runs = {
                row["run_id"]: row
                for row in db.execute(
                    f"SELECT run_id,status,source,run_config_json FROM runs "
                    f"WHERE run_id IN ({placeholders})",
                    normalized_ids,
                )
            }
            if any(run_id not in runs for run_id in normalized_ids):
                raise ApiError(404, "run_not_found", "One or more selected Runs do not exist")

            case_params: list[Any] = list(normalized_ids)
            case_filter = ""
            if case_keys:
                marks = ",".join("?" for _ in case_keys)
                case_filter = f" AND case_key IN ({marks})"
                case_params.extend(case_keys)
            cases: dict[tuple[str, str], str] = {}
            for row in db.execute(
                f"SELECT run_id,case_key,outcome FROM run_cases "
                f"WHERE run_id IN ({placeholders}){case_filter} ORDER BY run_id,case_key",
                case_params,
            ):
                cases[(row["run_id"], row["case_key"])] = row["outcome"]

            metric_filter = ""
            sample_params: list[Any] = list(normalized_ids)
            if case_keys:
                marks = ",".join("?" for _ in case_keys)
                metric_filter += f" AND s.case_key IN ({marks})"
                sample_params.extend(case_keys)
            if metric_ids:
                marks = ",".join("?" for _ in metric_ids)
                metric_filter += f" AND s.metric_id IN ({marks})"
                sample_params.extend(metric_ids)
            samples = db.execute(
                f"SELECT s.run_id,s.case_key,s.metric_id,s.repetition,s.value,"
                f"d.group_path,d.unit,d.optimization,d.allowed_aggregates "
                f"FROM metric_samples s JOIN run_cases c "
                f"ON c.run_id=s.run_id AND c.case_key=s.case_key "
                f"JOIN metric_descriptors d ON d.metric_id=s.metric_id "
                f"WHERE s.run_id IN ({placeholders}) AND c.outcome='measured' "
                f"{metric_filter} ORDER BY s.case_key,s.metric_id,s.run_id,s.repetition LIMIT ?",
                (*sample_params, _MAX_SAMPLE_ROWS + 1),
            ).fetchall()
            if len(samples) > _MAX_SAMPLE_ROWS:
                raise ApiError(413, "comparison_too_large", "Comparison exceeds sample scan limit")
            aggregate_rows = db.execute(
                f"SELECT a.run_id,a.case_key,a.metric_id,d.group_path,d.unit,"
                f"d.optimization,d.allowed_aggregates FROM metric_aggregates a "
                f"JOIN run_cases c ON c.run_id=a.run_id AND c.case_key=a.case_key "
                f"JOIN metric_descriptors d ON d.metric_id=a.metric_id "
                f"WHERE a.run_id IN ({placeholders}) AND c.outcome='measured' "
                f"{metric_filter.replace('s.', 'a.')} "
                f"ORDER BY a.case_key,a.metric_id,a.run_id LIMIT ?",
                (*sample_params, _MAX_RESULT_ROWS + 1),
            ).fetchall()
            if len(aggregate_rows) > _MAX_RESULT_ROWS:
                raise ApiError(
                    413, "comparison_too_large", "Comparison aggregate inventory exceeds row limit"
                )

            metadata_by_run: dict[str, dict[str, tuple[str, str]]] = {}
            for run_id, run in runs.items():
                try:
                    config = json.loads(run["run_config_json"])
                    descriptors = config.get("metric_snapshot", {}).get("descriptors", {})
                    metadata_by_run[run_id] = {
                        metric_id: (values[0], values[1])
                        for metric_id, values in descriptors.items()
                        if isinstance(metric_id, str)
                        and isinstance(values, list)
                        and len(values) == 2
                        and all(isinstance(value, str) and value for value in values)
                    }
                except (TypeError, ValueError, AttributeError):
                    metadata_by_run[run_id] = {}

            accumulators: dict[tuple[Any, ...], dict[str, list[float]]] = defaultdict(
                lambda: defaultdict(list)
            )
            descriptors_by_identity: dict[tuple[Any, ...], dict[str, Any]] = {}
            aggregate_presence: set[tuple[tuple[Any, ...], str]] = set()
            for sample in samples:
                run_id = sample["run_id"]
                metadata = metadata_by_run[run_id].get(sample["metric_id"])
                source, dimension = metadata if metadata is not None else ("unknown", "unknown")
                identity = (
                    sample["case_key"],
                    sample["metric_id"],
                    sample["unit"],
                    source,
                    dimension,
                )
                value = float(sample["value"])
                if not math.isfinite(value):
                    raise ApiError(503, "invalid_metric_value", "Stored metric value is not finite")
                accumulators[identity][run_id].append(value)
                descriptors_by_identity[identity] = {
                    "case_key": sample["case_key"],
                    "metric_id": sample["metric_id"],
                    "unit": sample["unit"],
                    "direction": sample["optimization"],
                    "allowed": tuple(
                        item for item in sample["allowed_aggregates"].split(",") if item
                    ),
                    "group_path": _group_path(sample["group_path"]),
                    "source": source,
                    "dimension": dimension,
                }
            for aggregate in aggregate_rows:
                run_id = aggregate["run_id"]
                metadata = metadata_by_run[run_id].get(aggregate["metric_id"])
                source, dimension = metadata if metadata is not None else ("unknown", "unknown")
                identity = (
                    aggregate["case_key"],
                    aggregate["metric_id"],
                    aggregate["unit"],
                    source,
                    dimension,
                )
                aggregate_presence.add((identity, run_id))
                if identity not in descriptors_by_identity:
                    descriptors_by_identity[identity] = {
                        "case_key": aggregate["case_key"],
                        "metric_id": aggregate["metric_id"],
                        "unit": aggregate["unit"],
                        "direction": aggregate["optimization"],
                        "allowed": tuple(
                            item for item in aggregate["allowed_aggregates"].split(",") if item
                        ),
                        "group_path": _group_path(aggregate["group_path"]),
                        "source": source,
                        "dimension": dimension,
                    }

            identities = sorted(
                descriptors_by_identity,
                key=lambda item: (descriptors_by_identity[item]["group_path"], *item),
            )
            if len(identities) > _MAX_RESULT_ROWS:
                raise ApiError(413, "comparison_too_large", "Comparison exceeds row limit")

            result_rows: list[dict[str, Any]] = []
            for identity in identities:
                descriptor = descriptors_by_identity[identity]
                supported = "mean" in descriptor["allowed"]
                values: dict[str, float] = {}
                counts: dict[str, int] = {}
                for run_id, repetitions in accumulators[identity].items():
                    if supported:
                        values[run_id] = math.fsum(repetitions) / len(repetitions)
                        counts[run_id] = len(repetitions)
                direction = descriptor["direction"]
                candidates = list(values.values())
                best = (
                    min(candidates)
                    if candidates and direction == "minimize"
                    else max(candidates)
                    if candidates and direction == "maximize"
                    else None
                )
                columns: list[dict[str, Any]] = []
                for run_id in normalized_ids:
                    value = values.get(run_id)
                    if value is not None:
                        status = "measured"
                    elif not supported:
                        status = "unsupported_aggregation"
                    elif (run_id, descriptor["case_key"]) not in cases:
                        status = "missing_case"
                    elif cases[(run_id, descriptor["case_key"])] != "measured":
                        status = "case_not_measured"
                    elif (identity, run_id) in aggregate_presence:
                        status = "no_repetitions"
                    else:
                        status = "missing_metric"
                    winner = value is not None and best is not None and value == best
                    delta = value - best if value is not None and best is not None else None
                    columns.append(
                        {
                            "run_id": run_id,
                            "value": value,
                            "status": status,
                            "sample_count": counts.get(run_id, 0),
                            "is_winner": winner,
                            "delta_absolute": delta,
                            "delta_percent": (
                                delta / abs(best) * 100 if delta is not None and best != 0 else None
                            ),
                        }
                    )
                result_rows.append(
                    {
                        "case_key": descriptor["case_key"],
                        "metric_id": descriptor["metric_id"],
                        "group_path": descriptor["group_path"],
                        "unit": descriptor["unit"],
                        "source": descriptor["source"],
                        "dimension": descriptor["dimension"],
                        "direction": direction,
                        "aggregation": "mean",
                        "best_value": best,
                        "columns": columns,
                    }
                )

            response = {
                "schema_version": 1,
                "aggregation": "mean",
                "run_ids": list(normalized_ids),
                "rows": result_rows,
            }
            encoded = json.dumps(response, separators=(",", ":"), ensure_ascii=False).encode(
                "utf-8"
            )
            if len(encoded) > _MAX_RESPONSE_BYTES:
                raise ApiError(413, "comparison_too_large", "Comparison response exceeds 1 MiB")
            return response
    except ApiError:
        raise
    except (OSError, sqlite3.Error, KeyError, TypeError, ValueError, OverflowError) as error:
        raise ApiError(
            503, "comparison_storage_unavailable", "Comparison storage is unavailable"
        ) from error
