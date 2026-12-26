"""Read-only, bounded v2 Run history queries with signed snapshot cursors."""

import base64
import binascii
import hashlib
import hmac
import json
import os
import re
import sqlite3
import stat
import unicodedata
from contextlib import closing
from datetime import UTC, datetime
from pathlib import Path
from typing import Any
from uuid import UUID

from performance_hub.api.errors import ApiError

_CURSOR_VERSION = 1
_MAX_CURSOR_BYTES = 2048
_MAX_LIMIT = 100
_TAG_KEY = re.compile(r"[a-z0-9][a-z0-9._-]{0,63}\Z")
_SORTS = {
    "started_at": "started_at_utc",
    "ended_at": "ended_at_utc",
    "status": "status",
    "source": "source",
}
_TERMINAL = ("completed", "failed", "interrupted", "cancelled")


def _database(root: Path) -> Path:
    path = root.absolute()
    if path.is_symlink() or not path.is_dir():
        raise OSError("Run storage root is unavailable")
    database = path / "performance-hub.sqlite3"
    if database.is_symlink() or not database.is_file():
        raise OSError("Run database is unavailable")
    return database


def _cursor_key(root: Path) -> bytes:
    key_path = root.absolute() / ".run-history-cursor.key"
    flags = os.O_RDONLY | getattr(os, "O_NOFOLLOW", 0)
    try:
        fd = os.open(key_path, flags)
    except FileNotFoundError:
        create_flags = os.O_WRONLY | os.O_CREAT | os.O_EXCL | getattr(os, "O_NOFOLLOW", 0)
        try:
            fd = os.open(key_path, create_flags, 0o600)
        except FileExistsError:
            fd = os.open(key_path, flags)
        else:
            try:
                key = os.urandom(32)
                remaining = memoryview(key)
                while remaining:
                    written = os.write(fd, remaining)
                    if written <= 0:
                        raise OSError("Cannot persist Run history cursor key")
                    remaining = remaining[written:]
                os.fsync(fd)
                return key
            finally:
                os.close(fd)
    try:
        metadata = os.fstat(fd)
        if not stat.S_ISREG(metadata.st_mode) or stat.S_IMODE(metadata.st_mode) & 0o077:
            raise OSError("Run history cursor key must be a private regular file")
        key = os.read(fd, 33)
        if len(key) != 32:
            raise OSError("Run history cursor key has an invalid size")
        return key
    finally:
        os.close(fd)


def _utc(value: object, field: str) -> str:
    if not isinstance(value, str) or not value:
        raise ApiError(422, "invalid_filter", f"{field} must be an RFC3339 UTC timestamp")
    try:
        parsed = datetime.fromisoformat(value.replace("Z", "+00:00"))
    except ValueError:
        raise ApiError(422, "invalid_filter", f"{field} must be an RFC3339 UTC timestamp") from None
    if parsed.tzinfo is None or parsed.utcoffset() is None:
        raise ApiError(422, "invalid_filter", f"{field} must include a UTC offset")
    return parsed.astimezone(UTC).isoformat(timespec="microseconds").replace("+00:00", "Z")


def _canonical_filters(filters: object) -> tuple[dict[str, Any], str]:
    if filters is None:
        filters = {}
    if not isinstance(filters, dict):
        raise ApiError(422, "invalid_filter", "filters must be a JSON object")
    allowed = {
        "started_at", "source", "status", "preset_id", "preset_revision", "case",
        "git_branch", "git_revision", "git_dirty", "build_profile", "tags",
    }
    unknown = set(filters) - allowed
    if unknown:
        raise ApiError(422, "invalid_filter", "filters contain unknown fields")
    result: dict[str, Any] = {}
    started = filters.get("started_at")
    if started is not None:
        if not isinstance(started, dict) or set(started) - {"from", "to"} or not started:
            raise ApiError(422, "invalid_filter", "started_at must contain from and/or to")
        normalized = {key: _utc(value, f"started_at.{key}") for key, value in started.items()}
        if "from" in normalized and "to" in normalized and normalized["from"] > normalized["to"]:
            raise ApiError(422, "invalid_filter", "started_at.from must not exceed started_at.to")
        result["started_at"] = normalized
    for field in ("source", "status", "git_branch", "git_revision", "build_profile"):
        value = filters.get(field)
        if value is not None:
            if not isinstance(value, str) or not value or len(value) > 256:
                raise ApiError(422, "invalid_filter", f"{field} must be a non-empty bounded string")
            if field == "status" and value not in _TERMINAL:
                raise ApiError(422, "invalid_filter", "status must be a terminal Run status")
            result[field] = value
    if filters.get("preset_id") is not None:
        try:
            result["preset_id"] = str(UUID(str(filters["preset_id"])))
        except (ValueError, TypeError, AttributeError):
            raise ApiError(422, "invalid_filter", "preset_id must be a UUID") from None
    revision = filters.get("preset_revision")
    if revision is not None:
        if type(revision) is not int or revision < 1:
            raise ApiError(422, "invalid_filter", "preset_revision must be a positive integer")
        result["preset_revision"] = revision
    if "preset_revision" in result and "preset_id" not in result:
        raise ApiError(422, "invalid_filter", "preset_revision requires preset_id")
    if "git_dirty" in filters:
        dirty = filters["git_dirty"]
        if dirty is not None and type(dirty) is not bool:
            raise ApiError(422, "invalid_filter", "git_dirty must be boolean or null")
        result["git_dirty"] = dirty
    if filters.get("case") is not None:
        case = filters["case"]
        if not isinstance(case, str) or len(case.encode("utf-8")) > 1024:
            raise ApiError(422, "invalid_filter", "case must be a bounded canonical case key")
        try:
            parsed = json.loads(case)
            if (
                not isinstance(parsed, list)
                or len(parsed) != 2
                or not isinstance(parsed[0], str)
                or parsed[1] not in ("cpu", "real", "manual")
                or json.dumps(parsed, separators=(",", ":"), ensure_ascii=False) != case
            ):
                raise ValueError
        except (ValueError, TypeError):
            raise ApiError(
                422, "invalid_filter", "case must be a canonical case identity"
            ) from None
        result["case"] = case
    if "tags" in filters:
        tags = filters["tags"]
        if not isinstance(tags, list):
            raise ApiError(422, "invalid_filter", "tags must be a list")
        by_key: dict[str, set[str]] = {}
        for tag in tags:
            if not isinstance(tag, dict) or set(tag) != {"key", "values"}:
                raise ApiError(422, "invalid_filter", "each tag requires key and values")
            raw_key, values = tag["key"], tag["values"]
            if not isinstance(raw_key, str):
                raise ApiError(422, "invalid_filter", "tag key must be a string")
            key = raw_key.strip().lower()
            if not _TAG_KEY.fullmatch(key):
                raise ApiError(422, "invalid_filter", "tag key is not canonicalizable")
            if not isinstance(values, list) or not values:
                raise ApiError(422, "invalid_filter", "tag values must be a non-empty list")
            normalized_values = set()
            for value in values:
                if not isinstance(value, str):
                    raise ApiError(422, "invalid_filter", "tag values must be strings")
                normalized = unicodedata.normalize("NFC", value.strip())
                if not normalized or len(normalized.encode("utf-8")) > 256:
                    raise ApiError(
                        422, "invalid_filter", "tag values must be non-empty and at most 256 bytes"
                    )
                normalized_values.add(normalized)
            by_key.setdefault(key, set()).update(normalized_values)
        result["tags"] = [
            {"key": key, "values": sorted(values)} for key, values in sorted(by_key.items())
        ]
    encoded = json.dumps(result, ensure_ascii=False, sort_keys=True, separators=(",", ":"))
    return result, hashlib.sha256(encoded.encode("utf-8")).hexdigest()


def _b64(data: bytes) -> str:
    return base64.urlsafe_b64encode(data).decode("ascii").rstrip("=")


def _unb64(value: str) -> bytes:
    return base64.b64decode(value + "=" * (-len(value) % 4), altchars=b"-_", validate=True)


def _sign_cursor(root: Path, payload: dict[str, Any]) -> str:
    raw = json.dumps(payload, sort_keys=True, separators=(",", ":")).encode("utf-8")
    signature = hmac.new(_cursor_key(root), raw, hashlib.sha256).digest()
    token = f"{_b64(raw)}.{_b64(signature)}"
    if len(token) > _MAX_CURSOR_BYTES:
        raise ApiError(422, "cursor_too_large", "Run history cursor exceeds its size limit")
    return token


def _verify_cursor(root: Path, token: str | None) -> dict[str, Any] | None:
    if token is None:
        return None
    if not token or len(token) > _MAX_CURSOR_BYTES or token.count(".") != 1:
        raise ApiError(422, "invalid_cursor", "Run history cursor is invalid")
    try:
        encoded, signed = token.split(".", 1)
        raw, signature = _unb64(encoded), _unb64(signed)
        expected = hmac.new(_cursor_key(root), raw, hashlib.sha256).digest()
        if _b64(raw) != encoded or _b64(signature) != signed:
            raise ValueError("non-canonical base64")
        if not hmac.compare_digest(signature, expected):
            raise ValueError("signature")
        payload = json.loads(raw)
        if json.dumps(payload, sort_keys=True, separators=(",", ":")).encode("utf-8") != raw:
            raise ValueError("non-canonical JSON")
        if (
            not isinstance(payload, dict)
            or set(payload) != {"v", "filters", "sort", "limit", "high_water", "last"}
            or type(payload["v"]) is not int
            or payload["v"] != _CURSOR_VERSION
            or type(payload["limit"]) is not int
            or type(payload["high_water"]) is not int
            or payload["high_water"] < 0
            or not isinstance(payload["filters"], str)
            or not isinstance(payload["sort"], str)
            or not isinstance(payload["last"], list)
            or len(payload["last"]) != 4
            or payload["sort"] not in {
                "started_at", "-started_at", "ended_at", "-ended_at",
                "status", "-status", "source", "-source",
            }
        ):
            raise ValueError("shape")
        return payload
    except (ValueError, TypeError, UnicodeDecodeError, json.JSONDecodeError, binascii.Error):
        raise ApiError(
            422, "invalid_cursor", "Run history cursor is invalid or has been modified"
        ) from None


def _summary(row: sqlite3.Row) -> dict[str, Any]:
    stored = json.loads(row["run_config_json"])
    if not isinstance(stored, dict):
        raise ValueError("Run metadata is invalid")
    runner_snapshot = stored.get("runner_snapshot")
    preset_id = revision = None
    if isinstance(runner_snapshot, dict):
        preset_id = runner_snapshot.get("preset_id")
        revision = runner_snapshot.get("revision")
    tags = None if row["tags_json"] is None else json.loads(row["tags_json"])
    return {
        "run_id": UUID(row["run_id"]),
        "job_id": UUID(row["canonical_job_id"]) if row["canonical_job_id"] else None,
        "source": row["source"],
        "status": row["status"],
        "created_at": row["created_at_utc"],
        "started_at": row["started_at_utc"],
        "ended_at": row["ended_at_utc"],
        "preset_id": UUID(row["preset_id"]) if row["preset_id"] else (
            UUID(str(preset_id)) if preset_id else None
        ),
        "revision": row["preset_revision"] if row["preset_revision"] is not None else revision,
        "git_branch": row["git_branch"],
        "git_revision": row["git_revision"] or None,
        "git_dirty": None if row["git_dirty"] is None else bool(row["git_dirty"]),
        "build_profile": row["build_profile"],
        "machine_name": row["machine_name"],
        "os": row["os"],
        "architecture": row["architecture"],
        "compiler": row["compiler"],
        "cpu": row["cpu"],
        "gpu": row["gpu"],
        "tags": tags,
        "case_count": row["case_count"],
    }


def list_runs_v2(
    root: Path,
    limit: int,
    sort: str,
    filters: object = None,
    cursor: str | None = None,
) -> dict[str, Any]:
    if type(limit) is not int or not 1 <= limit <= _MAX_LIMIT:
        raise ApiError(422, "invalid_limit", "limit must be between 1 and 100")
    descending = sort.startswith("-")
    field_name = sort[1:] if descending else sort
    if field_name not in _SORTS:
        raise ApiError(422, "invalid_sort", "sort must be started_at, ended_at, status or source")
    field = _SORTS[field_name]
    canonical, digest = _canonical_filters(filters)
    database = _database(root)
    position = _verify_cursor(root, cursor)
    if position is not None and (
        position["filters"] != digest or position["sort"] != sort or position["limit"] != limit
    ):
        raise ApiError(
            422, "cursor_mismatch", "Cursor belongs to a different filter, sort or page size"
        )

    clauses = ["r.status IN ('completed','failed','interrupted','cancelled')"]
    parameters: list[object] = []
    if "started_at" in canonical:
        value = canonical["started_at"]
        if "from" in value:
            clauses.append("r.started_at_utc >= ?")
            parameters.append(value["from"])
        if "to" in value:
            clauses.append("r.started_at_utc <= ?")
            parameters.append(value["to"])
    for key, column in (
        ("source", "source"), ("status", "status"), ("preset_id", "preset_id"),
        ("preset_revision", "preset_revision"), ("git_branch", "git_branch"),
        ("git_revision", "git_revision"), ("git_dirty", "git_dirty"),
        ("build_profile", "build_profile"),
    ):
        if key in canonical:
            if key == "git_dirty" and canonical[key] is None:
                clauses.append("r.git_dirty IS NULL")
            else:
                clauses.append(f"r.{column} = ?")
                parameters.append(canonical[key])
    if "case" in canonical:
        clauses.append(
            "EXISTS (SELECT 1 FROM run_cases c WHERE c.run_id=r.run_id AND c.case_key=?)"
        )
        parameters.append(canonical["case"])
    for tag in canonical.get("tags", []):
        values = tag["values"]
        placeholders = ",".join("?" for _ in values)
        clauses.append(
            "EXISTS (SELECT 1 FROM run_tags t WHERE t.run_id=r.run_id AND t.key=? "
            f"AND t.value IN ({placeholders}))"
        )
        parameters.extend((tag["key"], *values))

    query_filter = " AND ".join(clauses)
    sort_direction = "DESC" if descending else "ASC"
    seek_clause = ""
    if position is None:
        with closing(sqlite3.connect(database.as_uri() + "?mode=ro", uri=True, timeout=1)) as db:
            db.row_factory = sqlite3.Row
            db.execute("BEGIN")
            high_water = db.execute("SELECT COALESCE(MAX(history_seq),0) FROM runs").fetchone()[0]
            rows = db.execute(
                "SELECT r.run_id,r.canonical_job_id,r.source,r.status,r.created_at_utc,"
                "r.started_at_utc,"
                "r.ended_at_utc,r.preset_id,r.preset_revision,r.git_branch,"
                "r.git_revision,r.git_dirty,"
                "r.build_profile,r.machine_name,r.os,r.architecture,r.compiler,"
                "r.cpu,r.gpu,r.tags_json,"
                "(SELECT COUNT(*) FROM run_cases c WHERE c.run_id=r.run_id) AS case_count,"
                "r.run_config_json,r.history_seq "
                f"FROM runs r WHERE {query_filter} AND r.history_seq<=? "
                f"ORDER BY (r.{field} IS NULL) ASC,r.{field} {sort_direction},"
                "r.history_seq DESC,r.run_id DESC LIMIT ?",
                (*parameters, high_water, limit + 1),
            ).fetchall()
    else:
        high_water = position["high_water"]
        last_null, last_value, last_seq, last_id = position["last"]
        if (
            type(last_null) is not bool
            or type(last_seq) is not int
            or not 1 <= last_seq <= high_water
            or not isinstance(last_id, str)
            or (last_null and last_value is not None)
            or (not last_null and not isinstance(last_value, str))
        ):
            raise ApiError(422, "invalid_cursor", "Run history cursor position is invalid")
        try:
            parsed_last_id = UUID(last_id)
            if str(parsed_last_id) != last_id:
                raise ValueError("non-canonical UUID")
        except ValueError:
            raise ApiError(
                422, "invalid_cursor", "Run history cursor position is invalid"
            ) from None
        if last_null:
            seek_clause = (
                f" AND r.{field} IS NULL AND (r.history_seq < ? OR "
                "(r.history_seq = ? AND r.run_id < ?))"
            )
            seek_values = (last_seq, last_seq, last_id)
        else:
            comparison = "<" if descending else ">"
            seek_clause = (
                f" AND ((r.{field} IS NULL) OR (r.{field} IS NOT NULL AND "
                f"(r.{field} {comparison} ? OR (r.{field} = ? AND "
                "(r.history_seq < ? OR (r.history_seq = ? AND r.run_id < ?))))))"
            )
            seek_values = (last_value, last_value, last_seq, last_seq, last_id)
        with closing(sqlite3.connect(database.as_uri() + "?mode=ro", uri=True, timeout=1)) as db:
            db.row_factory = sqlite3.Row
            db.execute("BEGIN")
            rows = db.execute(
                "SELECT r.run_id,r.canonical_job_id,r.source,r.status,r.created_at_utc,"
                "r.started_at_utc,"
                "r.ended_at_utc,r.preset_id,r.preset_revision,r.git_branch,"
                "r.git_revision,r.git_dirty,"
                "r.build_profile,r.machine_name,r.os,r.architecture,r.compiler,"
                "r.cpu,r.gpu,r.tags_json,"
                "(SELECT COUNT(*) FROM run_cases c WHERE c.run_id=r.run_id) AS case_count,"
                "r.run_config_json,r.history_seq "
                f"FROM runs r WHERE {query_filter} AND r.history_seq<=? {seek_clause} "
                f"ORDER BY (r.{field} IS NULL) ASC,r.{field} {sort_direction},"
                "r.history_seq DESC,r.run_id DESC LIMIT ?",
                (*parameters, high_water, *seek_values, limit + 1),
            ).fetchall()

    has_more = len(rows) > limit
    selected = rows[:limit]
    items = [_summary(row) for row in selected]
    next_cursor = None
    if has_more and selected:
        last = selected[-1]
        next_cursor = _sign_cursor(
            root,
            {
                "v": _CURSOR_VERSION,
                "filters": digest,
                "sort": sort,
                "limit": limit,
                "high_water": high_water,
                "last": [
                    last[field] is None,
                    last[field],
                    last["history_seq"],
                    last["run_id"],
                ],
            },
        )
    return {"items": items, "next_cursor": next_cursor}
