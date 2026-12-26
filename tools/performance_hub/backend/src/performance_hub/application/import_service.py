"""CPU-only Google Benchmark importer using the native Run repository."""

import argparse
import fcntl
import hashlib
import json
import os
import sqlite3
import subprocess
import sys
import tempfile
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
    context = report.context
    values = [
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
        str(context.get("git_commit", context.get("git", ""))),
        json.dumps(
            {key: context[key] for key in ("host_name", "os", "architecture") if key in context},
            separators=(",", ":"),
        ),
        json.dumps(
            {key: context[key] for key in ("build_type", "compiler") if key in context},
            separators=(",", ":"),
        ),
        str(len(report.cases)),
    ]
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


def _existing(
    root: Path, import_key: str, digest: str, job: JobImport | None
) -> str | None:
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
                command.extend(
                    (str(job.run_link_id), job.created_at, job.started_at or "")
                )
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
