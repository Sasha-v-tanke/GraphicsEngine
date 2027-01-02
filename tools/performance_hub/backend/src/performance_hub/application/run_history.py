"""Read-only, bounded v2 Run history queries with signed snapshot cursors."""

import base64
import binascii
import fcntl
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
_DATETIME_FILTER = re.compile(
    r"[0-9]{4}-[0-9]{2}-[0-9]{2}[Tt][0-9]{2}:[0-9]{2}:[0-9]{2}(?:[.,][0-9]+)?"
    r"(?:[Zz]|[+-](?:[01][0-9]|2[0-3]):?[0-5][0-9])\Z"
)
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
    flags = os.O_RDONLY | os.O_NONBLOCK | getattr(os, "O_NOFOLLOW", 0) | getattr(os, "O_CLOEXEC", 0)
    created = False
    try:
        fd = os.open(
            key_path,
            os.O_WRONLY
            | os.O_CREAT
            | os.O_EXCL
            | getattr(os, "O_NOFOLLOW", 0)
            | getattr(os, "O_CLOEXEC", 0),
            0o600,
        )
        created = True
    except FileExistsError:
        fd = os.open(key_path, flags)
    try:
        fcntl.flock(fd, fcntl.LOCK_EX)
        metadata = os.fstat(fd)
        if not stat.S_ISREG(metadata.st_mode) or stat.S_IMODE(metadata.st_mode) & 0o077:
            raise OSError("Run history cursor key must be a private regular file")
        if created:
            key = os.urandom(32)
            remaining = memoryview(key)
            while remaining:
                written = os.write(fd, remaining)
                if written <= 0:
                    raise OSError("Cannot persist Run history cursor key")
                remaining = remaining[written:]
            os.fsync(fd)
            directory_fd = os.open(root, os.O_RDONLY | getattr(os, "O_DIRECTORY", 0))
            try:
                os.fsync(directory_fd)
            finally:
                os.close(directory_fd)
            return key
        key = os.read(fd, 33)
        if len(key) != 32:
            raise OSError("Run history cursor key has an invalid size")
        return key
    finally:
        try:
            fcntl.flock(fd, fcntl.LOCK_UN)
        finally:
            os.close(fd)


def _utc(value: object, field: str) -> str:
    if not isinstance(value, str) or not _DATETIME_FILTER.fullmatch(value):
        raise ApiError(422, "invalid_filter", f"{field} must be an RFC3339 UTC timestamp")
    try:
        normalized_value = value[:10] + "T" + value[11:]
        if normalized_value.endswith(("Z", "z")):
            normalized_value = normalized_value[:-1] + "+00:00"
        parsed = datetime.fromisoformat(normalized_value)
        if parsed.tzinfo is None or parsed.utcoffset() is None:
            raise ValueError("timezone offset is required")
        normalized = parsed.astimezone(UTC)
    except (ValueError, OverflowError):
        raise ApiError(
            422, "invalid_filter", f"{field} is outside the supported UTC datetime range"
        ) from None
    return normalized.isoformat(timespec="microseconds").replace("+00:00", "Z")


def _canonical_filters(filters: object) -> tuple[dict[str, Any], str]:
    if filters is None:
        filters = {}
    if not isinstance(filters, dict):
        raise ApiError(422, "invalid_filter", "filters must be a JSON object")
    allowed = {
        "started_at",
        "source",
        "status",
        "preset_id",
        "preset_revision",
        "case",
        "git_branch",
        "git_revision",
        "git_dirty",
        "build_profile",
        "machine_name",
        "tags",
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
    for field in (
        "source",
        "status",
        "git_branch",
        "git_revision",
        "build_profile",
        "machine_name",
    ):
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
    encoded = json.dumps(
        {"schema_version": 1, "filters": result},
        ensure_ascii=False,
        sort_keys=True,
        separators=(",", ":"),
    )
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
            or set(payload)
            != {"v", "api_version", "filters", "sort", "limit", "high_water", "last"}
            or type(payload["v"]) is not int
            or payload["v"] != _CURSOR_VERSION
            or type(payload["api_version"]) is not int
            or payload["api_version"] != 2
            or type(payload["limit"]) is not int
            or type(payload["high_water"]) is not int
            or payload["high_water"] < 0
            or not isinstance(payload["filters"], str)
            or not isinstance(payload["sort"], str)
            or not isinstance(payload["last"], list)
            or len(payload["last"]) != 4
            or payload["sort"]
            not in {
                "started_at",
                "-started_at",
                "ended_at",
                "-ended_at",
                "status",
                "-status",
                "source",
                "-source",
            }
        ):
            raise ValueError("shape")
        return payload
    except (ValueError, TypeError, UnicodeDecodeError, json.JSONDecodeError, binascii.Error):
        raise ApiError(
            422, "invalid_cursor", "Run history cursor is invalid or has been modified"
        ) from None


_MAX_DETAIL_PAGE = 100
_MAX_ARTIFACT_PAGE = 25
_MAX_RESPONSE_BYTES = 1024 * 1024
_MAX_ARTIFACT_SCAN_BYTES = 64 * 1024 * 1024


def _anchor_fingerprint(
    root: Path,
    kind: str,
    run_id: UUID,
    last: list[int],
    case_id: str | None,
    db: sqlite3.Connection | None = None,
) -> str | None:
    """Resolve an explicit identity to its immutable business key within this Run."""
    statements = {
        "cases": (
            "SELECT run_id,case_key FROM run_cases WHERE case_row_id=? AND run_id=?",
            (last[0], str(run_id)),
        ),
        "metrics": (
            "SELECT c.run_id,c.case_key,d.metric_id FROM run_cases c "
            "JOIN metric_descriptors d ON d.descriptor_row_id=? "
            "WHERE c.case_row_id=? AND c.run_id=? AND EXISTS "
            "(SELECT 1 FROM metric_samples s WHERE s.run_id=c.run_id "
            "AND s.case_key=c.case_key AND s.metric_id=d.metric_id)",
            (last[1] if len(last) > 1 else 0, last[0], str(run_id)),
        ),
        "aggregates": (
            "SELECT run_id,case_key,metric_id,aggregate_name FROM metric_aggregates "
            "WHERE aggregate_row_id=? AND run_id=?",
            (last[0], str(run_id)),
        ),
        "samples": (
            "SELECT run_id,case_key,metric_id,repetition FROM metric_samples "
            "WHERE sample_row_id=? AND run_id=? AND case_key=?",
            (last[0], str(run_id), case_id),
        ),
        "sample_aggregates": (
            "SELECT run_id,case_key,metric_id,aggregate_name FROM metric_aggregates "
            "WHERE aggregate_row_id=? AND run_id=? AND case_key=?",
            (last[0], str(run_id), case_id),
        ),
        "artifacts": (
            "SELECT run_id,relative_path FROM artifacts WHERE artifact_row_id=? AND run_id=?",
            (last[0], str(run_id)),
        ),
    }
    query, parameters = statements[kind]
    if db is None:
        database = _database(root)
        with closing(
            sqlite3.connect(database.as_uri() + "?mode=ro", uri=True, timeout=1)
        ) as opened:
            row = opened.execute(query, parameters).fetchone()
    else:
        row = db.execute(query, parameters).fetchone()
    if row is None:
        return None
    canonical = json.dumps(list(row), ensure_ascii=False, separators=(",", ":")).encode("utf-8")
    return hashlib.sha256(canonical).hexdigest()


def _missing_anchor() -> ApiError:
    return ApiError(409, "cursor_anchor_missing", "Collection cursor anchor is no longer available")


def _bounded_response(value: dict[str, Any]) -> dict[str, Any]:
    encoded = json.dumps(value, ensure_ascii=False, separators=(",", ":"), default=str).encode(
        "utf-8"
    )
    if len(encoded) > _MAX_RESPONSE_BYTES:
        raise ApiError(
            413,
            "response_too_large",
            "Run history response exceeds the 1 MiB limit; reduce page limits",
        )
    return value


def _sign_collection_cursor(
    root: Path,
    kind: str,
    run_id: UUID,
    limit: int,
    last: list[int],
    case_id: str | None = None,
) -> str:
    fingerprint = _anchor_fingerprint(root, kind, run_id, last, case_id)
    if fingerprint is None:
        raise _missing_anchor()
    payload: dict[str, Any] = {
        "v": 2,
        "api_version": 2,
        "kind": kind,
        "run_id": str(run_id),
        "limit": limit,
        "last": last,
        "anchor_fingerprint": fingerprint,
    }
    if case_id is not None:
        payload["case_digest"] = hashlib.sha256(case_id.encode("utf-8")).hexdigest()
    return _sign_cursor(root, payload)


def _decode_signed_token(root: Path, token: str) -> dict[str, Any]:
    if not token or len(token) > _MAX_CURSOR_BYTES or token.count(".") != 1:
        raise ValueError("invalid signed token")
    encoded, signed = token.split(".", 1)
    raw, signature = _unb64(encoded), _unb64(signed)
    expected = hmac.new(_cursor_key(root), raw, hashlib.sha256).digest()
    if _b64(raw) != encoded or _b64(signature) != signed:
        raise ValueError("non-canonical base64")
    if not hmac.compare_digest(signature, expected):
        raise ValueError("signature")
    payload = json.loads(raw)
    if (
        not isinstance(payload, dict)
        or json.dumps(payload, sort_keys=True, separators=(",", ":")).encode("utf-8") != raw
    ):
        raise ValueError("non-canonical JSON")
    return payload


def _verify_collection_cursor(
    root: Path,
    token: str | None,
    kind: str,
    run_id: UUID,
    limit: int,
    case_id: str | None = None,
    db: sqlite3.Connection | None = None,
) -> list[Any] | None:
    if token is None:
        return None
    try:
        payload = _decode_signed_token(root, token)
        expected_keys = {
            "v",
            "api_version",
            "kind",
            "run_id",
            "limit",
            "last",
            "anchor_fingerprint",
        }
        if case_id is not None:
            expected_keys.add("case_digest")
        if (
            set(payload) != expected_keys
            or type(payload["v"]) is not int
            or payload["v"] != 2
            or type(payload["api_version"]) is not int
            or payload["api_version"] != 2
            or payload["kind"] != kind
            or payload["run_id"] != str(run_id)
            or type(payload["limit"]) is not int
            or payload["limit"] != limit
            or (
                case_id is not None
                and payload["case_digest"] != hashlib.sha256(case_id.encode("utf-8")).hexdigest()
            )
            or not isinstance(payload["last"], list)
            or not isinstance(payload["anchor_fingerprint"], str)
            or len(payload["anchor_fingerprint"]) != 64
        ):
            raise ValueError("cursor scope")
        lengths = {
            "cases": 1,
            "metrics": 2,
            "aggregates": 1,
            "samples": 1,
            "sample_aggregates": 1,
            "artifacts": 1,
        }
        last = payload["last"]
        if len(last) != lengths[kind] or not all(type(item) is int and item > 0 for item in last):
            raise ValueError("cursor position")
        fingerprint = _anchor_fingerprint(root, kind, run_id, last, case_id, db)
        if fingerprint is None or not hmac.compare_digest(
            fingerprint, payload["anchor_fingerprint"]
        ):
            raise _missing_anchor()
        return last
    except ApiError:
        raise
    except (
        ValueError,
        TypeError,
        UnicodeDecodeError,
        json.JSONDecodeError,
        binascii.Error,
        KeyError,
    ):
        raise ApiError(
            422,
            "invalid_cursor",
            "Collection cursor is invalid, modified, or belongs to another query",
        ) from None


def _artifact_fingerprint(run_id: UUID, row: sqlite3.Row) -> str:
    identity = [
        str(run_id),
        row["relative_path"],
        row["content_hash"],
        row["byte_size"],
        row["type"],
    ]
    canonical = json.dumps(identity, ensure_ascii=False, separators=(",", ":")).encode("utf-8")
    return hashlib.sha256(canonical).hexdigest()


def _artifact_id(root: Path, run_id: UUID, row: sqlite3.Row) -> str:
    return _sign_cursor(
        root,
        {
            "v": 2,
            "api_version": 2,
            "kind": "artifact",
            "run_id": str(run_id),
            "row_id": int(row["cursor_rowid"]),
            "metadata_fingerprint": _artifact_fingerprint(run_id, row),
        },
    )


def _artifact_row_id_from_id(root: Path, run_id: UUID, artifact_id: str) -> tuple[int, str]:
    try:
        payload = _decode_signed_token(root, artifact_id)
        if (
            set(payload) != {"v", "api_version", "kind", "run_id", "row_id", "metadata_fingerprint"}
            or type(payload["v"]) is not int
            or payload["v"] != 2
            or type(payload["api_version"]) is not int
            or payload["api_version"] != 2
            or payload["kind"] != "artifact"
            or payload["run_id"] != str(run_id)
            or type(payload["row_id"]) is not int
            or payload["row_id"] <= 0
            or not isinstance(payload["metadata_fingerprint"], str)
            or len(payload["metadata_fingerprint"]) != 64
        ):
            raise ValueError("artifact token scope")
        return payload["row_id"], payload["metadata_fingerprint"]
    except (
        ValueError,
        TypeError,
        UnicodeDecodeError,
        json.JSONDecodeError,
        binascii.Error,
        KeyError,
    ):
        raise ApiError(
            404, "artifact_not_found", "Registered Run artifact does not exist"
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
        "preset_id": UUID(row["preset_id"])
        if row["preset_id"]
        else (UUID(str(preset_id)) if preset_id else None),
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
        ("source", "source"),
        ("status", "status"),
        ("preset_id", "preset_id"),
        ("preset_revision", "preset_revision"),
        ("git_branch", "git_branch"),
        ("git_revision", "git_revision"),
        ("git_dirty", "git_dirty"),
        ("build_profile", "build_profile"),
        ("machine_name", "machine_name"),
    ):
        if key in canonical:
            if key == "git_dirty" and canonical[key] is None:
                clauses.append("r.git_dirty IS NULL")
            else:
                clauses.append(f"r.{column} = ?")
                parameters.append(canonical[key])
    if "case" in canonical:
        clauses.append(
            "EXISTS (SELECT 1 FROM run_cases c INDEXED BY run_cases_history_idx "
            "WHERE c.run_id=r.run_id AND c.case_key=?)"
        )
        parameters.append(canonical["case"])
    for tag in canonical.get("tags", []):
        values = tag["values"]
        placeholders = ",".join("?" for _ in values)
        clauses.append(
            "EXISTS (SELECT 1 FROM run_tags t INDEXED BY run_tags_lookup_idx "
            "WHERE t.run_id=r.run_id AND t.key=? "
            f"AND t.value IN ({placeholders}))"
        )
        parameters.extend((tag["key"], *values))

    query_filter = " AND ".join(clauses)
    sort_direction = "DESC" if descending else "ASC"
    time_range_only = set(canonical) == {"started_at"} and field == "started_at_utc"
    null_order = (
        ""
        if time_range_only
        else f"(r.{field} IS NULL) ASC,"
        if field in {"started_at_utc", "ended_at_utc"}
        else ""
    )
    sort_indexes = {
        ("started_at_utc", "ASC"): "runs_started_at_asc_sort_idx",
        ("started_at_utc", "DESC"): "runs_started_at_desc_sort_idx",
        ("ended_at_utc", "ASC"): "runs_ended_at_asc_sort_idx",
        ("ended_at_utc", "DESC"): "runs_ended_at_desc_sort_idx",
        ("status", "ASC"): "runs_status_asc_sort_idx",
        ("status", "DESC"): "runs_status_desc_sort_idx",
        ("source", "ASC"): "runs_source_asc_sort_idx",
        ("source", "DESC"): "runs_source_desc_sort_idx",
    }
    range_indexes = {
        "ASC": "runs_started_at_range_asc_idx",
        "DESC": "runs_started_at_range_desc_idx",
    }
    filter_indexes = {
        frozenset({"status"}): "runs_status_history_idx",
        frozenset({"source"}): "runs_source_history_idx",
        frozenset({"git_branch"}): "runs_git_branch_history_idx",
        frozenset({"git_revision"}): "runs_git_revision_history_idx",
        frozenset({"git_dirty"}): "runs_git_dirty_history_idx",
        frozenset({"status", "source"}): "runs_status_source_idx",
        frozenset({"git_branch", "git_revision", "git_dirty"}): "runs_branch_revision_dirty_idx",
        frozenset({"build_profile"}): "runs_build_profile_idx",
        frozenset({"preset_id"}): "runs_preset_idx",
        frozenset({"preset_id", "preset_revision"}): "runs_preset_idx",
    }
    filter_index = filter_indexes.get(frozenset(canonical))
    index_hint = (
        f" INDEXED BY {range_indexes[sort_direction]}"
        if time_range_only
        else f" INDEXED BY {sort_indexes[(field, sort_direction)]}"
        if not canonical
        else f" INDEXED BY {filter_index}"
        if filter_index is not None
        else ""
    )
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
                f"FROM runs r{index_hint} WHERE {query_filter} AND r.history_seq<=? "
                f"ORDER BY {null_order}r.{field} {sort_direction},"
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
                f"FROM runs r{index_hint} WHERE {query_filter} AND r.history_seq<=? {seek_clause} "
                f"ORDER BY {null_order}r.{field} {sort_direction},"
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
                "api_version": 2,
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
    return _bounded_response({"items": items, "next_cursor": next_cursor})


def _run_row(root: Path, run_id: UUID) -> sqlite3.Row:
    database = _database(root)
    with closing(sqlite3.connect(database.as_uri() + "?mode=ro", uri=True, timeout=1)) as db:
        db.row_factory = sqlite3.Row
        row = db.execute("SELECT * FROM runs WHERE run_id=?", (str(run_id),)).fetchone()
        if row is None:
            raise ApiError(404, "run_not_found", "Run does not exist")
        if row["status"] not in _TERMINAL:
            raise ApiError(404, "run_not_found", "Run is not a terminal measurement Run")
        return row


def read_run_v2(
    root: Path,
    run_id: UUID,
    case_limit: int = 50,
    case_cursor: str | None = None,
    metric_limit: int = 100,
    metric_cursor: str | None = None,
    aggregate_limit: int = 100,
    aggregate_cursor: str | None = None,
    artifact_limit: int = 10,
    artifact_cursor: str | None = None,
) -> dict[str, Any]:
    limits = (
        ("case", case_limit, _MAX_DETAIL_PAGE),
        ("metric", metric_limit, _MAX_DETAIL_PAGE),
        ("aggregate", aggregate_limit, _MAX_DETAIL_PAGE),
        ("artifact", artifact_limit, _MAX_ARTIFACT_PAGE),
    )
    for name, limit, maximum in limits:
        if type(limit) is not int or not 1 <= limit <= maximum:
            raise ApiError(422, "invalid_limit", f"{name} limit must be between 1 and {maximum}")
    row = _run_row(root, run_id)
    database = _database(root)
    with closing(sqlite3.connect(database.as_uri() + "?mode=ro", uri=True, timeout=1)) as db:
        db.row_factory = sqlite3.Row
        db.execute("BEGIN")
        case_after = _verify_collection_cursor(
            root, case_cursor, "cases", run_id, case_limit, db=db
        )
        metric_after = _verify_collection_cursor(
            root, metric_cursor, "metrics", run_id, metric_limit, db=db
        )
        aggregate_after = _verify_collection_cursor(
            root, aggregate_cursor, "aggregates", run_id, aggregate_limit, db=db
        )
        artifact_after = _verify_collection_cursor(
            root, artifact_cursor, "artifacts", run_id, artifact_limit, db=db
        )
        case_rows = db.execute(
            "SELECT c.case_row_id AS cursor_rowid,c.case_key AS case_id,c.outcome,"
            "(SELECT COUNT(*) FROM metric_samples s "
            "WHERE s.run_id=c.run_id AND s.case_key=c.case_key) AS sample_count "
            "FROM run_cases c WHERE c.run_id=? AND "
            "(?=0 OR c.case_key>(SELECT last.case_key FROM run_cases last "
            "WHERE last.case_row_id=? AND last.run_id=?)) "
            "ORDER BY c.case_key LIMIT ?",
            (
                str(run_id),
                0 if case_after is None else case_after[0],
                0 if case_after is None else case_after[0],
                str(run_id),
                case_limit + 1,
            ),
        ).fetchall()
        metric_rows = db.execute(
            "SELECT c.case_row_id AS case_cursor_rowid,d.descriptor_row_id AS metric_cursor_rowid,"
            "s.case_key,s.metric_id,d.group_path,d.unit,d.optimization,"
            "COUNT(*) AS sample_count,MIN(s.value) AS minimum,MAX(s.value) AS maximum,"
            "AVG(s.value) AS mean "
            "FROM metric_samples s JOIN metric_descriptors d ON d.metric_id=s.metric_id "
            "JOIN run_cases c ON c.run_id=s.run_id AND c.case_key=s.case_key "
            "WHERE s.run_id=? AND c.outcome='measured' AND "
            "(?=0 OR (s.case_key,s.metric_id)>(SELECT last_case.case_key,last_metric.metric_id "
            "FROM run_cases last_case JOIN metric_descriptors last_metric "
            "ON last_metric.descriptor_row_id=? WHERE last_case.case_row_id=? AND "
            "last_case.run_id=?)) "
            "GROUP BY s.case_key,s.metric_id,d.group_path,d.unit,d.optimization "
            "ORDER BY s.case_key,s.metric_id LIMIT ?",
            (
                str(run_id),
                0 if metric_after is None else metric_after[0],
                0 if metric_after is None else metric_after[1],
                0 if metric_after is None else metric_after[0],
                str(run_id),
                metric_limit + 1,
            ),
        ).fetchall()
        aggregate_rows = db.execute(
            "SELECT a.aggregate_row_id AS "
            "cursor_rowid,a.case_key,a.metric_id,a.aggregate_name,a.value "
            "FROM metric_aggregates a JOIN run_cases c "
            "ON c.run_id=a.run_id AND c.case_key=a.case_key "
            "WHERE a.run_id=? AND c.outcome='measured' AND "
            "(?=0 OR (a.case_key,a.metric_id,a.aggregate_name)>("
            "SELECT last.case_key,last.metric_id,last.aggregate_name FROM metric_aggregates last "
            "WHERE last.aggregate_row_id=? AND last.run_id=?)) "
            "ORDER BY a.case_key,a.metric_id,a.aggregate_name LIMIT ?",
            (
                str(run_id),
                0 if aggregate_after is None else aggregate_after[0],
                0 if aggregate_after is None else aggregate_after[0],
                str(run_id),
                aggregate_limit + 1,
            ),
        ).fetchall()
        artifact_rows = db.execute(
            "SELECT a.artifact_row_id AS "
            "cursor_rowid,a.relative_path,a.content_hash,a.byte_size,a.type "
            "FROM artifacts a WHERE a.run_id=? AND "
            "(?=0 OR a.relative_path>(SELECT last.relative_path FROM artifacts last "
            "WHERE last.artifact_row_id=? AND last.run_id=?)) "
            "ORDER BY a.relative_path LIMIT ?",
            (
                str(run_id),
                0 if artifact_after is None else artifact_after[0],
                0 if artifact_after is None else artifact_after[0],
                str(run_id),
                artifact_limit + 1,
            ),
        ).fetchall()

    case_items = case_rows[:case_limit]
    case_next = (
        _sign_collection_cursor(
            root, "cases", run_id, case_limit, [int(case_items[-1]["cursor_rowid"])]
        )
        if len(case_rows) > case_limit and case_items
        else None
    )
    metric_items = metric_rows[:metric_limit]
    metric_next = (
        _sign_collection_cursor(
            root,
            "metrics",
            run_id,
            metric_limit,
            [
                int(metric_items[-1]["case_cursor_rowid"]),
                int(metric_items[-1]["metric_cursor_rowid"]),
            ],
        )
        if len(metric_rows) > metric_limit and metric_items
        else None
    )
    aggregate_items = aggregate_rows[:aggregate_limit]
    aggregate_next = (
        _sign_collection_cursor(
            root,
            "aggregates",
            run_id,
            aggregate_limit,
            [int(aggregate_items[-1]["cursor_rowid"])],
        )
        if len(aggregate_rows) > aggregate_limit and aggregate_items
        else None
    )
    artifact_items = artifact_rows[:artifact_limit]
    if (
        sum(
            max(0, int(item["byte_size"]))
            for item in artifact_items
            if item["type"] in {"benchmark-json", "json", "log", "text"}
        )
        > _MAX_ARTIFACT_SCAN_BYTES
    ):
        raise ApiError(
            413,
            "artifact_page_too_large",
            "Artifact inventory page exceeds the 64 MiB verification budget; reduce artifact_limit",
        )
    artifact_next = (
        _sign_collection_cursor(
            root, "artifacts", run_id, artifact_limit, [int(artifact_items[-1]["cursor_rowid"])]
        )
        if len(artifact_rows) > artifact_limit and artifact_items
        else None
    )
    config = json.loads(row["run_config_json"])
    if not isinstance(config, dict):
        raise ApiError(503, "run_metadata_corrupt", "Run config snapshot is invalid")
    tags = None if row["tags_json"] is None else json.loads(row["tags_json"])
    runner_snapshot = config.get("runner_snapshot")
    preset_id = row["preset_id"]
    revision = row["preset_revision"]
    if isinstance(runner_snapshot, dict):
        preset_id = preset_id or runner_snapshot.get("preset_id")
        revision = revision or runner_snapshot.get("revision")
    response = {
        "run_id": UUID(row["run_id"]),
        "job_id": UUID(row["canonical_job_id"]) if row["canonical_job_id"] else None,
        "source": row["source"],
        "status": row["status"],
        "created_at": row["created_at_utc"],
        "started_at": row["started_at_utc"],
        "ended_at": row["ended_at_utc"],
        "failure_reason": row["failure_reason"],
        "config": config,
        "preset": {"preset_id": preset_id, "revision": revision},
        "provenance": {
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
        },
        "cases": {
            "items": [
                {key: value for key, value in dict(item).items() if key != "cursor_rowid"}
                for item in case_items
            ],
            "next_cursor": case_next,
            "availability": "available" if case_items or case_cursor else "absent",
        },
        "metrics": {
            "items": [
                {
                    key: value
                    for key, value in dict(item).items()
                    if key not in {"case_cursor_rowid", "metric_cursor_rowid"}
                }
                for item in metric_items
            ],
            "next_cursor": metric_next,
            "availability": "available" if metric_items or metric_cursor else "absent",
        },
        "aggregates": {
            "items": [
                {key: value for key, value in dict(item).items() if key != "cursor_rowid"}
                for item in aggregate_items
            ],
            "next_cursor": aggregate_next,
            "availability": "available" if aggregate_items or aggregate_cursor else "absent",
        },
        "artifacts": {
            "items": [_artifact_metadata(root, run_id, item) for item in artifact_items],
            "next_cursor": artifact_next,
            "availability": "available" if artifact_items or artifact_cursor else "absent",
        },
    }
    return _bounded_response(response)


def _open_artifact_fd(root: Path, run_id: UUID, relative: Path) -> int:
    if (
        not relative.parts
        or relative.is_absolute()
        or any(part in ("", ".", "..") for part in relative.parts)
        or relative.as_posix() != str(relative)
    ):
        raise ApiError(422, "artifact_corrupt", "Registered artifact path is invalid")
    flags = os.O_RDONLY | getattr(os, "O_NOFOLLOW", 0)
    directory_flags = flags | getattr(os, "O_DIRECTORY", 0)
    descriptors: list[int] = []
    try:
        root_fd = os.open(root, directory_flags)
        descriptors.append(root_fd)
        runs_fd = os.open("runs", directory_flags, dir_fd=root_fd)
        descriptors.append(runs_fd)
        run_fd = os.open(str(run_id), directory_flags, dir_fd=runs_fd)
        descriptors.append(run_fd)
        parent_fd = run_fd
        for component in relative.parts[:-1]:
            parent_fd = os.open(component, directory_flags, dir_fd=parent_fd)
            descriptors.append(parent_fd)
        return os.open(relative.parts[-1], flags, dir_fd=parent_fd)
    finally:
        for descriptor in reversed(descriptors):
            os.close(descriptor)


def _artifact_metadata(root: Path, run_id: UUID, row: sqlite3.Row) -> dict[str, Any]:
    relative = Path(row["relative_path"])
    artifact_id = _artifact_id(root, run_id, row)
    status = "available"
    if row["type"] not in {"benchmark-json", "json", "log", "text"}:
        status = "unsupported"
    else:
        descriptor = None
        try:
            descriptor = _open_artifact_fd(root, run_id, relative)
            metadata = os.fstat(descriptor)
            if not stat.S_ISREG(metadata.st_mode) or metadata.st_size > row["byte_size"]:
                status = "corrupt"
            elif metadata.st_size < row["byte_size"]:
                status = "partial"
            elif metadata.st_size > 64 * 1024 * 1024:
                status = "unsupported"
            else:
                value = 0xCBF29CE484222325
                remaining = metadata.st_size
                while remaining:
                    chunk = os.read(descriptor, min(1024 * 1024, remaining))
                    if not chunk:
                        status = "partial"
                        break
                    remaining -= len(chunk)
                    for byte in chunk:
                        value = ((value ^ byte) * 0x100000001B3) & 0xFFFFFFFFFFFFFFFF
                if status == "available" and os.read(descriptor, 1):
                    status = "corrupt"
                if status == "available" and f"fnv1a64:{value:x}" != row["content_hash"]:
                    status = "corrupt"
        except FileNotFoundError:
            status = "missing"
        except (OSError, ApiError):
            status = "corrupt"
        finally:
            if descriptor is not None:
                os.close(descriptor)
    return {
        "artifact_id": artifact_id,
        "path": row["relative_path"],
        "type": row["type"],
        "byte_size": row["byte_size"],
        "hash_algorithm": "FNV-1a-64",
        "content_hash": row["content_hash"],
        "availability": status,
    }


def read_case_samples_v2(
    root: Path,
    run_id: UUID,
    case_id: str,
    limit: int,
    cursor: str | None,
    aggregate_limit: int,
    aggregate_cursor: str | None,
) -> dict[str, Any]:
    if type(limit) is not int or not 1 <= limit <= 1000:
        raise ApiError(422, "invalid_limit", "sample limit must be between 1 and 1000")
    if type(aggregate_limit) is not int or not 1 <= aggregate_limit <= _MAX_DETAIL_PAGE:
        raise ApiError(422, "invalid_limit", "aggregate limit must be between 1 and 100")
    _run_row(root, run_id)
    database = _database(root)
    with closing(sqlite3.connect(database.as_uri() + "?mode=ro", uri=True, timeout=1)) as db:
        db.row_factory = sqlite3.Row
        db.execute("BEGIN")
        sample_after = _verify_collection_cursor(
            root, cursor, "samples", run_id, limit, case_id, db
        )
        aggregate_after = _verify_collection_cursor(
            root, aggregate_cursor, "sample_aggregates", run_id, aggregate_limit, case_id, db
        )
        case = db.execute(
            "SELECT outcome FROM run_cases WHERE run_id=? AND case_key=?",
            (str(run_id), case_id),
        ).fetchone()
        if case is None:
            raise ApiError(404, "case_not_found", "Run case does not exist")
        rows = db.execute(
            "SELECT s.sample_row_id AS cursor_rowid,s.metric_id,d.group_path,d.unit,d.optimization,"
            "s.repetition,s.value "
            "FROM metric_samples s JOIN metric_descriptors d ON d.metric_id=s.metric_id "
            "JOIN run_cases c ON c.run_id=s.run_id AND c.case_key=s.case_key "
            "WHERE s.run_id=? AND s.case_key=? AND c.outcome='measured' AND "
            "(?=0 OR (s.repetition,s.metric_id)>(SELECT last.repetition,last.metric_id "
            "FROM metric_samples last WHERE last.sample_row_id=? AND last.run_id=? AND "
            "last.case_key=?)) "
            "ORDER BY s.repetition,s.metric_id LIMIT ?",
            (
                str(run_id),
                case_id,
                0 if sample_after is None else sample_after[0],
                0 if sample_after is None else sample_after[0],
                str(run_id),
                case_id,
                limit + 1,
            ),
        ).fetchall()
        aggregates = db.execute(
            "SELECT a.aggregate_row_id AS cursor_rowid,a.metric_id,d.unit,a.aggregate_name,a.value "
            "FROM metric_aggregates a JOIN metric_descriptors d ON d.metric_id=a.metric_id "
            "JOIN run_cases c ON c.run_id=a.run_id AND c.case_key=a.case_key "
            "WHERE a.run_id=? AND a.case_key=? AND c.outcome='measured' AND "
            "(?=0 OR (a.metric_id,a.aggregate_name)>(SELECT last.metric_id,last.aggregate_name "
            "FROM metric_aggregates last "
            "WHERE last.aggregate_row_id=? AND last.run_id=? AND last.case_key=?)) "
            "ORDER BY a.metric_id,a.aggregate_name LIMIT ?",
            (
                str(run_id),
                case_id,
                0 if aggregate_after is None else aggregate_after[0],
                0 if aggregate_after is None else aggregate_after[0],
                str(run_id),
                case_id,
                aggregate_limit + 1,
            ),
        ).fetchall()
    selected = rows[:limit]
    aggregate_items = aggregates[:aggregate_limit]
    next_sample = (
        _sign_collection_cursor(
            root,
            "samples",
            run_id,
            limit,
            [int(selected[-1]["cursor_rowid"])],
            case_id,
        )
        if len(rows) > limit and selected
        else None
    )
    next_aggregate = (
        _sign_collection_cursor(
            root,
            "sample_aggregates",
            run_id,
            aggregate_limit,
            [int(aggregate_items[-1]["cursor_rowid"])],
            case_id,
        )
        if len(aggregates) > aggregate_limit and aggregate_items
        else None
    )
    return _bounded_response(
        {
            "run_id": run_id,
            "case_id": case_id,
            "outcome": case["outcome"],
            "availability": "available" if selected or cursor else "absent",
            "items": [
                {key: value for key, value in dict(item).items() if key != "cursor_rowid"}
                for item in selected
            ],
            "next_cursor": next_sample,
            "aggregates": {
                "items": [
                    {key: value for key, value in dict(item).items() if key != "cursor_rowid"}
                    for item in aggregate_items
                ],
                "next_cursor": next_aggregate,
                "availability": "available" if aggregate_items or aggregate_cursor else "absent",
            },
        }
    )


def read_artifacts_v2(
    root: Path,
    run_id: UUID,
    limit: int,
    cursor: str | None,
) -> dict[str, Any]:
    if type(limit) is not int or not 1 <= limit <= _MAX_ARTIFACT_PAGE:
        raise ApiError(422, "invalid_limit", "artifact limit must be between 1 and 25")
    _run_row(root, run_id)
    database = _database(root)
    with closing(sqlite3.connect(database.as_uri() + "?mode=ro", uri=True, timeout=1)) as db:
        db.row_factory = sqlite3.Row
        db.execute("BEGIN")
        after = _verify_collection_cursor(root, cursor, "artifacts", run_id, limit, db=db)
        rows = db.execute(
            "SELECT a.artifact_row_id AS "
            "cursor_rowid,a.relative_path,a.content_hash,a.byte_size,a.type "
            "FROM artifacts a WHERE a.run_id=? AND "
            "(?=0 OR a.relative_path>(SELECT last.relative_path FROM artifacts last "
            "WHERE last.artifact_row_id=? AND last.run_id=?)) "
            "ORDER BY a.relative_path LIMIT ?",
            (
                str(run_id),
                0 if after is None else after[0],
                0 if after is None else after[0],
                str(run_id),
                limit + 1,
            ),
        ).fetchall()
    selected = rows[:limit]
    if (
        sum(
            max(0, int(item["byte_size"]))
            for item in selected
            if item["type"] in {"benchmark-json", "json", "log", "text"}
        )
        > _MAX_ARTIFACT_SCAN_BYTES
    ):
        raise ApiError(
            413,
            "artifact_page_too_large",
            "Artifact inventory page exceeds the 64 MiB verification budget; reduce limit",
        )
    next_cursor = (
        _sign_collection_cursor(
            root, "artifacts", run_id, limit, [int(selected[-1]["cursor_rowid"])]
        )
        if len(rows) > limit and selected
        else None
    )
    return _bounded_response(
        {
            "run_id": run_id,
            "items": [_artifact_metadata(root, run_id, item) for item in selected],
            "next_cursor": next_cursor,
            "availability": "available" if selected or cursor else "absent",
        }
    )


def download_artifact_v2(root: Path, run_id: UUID, artifact_id: str) -> tuple[bytes, str, str]:
    _run_row(root, run_id)
    artifact_row_id, fingerprint = _artifact_row_id_from_id(root, run_id, artifact_id)
    database = _database(root)
    with closing(sqlite3.connect(database.as_uri() + "?mode=ro", uri=True, timeout=1)) as db:
        db.row_factory = sqlite3.Row
        record = db.execute(
            "SELECT relative_path,content_hash,byte_size,type FROM artifacts "
            "WHERE run_id=? AND artifact_row_id=?",
            (str(run_id), artifact_row_id),
        ).fetchone()
    if record is None:
        raise ApiError(404, "artifact_not_found", "Registered Run artifact does not exist")
    if not hmac.compare_digest(_artifact_fingerprint(run_id, record), fingerprint):
        raise ApiError(404, "artifact_not_found", "Registered Run artifact does not exist")
    if record["type"] not in {"benchmark-json", "json", "log", "text"}:
        raise ApiError(422, "artifact_unsupported", "Artifact type is not supported for download")
    relative = Path(record["relative_path"])
    descriptor = None
    try:
        descriptor = _open_artifact_fd(root, run_id, relative)
        metadata = os.fstat(descriptor)
        if not stat.S_ISREG(metadata.st_mode) or metadata.st_size != record["byte_size"]:
            raise ApiError(422, "artifact_corrupt", "Artifact type or recorded size is invalid")
        if metadata.st_size > 64 * 1024 * 1024:
            raise ApiError(422, "artifact_too_large", "Artifact exceeds the 64 MiB limit")
        chunks = []
        remaining = metadata.st_size
        while remaining:
            chunk = os.read(descriptor, min(1024 * 1024, remaining))
            if not chunk:
                raise ApiError(422, "artifact_corrupt", "Artifact ended before its recorded size")
            chunks.append(chunk)
            remaining -= len(chunk)
        payload = b"".join(chunks)
        if os.read(descriptor, 1):
            raise ApiError(422, "artifact_corrupt", "Artifact grew while it was being read")
    except FileNotFoundError as error:
        raise ApiError(404, "artifact_missing", "Registered artifact is missing") from error
    except OSError as error:
        raise ApiError(422, "artifact_corrupt", "Artifact path or file is unsafe") from error
    finally:
        if descriptor is not None:
            os.close(descriptor)
    value = 0xCBF29CE484222325
    for byte in payload:
        value = ((value ^ byte) * 0x100000001B3) & 0xFFFFFFFFFFFFFFFF
    expected_hash = f"fnv1a64:{value:x}"
    if not hmac.compare_digest(expected_hash, record["content_hash"]):
        raise ApiError(422, "artifact_corrupt", "Artifact checksum does not match stored metadata")
    return payload, record["type"], record["relative_path"]
