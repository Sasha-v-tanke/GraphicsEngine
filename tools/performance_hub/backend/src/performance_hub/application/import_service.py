"""CPU-only Google Benchmark importer using the native Run repository."""

import argparse
import fcntl
import hashlib
import json
import os
import re
import sqlite3
import subprocess
import sys
import tempfile
import unicodedata
from contextlib import closing
from dataclasses import dataclass
from pathlib import Path
from typing import Literal
from uuid import UUID

from performance_hub.application import job_process
from performance_hub.application.benchmark_report import (
    MetricDescriptor,
    MetricValue,
    ParsedReport,
    ReportError,
    parse_file,
)

_IMPORT_TIMEOUT_SECONDS = 60


class ImportServiceError(RuntimeError):
    def __init__(self, code: Literal["storage_unavailable", "import_failed"], detail: str):
        self.code = code
        super().__init__(detail)


@dataclass(frozen=True)
class ImportOutcome:
    run_id: str
    already_imported: bool


@dataclass(frozen=True)
class JobImport:
    job_id: UUID
    snapshot: dict[str, object]
    run_link_id: UUID
    created_at: str
    started_at: str | None


@dataclass(frozen=True)
class ImportSnapshot:
    descriptors: tuple[MetricDescriptor, ...]
    samples: tuple[MetricValue, ...]
    aggregates: tuple[MetricValue, ...]


@dataclass(frozen=True)
class TerminalOutcome:
    run_id: str
    status: Literal["completed", "failed", "interrupted", "cancelled"]
    failure_reason: str | None


def open_native_storage(root: Path, native_import: Path) -> None:
    root = _storage_root(root)
    if not native_import.is_file():
        raise ImportServiceError("storage_unavailable", "Native import executable unavailable")
    try:
        process = subprocess.run(
            [str(native_import), "--open-v2", str(root)],
            capture_output=True,
            timeout=_IMPORT_TIMEOUT_SECONDS,
            check=False,
        )
    except (OSError, subprocess.SubprocessError) as error:
        raise ImportServiceError("storage_unavailable", str(error)) from error
    if process.returncode != 0:
        raise ImportServiceError(
            "storage_unavailable",
            process.stderr.decode("utf-8", errors="replace").strip()
            or "Native Storage::Open failed",
        )


def read_legacy_runner_links(root: Path) -> list[sqlite3.Row]:
    database = _storage_root(root) / "performance-hub.sqlite3"
    if not database.exists():
        return []
    if database.is_symlink() or not database.is_file():
        raise ImportServiceError("storage_unavailable", "Storage database is not a regular file")
    try:
        with closing(sqlite3.connect(database.as_uri() + "?mode=ro", uri=True, timeout=5)) as db:
            db.row_factory = sqlite3.Row
            return db.execute(
                "SELECT run_id,job_id,canonical_job_id,run_config_json,status,source "
                "FROM runs ORDER BY run_id"
            ).fetchall()
    except sqlite3.Error as error:
        raise ImportServiceError("storage_unavailable", str(error)) from error


def reconcile_legacy_job_link(
    root: Path,
    native_import: Path,
    job_id: UUID,
    run_id: str,
    immutable_snapshot: str,
) -> None:
    root = _storage_root(root)
    if not native_import.is_file():
        raise ImportServiceError("storage_unavailable", "Native import executable unavailable")
    if "\0" in immutable_snapshot:
        raise ImportServiceError("import_failed", "Run snapshot contains a NUL character")
    process = subprocess.run(
        [str(native_import), "--reconcile-v2", str(root), str(job_id), run_id],
        input=b"2\0" + immutable_snapshot.encode("utf-8") + b"\0",
        capture_output=True,
        timeout=_IMPORT_TIMEOUT_SECONDS,
        check=False,
    )
    if process.returncode != 0:
        raise ImportServiceError(
            "storage_unavailable",
            process.stderr.decode("utf-8", errors="replace").strip()
            or "Native legacy Run reconciliation failed",
        )


def finalize_job_run(
    root: Path,
    native_import: Path,
    job: JobImport,
    status: Literal["failed", "interrupted", "cancelled"],
    reason: str,
) -> TerminalOutcome:
    """Idempotently publish a terminal measurement Run through native Storage."""
    reason = " ".join(reason.split())[:4096]
    if status == "failed" and not reason:
        raise ImportServiceError("import_failed", "Failed Run requires an observed reason")
    if any("\0" in value for value in (reason, job.created_at, job.started_at or "")):
        raise ImportServiceError("import_failed", "Terminal Run metadata contains a NUL character")
    root = _storage_root(root)
    if not native_import.is_file():
        raise ImportServiceError("storage_unavailable", "Native import executable unavailable")
    root.mkdir(parents=True, exist_ok=True)
    open_native_storage(root, native_import)
    database = root / "performance-hub.sqlite3"
    existing: sqlite3.Row | None = None
    if database.exists():
        if database.is_symlink() or not database.is_file():
            raise ImportServiceError(
                "storage_unavailable", "Storage database is not a regular file"
            )
        try:
            with closing(
                sqlite3.connect(database.as_uri() + "?mode=ro", uri=True, timeout=5)
            ) as db:
                db.row_factory = sqlite3.Row
                rows = db.execute(
                    "SELECT run_id,job_id,canonical_job_id,run_config_json,status,"
                    "failure_reason,source "
                    "FROM runs WHERE run_id=? OR canonical_job_id=?",
                    (str(job.run_link_id), str(job.job_id)),
                ).fetchall()
        except sqlite3.Error as error:
            raise ImportServiceError("storage_unavailable", str(error)) from error
        if len(rows) > 1:
            raise ImportServiceError(
                "storage_unavailable", "Job identity resolves to multiple Runs"
            )
        if rows:
            existing = rows[0]
            try:
                stored_config = json.loads(existing["run_config_json"])
            except (TypeError, ValueError) as error:
                raise ImportServiceError(
                    "storage_unavailable", "Stored Run snapshot is invalid"
                ) from error
            if (
                existing["run_id"] != str(job.run_link_id)
                or existing["job_id"] != str(job.job_id)
                or existing["canonical_job_id"] != str(job.job_id)
                or existing["source"] not in ("runner", "import")
                or stored_config.get("runner_snapshot") != job.snapshot
            ):
                raise ImportServiceError(
                    "storage_unavailable", "Reserved Run does not match immutable Job evidence"
                )
            if existing["status"] in ("completed", "failed", "interrupted", "cancelled"):
                return TerminalOutcome(
                    str(existing["run_id"]),
                    existing["status"],
                    existing["failure_reason"],
                )
            if existing["status"] != "staged":
                raise ImportServiceError(
                    "storage_unavailable", "Reserved Run has an unsupported lifecycle state"
                )
    metadata = {
        "version": 1,
        "origin": "runner-terminal",
        "runner_snapshot": job.snapshot,
        "metric_snapshot": {"version": 1, "descriptors": {}, "original_units": []},
    }
    build_profile = job.snapshot.get("build_profile")
    preset_id = job.snapshot.get("preset_id")
    preset_revision = job.snapshot.get("revision")
    fields = [
        "2",
        json.dumps(metadata, separators=(",", ":")),
        str(job.job_id),
        "",
        "{}",
        "{}",
        "",
        "",
        build_profile if isinstance(build_profile, str) else "",
        preset_id if isinstance(preset_id, str) else "",
        str(preset_revision) if type(preset_revision) is int and preset_revision > 0 else "",
        "",
        "",
        "",
        "",
        "",
        "",
        "",
        "0",
        "0",
        "0",
        "0",
        "0",
    ]
    payload = ("\0".join(fields) + "\0").encode("utf-8")
    command_input = payload
    if existing is None:
        command = [
            str(native_import),
            "--terminal-v2",
            str(root),
            str(job.job_id),
            str(job.run_link_id),
            status,
            job.created_at,
            job.started_at or "",
            reason,
        ]
    else:
        command_input = b"2\0" + existing["run_config_json"].encode("utf-8") + b"\0"
        command = [
            str(native_import),
            "--finalize-existing-v2",
            str(root),
            str(job.job_id),
            str(job.run_link_id),
            status,
            reason,
        ]
    try:
        process = subprocess.run(
            command,
            input=command_input,
            capture_output=True,
            timeout=_IMPORT_TIMEOUT_SECONDS,
            check=False,
            start_new_session=True,
        )
    except (OSError, subprocess.SubprocessError) as error:
        raise ImportServiceError("storage_unavailable", str(error)) from error
    if process.returncode != 0:
        raise ImportServiceError(
            "storage_unavailable",
            process.stderr.decode("utf-8", errors="replace").strip()
            or f"Native terminal publication exited with code {process.returncode}",
        )
    lines = process.stdout.decode("utf-8", errors="strict").splitlines()
    if len(lines) != 3 or lines[0] != str(job.run_link_id):
        raise ImportServiceError(
            "storage_unavailable", "Native terminal publication returned invalid identity"
        )
    if lines[1] not in ("completed", "failed", "interrupted", "cancelled"):
        raise ImportServiceError(
            "storage_unavailable", "Native terminal publication returned invalid status"
        )
    return TerminalOutcome(lines[0], lines[1], lines[2] or None)


def _storage_root(root: Path) -> Path:
    # Anchor relative paths without resolving away symlinks before validation.
    path = root.absolute()
    if path.is_symlink() or (path.exists() and not path.is_dir()):
        raise ImportServiceError("storage_unavailable", "Storage root is not a directory")
    return path


def read_import_snapshot(
    root: Path, run_id: str, *, case_key: str | None = None
) -> ImportSnapshot | None:
    """Read normalized values with their original units from one completed import."""
    database = _storage_root(root) / "performance-hub.sqlite3"
    if database.is_symlink() or not database.is_file():
        raise ImportServiceError("storage_unavailable", "Storage database is not a regular file")
    try:
        with closing(sqlite3.connect(database.as_uri() + "?mode=ro", uri=True)) as db:
            db.execute("BEGIN")
            run = db.execute(
                "SELECT run_config_json FROM runs "
                "WHERE run_id=? AND source='import' AND status='completed'",
                (run_id,),
            ).fetchone()
            if run is None:
                return None
            config = json.loads(run[0])
            if config.get("origin") != "google-benchmark-json":
                return None
            metadata = config["metric_snapshot"]
            if metadata["version"] != 1:
                raise ValueError("unsupported import snapshot version")
            units = {
                (key, metric, index): unit
                for key, metric, index, unit in metadata["original_units"]
            }
            parameters = (run_id, case_key, case_key)
            samples = tuple(
                MetricValue(
                    key, metric, value, units[key, metric, repetition], repetition=repetition
                )
                for key, metric, repetition, value in db.execute(
                    "SELECT case_key,metric_id,repetition,value FROM metric_samples "
                    "WHERE run_id=? AND (? IS NULL OR case_key=?) "
                    "ORDER BY case_key,metric_id,repetition",
                    parameters,
                )
            )
            aggregates = tuple(
                MetricValue(key, metric, value, units[key, metric, name], aggregate_name=name)
                for key, metric, name, value in db.execute(
                    "SELECT case_key,metric_id,aggregate_name,value FROM metric_aggregates "
                    "WHERE run_id=? AND (? IS NULL OR case_key=?) "
                    "ORDER BY case_key,metric_id,aggregate_name",
                    parameters,
                )
            )
            used = {value.metric_id for value in (*samples, *aggregates)}
            descriptors = tuple(
                MetricDescriptor(
                    metric,
                    path,
                    unit,
                    direction,
                    *metadata["descriptors"][metric],
                    tuple(allowed.split(",")),
                )
                for metric, path, unit, direction, allowed in db.execute(
                    "SELECT metric_id,group_path,unit,optimization,allowed_aggregates "
                    "FROM metric_descriptors WHERE metric_id IN ("
                    "SELECT metric_id FROM metric_samples "
                    "WHERE run_id=? AND (? IS NULL OR case_key=?) "
                    "UNION SELECT metric_id FROM metric_aggregates "
                    "WHERE run_id=? AND (? IS NULL OR case_key=?)) "
                    "ORDER BY metric_id",
                    parameters * 2,
                )
            )
            if {descriptor.metric_id for descriptor in descriptors} != used:
                raise ValueError("incomplete metric catalog")
            return ImportSnapshot(descriptors, samples, aggregates)
    except (sqlite3.Error, KeyError, TypeError, ValueError, AttributeError) as error:
        raise ImportServiceError("storage_unavailable", str(error)) from error


def _wire(report: ParsedReport, import_key: str, job: JobImport | None) -> bytes:
    raw_document = json.loads(report.raw)
    raw_context = raw_document.get("context", {})
    context = {
        **report.context,
        **{
            key: raw_context[key]
            for key in (
                "build_profile",
                "preset_id",
                "preset_revision",
                "machine_name",
                "cpu",
                "gpu",
                "tags",
            )
            if key in raw_context
        },
    }
    snapshot = job.snapshot if job is not None else {}

    def text_value(key: str) -> str:
        value = context.get(key)
        return value if isinstance(value, str) else ""

    dirty_value = context.get("git_dirty")
    tags_value = context.get("tags")
    if tags_value is not None and not isinstance(tags_value, dict):
        raise ReportError("invalid_schema", "context tags must be an object")
    tags_by_key: dict[str, set[str]] = {}
    for raw_key, raw_value in (tags_value or {}).items():
        if not isinstance(raw_key, str) or not isinstance(raw_value, str):
            raise ReportError("invalid_schema", "context tag keys and values must be strings")
        key = raw_key.strip().lower()
        value = unicodedata.normalize("NFC", raw_value.strip())
        if (
            not re.fullmatch(r"[a-z0-9][a-z0-9._-]{0,63}", key)
            or not value
            or len(value.encode("utf-8")) > 256
        ):
            raise ReportError("invalid_schema", "context tag key or value is invalid")
        tags_by_key.setdefault(key, set()).add(value)
    tags = [(key, value) for key, values in sorted(tags_by_key.items()) for value in sorted(values)]
    if len(tags) > 256:
        raise ReportError("invalid_schema", "context contains too many tags")
    tags_json = (
        json.dumps(
            {key: sorted(values) for key, values in sorted(tags_by_key.items())},
            ensure_ascii=False,
            sort_keys=True,
            separators=(",", ":"),
        )
        if tags
        else "[]"
        if tags_value is not None
        else ""
    )
    for key in ("build_profile", "preset_id", "machine_name", "cpu", "gpu"):
        if key in context and not isinstance(context[key], str):
            raise ReportError("invalid_schema", f"context {key} must be a string")
    build_profile = snapshot.get("build_profile")
    if not isinstance(build_profile, str):
        build_profile = text_value("build_profile")
    preset_id = snapshot.get("preset_id")
    if not isinstance(preset_id, str):
        preset_id = text_value("preset_id")
    if preset_id:
        try:
            UUID(preset_id)
        except ValueError as error:
            raise ReportError("invalid_schema", "runner preset_id is not a UUID") from error
    preset_revision = snapshot.get("revision")
    if type(preset_revision) is not int or preset_revision <= 0:
        preset_revision = context.get("preset_revision", "")
    if preset_revision != "" and (type(preset_revision) is not int or preset_revision <= 0):
        raise ReportError("invalid_schema", "context preset_revision must be a positive integer")
    values = [
        "2",
        json.dumps(
            {
                "version": 1,
                "origin": "google-benchmark-json",
                "context": context,
                **({"runner_snapshot": job.snapshot} if job is not None else {}),
                "metric_snapshot": {
                    "version": 1,
                    "descriptors": {
                        descriptor.metric_id: (descriptor.source, descriptor.dimension)
                        for descriptor in report.descriptors
                    },
                    "original_units": [
                        (
                            value.case_key,
                            value.metric_id,
                            value.repetition
                            if value.repetition is not None
                            else value.aggregate_name,
                            value.original_unit,
                        )
                        for value in (*report.samples, *report.aggregates)
                    ],
                },
            },
            separators=(",", ":"),
        ),
        import_key,
        text_value("git_commit") or text_value("git"),
        json.dumps(
            {key: context[key] for key in ("host_name", "os", "architecture") if key in context},
            separators=(",", ":"),
        ),
        json.dumps(
            {key: context[key] for key in ("build_type", "compiler") if key in context},
            separators=(",", ":"),
        ),
        text_value("git_branch"),
        "1"
        if isinstance(dirty_value, bool) and dirty_value
        else ("0" if isinstance(dirty_value, bool) else ""),
        build_profile,
        preset_id,
        str(preset_revision) if preset_revision else "",
        text_value("machine_name") or text_value("host_name"),
        text_value("os"),
        text_value("architecture"),
        text_value("compiler"),
        text_value("cpu"),
        text_value("gpu"),
        tags_json,
        str(len(tags)),
    ]
    for key, value in tags:
        values.extend((key, value))
    values.append(str(len(report.cases)))
    for case in report.cases:
        values.extend((case.case_key, case.outcome))
    values.append(str(len(report.descriptors)))
    for descriptor in report.descriptors:
        values.extend(
            (
                descriptor.metric_id,
                descriptor.group_path,
                descriptor.unit,
                descriptor.direction,
                ",".join(descriptor.aggregates),
            )
        )
    values.append(str(len(report.samples)))
    for sample in report.samples:
        values.extend(
            (sample.case_key, sample.metric_id, str(sample.repetition), repr(sample.value))
        )
    values.append(str(len(report.aggregates)))
    for aggregate in report.aggregates:
        values.extend(
            (
                aggregate.case_key,
                aggregate.metric_id,
                str(aggregate.aggregate_name),
                repr(aggregate.value),
            )
        )
    if any("\0" in value for value in values):
        raise ReportError("invalid_schema", "NUL is not allowed in report metadata")
    return ("\0".join(values) + "\0").encode("utf-8")


def _existing(root: Path, import_key: str, digest: str, job: JobImport | None) -> str | None:
    database = root / "performance-hub.sqlite3"
    if not database.exists():
        return None
    if database.is_symlink() or not database.is_file():
        raise ImportServiceError("storage_unavailable", "Storage database is not a regular file")
    try:
        with closing(
            sqlite3.connect(database.as_uri() + "?mode=ro", uri=True, timeout=5)
        ) as connection:
            if job is None:
                rows = connection.execute(
                    "SELECT run_id FROM runs WHERE source='import' AND import_key=? "
                    "AND canonical_job_id IS NULL AND status='completed'",
                    (import_key,),
                ).fetchall()
            else:
                rows = connection.execute(
                    "SELECT run_id FROM runs WHERE canonical_job_id=? AND run_id=? "
                    "AND status='completed'",
                    (str(job.job_id), str(job.run_link_id)),
                ).fetchall()
    except sqlite3.Error as error:
        raise ImportServiceError("storage_unavailable", str(error)) from error
    if len(rows) > 1:
        raise ImportServiceError("storage_unavailable", "Import identity resolves to multiple Runs")
    if not rows:
        return None
    run_id = str(rows[0][0])
    artifact = root / "runs" / run_id / "reports" / "google-benchmark.json"
    if artifact.is_symlink() or not artifact.is_file():
        raise ImportServiceError("storage_unavailable", "Previously imported raw report is missing")
    if hashlib.sha256(artifact.read_bytes()).hexdigest() != digest:
        raise ImportServiceError("storage_unavailable", "Previously imported raw report is corrupt")
    return run_id


def import_report(
    path: Path, root: Path, native_import: Path, *, job: JobImport | None = None
) -> ImportOutcome:
    """Import an immutable Run by JobId, or by report digest for offline imports."""
    report = parse_file(path)
    digest = hashlib.sha256(report.raw).hexdigest()
    import_key = str(job.job_id) if job is not None else digest
    payload = _wire(report, import_key, job)
    root = _storage_root(root)
    if not native_import.is_file():
        raise ImportServiceError("storage_unavailable", "Native import executable unavailable")
    root.mkdir(parents=True, exist_ok=True)
    lock_path = root / ".benchmark-import.lock"
    lock_fd = os.open(lock_path, os.O_CREAT | os.O_RDWR | os.O_NOFOLLOW, 0o600)
    try:
        fcntl.flock(lock_fd, fcntl.LOCK_EX)
        existing = _existing(root, import_key, digest, job)
        if existing is not None:
            return ImportOutcome(existing, True)
        with tempfile.NamedTemporaryFile(dir=root, suffix=".json", delete=False) as snapshot:
            snapshot.write(report.raw)
            snapshot_path = Path(snapshot.name)
        try:
            command = [str(native_import), str(root), str(snapshot_path)]
            if job is not None:
                command.extend((str(job.run_link_id), job.created_at, job.started_at or ""))
            if job is not None:
                command = [
                    sys.executable,
                    str(Path(job_process.__file__).resolve()),
                    "--import",
                    str(_IMPORT_TIMEOUT_SECONDS),
                    str(lock_fd),
                    *command,
                ]
            process = subprocess.run(
                command,
                input=payload,
                capture_output=True,
                timeout=_IMPORT_TIMEOUT_SECONDS if job is None else None,
                check=False,
                start_new_session=job is not None,
                pass_fds=(lock_fd,),
            )
        except (OSError, subprocess.SubprocessError) as error:
            raise ImportServiceError("storage_unavailable", str(error)) from error
        finally:
            snapshot_path.unlink(missing_ok=True)
        if process.returncode != 0:
            if job is not None:
                existing = _existing(root, import_key, digest, job)
                if existing is not None:
                    return ImportOutcome(existing, True)
            raise ImportServiceError(
                "import_failed",
                process.stderr.decode("utf-8", errors="replace").strip()
                or f"Native importer exited with code {process.returncode}",
            )
        run_id = process.stdout.decode("ascii", errors="strict").strip()
        if not run_id:
            raise ImportServiceError("import_failed", "Native importer did not return RunId")
        if job is not None and run_id != str(job.run_link_id):
            raise ImportServiceError(
                "import_failed", "Native importer returned a different reserved RunId"
            )
        return ImportOutcome(run_id, False)
    finally:
        # Unlock by closing the last reference to the shared file description.
        os.close(lock_fd)


def main() -> int:
    parser = argparse.ArgumentParser(description="Import a Google Benchmark JSON report")
    parser.add_argument("report", type=Path)
    parser.add_argument("--storage-root", type=Path, required=True)
    parser.add_argument("--native-import", type=Path, required=True)
    args = parser.parse_args()
    try:
        result = import_report(args.report, args.storage_root, args.native_import)
    except (ReportError, ImportServiceError, OSError) as error:
        parser.exit(1, f"{getattr(error, 'code', 'io_error')}: {error}\n")
    print(result.run_id)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
