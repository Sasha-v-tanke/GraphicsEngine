"""Bounded read-only projections over immutable imported Runs."""

import base64
import binascii
import json
import sqlite3
from contextlib import closing
from datetime import UTC, datetime
from pathlib import Path
from uuid import UUID

from performance_hub.api.errors import ApiError
from performance_hub.application.import_service import ImportServiceError
from performance_hub.application.presets import RunConfig

_MAX_CASE_METRICS = 8


def _database(root: Path) -> Path:
    database = root / "performance-hub.sqlite3"
    if database.is_symlink() or not database.is_file():
        raise OSError("Run storage is unavailable")
    return database


def _connect(root: Path) -> sqlite3.Connection:
    connection = sqlite3.connect(_database(root).as_uri() + "?mode=ro", uri=True, timeout=1)
    connection.row_factory = sqlite3.Row
    return connection


def _encode_cursor(value: dict[str, object]) -> str:
    payload = json.dumps(value, separators=(",", ":"), sort_keys=True).encode("utf-8")
    return base64.urlsafe_b64encode(payload).decode("ascii").rstrip("=")


def _decode_cursor(cursor: str | None, expected: set[str]) -> dict[str, object] | None:
    if cursor is None:
        return None
    if not cursor or len(cursor) > 2048:
        raise ApiError(422, "invalid_cursor", "Cursor is invalid")
    try:
        raw = base64.b64decode(cursor + "=" * (-len(cursor) % 4), altchars=b"-_", validate=True)
        if base64.urlsafe_b64encode(raw).decode("ascii").rstrip("=") != cursor:
            raise ValueError("non-canonical cursor")
        value = json.loads(raw)
        if (
            not isinstance(value, dict)
            or set(value) != expected | {"v"}
            or type(value["v"]) is not int
            or value["v"] != 1
        ):
            raise ValueError("cursor version or shape")
        return value
    except (binascii.Error, UnicodeDecodeError, ValueError, TypeError):
        raise ApiError(422, "invalid_cursor", "Cursor is invalid or unsupported") from None


def _summary(row: sqlite3.Row) -> dict[str, object]:
    stored = json.loads(row["run_config_json"])
    if not isinstance(stored, dict):
        raise ValueError("Run metadata is invalid")
    snapshot = stored.get("runner_snapshot")
    config = RunConfig.model_validate(snapshot) if isinstance(snapshot, dict) else None
    job_id = None
    if config is not None:
        try:
            job_id = UUID(row["job_id"])
        except (ValueError, TypeError):
            job_id = None
    return {
        "run_id": UUID(row["run_id"]),
        "job_id": job_id,
        "source": row["source"],
        "status": row["status"],
        "started_at": row["started_at_utc"],
        "ended_at": row["ended_at_utc"],
        "preset_id": config.preset_id if config is not None else None,
        "revision": config.revision if config is not None else None,
        "git_commit": row["git_revision"] or None,
        "build_profile": config.build_profile if config is not None else None,
        "case_count": row["case_count"],
    }


def list_runs(root: Path, limit: int, cursor: str | None) -> dict[str, object]:
    position = _decode_cursor(cursor, {"started_at", "run_id"})
    parameters: tuple[object, ...] = ()
    seek = ""
    if position is not None:
        started_at = position["started_at"]
        run_id = position["run_id"]
        if not isinstance(started_at, str) or not isinstance(run_id, str):
            raise ApiError(422, "invalid_cursor", "Cursor is invalid")
        try:
            timestamp = datetime.fromisoformat(started_at.replace("Z", "+00:00"))
            parsed_id = UUID(run_id)
            if timestamp.utcoffset() != UTC.utcoffset(timestamp) or str(parsed_id) != run_id:
                raise ValueError("invalid cursor key")
        except ValueError:
            raise ApiError(422, "invalid_cursor", "Cursor is invalid") from None
        seek = " AND (started_at_utc < ? OR (started_at_utc = ? AND run_id < ?))"
        parameters = (started_at, started_at, run_id)

    query = (
        "SELECT run_id,source,status,started_at_utc,ended_at_utc,job_id,git_revision,"
        "run_config_json,(SELECT COUNT(*) FROM run_cases c WHERE c.run_id=r.run_id) AS case_count "
        "FROM runs r WHERE source='import' AND status='completed'"
        + seek
        + " ORDER BY started_at_utc DESC,run_id DESC LIMIT ?"
    )
    try:
        with closing(_connect(root)) as db:
            db.execute("BEGIN")
            rows = db.execute(query, (*parameters, limit + 1)).fetchall()
        has_more = len(rows) > limit
        selected = rows[:limit]
        items = [_summary(row) for row in selected]
        next_cursor = None
        if has_more and selected:
            last = selected[-1]
            next_cursor = _encode_cursor(
                {"v": 1, "started_at": last["started_at_utc"], "run_id": last["run_id"]}
            )
        return {"items": items, "next_cursor": next_cursor}
    except (sqlite3.Error, KeyError, TypeError, ValueError) as error:
        raise OSError("Run storage is unavailable") from error


def _case_cursor(cursor: str | None, run_id: UUID) -> str | None:
    value = _decode_cursor(cursor, {"case_key", "run_id"})
    if value is None:
        return None
    case_key = value["case_key"]
    cursor_run_id = value["run_id"]
    if not isinstance(cursor_run_id, str) or cursor_run_id != str(run_id):
        raise ApiError(422, "invalid_cursor", "Case cursor belongs to a different Run")
    if not isinstance(case_key, str) or len(case_key) > 1024:
        raise ApiError(422, "invalid_cursor", "Case cursor is invalid")
    try:
        parsed = json.loads(case_key)
        if (
            not isinstance(parsed, list)
            or len(parsed) != 2
            or not isinstance(parsed[0], str)
            or parsed[1] not in ("cpu", "real", "manual")
            or json.dumps(parsed, separators=(",", ":"), ensure_ascii=False) != case_key
        ):
            raise ValueError("invalid case key")
    except (ValueError, TypeError):
        raise ApiError(422, "invalid_cursor", "Case cursor is invalid") from None
    return case_key


def _case_metrics(
    db: sqlite3.Connection, run_id: str, case_key: str, original_units: dict
) -> tuple[list[dict[str, object]], bool]:
    count = db.execute(
        "SELECT COUNT(*) FROM ("
        "SELECT metric_id FROM metric_samples WHERE run_id=? AND case_key=? "
        "UNION SELECT metric_id FROM metric_aggregates WHERE run_id=? AND case_key=?)",
        (run_id, case_key, run_id, case_key),
    ).fetchone()[0]
    rows = db.execute(
        "WITH metric_ids AS ("
        "SELECT metric_id FROM ("
        "SELECT metric_id FROM metric_samples WHERE run_id=? AND case_key=? "
        "UNION SELECT metric_id FROM metric_aggregates WHERE run_id=? AND case_key=?) "
        "ORDER BY metric_id LIMIT ?), "
        "chosen AS ("
        "SELECT d.metric_id,a.value,d.unit,'aggregate' AS kind,a.aggregate_name AS detail "
        "FROM metric_ids m JOIN metric_descriptors d USING(metric_id) "
        "JOIN metric_aggregates a ON a.metric_id=m.metric_id AND a.run_id=? "
        "AND a.case_key=? AND a.aggregate_name='mean' "
        "UNION ALL "
        "SELECT d.metric_id,s.value,d.unit,'sample' AS kind,CAST(s.repetition AS TEXT) AS detail "
        "FROM metric_ids m JOIN metric_descriptors d USING(metric_id) "
        "JOIN metric_samples s ON s.metric_id=m.metric_id AND s.run_id=? AND s.case_key=? "
        "AND s.repetition=(SELECT MIN(s2.repetition) FROM metric_samples s2 "
        "WHERE s2.run_id=? AND s2.case_key=? AND s2.metric_id=m.metric_id) "
        "WHERE NOT EXISTS (SELECT 1 FROM metric_aggregates a WHERE a.run_id=? "
        "AND a.case_key=? AND a.metric_id=m.metric_id AND a.aggregate_name='mean') "
        "UNION ALL "
        "SELECT d.metric_id,a.value,d.unit,'aggregate' AS kind,a.aggregate_name AS detail "
        "FROM metric_ids m JOIN metric_descriptors d USING(metric_id) "
        "JOIN metric_aggregates a ON a.metric_id=m.metric_id AND a.run_id=? AND a.case_key=? "
        "AND a.aggregate_name=(SELECT MIN(a2.aggregate_name) FROM metric_aggregates a2 "
        "WHERE a2.run_id=? AND a2.case_key=? AND a2.metric_id=m.metric_id) "
        "WHERE NOT EXISTS (SELECT 1 FROM metric_aggregates a WHERE a.run_id=? "
        "AND a.case_key=? AND a.metric_id=m.metric_id AND a.aggregate_name='mean') "
        "AND NOT EXISTS (SELECT 1 FROM metric_samples s WHERE s.run_id=? "
        "AND s.case_key=? AND s.metric_id=m.metric_id)) "
        "SELECT metric_id,value,unit,kind,detail FROM chosen "
        "ORDER BY metric_id LIMIT ?",
        (
            run_id,
            case_key,
            run_id,
            case_key,
            _MAX_CASE_METRICS + 1,
            run_id,
            case_key,
            run_id,
            case_key,
            run_id,
            case_key,
            run_id,
            case_key,
            run_id,
            case_key,
            run_id,
            case_key,
            run_id,
            case_key,
            run_id,
            case_key,
            _MAX_CASE_METRICS,
        ),
    ).fetchall()
    metrics = []
    for row in rows:
        kind = row["kind"]
        detail = row["detail"]
        metrics.append(
            {
                "metric_id": row["metric_id"],
                "value": row["value"],
                "unit": row["unit"],
                "original_unit": original_units.get((case_key, row["metric_id"], detail)),
                "kind": kind,
                "repetition": int(detail) if kind == "sample" else None,
                "aggregate_name": detail if kind == "aggregate" else None,
            }
        )
    return metrics, count > _MAX_CASE_METRICS


def read_run(
    root: Path, run_id: UUID, case_limit: int = 50, case_cursor: str | None = None
) -> dict[str, object]:
    after = _case_cursor(case_cursor, run_id)
    try:
        with closing(_connect(root)) as db:
            db.execute("BEGIN")
            row = db.execute(
                "SELECT run_id,source,status,started_at_utc,ended_at_utc,job_id,git_revision,"
                "run_config_json,(SELECT COUNT(*) FROM run_cases c "
                "WHERE c.run_id=r.run_id) AS case_count "
                "FROM runs r WHERE run_id=? AND source='import' AND status='completed'",
                (str(run_id),),
            ).fetchone()
            if row is None:
                raise LookupError(run_id)
            stored = json.loads(row["run_config_json"])
            if not isinstance(stored, dict):
                raise ValueError("Run metadata is invalid")
            snapshot = stored.get("runner_snapshot")
            config = RunConfig.model_validate(snapshot) if isinstance(snapshot, dict) else None
            metric_snapshot = stored.get("metric_snapshot", {})
            if not isinstance(metric_snapshot, dict):
                raise ValueError("Run metric metadata is invalid")
            units = {
                (case_key, metric_id, str(repetition)): unit
                for case_key, metric_id, repetition, unit in metric_snapshot.get(
                    "original_units", []
                )
            }
            summary = _summary(row)
            seek = " AND case_key > ?" if after is not None else ""
            parameters = (str(run_id), after) if after is not None else (str(run_id),)
            cases = db.execute(
                "SELECT case_key,outcome FROM run_cases WHERE run_id=?"
                + seek
                + " ORDER BY case_key LIMIT ?",
                (*parameters, case_limit + 1),
            ).fetchall()
            has_more = len(cases) > case_limit
            selected = cases[:case_limit]
            items = []
            for case in selected:
                case_key = case["case_key"]
                name, time_source = json.loads(case_key)
                metrics, metrics_truncated = _case_metrics(db, str(run_id), case_key, units)
                items.append(
                    {
                        "case_key": case_key,
                        "name": name,
                        "time_source": time_source,
                        "outcome": case["outcome"],
                        "metrics": metrics,
                        "metrics_truncated": metrics_truncated,
                    }
                )
            next_case_cursor = None
            if has_more and selected:
                next_case_cursor = _encode_cursor(
                    {
                        "v": 1,
                        "case_key": selected[-1]["case_key"],
                        "run_id": str(run_id),
                    }
                )
        return {
            "summary": summary,
            "config": config.model_dump(mode="json") if config is not None else None,
            "cases": items,
            "next_case_cursor": next_case_cursor,
        }
    except LookupError:
        raise
    except (sqlite3.Error, KeyError, TypeError, ValueError, ImportServiceError) as error:
        raise OSError("Run storage is unavailable") from error
