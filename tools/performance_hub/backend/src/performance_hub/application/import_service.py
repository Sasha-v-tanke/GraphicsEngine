"""CPU-only Google Benchmark importer using the native Run repository."""

import argparse
import fcntl
import hashlib
import json
import os
import sqlite3
import subprocess
import tempfile
from contextlib import closing
from dataclasses import dataclass
from pathlib import Path
from typing import Literal

from performance_hub.application.benchmark_report import ParsedReport, ReportError, parse_file


class ImportServiceError(RuntimeError):
    def __init__(self, code: Literal["storage_unavailable", "import_failed"], detail: str):
        self.code = code
        super().__init__(detail)


@dataclass(frozen=True)
class ImportOutcome:
    run_id: str
    already_imported: bool


def _wire(report: ParsedReport, digest: str) -> bytes:
    context = report.context
    values = [
        json.dumps(
            {"version": 1, "origin": "google-benchmark-json", "context": context},
            separators=(",", ":"),
        ),
        digest,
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


def _existing(root: Path, digest: str) -> str | None:
    database = root / "performance-hub.sqlite3"
    if not database.exists():
        return None
    if database.is_symlink() or not database.is_file():
        raise ImportServiceError("storage_unavailable", "Storage database is not a regular file")
    try:
        with closing(
            sqlite3.connect(database.as_uri() + "?mode=ro", uri=True, timeout=5)
        ) as connection:
            row = connection.execute(
                "SELECT run_id FROM runs WHERE source='import' AND job_id=? "
                "AND status='completed' LIMIT 1",
                (digest,),
            ).fetchone()
    except sqlite3.Error as error:
        raise ImportServiceError("storage_unavailable", str(error)) from error
    if row is None:
        return None
    run_id = str(row[0])
    artifact = root / "runs" / run_id / "reports" / "google-benchmark.json"
    if artifact.is_symlink() or not artifact.is_file():
        raise ImportServiceError("storage_unavailable", "Previously imported raw report is missing")
    if hashlib.sha256(artifact.read_bytes()).hexdigest() != digest:
        raise ImportServiceError("storage_unavailable", "Previously imported raw report is corrupt")
    return run_id


def import_report(path: Path, root: Path, native_import: Path) -> ImportOutcome:
    """Import exactly one immutable Run; repeated bytes return its original RunId."""
    report = parse_file(path)
    digest = hashlib.sha256(report.raw).hexdigest()
    payload = _wire(report, digest)
    if root.is_symlink() or (root.exists() and not root.is_dir()):
        raise ImportServiceError("storage_unavailable", "Storage root is not a directory")
    if not native_import.is_file():
        raise ImportServiceError("storage_unavailable", "Native import executable unavailable")
    root.mkdir(parents=True, exist_ok=True)
    lock_path = root / ".benchmark-import.lock"
    lock_fd = os.open(lock_path, os.O_CREAT | os.O_RDWR | os.O_NOFOLLOW, 0o600)
    try:
        fcntl.flock(lock_fd, fcntl.LOCK_EX)
        existing = _existing(root, digest)
        if existing is not None:
            return ImportOutcome(existing, True)
        with tempfile.NamedTemporaryFile(dir=root, suffix=".json", delete=False) as snapshot:
            snapshot.write(report.raw)
            snapshot_path = Path(snapshot.name)
        try:
            process = subprocess.run(
                [str(native_import), str(root), str(snapshot_path)],
                input=payload,
                capture_output=True,
                timeout=60,
                check=False,
            )
        except (OSError, subprocess.SubprocessError) as error:
            raise ImportServiceError("storage_unavailable", str(error)) from error
        finally:
            snapshot_path.unlink(missing_ok=True)
        if process.returncode != 0:
            raise ImportServiceError(
                "import_failed", process.stderr.decode("utf-8", errors="replace").strip()
            )
        run_id = process.stdout.decode("ascii", errors="strict").strip()
        if not run_id:
            raise ImportServiceError("import_failed", "Native importer did not return RunId")
        return ImportOutcome(run_id, False)
    finally:
        fcntl.flock(lock_fd, fcntl.LOCK_UN)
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
