#!/usr/bin/env python3
"""ECS baseline runner with durable checkpointing and strict same-host resume."""

import argparse
import fcntl
import hashlib
import itertools
import json
import mmap
import ctypes
import math
import os
import platform
import re
import shlex
import shutil
import signal
import socket
import stat
import struct
import subprocess
import sys
import time
import uuid


def platform_name():
    """Return the platform used for runner behavior; tests may inject a fixture platform."""
    return sys.platform


PAUSE_REQUEST = "pause.request"
LIFECYCLE_STATE = "lifecycle.json"
PREPARATION = "preparation.json"
_PAUSE_SIGNAL = False


class PauseRequested(Exception):
    pass


def parse_duration(value):
    match = re.fullmatch(r"([0-9]+(?:\.[0-9]+)?)(s|m|h)", value)
    if not match:
        raise argparse.ArgumentTypeError("expected a positive duration such as 30s, 45m or 2h")
    seconds = float(match.group(1)) * {"s": 1.0, "m": 60.0, "h": 3600.0}[match.group(2)]
    if not math.isfinite(seconds) or seconds <= 0:
        raise argparse.ArgumentTypeError("time budget must be positive and finite")
    return seconds


class Lifecycle:
    def __init__(self, output, budget):
        self.output = Path(output)
        self.started = time.monotonic()
        self.deadline = None if budget is None else self.started + budget
        self.reason = None

    def boundary(self):
        global _PAUSE_SIGNAL
        if _PAUSE_SIGNAL:
            self.reason = "signal"
        elif (self.output / PAUSE_REQUEST).exists():
            self.reason = "owner-request"
        elif self.deadline is not None and time.monotonic() >= self.deadline:
            self.reason = "time-budget"
        if self.reason:
            raise PauseRequested(self.reason)

    def consume_request(self):
        request = self.output / PAUSE_REQUEST
        if request.exists():
            acknowledged = self.output / (PAUSE_REQUEST + ".ack")
            if acknowledged.exists():
                raise RunnerError("pause acknowledgement already exists")
            request.unlink()
            fsync_dir(self.output)

    def write_state(self, identity_digest, records, expected, status):
        now = time.monotonic()
        atomic_write(self.output / LIFECYCLE_STATE, canonical({
            "protocol_version": VERSION,
            "identity_digest": identity_digest,
            "status": status,
            "reason": self.reason,
            "committed_build_snapshots": len(read_json(self.output / PREPARATION, "preparation manifest").get("snapshots", {})) if (self.output / PREPARATION).is_file() else 0,
            "target_build_snapshots": 4,
            "committed_count": len(records),
            "target_count": len(expected),
            "next_record_id": next_record_id(expected, records),
            "elapsed_seconds": now - self.started,
            "deadline_overshoot_seconds": max(0.0, now - self.deadline) if self.deadline else 0.0,
        }))


def pause_session(session):
    output = Path(session).expanduser().resolve()
    if not output.is_dir() or not (output / IDENTITY).is_file():
        raise RunnerError("pause requires an initialized existing session")
    request = output / PAUSE_REQUEST
    flags = os.O_WRONLY | os.O_CREAT | os.O_EXCL | getattr(os, "O_NOFOLLOW", 0)
    try:
        fd = os.open(request, flags, 0o600)
    except FileExistsError:
        return "pause already requested"
    with os.fdopen(fd, "wb") as stream:
        stream.write(canonical({"protocol_version": VERSION, "requested_at": time.time()}))
        stream.flush()
        os.fsync(stream.fileno())
    fsync_dir(output)
    return "pause request durably recorded"


def run_isolated(args, cwd=None, check=True, capture_output=False,
                  separate_stderr=False):
    result = subprocess.run(
        args, cwd=cwd, check=False, text=True,
        stdout=subprocess.PIPE if capture_output else None,
        stderr=(subprocess.PIPE if capture_output and separate_stderr
                else subprocess.STDOUT if capture_output else None),
        start_new_session=True,
    )
    if check and result.returncode:
        raise subprocess.CalledProcessError(
            result.returncode, args, output=result.stdout, stderr=result.stderr
        )
    return result


def observed_record_case(record_id, cases):
    if record_id.endswith("/allocation-probe.json"):
        return "BM_EcsAllocationProbe", 0
    match = re.fullmatch(r"(Debug|Release)-(alloc|timing)/(\d{3})-(\d{2})\.json", record_id)
    if not match or not isinstance(cases, (list, tuple)) or int(match.group(3)) >= len(cases):
        raise RunnerError("observed measurement ID is outside the canonical matrix")
    return cases[int(match.group(3))], int(match.group(4))


def begin_observed_transaction(output, identity_digest, expected, records, record_id,
                               benchmark_case, repetition, build_provenance,
                               transaction_id=None):
    output = Path(output)
    if (platform_name() != "darwin" or record_id not in expected or record_id in records
            or (output / JOURNAL).exists()):
        raise RunnerError("cannot begin an unexpected or overlapping observed measurement")
    executable_sha256 = build_provenance.get("binary", {}).get("sha256")
    if not isinstance(executable_sha256, str) or not re.fullmatch(r"[0-9a-f]{64}", executable_sha256):
        raise RunnerError("observed transaction executable SHA256 invalid")
    build_snapshot_id = hashlib.sha256(canonical(build_provenance)).hexdigest()
    transaction_id = transaction_id or uuid.uuid4().hex
    if not isinstance(transaction_id, str) or not re.fullmatch(r"[0-9a-f]{32}", transaction_id):
        raise RunnerError("observed transaction ID is invalid")
    label, filename = record_id.split("/", 1)
    staging_path = f"{STAGING}/{transaction_id}.benchmark"
    provenance_staging_path = staging_path + ".provenance"
    raw_path = f"{RAW}/{label}/{filename}"
    transaction = {
        "protocol_version": VERSION, "state": "RUNNING",
        "transaction_id": transaction_id, "identity_digest": identity_digest,
        "record_id": record_id, "staging_path": staging_path, "raw_path": raw_path,
        "record_sha256": None,
        "provenance_staging_path": provenance_staging_path,
        "provenance_raw_path": raw_path + ".provenance.json",
        "provenance_sha256": None, "child_pid": 0,
        "benchmark_case": benchmark_case, "repetition": repetition,
        "build_snapshot_id": build_snapshot_id, "executable_sha256": executable_sha256,
    }
    for relative in (staging_path, provenance_staging_path, raw_path,
                     transaction["provenance_raw_path"]):
        path = output / relative
        if path.exists() or path.is_symlink() or path.parent.is_symlink():
            raise RunnerError("observed transaction path already exists or is symlinked")
    atomic_write(output / JOURNAL, canonical(transaction))
    return transaction


def run_observed_child(args, output, transaction, binary, build_provenance, boundary=None):
    if platform_name() != "darwin":
        raise RunnerError("compiled-in dyld observer may only be requested on macOS")
    output = Path(output)
    stage = output / transaction["staging_path"]
    sidecar = output / transaction["provenance_staging_path"]
    binary = Path(binary).resolve(strict=True)
    if (stage.parent != sidecar.parent or stage.parent.name != STAGING
            or sidecar.exists() or sidecar.is_symlink() or stage.exists() or stage.is_symlink()):
        raise RunnerError("observed child staging paths are ambiguous or already exist")
    executable_sha256 = transaction["executable_sha256"]
    if digest(binary) != executable_sha256:
        raise RunnerError("pinned benchmark executable changed before child launch")
    observer_args = [
        "--ge-observer-sidecar=" + str(sidecar.resolve()),
        "--ge-observer-identity=" + transaction["identity_digest"],
        "--ge-observer-measurement=" + transaction["record_id"],
        "--ge-observer-build=" + transaction["build_snapshot_id"],
        "--ge-observer-executable=" + executable_sha256,
        "--ge-observer-case=" + transaction["benchmark_case"],
        "--ge-observer-repetition=" + str(transaction["repetition"]),
    ]
    try:
        if boundary:
            boundary()
        child = subprocess.Popen(args + observer_args, start_new_session=True)
    except OSError as error:
        journal_path = output / JOURNAL
        if journal_path.is_file() and not stage.exists() and not sidecar.exists():
            try:
                pending = read_json(journal_path, "failed child launch intent")
                if pending.get("transaction_id") == transaction["transaction_id"]:
                    journal_path.unlink()
                    fsync_dir(journal_path.parent)
            except RunnerError:
                pass
        raise RunnerError("cannot launch observed benchmark child: " + str(error)) from error
    except BaseException:
        journal_path = output / JOURNAL
        if journal_path.is_file() and not stage.exists() and not sidecar.exists():
            try:
                pending = read_json(journal_path, "cancelled child launch intent")
                if pending.get("transaction_id") == transaction["transaction_id"]:
                    journal_path.unlink()
                    fsync_dir(journal_path.parent)
            except RunnerError:
                pass
        raise

    transaction["child_pid"] = child.pid
    try:
        atomic_write(output / JOURNAL, canonical(transaction))
    except (OSError, RunnerError):
        # The child sidecar carries its own PID; recovery can still resolve this
        # narrow parent-journal update gap without launching a second child.
        pass
    return_code = child.wait()
    if return_code != 0:
        detail = ""
        if sidecar.is_file() and not sidecar.is_symlink():
            try:
                failure = read_json(sidecar, "unqualified child sidecar")
                detail = "; observer status=" + str(failure.get("status"))
                flags = failure.get("failure_flags")
                if isinstance(flags, list) and flags:
                    detail += "; " + "; ".join(str(item) for item in flags)
            except RunnerError:
                detail = "; child sidecar is malformed"
        raise RunnerError(
            "benchmark child exited without qualified runtime provenance: "
            + str(return_code) + detail
        )
    if sidecar.is_symlink() or not sidecar.is_file() or sidecar.stat().st_size > 32 * 1024 * 1024:
        raise RunnerError("benchmark child did not atomically publish a bounded sidecar")
    document = read_json(sidecar, "child provenance sidecar")
    summary = validate_child_sidecar(
        document, child_pid=child.pid, binary=binary,
        executable_sha256=executable_sha256,
        identity_digest=transaction["identity_digest"],
        measurement_id=transaction["record_id"],
        build_snapshot_id=transaction["build_snapshot_id"],
        benchmark_case=transaction["benchmark_case"],
        repetition=transaction["repetition"],
        build_provenance=build_provenance,
    )
    if digest(binary) != executable_sha256:
        raise RunnerError("benchmark executable changed while observed child was running")
    envelope = {
        "wrapper_version": 1,
        "child_sidecar": document,
        "child_sidecar_sha256": hashlib.sha256(canonical(document)).hexdigest(),
        "file_hashes": summary["file_hashes"],
        "resolved_dependencies": summary["resolved_dependencies"],
        "cache_files": summary["cache_files"],
    }
    atomic_write(sidecar, canonical(envelope))
    if sidecar.stat().st_size > 32 * 1024 * 1024:
        raise RunnerError("parent-validated provenance envelope exceeds the sidecar size bound")
    return {
        "staging_path": transaction["provenance_staging_path"],
        "sha256": digest(sidecar), "child_pid": child.pid, "summary": summary,
    }


def prepare_observed_transaction(output, transaction, child_pid, result, provenance_info,
                                 cases, build_provenance):
    output = Path(output)
    journal_path = output / JOURNAL
    journal = read_json(journal_path, "observed transaction journal")
    if (journal.get("state") != "RUNNING"
            or journal.get("transaction_id") != transaction["transaction_id"]
            or journal.get("record_id") != transaction["record_id"]
            or journal.get("identity_digest") != transaction["identity_digest"]):
        raise RunnerError("observed transaction journal changed before prepare")
    stage = output / journal["staging_path"]
    sidecar = output / journal["provenance_staging_path"]
    if (stage.is_symlink() or sidecar.is_symlink() or not stage.is_file()
            or not sidecar.is_file() or stage.parent.is_symlink()):
        raise RunnerError("observed child did not leave both durable staging artifacts")
    benchmark_case, repetition = observed_record_case(journal["record_id"], cases)
    if (benchmark_case != journal["benchmark_case"] or repetition != journal["repetition"]
            or provenance_info.get("child_pid") != child_pid
            or provenance_info.get("staging_path") != journal["provenance_staging_path"]
            or digest(sidecar) != provenance_info.get("sha256")):
        raise RunnerError("observed transaction child/case/sidecar identity mismatch")
    validate_record_for_id(journal["record_id"], result, cases)
    sidecar_document = read_json(sidecar, "prepared child provenance")
    validate_child_sidecar(
        sidecar_document, child_pid=child_pid,
        binary=build_provenance["binary"]["path"],
        executable_sha256=journal["executable_sha256"],
        identity_digest=journal["identity_digest"], measurement_id=journal["record_id"],
        build_snapshot_id=journal["build_snapshot_id"],
        benchmark_case=benchmark_case, repetition=repetition,
        build_provenance=build_provenance,
    )
    journal["child_pid"] = child_pid
    journal["state"] = "PREPARED"
    journal["record_sha256"] = digest(stage)
    journal["provenance_sha256"] = digest(sidecar)
    atomic_write(journal_path, canonical(journal))
    return journal


def commit_observed_result(output, identity_digest, expected, records, transaction,
                           child_pid, result, provenance_info, cases, build_provenance,
                           fault=None):
    journal = prepare_observed_transaction(
        output, transaction, child_pid, result, provenance_info, cases, build_provenance
    )
    if journal["identity_digest"] != identity_digest:
        raise RunnerError("observed transaction identity changed before commit")
    commit_transaction(output, journal, records, expected, fault)


def commit_preparation_snapshot(output, identity_digest, label):
    identity = read_json(Path(output) / IDENTITY, "identity")
    provenance = identity.get("builds", {}).get(label)
    if not isinstance(provenance, dict):
        raise RunnerError("build snapshot provenance missing: " + label)
    directory = Path(output) / label
    artifacts = []
    for name in ("build.log", "CMakeCache.txt", "compile_commands.json", "runtime-inspection.txt"):
        path = directory / name
        if path.is_symlink() or not path.is_file():
            raise RunnerError("build snapshot artifact missing: " + str(path))
        artifacts.append({"path": str(path.relative_to(output)), "sha256": digest(path)})
    binary = provenance.get("binary", {})
    binary_path = Path(binary.get("path", ""))
    if not binary_path.is_file() or digest(binary_path) != binary.get("sha256"):
        raise RunnerError("build snapshot executable hash mismatch: " + label)
    artifacts.append({"path": str(binary_path), "sha256": binary["sha256"]})
    manifest_path = Path(output) / PREPARATION
    if manifest_path.exists():
        manifest = read_json(manifest_path, "preparation manifest")
        if (not isinstance(manifest, dict) or manifest.get("protocol_version") != VERSION
                or manifest.get("identity_digest") != identity_digest
                or not isinstance(manifest.get("snapshots"), dict)):
            raise RunnerError("preparation manifest identity/schema mismatch")
    else:
        manifest = {"protocol_version": VERSION, "identity_digest": identity_digest, "snapshots": {}}
    snapshot = {
        "configuration": label, "exit_status": 0,
        "build_inputs": {"configure": provenance["configure"], "build": provenance["build"],
                         "compiler": provenance["compiler"]},
        "artifacts": artifacts, "provenance": provenance,
    }
    old = manifest["snapshots"].get(label)
    if old is not None and old != snapshot:
        raise RunnerError("committed build snapshot changed: " + label)
    manifest["snapshots"][label] = snapshot
    atomic_write(manifest_path, canonical(manifest))


def validate_preparation(output, identity_digest):
    required = {"Debug-timing", "Debug-alloc", "Release-timing", "Release-alloc"}
    manifest = read_json(Path(output) / PREPARATION, "preparation manifest")
    identity = read_json(Path(output) / IDENTITY, "identity")
    if (not isinstance(manifest, dict) or manifest.get("protocol_version") != VERSION
            or manifest.get("identity_digest") != identity_digest
            or set(manifest.get("snapshots", {})) != required
            or set(identity.get("builds", {})) != required):
        raise RunnerError("all four independently committed build snapshots are required")
    for label in sorted(required):
        snapshot, provenance = manifest["snapshots"][label], identity["builds"][label]
        if (snapshot.get("configuration") != label or snapshot.get("exit_status") != 0
                or snapshot.get("provenance") != provenance):
            raise RunnerError("build snapshot provenance mismatch: " + label)
        artifacts = snapshot.get("artifacts")
        if not isinstance(artifacts, list) or not artifacts:
            raise RunnerError("build snapshot artifact inventory missing: " + label)
        for artifact in artifacts:
            path = Path(artifact["path"])
            if not path.is_absolute():
                path = Path(output) / path
            if path.is_symlink() or not path.is_file() or digest(path) != artifact["sha256"]:
                raise RunnerError("pinned build artifact changed: " + str(path))
    return manifest

from pathlib import Path

VERSION = 4
MANIFEST, IDENTITY, LOCK, JOURNAL = "completion.json", "identity.json", ".runner.lock", "transaction.json"
RAW, STAGING = "raw", ".staging"
ENV_KEYS = ("CC", "CXX", "CFLAGS", "CXXFLAGS", "CPPFLAGS", "LDFLAGS", "LD_LIBRARY_PATH",
            "DYLD_LIBRARY_PATH", "DYLD_FALLBACK_LIBRARY_PATH", "PATH", "CMAKE_PREFIX_PATH",
            "PKG_CONFIG_PATH", "PYTHONPATH", "PYTHONHOME", "VIRTUAL_ENV", "CONDA_PREFIX",
            "CMAKE_GENERATOR", "CMAKE_TOOLCHAIN_FILE", "CMAKE_BUILD_PARALLEL_LEVEL",
            "MAKEFLAGS", "NINJAFLAGS", "SDKROOT", "MACOSX_DEPLOYMENT_TARGET",
            "CPATH", "C_INCLUDE_PATH", "CPLUS_INCLUDE_PATH", "LIBRARY_PATH",
            "LD_PRELOAD", "DYLD_INSERT_LIBRARIES", "SOURCE_DATE_EPOCH",
            "OMP_NUM_THREADS", "OMP_PROC_BIND", "OMP_PLACES", "GOMP_CPU_AFFINITY")


class RunnerError(RuntimeError):
    pass


def canonical(value):
    return (json.dumps(value, sort_keys=True, separators=(",", ":"), ensure_ascii=True,
                       allow_nan=False) + "\n").encode()


def digest(path):
    result = hashlib.sha256()
    with Path(path).open("rb") as stream:
        for chunk in iter(lambda: stream.read(1024 * 1024), b""):
            result.update(chunk)
    return result.hexdigest()


def fsync_dir(path):
    fd = os.open(str(path), os.O_RDONLY)
    try:
        os.fsync(fd)
    finally:
        os.close(fd)


def atomic_write(path, data, fault=None, label="write"):
    path = Path(path)
    path.parent.mkdir(parents=True, exist_ok=True)
    temporary = path.with_name(path.name + "." + uuid.uuid4().hex + ".tmp")
    try:
        with temporary.open("xb") as stream:
            stream.write(data)
            stream.flush()
            os.fsync(stream.fileno())
        if fault:
            fault(label + ":fsynced")
        os.replace(temporary, path)
        fsync_dir(path.parent)
        if fault:
            fault(label + ":replaced")
    finally:
        if temporary.exists():
            temporary.unlink()


def unique_object(pairs):
    result = {}
    for key, value in pairs:
        if key in result:
            raise ValueError("duplicate JSON object key: " + key)
        result[key] = value
    return result


def reject_json_constant(value):
    raise ValueError("non-finite JSON number: " + value)


def read_json(path, label):
    try:
        if Path(path).is_symlink():
            raise RunnerError(f"symlinked {label} is not trusted")
        return json.loads(Path(path).read_text(encoding="utf-8"),
                          object_pairs_hook=unique_object, parse_constant=reject_json_constant)
    except (OSError, UnicodeError, json.JSONDecodeError, ValueError) as error:
        raise RunnerError(f"invalid {label}: {error}") from error


def command(args, cwd=None):
    try:
        return run_isolated(args, cwd=cwd, check=True, capture_output=True).stdout
    except (OSError, subprocess.CalledProcessError) as error:
        raise RunnerError(f"command failed {args}: {error}") from error

def benchmark_catalog(args):
    try:
        result = run_isolated(
            args, check=False, capture_output=True, separate_stderr=True
        )
    except OSError as error:
        raise RunnerError(f"benchmark catalog command failed {args}: {error}") from error
    if result.returncode:
        raise RunnerError(
            f"benchmark catalog command failed {args}: exit {result.returncode}; "
            f"stderr: {result.stderr}"
        )
    catalog = result.stdout.splitlines()
    if len(catalog) != len(set(catalog)):
        raise RunnerError("benchmark catalog contains duplicate entries")
    if set(catalog) != matrix():
        missing = sorted(matrix() - set(catalog))
        unexpected = sorted(set(catalog) - matrix())
        raise RunnerError(
            "benchmark catalog differs from registered 288-case matrix; "
            f"missing={missing[:5]}, unexpected={unexpected[:5]}"
        )
    return catalog


def host_id():
    if sys.platform.startswith("linux"):
        for path in (Path("/etc/machine-id"), Path("/var/lib/dbus/machine-id")):
            if path.is_file() and path.read_text().strip():
                return path.read_text().strip()
    if sys.platform == "darwin":
        match = re.search(r'"IOPlatformUUID"\s*=\s*"([^"]+)"',
                          command(["ioreg", "-rd1", "-c", "IOPlatformExpertDevice"]))
        if match:
            return match.group(1)
    raise RunnerError("stable host identity unavailable")


def process_start(pid):
    if sys.platform.startswith("linux"):
        try:
            stat = Path(f"/proc/{pid}/stat").read_text()
            closing = stat.rfind(")")
            fields = stat[closing + 2:].split()
            return fields[19] if closing >= 0 and len(fields) > 19 else None
        except (OSError, IndexError):
            return None
    if sys.platform == "darwin":
        try:
            return command(["ps", "-o", "lstart=", "-p", str(pid)]).strip() or None
        except RunnerError:
            return None
    return None


def validate_identity(document, case):
    def require(ok, field):
        if not ok:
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

    def number(field, positive=False):
        value = record.get(field)
        if type(value) not in (int, float) or not math.isfinite(value):
            raise ValueError(f"{case}: invalid {field}")
        if (value <= 0) if positive else (value < 0):
            raise ValueError(f"{case}: invalid {field}")

    if record.get("time_unit") not in ("ns", "us", "ms", "s"):
        raise ValueError(f"{case}: invalid time_unit")
    number("real_time", True)
    number("items_per_second", True)
    number("process_peak_rss_available")
    if record["process_peak_rss_available"] != 1:
        raise ValueError(f"{case}: RSS unavailable")
    number("process_peak_rss_bytes", True)
    number("allocations_available")
    if record["allocations_available"] != int(instrumented):
        raise ValueError(f"{case}: allocation availability mismatch")
    if instrumented:
        number("cpp_new_calls_per_iteration")
    elif "cpp_new_calls_per_iteration" in record:
        raise ValueError(f"{case}: unexpected allocation metric")
    return record


def matrix():
    cases = set()
    for family, modes in (("Scan", (0, 1)), ("Mixed", (1, 2, 8)),
                          ("Structural", (0, 1)), ("Hierarchy", (None,))):
        for size, density, mix, mode in itertools.product(
                (1000, 10000, 100000, 1000000), range(3), (2, 4, 8), modes):
            values = [size, density, mix] + ([] if mode is None else [mode])
            cases.add("BM_EcsWorkload" + family + "/" + "/".join(map(str, values)) + "/real_time")
    return cases


def smoke_matrix():
    return {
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


def planned(cases, repetitions):
    result = set()
    for config, alloc in itertools.product(("Debug", "Release"), (False, True)):
        label = config + ("-alloc" if alloc else "-timing")
        if alloc:
            result.add(label + "/allocation-probe.json")
        for index, _ in enumerate(sorted(cases)):
            for repetition in range(repetitions):
                result.add(f"{label}/{index:03d}-{repetition:02d}.json")
    return result

def ordered_measurement_ids(expected):
    """Return the exact execution order shared by lifecycle reporting and run_build."""
    ordered = []
    for label in ("Debug-timing", "Debug-alloc", "Release-timing", "Release-alloc"):
        prefix = label + "/"
        probe_id = prefix + "allocation-probe.json"
        if probe_id in expected:
            ordered.append(probe_id)
        numbered = []
        for record_id in expected:
            if not record_id.startswith(prefix):
                continue
            match = re.fullmatch(r"(\\d{3})-(\\d{2})\\.json", record_id[len(prefix):])
            if not match:
                if record_id != probe_id:
                    raise RunnerError("measurement plan contains an unknown record ID: " + record_id)
                continue
            numbered.append((int(match.group(1)), int(match.group(2)), record_id))
        ordered.extend(record_id for _, _, record_id in sorted(numbered))
    if len(ordered) != len(expected):
        raise RunnerError("measurement plan contains records outside the four execution configurations")
    return ordered


def next_record_id(expected, records):
    return next((record_id for record_id in ordered_measurement_ids(expected)
                 if record_id not in records), None)


def git_state(root):
    sha = command(["git", "rev-parse", "HEAD"], root).strip()
    tree = command(["git", "rev-parse", "HEAD^{tree}"], root).strip()
    status = command(["git", "status", "--porcelain", "--untracked-files=all"], root)
    if status.strip():
        raise RunnerError("checkout must be clean including untracked files")
    return {"commit": sha, "tree": tree, "status": status}


def parse_linux_cpuinfo(cpuinfo_text):
    """Parse Linux /proc/cpuinfo into the runner's canonical CPU identity."""
    if not isinstance(cpuinfo_text, str) or not cpuinfo_text.strip():
        raise RunnerError("stable CPU identity unavailable: empty /proc/cpuinfo")

    records = []
    current = {}
    required = ("processor", "vendor_id", "model name", "cpu family",
                "model", "stepping", "physical id", "core id")
    numeric = ("processor", "cpu family", "model", "stepping", "physical id", "core id")
    common = ("vendor_id", "model name", "cpu family", "model", "stepping")

    for line_number, line in enumerate(cpuinfo_text.splitlines(), 1):
        if not line.strip(" \t\r"):
            if current:
                records.append(current)
                current = {}
            elif records:
                raise RunnerError(
                    f"malformed /proc/cpuinfo: empty CPU record before line {line_number}"
                )
            continue
        if ":" not in line:
            raise RunnerError(
                f"malformed /proc/cpuinfo line {line_number}: missing ':' separator"
            )
        key, value = line.split(":", 1)
        key = key.strip(" \t")
        value = value.strip(" \t")
        if not key:
            raise RunnerError(f"malformed /proc/cpuinfo line {line_number}: empty key")
        if key in current:
            raise RunnerError(f"duplicate /proc/cpuinfo field '{key}' in CPU record")
        current[key] = value

    if current:
        records.append(current)
    if not records:
        raise RunnerError("stable CPU identity unavailable: no CPU records")

    processor_ids = set()
    physical_cores = set()
    reference_identity = None
    for record_index, record in enumerate(records):
        for field in required:
            if field not in record or not record[field]:
                raise RunnerError(
                    f"stable CPU metadata unavailable: CPU record {record_index} field '{field}'"
                )
        for field in numeric:
            if re.fullmatch(r"[0-9]+", record[field]) is None:
                raise RunnerError(
                    f"invalid /proc/cpuinfo integer '{field}' in CPU record {record_index}"
                )
        identity = tuple(record[field] for field in common)
        if reference_identity is None:
            reference_identity = identity
        elif identity != reference_identity:
            raise RunnerError(f"conflicting CPU identity in CPU record {record_index}")
        processor_id = int(record["processor"])
        if processor_id in processor_ids:
            raise RunnerError(f"duplicate logical processor ID: {processor_id}")
        processor_ids.add(processor_id)
        physical_cores.add((int(record["physical id"]), int(record["core id"])))

    first = records[0]
    logical_ids = sorted(str(value) for value in processor_ids)
    return {
        "vendor": first["vendor_id"],
        "model": first["model name"],
        "family": first["cpu family"],
        "model_id": first["model"],
        "stepping": first["stepping"],
        "logical_cpu_ids": logical_ids,
        "logical_cpu_count": len(logical_ids),
        "physical_core_count": len(physical_cores),
    }


def host_state(cpuinfo_text=None):
    """Return stable host identity fields; exclude dynamic RAM and CPU telemetry."""
    if platform_name().startswith("linux"):
        if cpuinfo_text is None:
            cpuinfo_text = Path("/proc/cpuinfo").read_text(encoding="utf-8")
        cpu = parse_linux_cpuinfo(cpuinfo_text)
        match = re.search(r"^MemTotal:\s+(\d+)\s+kB$",
                          Path("/proc/meminfo").read_text(), re.MULTILINE)
        if not match:
            raise RunnerError("stable physical RAM total unavailable")
        policies = sorted(Path("/sys/devices/system/cpu").glob("cpufreq/policy*"))
        if not policies:
            raise RunnerError("CPU performance/power policy unavailable")
        power = []
        for policy in policies:
            values = {}
            for name in ("scaling_governor", "scaling_min_freq", "scaling_max_freq"):
                field = policy / name
                if not field.is_file() or not field.read_text().strip():
                    raise RunnerError("CPU power policy field unavailable: " + str(field))
                value = field.read_text().strip()
                if value.lower() in ("unknown", "n/a", "none"):
                    raise RunnerError("CPU power policy field is unknown: " + str(field))
                values[name] = value
            power.append({"policy": policy.name, **values})
        ram = {"mem_total_kib": int(match.group(1))}
    elif platform_name() == "darwin":
        values = command(["sysctl", "-n", "hw.model", "hw.physicalcpu", "hw.logicalcpu", "hw.memsize"]).splitlines()
        if len(values) != 4 or any(not value.strip() for value in values):
            raise RunnerError("stable macOS CPU/RAM metadata unavailable")
        cpu = {"model": values[0], "physical_cpu_count": int(values[1]),
               "logical_cpu_count": int(values[2])}
        ram = {"bytes": int(values[3])}
        power_text = command(["pmset", "-g", "custom"])
        if not power_text.strip():
            raise RunnerError("macOS power policy unavailable")
        power = {"pmset_custom": power_text.strip()}
    else:
        raise RunnerError("only Linux and macOS are supported")
    if hasattr(os, "sched_getaffinity"):
        affinity = sorted(os.sched_getaffinity(0))
    elif platform_name() == "darwin" and os.cpu_count():
        affinity = list(range(os.cpu_count()))
    else:
        raise RunnerError("process CPU affinity cannot be established")
    return {"host": socket.gethostname(), "host_id": host_id(), "cpu": cpu, "ram": ram,
            "cpu_affinity": affinity, "power_policy": power, "os": platform.platform(),
            "kernel": platform.release(), "architecture": platform.machine(), "python": sys.version}


def host_observations():
    if platform_name().startswith("linux"):
        return {"meminfo": Path("/proc/meminfo").read_text(encoding="utf-8"),
                "cpuinfo": Path("/proc/cpuinfo").read_text(encoding="utf-8")}
    if platform_name() == "darwin":
        return {"vm_stat": command(["vm_stat"]), "load": command(["sysctl", "vm.loadavg"])}
    raise RunnerError("host observations unavailable")


def compiler_state(cache):
    match = re.search(r"^CMAKE_CXX_COMPILER:[^=]+=(.+)$", cache, re.MULTILINE)
    if not match:
        raise RunnerError("CMAKE_CXX_COMPILER missing")
    path = str(Path(match.group(1)).resolve(strict=True))
    version = command([path, "--version"])
    if not version.strip():
        raise RunnerError("compiler version metadata unavailable")
    return {"path": path, "version": version}


def resolved_link_inputs(line, cwd, compiler=None):
    tokens, search, explicit, names = shlex.split(line), [], [], []
    static_mode = False
    index = 0
    while index < len(tokens):
        token = tokens[index]
        if token in ("-static", "-Wl,-Bstatic"):
            static_mode = True
        elif token == "-Wl,-Bdynamic":
            static_mode = False
        if token in ("-o", "-isysroot", "-arch", "-target", "-F") and index + 1 < len(tokens):
            index += 2
            continue
        if token == "-L" and index + 1 < len(tokens):
            search.append(tokens[index + 1])
            index += 2
            continue
        if token.startswith("-L") and len(token) > 2:
            search.append(token[2:])
        elif token.startswith("-l") and len(token) > 2:
            names.append((token[2:], static_mode))
        elif token == "-framework" and index + 1 < len(tokens):
            raise RunnerError("framework link input requires explicit framework binary resolution")
        elif token.startswith("@"):
            raise RunnerError("linker response file cannot be verified")
        elif not token.startswith("-"):
            path = Path(token)
            if not path.is_absolute():
                path = cwd / path
            if path.is_file() and path.suffix in (".o", ".a", ".so", ".dylib", ".tbd"):
                explicit.append(path.resolve())
        index += 1
    result = set(explicit)
    for name, use_static in names:
        found = []
        for directory in search:
            base = Path(directory)
            if not base.is_absolute():
                base = cwd / base
            suffixes = (".a", ".so", ".dylib") if use_static else (".so", ".a", ".dylib")
            for suffix in suffixes:
                candidate = base / ("lib" + name + suffix)
                if candidate.is_file():
                    found.append(candidate.resolve())
                    break
            if found:
                break
        if not found and compiler:
            suffixes = (".a", ".so", ".dylib") if use_static else (".so", ".a", ".dylib")
            for suffix in suffixes:
                candidate_text = command([compiler, "-print-file-name=lib" + name + suffix]).strip()
                candidate = Path(candidate_text)
                if candidate.is_file():
                    found.append(candidate.resolve())
                    break
        if not found:
            raise RunnerError("link input -l" + name + " cannot be resolved")
        result.add(found[0])
    if not result:
        raise RunnerError("link command has no verifiable inputs")
    return sorted(result)


def is_homebrew_formula_source(source_file, formula, tap):
    if (source_file.name != formula + ".rb" or not isinstance(tap, str)
            or not re.fullmatch(r"[^/\s]+/[^/\s]+", tap)):
        return False
    tap_owner, tap_repository = tap.split("/", 1)
    expected = ("Taps", tap_owner, "homebrew-" + tap_repository, "Formula")
    parts = source_file.parts
    return any(parts[index:index + len(expected)] == expected
               for index in range(len(parts) - len(expected) + 1))


def homebrew_package_provenance(path):
    path = Path(path).resolve(strict=True)
    if not path.is_file():
        raise RunnerError("Homebrew dependency is not a regular file: " + str(path))

    keg = None
    for candidate in path.parents:
        formula_directory = candidate.parent
        cellar = formula_directory.parent
        if cellar.name == "Cellar" and path.is_relative_to(candidate):
            keg = candidate
            break
    if keg is None:
        return None

    formula_directory = keg.parent
    cellar = formula_directory.parent
    if (keg.is_symlink() or formula_directory.is_symlink() or cellar.is_symlink()
            or not cellar.is_dir()):
        raise RunnerError("Homebrew Cellar path is not canonical: " + str(path))

    formula = formula_directory.name
    version = keg.name
    if not re.fullmatch(r"[A-Za-z0-9@+_.-]+", formula) or not version:
        raise RunnerError("Homebrew formula/version path is malformed: " + str(keg))

    receipt_path = keg / "INSTALL_RECEIPT.json"
    if receipt_path.is_symlink() or not receipt_path.is_file():
        raise RunnerError("Homebrew INSTALL_RECEIPT.json is missing or symlinked: " + str(keg))
    try:
        descriptor = os.open(str(receipt_path), os.O_RDONLY | getattr(os, "O_NOFOLLOW", 0))
        try:
            receipt_stat = os.fstat(descriptor)
            if not stat.S_ISREG(receipt_stat.st_mode) or receipt_stat.st_size > 4 * 1024 * 1024:
                raise RunnerError("Homebrew INSTALL_RECEIPT.json is not a bounded regular file: "
                                  + str(receipt_path))
            chunks = []
            while True:
                chunk = os.read(descriptor, 64 * 1024)
                if not chunk:
                    break
                chunks.append(chunk)
            receipt_bytes = b"".join(chunks)
            final_stat = os.fstat(descriptor)
            before = (receipt_stat.st_dev, receipt_stat.st_ino, receipt_stat.st_size,
                      receipt_stat.st_mtime_ns)
            after = (final_stat.st_dev, final_stat.st_ino, final_stat.st_size, final_stat.st_mtime_ns)
            if before != after or len(receipt_bytes) != receipt_stat.st_size:
                raise RunnerError("Homebrew INSTALL_RECEIPT.json changed while being read: "
                                  + str(receipt_path))
        finally:
            os.close(descriptor)
        receipt = json.loads(receipt_bytes.decode("utf-8"))
    except (OSError, UnicodeError, json.JSONDecodeError) as error:
        raise RunnerError("Homebrew INSTALL_RECEIPT.json is unreadable: " + str(receipt_path)) from error
    receipt_sha256 = hashlib.sha256(receipt_bytes).hexdigest()
    if not isinstance(receipt, dict):
        raise RunnerError("Homebrew INSTALL_RECEIPT.json root is not an object: " + str(receipt_path))

    source = receipt.get("source")
    versions = source.get("versions") if isinstance(source, dict) else None
    tap = source.get("tap") if isinstance(source, dict) else None
    source_path = source.get("path") if isinstance(source, dict) else None
    stable_version = versions.get("stable") if isinstance(versions, dict) else None

    source_identity_valid = False
    source_kind = None
    if isinstance(source_path, str) and source_path:
        source_file = Path(source_path)
        if source_file.is_absolute() and ".." not in source_file.parts:
            if is_homebrew_formula_source(source_file, formula, tap):
                source_identity_valid = True
                source_kind = "formula-ruby"
            elif (source_file.parent.name == "api"
                  and source_file.name == "formula.jws.json"
                  and receipt.get("loaded_from_api") is True):
                source_identity_valid = True
                source_kind = "formula-api"
            elif (source_file.parent.name == "internal"
                  and source_file.parent.parent.name == "api"
                  and re.fullmatch(r"packages\.[A-Za-z0-9_.]+\.jws\.json", source_file.name)
                  and receipt.get("loaded_from_internal_api") is True):
                source_identity_valid = True
                source_kind = "internal-packages-api"

    if (not isinstance(receipt.get("homebrew_version"), str) or not receipt["homebrew_version"]
            or not isinstance(tap, str) or not re.fullmatch(r"[^/\s]+/[^/\s]+", tap)
            or not isinstance(source, dict) or source.get("spec") != "stable"
            or stable_version != version or not source_identity_valid):
        raise RunnerError("Homebrew receipt does not prove formula, stable version, tap and source: "
                          + str(receipt_path))

    resolved_receipt = receipt_path.resolve(strict=True)
    if resolved_receipt.parent != keg or not path.is_relative_to(keg):
        raise RunnerError("Homebrew dependency/receipt escaped its canonical keg: " + str(path))

    return {
        "manager": "homebrew",
        "package": formula,
        "version": stable_version,
        "tap": tap,
        "spec": "stable",
        "source": source_path,
        "source_kind": source_kind,
        "loaded_from_api": receipt.get("loaded_from_api") is True,
        "loaded_from_internal_api": receipt.get("loaded_from_internal_api") is True,
        "homebrew_version": receipt["homebrew_version"],
        "receipt": str(resolved_receipt),
        "receipt_sha256": receipt_sha256,
    }


def package_provenance(path):
    if platform_name().startswith("linux"):
        try:
            owner = command(["dpkg-query", "-S", str(path)]).splitlines()[0].split(":", 1)[0]
            version = command(["dpkg-query", "-W", "-f=${Version}", owner]).strip()
            if owner and version:
                return {"manager": "dpkg", "package": owner, "version": version}
        except (RunnerError, IndexError):
            try:
                owner = command(["rpm", "-qf", "--qf", "%{NAME}", str(path)]).strip()
                version = command(["rpm", "-qf", "--qf", "%{VERSION}-%{RELEASE}", str(path)]).strip()
                if owner and version:
                    return {"manager": "rpm", "package": owner, "version": version}
            except RunnerError:
                pass
    if platform_name() == "darwin":
        homebrew = homebrew_package_provenance(path)
        if homebrew is not None:
            return homebrew
        try:
            receipt = command(["pkgutil", "--file-info", str(path)])
            package = re.search(r"^pkgid:\s*(\S+)$", receipt, re.MULTILINE)
            if package:
                details = command(["pkgutil", "--pkg-info", package.group(1)])
                version = re.search(r"^version:\s*(\S+)$", details, re.MULTILINE)
                if version:
                    return {"manager": "pkgutil", "package": package.group(1),
                            "version": version.group(1)}
        except RunnerError:
            pass
    raise RunnerError("dependency package/version provenance unavailable: " + str(path))


def source_tree_digest(root):
    root = Path(root).resolve(strict=True)
    digest_state = hashlib.sha256()
    files = sorted(path for path in root.rglob("*")
                   if path.is_file() or path.is_symlink())
    if not files:
        raise RunnerError("dependency source tree is empty: " + str(root))
    for path in files:
        if ".git" in path.relative_to(root).parts:
            continue
        digest_state.update(path.relative_to(root).as_posix().encode())
        digest_state.update(b"\0")
        if path.is_symlink():
            digest_state.update(os.readlink(path).encode())
        else:
            digest_state.update(digest(path).encode())
    return digest_state.hexdigest()


def _cmake_cache_value(cache, key):
    matches = re.findall(r"^" + re.escape(key) + r":[^=]*=(.*)$", cache, re.MULTILINE)
    if len(matches) != 1 or not matches[0]:
        raise RunnerError("CMake cache value missing or ambiguous: " + key)
    return matches[0]


def _resolve_tool_path(value, label):
    candidate = Path(value)
    if not candidate.is_absolute():
        candidate_text = shutil.which(value)
        if not candidate_text:
            raise RunnerError(label + " executable cannot be resolved: " + value)
        candidate = Path(candidate_text)
    try:
        resolved = candidate.resolve(strict=True)
    except OSError as error:
        raise RunnerError(label + " executable is unavailable: " + value) from error
    if not resolved.is_file() or not os.access(resolved, os.X_OK):
        raise RunnerError(label + " is not an executable file: " + str(resolved))
    return resolved


def _shell_command_segments(line):
    if not isinstance(line, str) or not line.strip():
        raise RunnerError("CMake archive command is empty or invalid")
    raw_segments = []
    start = 0
    quote = None
    escaped = False
    index = 0
    while index < len(line):
        character = line[index]
        if escaped:
            escaped = False
            if character == "\n":
                raise RunnerError("CMake archive command uses a continued shell line")
            index += 1
            continue
        if character == "\\" and quote != "'":
            escaped = True
            index += 1
            continue
        if quote is not None:
            if character == quote:
                quote = None
            index += 1
            continue
        if character in ("'", '"'):
            quote = character
            index += 1
            continue
        if character == "\n" or line.startswith("&&", index):
            segment = line[start:index].strip()
            if segment:
                raw_segments.append(segment)
            elif line.startswith("&&", index):
                raise RunnerError("CMake archive command has an empty && segment")
            if character == "\n":
                index += 1
            else:
                index += 2
            start = index
            continue
        if character == "&":
            raise RunnerError("CMake archive command contains an unsupported shell operator")
        index += 1
    if quote is not None or escaped:
        raise RunnerError("CMake archive command has an unterminated quote or escape")
    tail = line[start:].strip()
    if tail:
        raw_segments.append(tail)
    segments = []
    for raw_segment in raw_segments:
        try:
            tokens = shlex.split(raw_segment)
        except ValueError as error:
            raise RunnerError("CMake archive command cannot be parsed") from error
        if tokens and tokens != [":"]:
            segments.append(tokens)
    return segments


def _archive_member_bytes(archiver, archive, member, build):
    try:
        result = subprocess.run(
            [str(archiver), "-p", str(archive), member],
            cwd=build, capture_output=True, check=True, start_new_session=True,
        )
    except (OSError, subprocess.CalledProcessError) as error:
        raise RunnerError("cannot read member from project archive: " + member) from error
    return result.stdout


def project_static_archive_origin(path, build, compiler):
    build = Path(build).resolve(strict=True)
    path = Path(path).resolve(strict=True)
    if (not path.is_file() or path.is_symlink() or not path.is_relative_to(build)
            or path.suffix != ".a" or path.is_relative_to(build / "_deps")):
        raise RunnerError("project static archive is not a regular build-root output: " + str(path))

    cache_path = build / "CMakeCache.txt"
    compile_db_path = build / "compile_commands.json"
    if (cache_path.is_symlink() or compile_db_path.is_symlink()
            or not cache_path.is_file() or not compile_db_path.is_file()):
        raise RunnerError("project archive requires regular CMakeCache and compile database")
    cache = cache_path.read_text(encoding="utf-8")
    if _cmake_cache_value(cache, "CMAKE_GENERATOR") != "Unix Makefiles":
        raise RunnerError("project archive provenance requires Unix Makefiles")
    source_root = Path(_cmake_cache_value(cache, "CMAKE_HOME_DIRECTORY")).resolve(strict=True)
    if not source_root.is_dir() or source_root.is_symlink():
        raise RunnerError("CMake source root is not a canonical directory")
    git_root_text = command(["git", "-C", str(source_root), "rev-parse", "--show-toplevel"]).strip()
    git_root = Path(git_root_text).resolve(strict=True)
    if git_root != source_root:
        raise RunnerError("CMake source root is not the Git worktree root")
    source_git = {
        "commit": command(["git", "-C", str(source_root), "rev-parse", "HEAD"]).strip(),
        "tree": command(["git", "-C", str(source_root), "rev-parse", "HEAD^{tree}"]).strip(),
        "status": command([
            "git", "-C", str(source_root), "status", "--porcelain", "--untracked-files=all"
        ]),
    }
    if (not re.fullmatch(r"[0-9a-f]{40,64}", source_git["commit"])
            or not re.fullmatch(r"[0-9a-f]{40,64}", source_git["tree"])):
        raise RunnerError("CMake source Git identity is invalid")

    compiler_path = Path(compiler.get("path", "")).resolve(strict=True)
    cache_compiler = _resolve_tool_path(
        _cmake_cache_value(cache, "CMAKE_CXX_COMPILER"), "CMake C++ compiler"
    )
    if compiler_path != cache_compiler:
        raise RunnerError("project archive compiler differs from pinned CMake compiler")
    archiver = _resolve_tool_path(_cmake_cache_value(cache, "CMAKE_AR"), "CMake archiver")
    ranlib = _resolve_tool_path(_cmake_cache_value(cache, "CMAKE_RANLIB"), "CMake ranlib")

    matches = []
    cmake_files = build / "CMakeFiles"
    if not cmake_files.is_dir() or cmake_files.is_symlink():
        raise RunnerError("CMakeFiles directory is unavailable for project archive provenance")
    for link_file in sorted(cmake_files.rglob("link.txt")):
        if (link_file.is_symlink() or not link_file.is_file()
                or not link_file.parent.name.endswith(".dir")
                or link_file.parent.is_symlink()):
            continue
        line = link_file.read_text(encoding="utf-8").strip()
        segments = _shell_command_segments(line)
        if len(segments) != 2:
            continue
        archive_command, ranlib_command = segments
        if len(archive_command) < 4 or len(ranlib_command) != 2:
            continue
        try:
            archive_tool = _resolve_tool_path(archive_command[0], "archive command")
            ranlib_tool = _resolve_tool_path(ranlib_command[0], "ranlib command")
        except RunnerError:
            continue
        if archive_tool != archiver or ranlib_tool != ranlib:
            continue
        if archive_command[1] != "qc":
            continue
        archive_output = Path(archive_command[2])
        if not archive_output.is_absolute():
            archive_output = build / archive_output
        try:
            archive_output = archive_output.resolve(strict=True)
            ranlib_output = Path(ranlib_command[1])
            if not ranlib_output.is_absolute():
                ranlib_output = build / ranlib_output
            ranlib_output = ranlib_output.resolve(strict=True)
        except OSError:
            continue
        if archive_output == path and ranlib_output == path:
            matches.append((link_file, line, archive_command, ranlib_command))

    if len(matches) != 1:
        raise RunnerError("expected exactly one actual CMake archive creation command for " + str(path))
    link_file, line, archive_command, ranlib_command = matches[0]
    target_directory = link_file.parent.resolve(strict=True)
    target = target_directory.name[:-4]
    if (not target or not target_directory.is_relative_to(cmake_files.resolve())
            or target_directory.is_symlink()):
        raise RunnerError("project archive target directory is not canonical")
    if not archive_command[3:]:
        raise RunnerError("project archive command has no object inputs")

    object_paths = []
    for token in archive_command[3:]:
        if token.startswith("-"):
            raise RunnerError("project archive command contains an unverified option")
        object_path = Path(token)
        if not object_path.is_absolute():
            object_path = build / object_path
        try:
            object_path = object_path.resolve(strict=True)
        except OSError as error:
            raise RunnerError("project archive object is missing: " + token) from error
        if (object_path.is_symlink() or not object_path.is_file()
                or not object_path.is_relative_to(target_directory)):
            raise RunnerError("project archive object escaped its target directory: " + token)
        object_paths.append(object_path)
    if len(object_paths) != len(set(object_paths)):
        raise RunnerError("project archive command repeats an object input")
    member_names = [object_path.name for object_path in object_paths]
    if len(member_names) != len(set(member_names)):
        raise RunnerError("project archive has ambiguous duplicate object member names")

    compile_entries = read_json(compile_db_path, "CMake compile database")
    if not isinstance(compile_entries, list):
        raise RunnerError("CMake compile database is not an array")
    compiled_objects = {}
    for entry in compile_entries:
        if not isinstance(entry, dict) or not isinstance(entry.get("directory"), str):
            raise RunnerError("CMake compile database entry is malformed")
        directory = Path(entry["directory"]).resolve(strict=True)
        if not directory.is_relative_to(build):
            continue
        arguments = entry.get("arguments")
        if arguments is None:
            command_text = entry.get("command")
            if not isinstance(command_text, str):
                raise RunnerError("CMake compile command is missing")
            try:
                arguments = shlex.split(command_text)
            except ValueError as error:
                raise RunnerError("CMake compile command cannot be parsed") from error
        if (not isinstance(arguments, list) or not arguments
                or any(not isinstance(argument, str) for argument in arguments)):
            raise RunnerError("CMake compile command arguments are malformed")
        output_arguments = []
        for index, argument in enumerate(arguments):
            if argument == "-o" and index + 1 < len(arguments):
                output_arguments.append(arguments[index + 1])
            elif argument.startswith("-o") and len(argument) > 2:
                output_arguments.append(argument[2:])
        if len(output_arguments) != 1:
            continue
        object_output = Path(output_arguments[0])
        if not object_output.is_absolute():
            object_output = directory / object_output
        object_output = object_output.resolve()
        if not object_output.is_relative_to(target_directory):
            continue
        if object_output in compiled_objects:
            raise RunnerError("CMake compile database repeats a project archive object")
        compiler_argument = Path(arguments[0])
        if not compiler_argument.is_absolute():
            compiler_text = shutil.which(arguments[0])
            if not compiler_text:
                raise RunnerError("compile command compiler cannot be resolved")
            compiler_argument = Path(compiler_text)
        if compiler_argument.resolve(strict=True) != compiler_path:
            raise RunnerError("project archive object was not compiled by the pinned compiler")
        source_value = entry.get("file")
        if not isinstance(source_value, str) or not source_value:
            raise RunnerError("CMake compile database source path is missing")
        source_file = Path(source_value)
        if not source_file.is_absolute():
            source_file = directory / source_file
        source_file = source_file.resolve(strict=True)
        if (source_file.is_symlink() or not source_file.is_file()
                or not source_file.is_relative_to(source_root)):
            raise RunnerError("project archive source escaped the CMake source root")
        compiled_objects[object_output] = {
            "source": str(source_file),
            "source_sha256": digest(source_file),
            "compile_command_sha256": hashlib.sha256(
                canonical(arguments)
            ).hexdigest(),
        }

    compile_provenance = []
    for object_path in object_paths:
        compiled = compiled_objects.get(object_path)
        if compiled is None:
            raise RunnerError("project archive object has no matching CMake compile entry: "
                              + str(object_path))
        compile_provenance.append({
            "object": str(object_path),
            "object_sha256": digest(object_path),
            **compiled,
        })

    try:
        archive_listing = command([str(archiver), "-t", str(path)], cwd=build)
    except RunnerError as error:
        raise RunnerError("CMake project archive cannot be inspected") from error
    actual_members = [member.strip() for member in archive_listing.splitlines() if member.strip()]
    symbol_table_members = {
        "__.SYMDEF", "__.SYMDEF SORTED",
        "__.SYMDEF_64", "__.SYMDEF_64 SORTED",
    }
    metadata_members = [member for member in actual_members if member in symbol_table_members]
    if (len(metadata_members) > 1
            or (metadata_members and actual_members[0] not in symbol_table_members)):
        raise RunnerError("project archive has duplicate or misplaced symbol-table metadata")
    object_members = [member for member in actual_members if member not in symbol_table_members]
    if len(object_members) != len(set(object_members)) or object_members != member_names:
        raise RunnerError("project archive members differ from its actual CMake object inputs")
    for object_path in object_paths:
        member = _archive_member_bytes(archiver, path, object_path.name, build)
        if hashlib.sha256(member).hexdigest() != digest(object_path):
            raise RunnerError("project archive member bytes differ from compiled object: "
                              + object_path.name)

    return {
        "kind": "project-static-archive",
        "target": target,
        "build_root": str(build),
        "source_root": str(source_root),
        "source_git": source_git,
        "compiler": compiler,
        "archive_command": line,
        "archive_command_sha256": hashlib.sha256(line.encode()).hexdigest(),
        "link_file": str(link_file.resolve()),
        "link_file_sha256": digest(link_file),
        "archive_tool": str(archiver),
        "ranlib_tool": str(ranlib),
        "archive_sha256": digest(path),
        "archive_members": actual_members,
        "archive_object_members": object_members,
        "archive_symbol_table_members": metadata_members,
        "objects": compile_provenance,
        "cmake_cache_sha256": digest(cache_path),
        "compile_commands_sha256": digest(compile_db_path),
    }


def local_link_origin(path, build, compiler):
    build = Path(build).resolve()
    path = Path(path).resolve(strict=True)
    dependencies = build / "_deps"
    if path.is_relative_to(dependencies):
        relative = path.relative_to(dependencies)
        dependency_name = relative.parts[0].removesuffix("-build").removesuffix("-src")
        source = dependencies / (dependency_name + "-src")
        if not source.is_dir():
            raise RunnerError("linked FetchContent dependency source missing: " + dependency_name)
        version = None
        for metadata in (source / "CMakeLists.txt", source / "VERSION", source / "version.txt"):
            if not metadata.is_file():
                continue
            content = metadata.read_text(encoding="utf-8", errors="strict")
            match = re.search(r"\bproject\s*\([^)]*?\bVERSION\s+([0-9][A-Za-z0-9.+_-]*)",
                              content, re.IGNORECASE | re.DOTALL)
            if not match:
                match = re.search(r"\b(?:PROJECT_)?VERSION\s+[\"']?([0-9][A-Za-z0-9.+_-]*)", content)
            if match:
                version = match.group(1)
                break
        if not version:
            raise RunnerError("linked FetchContent dependency version unavailable: " + dependency_name)
        return {"kind": "fetchcontent", "name": dependency_name, "version": version,
                "source_path": str(source.resolve()), "source_tree_sha256": source_tree_digest(source)}
    if path.suffix == ".a" and path.is_relative_to(build):
        return project_static_archive_origin(path, build, compiler)
    if path.is_relative_to(build / "CMakeFiles"):
        return {"kind": "project-build-output", "build_root": str(build),
                "compiler": compiler}
    raise RunnerError("linked file inside build tree has no verifiable source provenance: " + str(path))

# The offsets and record sizes below match Apple's current public
# dyld_cache_format.h layout (dyld cache formatVersion 10). Unknown layouts
# are deliberately rejected rather than interpreted using guessed offsets.
_DYLD_CACHE_HEADER_SIZE = 552
_DYLD_CACHE_FORMAT_VERSION = 10
_DYLD_CACHE_MAPPING_SIZE = 32
_DYLD_CACHE_IMAGE_TEXT_SIZE = 32
_DYLD_SUBCACHE_ENTRY_SIZE = 56
_DYLD_MH_DYLIB = 6
_DYLD_MH_DYLIB_IN_CACHE = 0x80000000
_DYLD_LC_UUID = 0x1B


def _dyld_range(data, offset, size, label):
    if (type(offset) is not int or type(size) is not int or offset < 0 or size < 0
            or offset > len(data) or size > len(data) - offset):
        raise RunnerError("dyld cache " + label + " is outside file bounds")
    return data[offset:offset + size]


def _dyld_u32(data, offset, label):
    return struct.unpack("<I", _dyld_range(data, offset, 4, label))[0]


def _dyld_u64(data, offset, label):
    return struct.unpack("<Q", _dyld_range(data, offset, 8, label))[0]


def _dyld_uuid(value, label):
    if not isinstance(value, bytes) or len(value) != 16 or value == bytes(16):
        raise RunnerError("dyld cache " + label + " UUID is invalid")
    return value.hex()


def _dyld_range_covered(mappings, address, size):
    if size <= 0 or address < 0 or address > (1 << 64) - size:
        return False
    cursor, end = address, address + size
    for mapping in mappings:
        start = mapping["address"]
        limit = start + mapping["size"]
        if limit <= cursor:
            continue
        if start > cursor:
            return False
        cursor = min(end, limit)
        if cursor == end:
            return True
    return False


def _parse_dyld_cache_image(data, file_offset, expected_uuid):
    header = _dyld_range(data, file_offset, 32, "Mach-O image header")
    magic = struct.unpack_from("<I", header, 0)[0]
    if magic == 0xFEEDFACF:
        header_size, flags_offset = 32, 24
    elif magic == 0xFEEDFACE:
        header_size, flags_offset = 28, 24
    else:
        raise RunnerError("dyld cache image has unsupported Mach-O magic")
    mach = _dyld_range(data, file_offset, header_size, "Mach-O header")
    filetype = _dyld_u32(mach, 12, "Mach-O filetype")
    ncmds = _dyld_u32(mach, 16, "Mach-O load-command count")
    sizeofcmds = _dyld_u32(mach, 20, "Mach-O load-command size")
    flags = _dyld_u32(mach, flags_offset, "Mach-O flags")
    if filetype != _DYLD_MH_DYLIB or not (flags & _DYLD_MH_DYLIB_IN_CACHE):
        raise RunnerError("dyld cache image lacks MH_DYLIB_IN_CACHE")
    if ncmds <= 0 or ncmds > 65536 or sizeofcmds < ncmds * 8 or sizeofcmds > 16 * 1024 * 1024:
        raise RunnerError("dyld cache Mach-O load-command bounds are invalid")
    commands = _dyld_range(data, file_offset + header_size, sizeofcmds,
                           "Mach-O load-command table")
    cursor, found, install_ids = 0, [], []
    for _ in range(ncmds):
        if cursor > len(commands) - 8:
            raise RunnerError("dyld cache Mach-O load-command header is truncated")
        command, command_size = struct.unpack_from("<II", commands, cursor)
        if command_size < 8 or command_size % (8 if header_size == 32 else 4):
            raise RunnerError("dyld cache Mach-O load-command size/alignment invalid")
        if command_size > len(commands) - cursor:
            raise RunnerError("dyld cache Mach-O load command exceeds table")
        if command == _DYLD_LC_UUID:
            if command_size != 24:
                raise RunnerError("dyld cache LC_UUID command has unexpected size")
            found.append(commands[cursor + 8:cursor + 24])
        elif command == 0xD:
            if command_size < 24:
                raise RunnerError("dyld cache LC_ID_DYLIB command is truncated")
            name_offset = _dyld_u32(commands, cursor + 8, "cache LC_ID_DYLIB name offset")
            if name_offset < 24 or name_offset >= command_size:
                raise RunnerError("dyld cache LC_ID_DYLIB name offset is invalid")
            name_start = cursor + name_offset
            name_end = commands.find(b"\0", name_start, cursor + command_size)
            if name_end < 0:
                raise RunnerError("dyld cache LC_ID_DYLIB name is unterminated")
            try:
                install_id = bytes(commands[name_start:name_end]).decode("utf-8", "strict")
            except UnicodeError as error:
                raise RunnerError("dyld cache LC_ID_DYLIB is not UTF-8") from error
            if not install_id or len(install_id.encode("utf-8")) >= 1024:
                raise RunnerError("dyld cache LC_ID_DYLIB is empty or excessive")
            install_ids.append(install_id)
        cursor += command_size
    if cursor != sizeofcmds or len(found) != 1 or len(install_ids) > 1:
        raise RunnerError("dyld cache Mach-O must contain one LC_UUID and at most one LC_ID_DYLIB")
    actual_uuid = _dyld_uuid(found[0], "Mach-O image")
    if actual_uuid != expected_uuid:
        raise RunnerError("dyld cache image LC_UUID does not match image-text table")
    return {
        "uuid": actual_uuid, "filetype": filetype, "flags": flags,
        "install_id": install_ids[0] if install_ids else "",
    }


def parse_dyld_cache_blob(data, expected_uuid=None, require_images=True):
    """Parse only the explicitly supported Apple dyld cache formatVersion 10."""
    if len(data) < _DYLD_CACHE_HEADER_SIZE:
        raise RunnerError("dyld cache header is truncated or unsupported")
    magic = bytes(data[:16])
    try:
        magic_text = magic.rstrip(bytes([0, 32])).decode("ascii", "strict")
    except UnicodeError as error:
        raise RunnerError("dyld cache magic/architecture is not ASCII") from error
    if not magic_text.startswith("dyld_v1 ") or len(magic_text) <= 8:
        raise RunnerError("dyld cache magic/architecture is unsupported")
    mapping_offset = _dyld_u32(data, 16, "mapping table offset")
    mapping_count = _dyld_u32(data, 20, "mapping count")
    cache_uuid_raw = bytes(_dyld_range(data, 88, 16, "cache UUID"))
    cache_uuid = _dyld_uuid(cache_uuid_raw, "main/subcache")
    if expected_uuid is not None and cache_uuid != expected_uuid:
        raise RunnerError("dyld subcache UUID does not match main-cache subcache entry")
    format_word = _dyld_u32(data, 220, "format version")
    format_version = format_word & 0xFF
    if format_version != _DYLD_CACHE_FORMAT_VERSION:
        raise RunnerError("unsupported dyld cache formatVersion: " + str(format_version))
    if mapping_offset != _DYLD_CACHE_HEADER_SIZE or mapping_count <= 0 or mapping_count > 4096:
        raise RunnerError("dyld cache mapping table layout/count is unsupported")
    _dyld_range(data, mapping_offset, mapping_count * _DYLD_CACHE_MAPPING_SIZE,
                "mapping table")
    mappings = []
    previous_end = 0
    for index in range(mapping_count):
        offset = mapping_offset + index * _DYLD_CACHE_MAPPING_SIZE
        address, size, file_offset, max_prot, init_prot = struct.unpack_from(
            "<QQQII", data, offset
        )
        if (size <= 0 or address > (1 << 64) - size or file_offset > len(data)
                or size > len(data) - file_offset or address < previous_end
                or max_prot & ~7 or init_prot & ~7 or init_prot & ~max_prot):
            raise RunnerError("dyld cache mapping is invalid, overlapping or out of bounds")
        mappings.append({"address": address, "size": size, "file_offset": file_offset,
                         "max_prot": max_prot, "init_prot": init_prot})
        previous_end = address + size

    images_text_offset = _dyld_u64(data, 136, "image-text table offset")
    images_text_count = _dyld_u64(data, 144, "image-text count")
    if images_text_count > 100000 or (require_images and images_text_count == 0):
        raise RunnerError("dyld cache image-text table is empty or excessive")
    if images_text_count:
        _dyld_range(data, images_text_offset, images_text_count * _DYLD_CACHE_IMAGE_TEXT_SIZE,
                    "image-text table")
    elif images_text_offset:
        raise RunnerError("dyld cache has image-text offset but zero count")
    images, seen_paths, seen_uuids = [], set(), set()
    for index in range(images_text_count):
        offset = images_text_offset + index * _DYLD_CACHE_IMAGE_TEXT_SIZE
        image_uuid = _dyld_uuid(bytes(data[offset:offset + 16]), "image-text")
        load_address, text_size, path_offset = struct.unpack_from("<QII", data, offset + 16)
        if image_uuid in seen_uuids or not _dyld_range_covered(mappings, load_address, text_size):
            raise RunnerError("dyld cache image-text UUID is duplicate or text mapping is incomplete")
        if path_offset >= len(data):
            raise RunnerError("dyld cache image path offset is outside file")
        path_end = data.find(b"\0", path_offset, min(len(data), path_offset + 4096))
        if path_end < 0:
            raise RunnerError("dyld cache image path is unterminated or too long")
        try:
            image_path = bytes(data[path_offset:path_end]).decode("utf-8", "strict")
        except UnicodeError as error:
            raise RunnerError("dyld cache image path is not UTF-8") from error
        if not image_path.startswith("/") or image_path in seen_paths:
            raise RunnerError("dyld cache image path is not absolute or is duplicated")
        mapping = next((item for item in mappings
                        if item["address"] <= load_address < item["address"] + item["size"]), None)
        if mapping is None:
            raise RunnerError("dyld cache image header has no file-backed mapping")
        image_file_offset = mapping["file_offset"] + load_address - mapping["address"]
        macho = _parse_dyld_cache_image(data, image_file_offset, image_uuid)
        images.append({"path": image_path, "uuid": image_uuid,
                       "load_address": load_address, "text_size": text_size,
                       "macho": macho})
        seen_paths.add(image_path)
        seen_uuids.add(image_uuid)

    shared_region_start = _dyld_u64(data, 224, "shared region start")
    shared_region_size = _dyld_u64(data, 232, "shared region size")
    max_slide = _dyld_u64(data, 240, "maximum cache slide")
    if (shared_region_start == 0 or shared_region_size == 0
            or shared_region_start > (1 << 64) - shared_region_size
            or max_slide > shared_region_size):
        raise RunnerError("dyld cache shared-region bounds are invalid")
    subcache_offset = _dyld_u32(data, 392, "subcache array offset")
    subcache_count = _dyld_u32(data, 396, "subcache array count")
    cache_type = _dyld_u64(data, 104, "cache type")
    if subcache_count > 256 or (subcache_count and cache_type != 2):
        raise RunnerError("dyld cache subcache metadata is unsupported")
    subcaches = []
    if subcache_count:
        _dyld_range(data, subcache_offset, subcache_count * _DYLD_SUBCACHE_ENTRY_SIZE,
                    "subcache array")
        suffixes, uuids, vm_offsets = set(), {cache_uuid}, set()
        for index in range(subcache_count):
            offset = subcache_offset + index * _DYLD_SUBCACHE_ENTRY_SIZE
            sub_uuid = _dyld_uuid(bytes(data[offset:offset + 16]), "subcache")
            vm_offset = _dyld_u64(data, offset + 16, "subcache VM offset")
            raw_suffix = bytes(data[offset + 24:offset + 56])
            if b"\0" not in raw_suffix:
                raise RunnerError("dyld subcache suffix is not NUL terminated")
            try:
                suffix = raw_suffix.split(b"\0", 1)[0].decode("ascii", "strict")
            except UnicodeError as error:
                raise RunnerError("dyld subcache suffix is not ASCII") from error
            if (not suffix.startswith(".") or "/" in suffix or "\\" in suffix
                    or ".." in suffix or suffix in suffixes or sub_uuid in uuids
                    or vm_offset == 0 or vm_offset >= shared_region_size
                    or vm_offset in vm_offsets):
                raise RunnerError("dyld subcache suffix/UUID/VM offset is invalid or duplicated")
            suffixes.add(suffix)
            uuids.add(sub_uuid)
            vm_offsets.add(vm_offset)
            subcaches.append({"uuid": sub_uuid, "vm_offset": vm_offset, "suffix": suffix})
    elif subcache_offset != 0:
        raise RunnerError("dyld cache has subcache offset but zero subcache count")
    return {"format_version": format_version, "magic": magic_text,
            "uuid": cache_uuid, "shared_region_start": shared_region_start,
            "shared_region_size": shared_region_size, "max_slide": max_slide,
            "mappings": mappings, "images": images, "subcaches": subcaches}


def inspect_dyld_cache_set(main_cache_path):
    """Hash and parse the main cache plus only suffix-named subcaches it declares."""
    main_path = Path(main_cache_path)
    if main_path.is_symlink() or not main_path.is_file():
        raise RunnerError("dyld cache path is not a regular file")
    cache_paths = [(main_path, None)]
    inventories, seen_uuids = [], set()
    for path, expected_uuid in cache_paths:
        flags = os.O_RDONLY | getattr(os, "O_NOFOLLOW", 0)
        try:
            fd = os.open(path, flags)
            before = os.fstat(fd)
            if not stat.S_ISREG(before.st_mode) or before.st_size < _DYLD_CACHE_HEADER_SIZE:
                raise RunnerError("dyld cache file is not regular or is truncated")
            with os.fdopen(fd, "rb", closefd=True) as stream:
                fd = -1
                with mmap.mmap(stream.fileno(), 0, access=mmap.ACCESS_READ) as mapped:
                    parsed = parse_dyld_cache_blob(mapped, expected_uuid, require_images=(expected_uuid is None))
                stream.seek(0)
                hasher = hashlib.sha256()
                for chunk in iter(lambda: stream.read(1024 * 1024), b""):
                    hasher.update(chunk)
                after = os.fstat(stream.fileno())
            if ((before.st_dev, before.st_ino, before.st_size, before.st_mtime_ns)
                    != (after.st_dev, after.st_ino, after.st_size, after.st_mtime_ns)):
                raise RunnerError("dyld cache file changed while being inspected")
        except OSError as error:
            raise RunnerError("cannot inspect dyld cache file: " + str(path)) from error
        finally:
            if fd >= 0:
                os.close(fd)
        if parsed["uuid"] in seen_uuids:
            raise RunnerError("duplicate UUID across main/subcache files")
        seen_uuids.add(parsed["uuid"])
        inventories.append({
            "path": str(path.resolve()), "uuid": parsed["uuid"],
            "sha256": hasher.hexdigest(), "device": before.st_dev, "inode": before.st_ino,
            "size": before.st_size, "mtime_ns": before.st_mtime_ns,
            "shared_region_start": parsed["shared_region_start"],
            "shared_region_size": parsed["shared_region_size"], "max_slide": parsed["max_slide"],
            "mappings": parsed["mappings"], "images": parsed["images"],
        })
        if len(inventories) == 1:
            cache_paths.extend((Path(str(main_path) + item["suffix"]), item["uuid"])
                               for item in parsed["subcaches"])
    main_region_start = inventories[0]["shared_region_start"]
    main_region_end = main_region_start + inventories[0]["shared_region_size"]
    all_mappings, image_paths, image_uuids = [], set(), set()
    for item in inventories:
        if (item["shared_region_start"] != main_region_start
                or item["shared_region_size"] != inventories[0]["shared_region_size"]
                or item["max_slide"] != inventories[0]["max_slide"]):
            raise RunnerError("main/subcache shared-region identity/bounds disagree")
        for mapping in item["mappings"]:
            if (mapping["address"] < main_region_start
                    or mapping["address"] + mapping["size"] > main_region_end):
                raise RunnerError("main/subcache mapping escapes declared shared-region bounds")
            all_mappings.append((mapping["address"], mapping["address"] + mapping["size"]))
        for image in item["images"]:
            if image["path"] in image_paths or image["uuid"] in image_uuids:
                raise RunnerError("duplicate image path/UUID across main/subcache files")
            image_paths.add(image["path"])
            image_uuids.add(image["uuid"])
    all_mappings.sort()
    if any(current[0] < previous[1] for previous, current in zip(all_mappings, all_mappings[1:])):
        raise RunnerError("main/subcache VM mappings overlap")
    return {
        "files": inventories,
        "images": [
            {**image, "cache_path": item["path"]}
            for item in inventories for image in item["images"]
        ],
    }


def parse_dyld_all_image_infos(data, pointer_size=8):
    """Parse the public dyld_all_image_infos prefix for version 15+."""
    if pointer_size != 8:
        raise RunnerError("32-bit dyld_all_image_infos is unsupported")
    if len(data) < 184:
        raise RunnerError("dyld_all_image_infos is truncated before shared-cache identity")
    version = _dyld_u32(data, 0, "dyld_all_image_infos version")
    if version < 15:
        raise RunnerError("dyld_all_image_infos version lacks sharedCacheBaseAddress")
    detached = data[24]
    if detached not in (0, 1):
        raise RunnerError("dyld_all_image_infos detached flag is invalid")
    cache_slide = _dyld_u64(data, 152, "sharedCacheSlide")
    cache_uuid = _dyld_uuid(bytes(_dyld_range(data, 160, 16, "sharedCacheUUID")), "runtime shared-cache")
    cache_base = _dyld_u64(data, 176, "sharedCacheBaseAddress")
    if detached or cache_base == 0:
        raise RunnerError("process is detached from dyld shared cache or has no cache base")
    return {"version": version, "shared_cache_uuid": cache_uuid, "shared_cache_base_address": cache_base,
            "shared_cache_slide": cache_slide, "process_detached_from_shared_region": bool(detached)}


def current_process_task_dyld_info():
    """Read TASK_DYLD_INFO for this Python process only; never use as child evidence."""
    if platform_name() != "darwin" or ctypes.sizeof(ctypes.c_void_p) != 8:
        raise RunnerError("TASK_DYLD_INFO current-process adapter requires 64-bit macOS")
    try:
        libsystem = ctypes.CDLL("/usr/lib/libSystem.B.dylib")
        task_self = ctypes.c_uint32.in_dll(libsystem, "mach_task_self_").value
        task_info = libsystem.task_info
        task_info.argtypes = [ctypes.c_uint32, ctypes.c_int, ctypes.POINTER(ctypes.c_uint32), ctypes.POINTER(ctypes.c_uint32)]
        task_info.restype = ctypes.c_int
        words = (ctypes.c_uint32 * 6)()
        count = ctypes.c_uint32(6)
        result = task_info(task_self, 17, words, ctypes.byref(count))
        if result != 0 or count.value != 6:
            raise RunnerError("TASK_DYLD_INFO failed or returned an unexpected structure size")
        address = words[0] | (words[1] << 32)
        size = words[2] | (words[3] << 32)
        info_format = words[4]
        if info_format != 0 or address == 0 or size < 184 or size > 65536:
            raise RunnerError("TASK_DYLD_INFO address/size/format is unsupported")
        parsed = parse_dyld_all_image_infos(ctypes.string_at(address, size), 8)
        return {"scope": "current-process-only", "all_image_info_address": address,
                "all_image_info_size": size, "all_image_info_format": info_format, **parsed}
    except (OSError, ValueError, ctypes.ArgumentError) as error:
        raise RunnerError("public TASK_DYLD_INFO current-process inspection failed") from error


def parse_macho_file(path):
    path = Path(path)
    if path.is_symlink() or not path.is_file():
        raise RunnerError("runtime image is not a regular file: " + str(path))
    flags = os.O_RDONLY | getattr(os, "O_NOFOLLOW", 0)
    try:
        fd = os.open(path, flags)
        status = os.fstat(fd)
        if not stat.S_ISREG(status.st_mode) or status.st_size < 32:
            raise RunnerError("runtime Mach-O file is truncated or not regular")
        with os.fdopen(fd, "rb", closefd=True) as stream:
            with mmap.mmap(stream.fileno(), 0, access=mmap.ACCESS_READ) as data:
                magic = _dyld_u32(data, 0, "runtime Mach-O magic")
                if magic != 0xFEEDFACF:
                    raise RunnerError("runtime image is not a supported 64-bit little-endian Mach-O")
                header = _dyld_range(data, 0, 32, "runtime Mach-O header")
                _, cpu_type, cpu_subtype, filetype, ncmds, sizeofcmds, flags, _ = struct.unpack(
                    "<IiiIIIII", header
                )
                if (ncmds <= 0 or ncmds > 65536 or sizeofcmds < ncmds * 8
                        or sizeofcmds > 16 * 1024 * 1024):
                    raise RunnerError("runtime Mach-O load-command bounds are invalid")
                commands = _dyld_range(data, 32, sizeofcmds, "runtime Mach-O load commands")
                cursor, uuids, texts, install_ids = 0, [], [], []
                for _ in range(ncmds):
                    if cursor > len(commands) - 8:
                        raise RunnerError("runtime Mach-O load-command header is truncated")
                    command, command_size = struct.unpack_from("<II", commands, cursor)
                    if (command_size < 8 or command_size % 8
                            or command_size > len(commands) - cursor):
                        raise RunnerError("runtime Mach-O load-command size/alignment invalid")
                    if command == _DYLD_LC_UUID:
                        if command_size != 24:
                            raise RunnerError("runtime Mach-O LC_UUID size invalid")
                        uuids.append(bytes(commands[cursor + 8:cursor + 24]).hex())
                    elif command == 0x19:
                        if command_size < 72:
                            raise RunnerError("runtime LC_SEGMENT_64 is truncated")
                        segment_name = bytes(commands[cursor + 8:cursor + 24]).split(b"\0", 1)[0]
                        if segment_name == b"__TEXT":
                            vmaddr, vmsize, fileoff = struct.unpack_from("<QQQ", commands, cursor + 24)
                            texts.append({"vmaddr": vmaddr, "vmsize": vmsize, "fileoff": fileoff})
                    elif command == 0x0D:
                        if command_size < 24:
                            raise RunnerError("runtime LC_ID_DYLIB is truncated")
                        name_offset = struct.unpack_from("<I", commands, cursor + 8)[0]
                        if name_offset < 24 or name_offset >= command_size:
                            raise RunnerError("runtime LC_ID_DYLIB name offset invalid")
                        end = commands.find(b"\0", cursor + name_offset, cursor + command_size)
                        if end < 0:
                            raise RunnerError("runtime LC_ID_DYLIB name is unterminated")
                        try:
                            install_ids.append(bytes(commands[cursor + name_offset:end]).decode("utf-8", "strict"))
                        except UnicodeError as error:
                            raise RunnerError("runtime LC_ID_DYLIB name is not UTF-8") from error
                    cursor += command_size
                if cursor != sizeofcmds or len(uuids) != 1 or len(texts) != 1 or len(install_ids) > 1:
                    raise RunnerError("runtime Mach-O UUID/__TEXT/install-name inventory is ambiguous")
                if texts[0]["vmsize"] <= 0 or texts[0]["vmaddr"] > (1 << 64) - texts[0]["vmsize"]:
                    raise RunnerError("runtime Mach-O __TEXT bounds invalid")
                return {
                    "uuid": uuids[0], "cpu_type": cpu_type, "cpu_subtype": cpu_subtype,
                    "filetype": filetype, "flags": flags, "text": texts[0],
                    "install_id": install_ids[0] if install_ids else "",
                }
    except OSError as error:
        raise RunnerError("cannot inspect runtime Mach-O file: " + str(path)) from error


def _sidecar_identity_matches(path, identity):
    if not isinstance(identity, dict):
        return False
    status = os.stat(path, follow_symlinks=False)
    return (
        stat.S_ISREG(status.st_mode)
        and identity.get("device") == status.st_dev
        and identity.get("inode") == status.st_ino
        and identity.get("size") == status.st_size
        and identity.get("mtime_seconds") == status.st_mtime_ns // 1_000_000_000
        and identity.get("mtime_nanoseconds") == status.st_mtime_ns % 1_000_000_000
    )


def _sidecar_mapping_covers(mappings, pid, path, start, size, file_offset):
    if (type(start) is not int or type(size) is not int or type(file_offset) is not int
            or start < 0 or size <= 0 or start > (1 << 64) - size or file_offset < 0):
        return False
    cursor, end = start, start + size
    candidates = sorted(
        (item for item in mappings if item.get("pid") == pid and item.get("path") == path
         and type(item.get("start")) is int and type(item.get("end")) is int
         and item["start"] < end and item["end"] > start),
        key=lambda item: item["start"],
    )
    for item in candidates:
        overlap_start = max(cursor, item["start"])
        overlap_end = min(end, item["end"])
        if overlap_start > cursor:
            return False
        actual_offset = item["file_offset"] + overlap_start - item["start"]
        expected_offset = file_offset + overlap_start - start
        if actual_offset != expected_offset:
            return False
        cursor = max(cursor, overlap_end)
        if cursor == end:
            return True
    return False


def _validate_sidecar_mappings(mappings, pid, cache_inventory, hash_cache=None):
    if not isinstance(mappings, list) or not mappings or len(mappings) > 16384:
        raise RunnerError("child VM mapping evidence is missing or excessive")
    seen = set()
    hashes = {}
    for item in mappings:
        if not isinstance(item, dict):
            raise RunnerError("child VM mapping record is not an object")
        path = item.get("path")
        start, end, offset = item.get("start"), item.get("end"), item.get("file_offset")
        if (item.get("pid") != pid or not isinstance(path, str) or not path.startswith("/")
                or type(start) is not int or type(end) is not int or type(offset) is not int
                or start < 0 or end <= start or offset < 0):
            raise RunnerError("child VM mapping has invalid PID/path/range")
        key = (path, start, end, offset)
        if key in seen:
            raise RunnerError("duplicate child VM mapping record")
        seen.add(key)
        if (not Path(path).is_file() or Path(path).is_symlink()
                or Path(path).resolve(strict=True) != Path(path)):
            raise RunnerError("child VM mapping backing file is missing, symlinked or non-canonical")
        status = os.stat(path, follow_symlinks=False)
        identity = (item.get("device"), item.get("inode"), item.get("size"),
                    item.get("mtime_seconds"), item.get("mtime_nanoseconds"))
        actual = (status.st_dev, status.st_ino, status.st_size,
                  status.st_mtime_ns // 1_000_000_000,
                  status.st_mtime_ns % 1_000_000_000)
        if not stat.S_ISREG(status.st_mode) or identity != actual:
            raise RunnerError("child VM mapping file identity changed")
        if path not in hashes:
            if hash_cache is not None and path in hash_cache:
                hashes[path] = hash_cache[path]
            else:
                hashes[path] = digest(path)
                if hash_cache is not None:
                    hash_cache[path] = hashes[path]
    for cache_file in cache_inventory["files"]:
        if cache_file["path"] not in hashes:
            raise RunnerError("child did not map the declared main/subcache file")
        if hashes[cache_file["path"]] != cache_file["sha256"]:
            raise RunnerError("child cache mapping SHA256 differs from parsed cache file")
    return hashes


def _validate_sidecar_image_inventory(images, mappings, pid, cache_inventory, macho_cache=None):
    if not isinstance(images, list) or not images or len(images) > 1024:
        raise RunnerError("child loaded-image inventory is missing or excessive")
    cache_images = cache_inventory["images"]
    resolved, keys = [], set()
    for image in images:
        if not isinstance(image, dict):
            raise RunnerError("child loaded-image entry is not an object")
        header, slide, image_uuid = image.get("header_address"), image.get("slide"), image.get("uuid")
        path, runtime_path = image.get("path"), image.get("runtime_path")
        is_cache_image = image.get("is_cache_image")
        valid_runtime_path = (
            runtime_path == "" if is_cache_image is True
            else isinstance(runtime_path, str) and runtime_path.startswith("/")
        )
        if (type(header) is not int or header <= 0 or type(slide) is not int
                or not isinstance(image_uuid, str) or not re.fullmatch(r"[0-9a-f]{32}", image_uuid)
                or not isinstance(path, str) or not path.startswith("/")
                or len(path.encode("utf-8")) >= 1024
                or type(is_cache_image) is not bool or not valid_runtime_path
                or not isinstance(runtime_path, str) or len(runtime_path.encode("utf-8")) >= 1024):
            raise RunnerError("child loaded-image identity/runtime path is malformed or excessive")
        key = (header, slide, image_uuid)
        if key in keys:
            raise RunnerError("duplicate child loaded-image identity")
        keys.add(key)
        text_vmaddr, text_vmsize, text_fileoff = (
            image.get("text_vmaddr"), image.get("text_vmsize"), image.get("text_fileoff")
        )
        if (type(text_vmaddr) is not int or type(text_vmsize) is not int
                or type(text_fileoff) is not int or text_vmsize <= 0 or text_fileoff < 0
                or text_vmaddr + slide != header):
            raise RunnerError("child Mach-O __TEXT identity/range mismatch")
        if not _sidecar_identity_matches(path, image.get("file_identity", {})):
            raise RunnerError("child image backing-file identity changed")
        if is_cache_image:
            matches = [
                cached for cached in cache_images
                if cached["uuid"] == image_uuid and cached["load_address"] + slide == header
                and cached["cache_path"] == path
            ]
            if len(matches) != 1:
                raise RunnerError("child cached image does not uniquely match backing cache/UUID/address")
            cached = matches[0]
            resolved_runtime_path = cached["path"]
            if (not isinstance(resolved_runtime_path, str)
                    or not resolved_runtime_path.startswith("/")
                    or len(resolved_runtime_path.encode("utf-8")) >= 1024):
                raise RunnerError("cache image table has no valid absolute runtime path")
            install_id = image.get("install_id")
            if not isinstance(install_id, str) or len(install_id.encode("utf-8")) >= 1024:
                raise RunnerError("cached Mach-O LC_ID_DYLIB is malformed")
            if install_id.startswith("/"):
                if install_id != resolved_runtime_path:
                    raise RunnerError("absolute cache LC_ID_DYLIB does not match cache image path")
            elif install_id and not install_id.startswith((
                    "@rpath/", "@loader_path/", "@executable_path/")):
                raise RunnerError("unsupported relative cache LC_ID_DYLIB")
            if cached["macho"].get("install_id") != install_id:
                raise RunnerError("cached Mach-O LC_ID_DYLIB differs from the mapped cache image")
            if (not (cached["macho"]["flags"] & _DYLD_MH_DYLIB_IN_CACHE)
                    or cached["macho"]["filetype"] != image.get("filetype")
                    or cached["text_size"] != text_vmsize):
                raise RunnerError("child cached Mach-O flags/filetype/text size disagree with cache image-text")
            mapping = next((item for item in cache_inventory["files"]
                            if item["path"] == cached["cache_path"]), None)
            if mapping is None:
                raise RunnerError("child cached image has no main/subcache file")
            source_mapping = next((item for item in mapping["mappings"]
                                   if item["address"] <= cached["load_address"]
                                   < item["address"] + item["size"]), None)
            if source_mapping is None:
                raise RunnerError("cache image header is outside cache file mappings")
            expected_offset = (source_mapping["file_offset"]
                               + cached["load_address"] - source_mapping["address"])
            if not _sidecar_mapping_covers(
                    mappings, pid, path, header, text_vmsize, expected_offset):
                raise RunnerError("child cache image __TEXT mapping is incomplete or has wrong file offsets")
        else:
            resolved_runtime = Path(runtime_path).resolve(strict=True)
            resolved_backing = Path(path).resolve(strict=True)
            if resolved_runtime != resolved_backing:
                raise RunnerError("file-backed dyld runtime path does not resolve to the mapped backing file")
            if macho_cache is not None and path in macho_cache:
                macho = macho_cache[path]
            else:
                macho = parse_macho_file(path)
                if macho_cache is not None:
                    macho_cache[path] = macho
            install_id = image.get("install_id")
            if (macho["uuid"] != image_uuid or macho["filetype"] != image.get("filetype")
                    or macho["flags"] != image.get("flags")
                    or macho["text"] != {"vmaddr": text_vmaddr, "vmsize": text_vmsize,
                                         "fileoff": text_fileoff}
                    or macho["install_id"] != install_id):
                raise RunnerError("child file-backed Mach-O identity differs from mapped file")
            if not _sidecar_mapping_covers(
                    mappings, pid, path, header, text_vmsize, text_fileoff):
                raise RunnerError("child file-backed image __TEXT mapping is incomplete or offset-mismatched")
            resolved_runtime_path = runtime_path
        resolved.append({
            "header_address": header, "slide": slide, "uuid": image_uuid,
            "path": resolved_runtime_path, "backing_path": path, "install_id": install_id,
        })
    return resolved


def validate_child_sidecar(document, *, child_pid, binary, executable_sha256,
                           identity_digest, measurement_id, build_snapshot_id,
                           benchmark_case, repetition, build_provenance,
                           validation_cache=None):
    wrapper_fields = {
        "wrapper_version", "child_sidecar", "child_sidecar_sha256",
        "file_hashes", "resolved_dependencies", "cache_files",
    }
    if isinstance(document, dict) and set(document) == wrapper_fields:
        child_document = document["child_sidecar"]
        if (document["wrapper_version"] != 1
                or not isinstance(child_document, dict)
                or hashlib.sha256(canonical(child_document)).hexdigest()
                   != document["child_sidecar_sha256"]):
            raise RunnerError("parent provenance envelope or child sidecar hash is invalid")
        summary = validate_child_sidecar(
            child_document, child_pid=child_pid, binary=binary,
            executable_sha256=executable_sha256, identity_digest=identity_digest,
            measurement_id=measurement_id, build_snapshot_id=build_snapshot_id,
            benchmark_case=benchmark_case, repetition=repetition,
            build_provenance=build_provenance, validation_cache=validation_cache,
        )
        if (document["file_hashes"] != summary["file_hashes"]
                or document["resolved_dependencies"] != summary["resolved_dependencies"]
                or document["cache_files"] != summary["cache_files"]):
            raise RunnerError("parent provenance envelope differs from revalidated runtime file evidence")
        return summary
    if not isinstance(document, dict):
        raise RunnerError("child provenance sidecar is not an object")
    required = {
        "schema_version", "observer_protocol_version", "status", "child_pid",
        "identity_digest", "measurement_id", "build_snapshot_id", "executable_sha256",
        "executable_path", "executable_file_identity", "benchmark_case", "repetition",
        "repetition_count", "dyld_info_version", "shared_cache", "invocation_start_sequence",
        "invocation_end_sequence", "final_sequence", "event_log_complete", "events",
        "initial_images", "final_images", "initial_mappings", "final_mappings", "mappings",
        "failure_flags", "benchmark_exit_status",
    }
    if set(document) != required:
        raise RunnerError("child provenance sidecar schema has missing or unexpected fields")
    if (document["schema_version"] != 1 or document["observer_protocol_version"] != 1
            or document["status"] != "QUALIFIED" or document["child_pid"] != child_pid
            or document["identity_digest"] != identity_digest
            or document["measurement_id"] != measurement_id
            or document["build_snapshot_id"] != build_snapshot_id
            or document["executable_sha256"] != executable_sha256
            or document["benchmark_case"] != benchmark_case
            or document["repetition"] != repetition or document["repetition_count"] != 1
            or document["benchmark_exit_status"] != 0 or document["failure_flags"] != []
            or document["event_log_complete"] is not True):
        raise RunnerError("child provenance sidecar does not match the pinned measurement identity")
    binary = Path(binary).resolve(strict=True)
    executable = Path(document["executable_path"])
    if executable.resolve(strict=True) != binary or digest(binary) != executable_sha256:
        raise RunnerError("actual child executable path/hash differs from pinned build")
    if not _sidecar_identity_matches(binary, document["executable_file_identity"]):
        raise RunnerError("actual child executable file identity differs from pinned build")
    if type(document["dyld_info_version"]) is not int or document["dyld_info_version"] < 17:
        raise RunnerError("child dyld_all_image_infos version is unsupported")
    runtime = document["shared_cache"]
    if (not isinstance(runtime, dict) or set(runtime) != {
            "uuid", "base_address", "slide", "detached", "translated", "aot_present"}
            or not isinstance(runtime["uuid"], str)
            or not re.fullmatch(r"[0-9a-f]{32}", runtime["uuid"])
            or type(runtime["base_address"]) is not int or type(runtime["slide"]) is not int
            or runtime["base_address"] <= 0 or runtime["slide"] < 0
            or runtime["detached"] is not False or runtime["translated"] is not False
            or runtime["aot_present"] is not False):
        raise RunnerError("child shared-cache runtime identity is detached, translated, AOT or malformed")

    events = document["events"]
    start_sequence, end_sequence, final_sequence = (
        document["invocation_start_sequence"], document["invocation_end_sequence"],
        document["final_sequence"],
    )
    if (not isinstance(events, list) or len(events) > 1024
            or type(start_sequence) is not int or type(end_sequence) is not int
            or type(final_sequence) is not int or start_sequence < 0
            or start_sequence != end_sequence or final_sequence != len(events)):
        raise RunnerError("child event journal sequence boundaries are invalid")
    active = {}
    initial_keys = None
    for sequence, event in enumerate(events):
        if not isinstance(event, dict) or set(event) != {
                "sequence", "timestamp", "clock_domain", "kind", "phase",
                "header_address", "slide", "uuid", "path"}:
            raise RunnerError("child event record schema invalid")
        if (event["sequence"] != sequence or type(event["timestamp"]) is not int
                or event["timestamp"] <= 0 or event["clock_domain"] != "mach_absolute_time"
                or event["kind"] not in ("ADD", "REMOVE") or type(event["phase"]) is not int
                or event["phase"] not in (0, 1, 4)
                or type(event["header_address"]) is not int or event["header_address"] <= 0
                or type(event["slide"]) is not int
                or not isinstance(event["uuid"], str)
                or not re.fullmatch(r"[0-9a-f]{32}", event["uuid"])
                or not isinstance(event["path"], str) or not event["path"].startswith("/")
                or len(event["path"].encode("utf-8")) >= 1024):
            raise RunnerError("child event record contains invalid or unqualified fields")
        key = (event["header_address"], event["slide"], event["uuid"])
        if event["kind"] == "ADD":
            if key in active:
                raise RunnerError("child event journal contains duplicate ADD")
            active[key] = event["path"]
        else:
            if key not in active:
                raise RunnerError("child event journal contains unmatched REMOVE")
            if active[key] != event["path"]:
                raise RunnerError("child REMOVE path differs from its matching ADD")
            del active[key]
        if sequence + 1 == start_sequence:
            initial_keys = dict(active)
        if start_sequence <= sequence < end_sequence:
            raise RunnerError("child image event occurred during measured invocation")
    if initial_keys is None:
        if start_sequence == 0:
            initial_keys = {}
        else:
            raise RunnerError("child event journal does not contain the invocation-start boundary")
    initial_images = document["initial_images"]
    final_images = document["final_images"]
    def image_keys(images):
        if not isinstance(images, list):
            raise RunnerError("child image inventory is not a list")
        return {
            (item.get("header_address"), item.get("slide"), item.get("uuid")): item.get("path")
            for item in images if isinstance(item, dict)
        }
    if image_keys(initial_images) != initial_keys or image_keys(final_images) != active:
        raise RunnerError("child initial/final image inventories disagree with callback event replay")
    event_paths = {
        (item.get("header_address"), item.get("slide"), item.get("uuid")): item.get("path")
        for item in initial_images + final_images if isinstance(item, dict)
    }
    for event in events:
        key = (event["header_address"], event["slide"], event["uuid"])
        if event_paths.get(key) != event["path"]:
            raise RunnerError("child event path cannot be reconciled with initial/final image inventory")

    cache_paths = sorted({
        image["path"] for image in initial_images + final_images
        if isinstance(image, dict) and image.get("is_cache_image") is True
    })
    if not cache_paths:
        raise RunnerError("child did not report any MH_DYLIB_IN_CACHE image")
    validation_cache = validation_cache if validation_cache is not None else {}
    cache_inventories = validation_cache.setdefault("cache_inventories", {})
    cache_matches = []
    for path in cache_paths:
        try:
            if path in cache_inventories:
                inventory = cache_inventories[path]
            else:
                inventory = inspect_dyld_cache_set(path)
                cache_inventories[path] = inventory
        except RunnerError:
            continue
        if inventory["files"][0]["uuid"] == runtime["uuid"]:
            cache_matches.append(inventory)
    if len(cache_matches) != 1:
        raise RunnerError("child mapped main dyld shared cache is missing or ambiguous")
    cache_inventory = cache_matches[0]
    main_cache = cache_inventory["files"][0]
    if (runtime["slide"] > main_cache["max_slide"]
            or runtime["base_address"] != main_cache["shared_region_start"] + runtime["slide"]):
        raise RunnerError("child runtime shared-cache base/slide differs from parsed cache header")

    initial_mappings = document["initial_mappings"]
    final_mappings = document["final_mappings"]
    file_hashes = validation_cache.setdefault("file_hashes", {})
    for cache_file in cache_inventory["files"]:
        file_hashes.setdefault(cache_file["path"], cache_file["sha256"])
    macho_cache = validation_cache.setdefault("macho", {})
    _validate_sidecar_mappings(initial_mappings, child_pid, cache_inventory, file_hashes)
    _validate_sidecar_mappings(final_mappings, child_pid, cache_inventory, file_hashes)
    initial_resolved = _validate_sidecar_image_inventory(
        initial_images, initial_mappings, child_pid, cache_inventory, macho_cache
    )
    final_resolved = _validate_sidecar_image_inventory(
        final_images, final_mappings, child_pid, cache_inventory, macho_cache
    )

    dependencies = build_provenance.get("dependencies", {})
    install_names = dependencies.get("runtime_install_names")
    if not isinstance(install_names, list) or not install_names:
        raise RunnerError("pinned build has no explicit runtime install-name inventory")
    resolved_dependencies = []
    for install_name in install_names:
        matches = [image for image in final_resolved
                   if image["install_id"] == install_name or image["path"] == install_name]
        if len(matches) != 1:
            raise RunnerError("runtime install name is absent or ambiguous in actual child image inventory: "
                              + install_name)
        resolved_dependencies.append({"install_name": install_name, **matches[0]})
    current_paths = {
        item["path"] for item in initial_mappings + final_mappings
    }
    current_paths.update(item["path"] for item in cache_inventory["files"])
    validated_file_hashes = {
        path: file_hashes[path] for path in sorted(current_paths) if path in file_hashes
    }
    if set(validated_file_hashes) != current_paths:
        raise RunnerError("not every mapped runtime/cache file has a validated SHA256")
    cache_file_summaries = [
        {key: item[key] for key in (
            "path", "uuid", "sha256", "device", "inode", "size", "mtime_ns",
            "shared_region_start", "shared_region_size", "max_slide",
        )}
        for item in cache_inventory["files"]
    ]
    return {
        "child_pid": child_pid,
        "shared_cache_uuid": runtime["uuid"],
        "shared_cache_slide": runtime["slide"],
        "cache_files": cache_file_summaries,
        "file_hashes": validated_file_hashes,
        "initial_images": initial_resolved,
        "final_images": final_resolved,
        "resolved_dependencies": resolved_dependencies,
    }


def require_supported_cmake_generator(build):
    cache_path = Path(build) / "CMakeCache.txt"
    if not cache_path.is_file():
        raise RunnerError("CMakeCache missing before generator validation")
    cache = cache_path.read_text(encoding="utf-8")
    generators = re.findall(r"^CMAKE_GENERATOR:INTERNAL=(.*)$", cache, re.MULTILINE)
    if len(generators) != 1 or generators[0] != "Unix Makefiles":
        actual = generators[0] if len(generators) == 1 else "unknown"
        raise RunnerError(
            "workload baseline requires CMake generator 'Unix Makefiles' to capture the actual "
            "CMakeFiles/GraphicsEngineBenchmarks.dir/link.txt command; found " + actual
        )
    return generators[0]


def dependency_state(build, binary):
    require_supported_cmake_generator(build)
    link_files = list(build.rglob("CMakeFiles/GraphicsEngineBenchmarks.dir/link.txt"))
    if len(link_files) != 1:
        raise RunnerError("expected exactly one actual linker command")
    link_file = link_files[0]
    line = link_file.read_text(encoding="utf-8").strip()
    if not line:
        raise RunnerError("empty linker command")
    compiler = compiler_state((build / "CMakeCache.txt").read_text())["path"]
    inputs = resolved_link_inputs(line, build, compiler)
    if platform_name().startswith("linux"):
        loaded_text = command(["ldd", str(binary)])
        loaded = []
        for row in loaded_text.splitlines():
            match = re.search(r"=>\s+(/[^ ]+)", row)
            direct = re.match(r"\s*(/[^ ]+)\s+\(", row)
            if match:
                loaded.append(match.group(1))
            elif direct:
                loaded.append(direct.group(1))
            elif "not found" in row:
                raise RunnerError("runtime dependency not found: " + row.strip())
            elif row.strip() and "linux-vdso" not in row and "statically linked" not in row:
                raise RunnerError("unrecognized ldd dependency evidence: " + row.strip())
    elif platform_name() == "darwin":
        loaded_text = command(["otool", "-L", str(binary)])
        loaded = []
        runtime_install_names = []
        for row in loaded_text.splitlines()[1:]:
            value = row.strip().split(" (", 1)[0]
            if value:
                if value in runtime_install_names:
                    raise RunnerError("duplicate macOS runtime install name: " + value)
                runtime_install_names.append(value)
        if not runtime_install_names:
            raise RunnerError("otool returned no linked runtime install names")
    else:
        raise RunnerError("runtime dependency inspection unsupported")
    if not loaded and platform_name() != "darwin":
        raise RunnerError("runtime-loaded shared-library closure unavailable")
    runtime = []
    for value in sorted(set(loaded)):
        path = Path(value)
        if not path.is_file():
            raise RunnerError("runtime dependency cannot be hashed: " + value)
        resolved = path.resolve(strict=True)
        runtime.append({"path": str(resolved), "sha256": digest(resolved),
                        "package": package_provenance(resolved)})
    linked = []
    for path in inputs:
        if path.is_relative_to(build.resolve()):
            origin = local_link_origin(path, build, compiler_state((build / "CMakeCache.txt").read_text()))
        else:
            origin = package_provenance(path)
        linked.append({"path": str(path), "sha256": digest(path), "origin": origin})
    result = {"link_command": line, "link_file": str(link_file.resolve()),
              "link_inputs": linked, "runtime_loaded_libraries": runtime,
              "runtime_inspection": loaded_text}
    if platform_name() == "darwin":
        result["runtime_install_names"] = sorted(runtime_install_names)
        result["runtime_provenance"] = "deferred-to-each-actual-benchmark-child-sidecar"
    return result


def validate_manifest(document, identity_digest, expected):
    if (not isinstance(document, dict) or type(document.get("protocol_version")) is not int
            or document.get("protocol_version") != VERSION):
        raise RunnerError("manifest schema/version invalid")
    if document.get("identity_digest") != identity_digest:
        raise RunnerError("manifest identity mismatch")
    entries = document.get("records")
    if not isinstance(entries, list):
        raise RunnerError("manifest records invalid")
    if (document.get("expected_records") != sorted(expected)
            or type(document.get("expected_count")) is not int
            or document["expected_count"] != len(expected)
            or type(document.get("actual_count")) is not int
            or document["actual_count"] != len(entries)
            or type(document.get("complete")) is not bool):
        raise RunnerError("manifest expected/actual counts or membership invalid")
    base_fields = {"record_id", "transaction_id", "sha256", "path"}
    provenance_fields = {"provenance_path", "provenance_sha256"}
    ids, txids = [], []
    for entry in entries:
        if not isinstance(entry, dict) or set(entry) not in (
                base_fields, base_fields | provenance_fields):
            raise RunnerError("manifest record schema invalid")
        record_id, txid = entry["record_id"], entry["transaction_id"]
        if not isinstance(record_id, str) or record_id not in expected:
            raise RunnerError("manifest record ID outside expected matrix")
        if not isinstance(txid, str) or not re.fullmatch(r"[0-9a-f]{32}", txid):
            raise RunnerError("manifest transaction ID malformed")
        if not isinstance(entry["sha256"], str) or not re.fullmatch(r"[0-9a-f]{64}", entry["sha256"]):
            raise RunnerError("manifest record hash malformed")
        label, filename = record_id.split("/", 1)
        expected_path = RAW + "/" + label + "/" + filename
        if entry["path"] != expected_path or Path(entry["path"]).is_absolute() or ".." in Path(entry["path"]).parts:
            raise RunnerError("manifest record path invalid")
        if "provenance_path" in entry:
            expected_provenance = expected_path + ".provenance.json"
            if (entry["provenance_path"] != expected_provenance
                    or Path(entry["provenance_path"]).is_absolute()
                    or ".." in Path(entry["provenance_path"]).parts
                    or not isinstance(entry["provenance_sha256"], str)
                    or not re.fullmatch(r"[0-9a-f]{64}", entry["provenance_sha256"])):
                raise RunnerError("manifest provenance path/hash invalid")
        ids.append(record_id)
        txids.append(txid)
    if len(ids) != len(set(ids)) or len(txids) != len(set(txids)):
        raise RunnerError("manifest duplicate record or transaction IDs")
    return {entry["record_id"]: entry for entry in entries}

def write_manifest(output, identity_digest, records, expected):
    entries = [records[key] for key in sorted(records)]
    value = {"protocol_version": VERSION, "identity_digest": identity_digest,
             "complete": set(records) == expected, "expected_count": len(expected),
             "actual_count": len(entries), "expected_records": sorted(expected), "records": entries}
    atomic_write(Path(output) / MANIFEST, canonical(value))
    return value


def validate_raw(path, expected_hash):
    if Path(path).is_symlink() or not Path(path).is_file() or digest(path) != expected_hash:
        raise RunnerError(f"raw file missing or hash mismatch: {path}")
    value = read_json(path, "raw record")
    if not isinstance(value, dict) or not isinstance(value.get("benchmarks"), list):
        raise RunnerError(f"raw record schema invalid: {path}")


def commit_transaction(output, journal, records, expected, fault=None):
    if journal.get("state") == "RUNNING":
        raise RunnerError("cannot commit an observed child before its durable result is prepared")
    stage, raw = Path(output) / journal["staging_path"], Path(output) / journal["raw_path"]
    record_id = journal["record_id"]
    if raw.exists():
        if raw.is_symlink() or digest(raw) != journal["record_sha256"] or stage.exists() or stage.is_symlink():
            raise RunnerError("published raw conflicts with staging/journal")
    elif stage.exists():
        if stage.is_symlink() or digest(stage) != journal["record_sha256"]:
            raise RunnerError("staging hash mismatch")
        raw.parent.mkdir(parents=True, exist_ok=True)
        fsync_dir(raw.parent.parent)
        os.replace(stage, raw)
        fsync_dir(raw.parent)
        fsync_dir(stage.parent)
        if fault:
            fault("raw-published")
    else:
        raise RunnerError("transaction has no valid staging or raw file")

    provenance_entry = {}
    if "provenance_staging_path" in journal:
        provenance_stage = Path(output) / journal["provenance_staging_path"]
        provenance_raw = Path(output) / journal["provenance_raw_path"]
        if provenance_raw.exists():
            if (provenance_raw.is_symlink()
                    or digest(provenance_raw) != journal["provenance_sha256"]
                    or provenance_stage.exists() or provenance_stage.is_symlink()):
                raise RunnerError("published provenance conflicts with staging/journal")
        elif provenance_stage.exists():
            if provenance_stage.is_symlink() or digest(provenance_stage) != journal["provenance_sha256"]:
                raise RunnerError("staged provenance hash mismatch")
            provenance_raw.parent.mkdir(parents=True, exist_ok=True)
            fsync_dir(provenance_raw.parent.parent)
            os.replace(provenance_stage, provenance_raw)
            fsync_dir(provenance_raw.parent)
            fsync_dir(provenance_stage.parent)
            if fault:
                fault("provenance-published")
        else:
            raise RunnerError("transaction has no valid provenance sidecar")
        provenance_entry = {
            "provenance_path": journal["provenance_raw_path"],
            "provenance_sha256": journal["provenance_sha256"],
        }

    old = records.get(record_id)
    if old:
        expected_entry = {
            "record_id": record_id, "transaction_id": journal["transaction_id"],
            "sha256": journal["record_sha256"], "path": journal["raw_path"],
            **provenance_entry,
        }
        if old != expected_entry:
            raise RunnerError("transaction conflicts with committed record")
    else:
        if record_id not in expected or any(
                item["transaction_id"] == journal["transaction_id"] for item in records.values()):
            raise RunnerError("unexpected record or duplicate transaction ID")
        records[record_id] = {
            "record_id": record_id, "transaction_id": journal["transaction_id"],
            "sha256": journal["record_sha256"], "path": journal["raw_path"],
            **provenance_entry,
        }
        write_manifest(output, journal["identity_digest"], records, expected)
        if fault:
            fault("manifest-committed")
    journal_path = Path(output) / JOURNAL
    journal_path.unlink()
    fsync_dir(journal_path.parent)
    if fault:
        fault("journal-removed")

def validate_record_for_id(record_id, document, cases):
    if record_id.endswith("/allocation-probe.json"):
        validate_probe(document)
        return
    match = re.fullmatch(r"(Debug|Release)-(alloc|timing)/(\d{3})-(\d{2})\.json", record_id)
    if not match:
        raise RunnerError("record ID path/schema invalid")
    index = int(match.group(3))
    if index >= len(cases):
        raise RunnerError("record case index outside registered workload")
    validate_record(document, cases[index], match.group(2) == "alloc")


def _process_is_alive(pid):
    if type(pid) is not int or pid <= 0:
        return False
    try:
        os.kill(pid, 0)
        return True
    except ProcessLookupError:
        return False
    except PermissionError:
        return True


def recover_observed_intent(output, journal, identity, identity_digest, expected,
                            cases, validation_cache, apply):
    fields = {
        "protocol_version", "state", "transaction_id", "identity_digest", "record_id",
        "staging_path", "raw_path", "record_sha256", "provenance_staging_path",
        "provenance_raw_path", "provenance_sha256", "child_pid", "benchmark_case",
        "repetition", "build_snapshot_id", "executable_sha256",
    }
    if not isinstance(journal, dict) or set(journal) != fields:
        raise RunnerError("observed child transaction journal schema invalid")
    txid, record_id = journal["transaction_id"], journal["record_id"]
    if (journal["state"] not in ("RUNNING", "PREPARED")
            or type(journal["protocol_version"]) is not int or journal["protocol_version"] != VERSION
            or journal["identity_digest"] != identity_digest
            or not isinstance(txid, str) or not re.fullmatch(r"[0-9a-f]{32}", txid)
            or not isinstance(record_id, str) or record_id not in expected
            or journal["staging_path"] != f"{STAGING}/{txid}.benchmark"
            or journal["provenance_staging_path"] != journal["staging_path"] + ".provenance"
            or journal["raw_path"] != f"{RAW}/{record_id.split('/', 1)[0]}/{record_id.rsplit('/', 1)[-1]}"
            or journal["provenance_raw_path"] != journal["raw_path"] + ".provenance.json"
            or type(journal["child_pid"]) is not int or journal["child_pid"] < 0):
        raise RunnerError("observed child transaction identity/path invalid")
    label = record_id.split("/", 1)[0]
    build_provenance = identity.get("builds", {}).get(label)
    if not isinstance(build_provenance, dict):
        raise RunnerError("observed child transaction has no pinned build snapshot")
    benchmark_case, repetition = observed_record_case(record_id, cases)
    build_snapshot_id = hashlib.sha256(canonical(build_provenance)).hexdigest()
    executable_sha256 = build_provenance.get("binary", {}).get("sha256")
    if (journal["benchmark_case"] != benchmark_case or journal["repetition"] != repetition
            or journal["build_snapshot_id"] != build_snapshot_id
            or journal["executable_sha256"] != executable_sha256):
        raise RunnerError("observed child transaction differs from pinned build/matrix identity")

    raw_path = output / journal["raw_path"]
    stage_path = output / journal["staging_path"]
    provenance_raw = output / journal["provenance_raw_path"]
    provenance_stage = output / journal["provenance_staging_path"]
    paths = (raw_path, stage_path, provenance_raw, provenance_stage)
    if (any(path.is_symlink() or path.parent.is_symlink() for path in paths)
            or (raw_path.exists() and stage_path.exists())
            or (provenance_raw.exists() and provenance_stage.exists())):
        raise RunnerError("observed child transaction has symlinked or ambiguous artifact paths")
    pending_raw = raw_path if raw_path.is_file() else stage_path
    pending_provenance = provenance_raw if provenance_raw.is_file() else provenance_stage
    if not pending_raw.is_file() or not pending_provenance.is_file():
        raise RunnerError(
            "observed child intent has incomplete artifacts; refuse to re-execute an uncertain measurement"
        )
    if (not pending_raw.resolve().is_relative_to(output.resolve())
            or not pending_provenance.resolve().is_relative_to(output.resolve())):
        raise RunnerError("observed child artifacts escape the durable session")

    sidecar = read_json(pending_provenance, "observed child recovery sidecar")
    if not isinstance(sidecar, dict) or set(sidecar) != {
            "wrapper_version", "child_sidecar", "child_sidecar_sha256",
            "file_hashes", "resolved_dependencies", "cache_files"}:
        raise RunnerError("observed child recovery requires the parent-validated file hash envelope")
    child_sidecar = sidecar.get("child_sidecar")
    sidecar_pid = child_sidecar.get("child_pid") if isinstance(child_sidecar, dict) else None
    child_pid = journal["child_pid"] or sidecar_pid
    if type(child_pid) is not int or child_pid <= 0 or sidecar_pid != child_pid:
        raise RunnerError("observed child PID is missing or disagrees with durable sidecar")
    if _process_is_alive(child_pid):
        raise RunnerError("observed benchmark child may still be running; wait before resuming")
    if journal["state"] == "PREPARED":
        if (not isinstance(journal["record_sha256"], str)
                or not re.fullmatch(r"[0-9a-f]{64}", journal["record_sha256"])
                or not isinstance(journal["provenance_sha256"], str)
                or not re.fullmatch(r"[0-9a-f]{64}", journal["provenance_sha256"])
                or digest(pending_raw) != journal["record_sha256"]
                or digest(pending_provenance) != journal["provenance_sha256"]):
            raise RunnerError("prepared observed child artifact hash mismatch")
    elif journal["record_sha256"] is not None or journal["provenance_sha256"] is not None:
        raise RunnerError("running observed child journal unexpectedly contains result hashes")

    result = read_json(pending_raw, "observed child raw benchmark output")
    validate_record_for_id(record_id, result, cases)
    validate_child_sidecar(
        sidecar, child_pid=child_pid, binary=build_provenance["binary"]["path"],
        executable_sha256=executable_sha256, identity_digest=identity_digest,
        measurement_id=record_id, build_snapshot_id=build_snapshot_id,
        benchmark_case=benchmark_case, repetition=repetition,
        build_provenance=build_provenance, validation_cache=validation_cache,
    )
    prepared = dict(journal)
    prepared["state"] = "PREPARED"
    prepared["child_pid"] = child_pid
    prepared["record_sha256"] = digest(pending_raw)
    prepared["provenance_sha256"] = digest(pending_provenance)
    if apply:
        atomic_write(output / JOURNAL, canonical(prepared))
    return prepared


def recover(output, identity_digest, expected, fault=None, cases=None, apply=True,
            allow_completed=False, reject_pending=False, require_provenance=False):
    output = Path(output)
    manifest_path = output / MANIFEST
    if not manifest_path.is_file():
        raise RunnerError("manifest missing")
    document = read_json(manifest_path, "manifest")
    records = validate_manifest(document, identity_digest, expected)
    identity_path = output / IDENTITY
    if identity_path.is_file():
        identity = read_json(identity_path, "identity")
    elif require_provenance:
        raise RunnerError("Darwin provenance verification requires the pinned identity file")
    else:
        identity = {}
    provenance_validation_cache = {}
    for record_id, entry in records.items():
        parent = output / RAW / record_id.split("/", 1)[0]
        path = output / entry.get("path", "")
        if (path.parent != parent or path.name != record_id.rsplit("/", 1)[-1]
                or path.is_symlink() or path.parent.is_symlink()
                or not path.resolve().is_relative_to(output.resolve())):
            raise RunnerError("manifest raw path invalid or escapes output directory")
        validate_raw(path, entry.get("sha256"))
        if cases is not None:
            validate_record_for_id(record_id, read_json(path, "committed raw record"), cases)
        if require_provenance and "provenance_path" not in entry:
            raise RunnerError("Darwin committed measurement lacks child provenance sidecar")
        if "provenance_path" in entry:
            provenance_path = output / entry["provenance_path"]
            if (provenance_path.parent != parent
                    or provenance_path.name != path.name + ".provenance.json"
                    or provenance_path.is_symlink() or provenance_path.parent.is_symlink()
                    or not provenance_path.resolve().is_relative_to(output.resolve())
                    or digest(provenance_path) != entry["provenance_sha256"]):
                raise RunnerError("committed child provenance sidecar missing or hash mismatch")
            sidecar = read_json(provenance_path, "committed child provenance")
            child_sidecar = sidecar.get("child_sidecar", sidecar) if isinstance(sidecar, dict) else None
            if (require_provenance and set(sidecar) != {
                    "wrapper_version", "child_sidecar", "child_sidecar_sha256",
                    "file_hashes", "resolved_dependencies", "cache_files"}):
                raise RunnerError("Darwin committed measurement lacks parent-validated file hash envelope")
            if (not isinstance(child_sidecar, dict) or child_sidecar.get("status") != "QUALIFIED"
                    or child_sidecar.get("identity_digest") != identity_digest
                    or child_sidecar.get("measurement_id") != record_id):
                raise RunnerError("committed child provenance identity/status mismatch")
            if require_provenance:
                label = record_id.split("/", 1)[0]
                build_provenance = identity.get("builds", {}).get(label)
                if not isinstance(build_provenance, dict):
                    raise RunnerError("committed child provenance has no pinned build snapshot")
                if record_id.endswith("/allocation-probe.json"):
                    benchmark_case, repetition = "BM_EcsAllocationProbe", 0
                else:
                    match = re.fullmatch(r"(Debug|Release)-(alloc|timing)/(\d{3})-(\d{2})\.json",
                                         record_id)
                    if not match or cases is None or int(match.group(3)) >= len(cases):
                        raise RunnerError("committed child provenance measurement ID is invalid")
                    benchmark_case, repetition = cases[int(match.group(3))], int(match.group(4))
                validate_child_sidecar(
                    sidecar, child_pid=child_sidecar.get("child_pid"),
                    binary=build_provenance["binary"]["path"],
                    executable_sha256=build_provenance["binary"]["sha256"],
                    identity_digest=identity_digest, measurement_id=record_id,
                    build_snapshot_id=hashlib.sha256(canonical(build_provenance)).hexdigest(),
                    benchmark_case=benchmark_case, repetition=repetition,
                    build_provenance=build_provenance,
                    validation_cache=provenance_validation_cache,
                )

    staging, raw_root = output / STAGING, output / RAW
    if (not staging.is_dir() or not raw_root.is_dir() or staging.is_symlink()
            or raw_root.is_symlink()):
        raise RunnerError("transaction directories missing or symlinked")
    journal_path = output / JOURNAL
    journal_was_present = journal_path.exists()
    if reject_pending and journal_was_present:
        raise RunnerError("read-only verification refuses an ambiguous pending transaction journal")
    journal = None
    recovered_transaction = False
    if journal_was_present:
        journal = read_json(journal_path, "journal")
        if isinstance(journal, dict) and journal.get("state") in ("RUNNING", "PREPARED"):
            if not require_provenance:
                raise RunnerError("observed child journal requires Darwin provenance mode")
            journal = recover_observed_intent(
                output, journal, identity, identity_digest, expected, cases,
                provenance_validation_cache, apply,
            )
            if apply:
                commit_transaction(output, journal, records, expected, fault)
                if journal_path.exists():
                    raise RunnerError("recovered transaction journal was not durably removed")
                journal_was_present = False
                recovered_transaction = True
                document = read_json(manifest_path, "recovered manifest")
        else:
            if require_provenance:
                raise RunnerError("Darwin pending measurement lacks durable observed-child intent")
            fields = {"protocol_version", "transaction_id", "identity_digest", "record_id",
                      "staging_path", "raw_path", "record_sha256"}
            provenance_fields = {"provenance_staging_path", "provenance_raw_path",
                                 "provenance_sha256"}
            if not isinstance(journal, dict) or set(journal) not in (fields, fields | provenance_fields):
                raise RunnerError("journal schema invalid")
            txid, record_id = journal["transaction_id"], journal["record_id"]
            if (type(journal["protocol_version"]) is not int or journal["protocol_version"] != VERSION
                    or journal["identity_digest"] != identity_digest
                    or not isinstance(txid, str) or not re.fullmatch(r"[0-9a-f]{32}", txid)
                    or not isinstance(record_id, str) or record_id not in expected
                    or journal["staging_path"] != f"{STAGING}/{txid}.json"
                    or journal["raw_path"] != f"{RAW}/{record_id.split('/', 1)[0]}/{record_id.rsplit('/', 1)[-1]}"
                    or not isinstance(journal["record_sha256"], str)
                    or not re.fullmatch(r"[0-9a-f]{64}", journal["record_sha256"])):
                raise RunnerError("journal identity/path invalid")
            if require_provenance and not provenance_fields <= set(journal):
                raise RunnerError("Darwin pending transaction has no child provenance sidecar")
            if provenance_fields <= set(journal):
                provenance_stage = journal["provenance_staging_path"]
                provenance_raw = journal["provenance_raw_path"]
                if (not isinstance(provenance_stage, str)
                        or Path(provenance_stage).parent.as_posix() != STAGING
                        or not re.fullmatch(r"[0-9a-f]{32}\.benchmark\.provenance",
                                            Path(provenance_stage).name)
                        or provenance_raw != journal["raw_path"] + ".provenance.json"
                        or not isinstance(journal["provenance_sha256"], str)
                        or not re.fullmatch(r"[0-9a-f]{64}", journal["provenance_sha256"])):
                    raise RunnerError("journal provenance identity/path invalid")
            if any(item["transaction_id"] == txid and key != record_id
                   for key, item in records.items()):
                raise RunnerError("duplicate transaction ID")
            raw_pending = output / journal["raw_path"]
            stage_pending = output / journal["staging_path"]
            if (raw_pending.is_symlink() or stage_pending.is_symlink()
                    or raw_pending.parent.is_symlink() or stage_pending.parent.is_symlink()
                    or (raw_pending.exists() and stage_pending.exists())):
                raise RunnerError("pending transaction paths are symlinked or ambiguous")
            pending_path = raw_pending if raw_pending.is_file() else stage_pending
            if (not pending_path.is_file()
                    or not pending_path.resolve().is_relative_to(output.resolve())
                    or digest(pending_path) != journal["record_sha256"]):
                raise RunnerError("pending transaction payload missing or hash mismatch")
            if cases is not None:
                validate_record_for_id(record_id, read_json(pending_path, "pending transaction"), cases)
            if provenance_fields <= set(journal):
                provenance_raw_pending = output / journal["provenance_raw_path"]
                provenance_stage_pending = output / journal["provenance_staging_path"]
                if (provenance_raw_pending.is_symlink() or provenance_stage_pending.is_symlink()
                        or provenance_raw_pending.parent.is_symlink()
                        or provenance_stage_pending.parent.is_symlink()
                        or (provenance_raw_pending.exists() and provenance_stage_pending.exists())):
                    raise RunnerError("pending provenance paths are symlinked or ambiguous")
                provenance_pending = (provenance_raw_pending if provenance_raw_pending.is_file()
                                      else provenance_stage_pending)
                if (not provenance_pending.is_file()
                        or digest(provenance_pending) != journal["provenance_sha256"]):
                    raise RunnerError("pending child provenance sidecar missing or hash mismatch")
                sidecar = read_json(provenance_pending, "pending child provenance")
                if (not isinstance(sidecar, dict) or sidecar.get("status") != "QUALIFIED"
                        or sidecar.get("identity_digest") != identity_digest
                        or sidecar.get("measurement_id") != record_id):
                    raise RunnerError("pending child provenance identity/status mismatch")
            if apply:
                commit_transaction(output, journal, records, expected, fault)
                if journal_path.exists():
                    raise RunnerError("recovered transaction journal was not durably removed")
                journal_was_present = False
                recovered_transaction = True
                document = read_json(manifest_path, "recovered manifest")

    elif any(staging.iterdir()):
        raise RunnerError("orphan staging file without journal")

    known = {item["path"] for item in records.values()}
    known.update(item["provenance_path"] for item in records.values()
                 if "provenance_path" in item)
    pending_raw = journal["raw_path"] if journal_was_present else None
    pending_stage = journal["staging_path"] if journal_was_present else None
    pending_provenance_raw = journal.get("provenance_raw_path") if journal_was_present else None
    pending_provenance_stage = journal.get("provenance_staging_path") if journal_was_present else None
    if any(path.is_symlink() for path in raw_root.iterdir()):
        raise RunnerError("symlinked raw configuration directory")
    for path in raw_root.rglob("*"):
        relative = path.relative_to(output).as_posix()
        if path.is_file() and relative not in known and not (
                not apply and relative in (pending_raw, pending_provenance_raw)):
            raise RunnerError(f"orphan raw file: {path}")
    for path in staging.iterdir():
        relative = path.relative_to(output).as_posix()
        if not (not apply and journal_was_present
                and relative in (pending_stage, pending_provenance_stage)):
            raise RunnerError(f"orphan staging file: {path}")
    if document.get("complete") != (set(records) == expected):
        raise RunnerError("manifest completion flag inconsistent")
    if document["complete"]:
        if journal_path.exists() or journal_was_present:
            raise RunnerError("completed experiment has an unexpected pending transaction")
        if not allow_completed and not recovered_transaction:
            raise RunnerError("completed experiment cannot be resumed or extended")
    return records

def store_result(output, identity_digest, expected, records, record_id, document,
                 fault=None, cases=None, provenance=None):
    if record_id not in expected or record_id in records or (Path(output) / JOURNAL).exists():
        raise RunnerError("unexpected/duplicate record or pending journal")
    if platform_name() == "darwin" and provenance is None:
        raise RunnerError("Darwin measurement cannot commit without actual-child provenance")
    if cases is not None:
        validate_record_for_id(record_id, document, cases)
    txid = uuid.uuid4().hex
    if any(entry["transaction_id"] == txid for entry in records.values()):
        raise RunnerError("generated duplicate transaction ID")
    stage_relative = f"{STAGING}/{txid}.json"
    raw_relative = f"{RAW}/{record_id.split('/', 1)[0]}/{record_id.rsplit('/', 1)[-1]}"
    stage, raw = Path(output) / stage_relative, Path(output) / raw_relative
    if ((Path(output) / STAGING).is_symlink() or (Path(output) / RAW).is_symlink()
            or raw.parent.is_symlink() or stage.parent.is_symlink()):
        raise RunnerError("transaction directories must not be symlinks")
    if stage.exists() or stage.is_symlink() or raw.exists() or raw.is_symlink():
        raise RunnerError("transaction destination exists")

    provenance_fields = {}
    if provenance is not None:
        provenance_stage_relative = provenance.get("staging_path")
        provenance_sha256 = provenance.get("sha256")
        if (not isinstance(provenance_stage_relative, str)
                or Path(provenance_stage_relative).parent.as_posix() != STAGING
                or not re.fullmatch(r"[0-9a-f]{32}\.benchmark\.provenance",
                                    Path(provenance_stage_relative).name)
                or not isinstance(provenance_sha256, str)
                or not re.fullmatch(r"[0-9a-f]{64}", provenance_sha256)):
            raise RunnerError("child provenance transaction path/hash invalid")
        provenance_stage = Path(output) / provenance_stage_relative
        provenance_raw_relative = raw_relative + ".provenance.json"
        provenance_raw = Path(output) / provenance_raw_relative
        if (provenance_stage.is_symlink() or not provenance_stage.is_file()
                or digest(provenance_stage) != provenance_sha256
                or provenance_raw.exists() or provenance_raw.is_symlink()
                or provenance_raw.parent.is_symlink()):
            raise RunnerError("child provenance staging sidecar missing, changed or colliding")
        sidecar = read_json(provenance_stage, "staged child provenance")
        if (not isinstance(sidecar, dict) or sidecar.get("status") != "QUALIFIED"
                or sidecar.get("identity_digest") != identity_digest
                or sidecar.get("measurement_id") != record_id):
            raise RunnerError("staged child provenance does not match measurement")
        provenance_fields = {
            "provenance_staging_path": provenance_stage_relative,
            "provenance_raw_path": provenance_raw_relative,
            "provenance_sha256": provenance_sha256,
        }

    payload = canonical(document)
    with stage.open("xb") as stream:
        stream.write(payload)
        stream.flush()
        os.fsync(stream.fileno())
    fsync_dir(stage.parent)
    if fault:
        fault("staging-fsynced")
    staged_document = read_json(stage, "staging")
    if canonical(staged_document) != payload:
        raise RunnerError("staging read-back mismatch")
    if cases is not None:
        validate_record_for_id(record_id, staged_document, cases)
    journal = {
        "protocol_version": VERSION, "transaction_id": txid,
        "identity_digest": identity_digest, "record_id": record_id,
        "staging_path": stage_relative, "raw_path": raw_relative,
        "record_sha256": hashlib.sha256(payload).hexdigest(),
        **provenance_fields,
    }
    atomic_write(Path(output) / JOURNAL, canonical(journal), fault, "journal")
    if fault:
        fault("journal-durable")
    commit_transaction(output, journal, records, expected, fault)

class OutputLock:
    """Hold an OS advisory lock throughout ownership; serialize stale takeover."""

    def __init__(self, output, identity_digest, recover_stale=False):
        self.output = Path(output)
        self.path = self.output / LOCK
        self.guard_path = self.output / (LOCK + ".guard")
        self.digest = identity_digest
        self.recover_stale = recover_stale
        self.token = uuid.uuid4().hex
        self.guard_fd = None
        self.owned = False

    def acquire(self):
        guard_flags = os.O_CREAT | os.O_RDWR | getattr(os, "O_NOFOLLOW", 0)
        self.guard_fd = os.open(self.guard_path, guard_flags, 0o600)
        try:
            fcntl.flock(self.guard_fd, fcntl.LOCK_EX | fcntl.LOCK_NB)
        except BlockingIOError as error:
            os.close(self.guard_fd)
            self.guard_fd = None
            raise RunnerError("output directory already has an active owner") from error
        try:
            if self.path.exists():
                if not self.recover_stale:
                    raise RunnerError("output lock metadata exists; explicit stale recovery required")
                old = read_json(self.path, "stale lock")
                fields = {"token", "host_id", "pid", "process_start", "identity_digest"}
                if not isinstance(old, dict) or set(old) != fields:
                    raise RunnerError("stale lock metadata schema invalid")
                if (old["host_id"] != host_id() or type(old["pid"]) is not int or old["pid"] <= 0
                        or not isinstance(old["identity_digest"], str)
                        or not re.fullmatch(r"[0-9a-f]{64}", old["identity_digest"])):
                    raise RunnerError("cannot prove stale lock host/PID/experiment identity")
                if not isinstance(old["token"], str) or not re.fullmatch(r"[0-9a-f]{32}", old["token"]):
                    raise RunnerError("stale lock token invalid")
                old_start = old["process_start"]
                if not isinstance(old_start, str) or not old_start:
                    raise RunnerError("stale lock process-start identity missing")
                current_start = process_start(old["pid"])
                if current_start is not None:
                    if current_start != old_start:
                        raise RunnerError("stale lock PID has been reused")
                    raise RunnerError("stale lock owner process is still alive")
                try:
                    os.kill(old["pid"], 0)
                except ProcessLookupError:
                    pass
                except PermissionError as error:
                    raise RunnerError("cannot prove stale PID is absent") from error
                else:
                    raise RunnerError("PID exists but process-start identity is unavailable")
            start = process_start(os.getpid())
            if not isinstance(start, str) or not start:
                raise RunnerError("process start identity unavailable")
            record = {"token": self.token, "host_id": host_id(), "pid": os.getpid(),
                      "process_start": start, "identity_digest": self.digest}
            atomic_write(self.path, canonical(record))
            self.owned = True
        except BaseException:
            fcntl.flock(self.guard_fd, fcntl.LOCK_UN)
            os.close(self.guard_fd)
            self.guard_fd = None
            raise

    def set_identity_digest(self, identity_digest):
        if not isinstance(identity_digest, str) or not re.fullmatch(r"[0-9a-f]{64}", identity_digest):
            raise RunnerError("experiment identity digest is invalid")
        if not self.owned:
            raise RunnerError("cannot update identity before acquiring output lock")
        current = read_json(self.path, "owned lock")
        if current.get("token") != self.token or current.get("pid") != os.getpid():
            raise RunnerError("lock ownership changed before identity update")
        current["identity_digest"] = identity_digest
        atomic_write(self.path, canonical(current))
        self.digest = identity_digest


    def release(self):
        if self.guard_fd is None:
            return
        try:
            if self.owned:
                current = read_json(self.path, "owned lock")
                if current.get("token") != self.token or current.get("pid") != os.getpid():
                    raise RunnerError("lock ownership changed")
                self.path.unlink()
                fsync_dir(self.output)
                self.owned = False
        finally:
            fcntl.flock(self.guard_fd, fcntl.LOCK_UN)
            os.close(self.guard_fd)
            self.guard_fd = None

    def __enter__(self):
        self.acquire()
        return self

    def __exit__(self, exc_type, exc_value, traceback):
        self.release()


class ReadOnlyOutputLock:
    """Serialize verification without creating or changing session lock metadata."""

    def __init__(self, output, identity_digest, recover_stale=False):
        self.output = Path(output)
        self.guard_path = self.output / (LOCK + ".guard")
        self.lock_path = self.output / LOCK
        self.digest = identity_digest
        self.guard_fd = None

    def acquire(self):
        if self.guard_path.is_symlink() or not self.guard_path.is_file():
            raise RunnerError("read-only verification requires an existing regular lock guard")
        flags = os.O_RDONLY | getattr(os, "O_NOFOLLOW", 0)
        try:
            self.guard_fd = os.open(self.guard_path, flags)
            fcntl.flock(self.guard_fd, fcntl.LOCK_SH | fcntl.LOCK_NB)
        except BlockingIOError as error:
            if self.guard_fd is not None:
                os.close(self.guard_fd)
                self.guard_fd = None
            raise RunnerError("output directory already has an active owner") from error
        except OSError as error:
            if self.guard_fd is not None:
                os.close(self.guard_fd)
                self.guard_fd = None
            raise RunnerError("cannot acquire existing read-only verification guard") from error
        if self.lock_path.exists() or self.lock_path.is_symlink():
            self.release()
            raise RunnerError("output lock metadata exists; read-only verification refused")

    def set_identity_digest(self, identity_digest):
        if not isinstance(identity_digest, str) or not re.fullmatch(r"[0-9a-f]{64}", identity_digest):
            raise RunnerError("experiment identity digest is invalid")
        self.digest = identity_digest

    def release(self):
        if self.guard_fd is None:
            return
        try:
            fcntl.flock(self.guard_fd, fcntl.LOCK_UN)
        finally:
            os.close(self.guard_fd)
            self.guard_fd = None

    def __enter__(self):
        self.acquire()
        return self

    def __exit__(self, exc_type, exc_value, traceback):
        self.release()


def verify_layout(output):
    allowed = {MANIFEST, IDENTITY, LOCK, LOCK + ".guard", JOURNAL,
               "host-observations.json", RAW, STAGING, PREPARATION, LIFECYCLE_STATE, PAUSE_REQUEST,
               "Debug-alloc", "Debug-timing", "Release-alloc", "Release-timing"}
    extra = {path.name for path in Path(output).iterdir()} - allowed
    if extra:
        raise RunnerError(f"unexpected output entries: {sorted(extra)}")


def write_immutable(path, data):
    path = Path(path)
    if path.exists():
        if path.read_bytes() != data:
            raise RunnerError("trusted evidence would be overwritten: " + str(path))
        return
    atomic_write(path, data)


def copy_immutable(source, destination):
    write_immutable(destination, Path(source).read_bytes())


def preserve_build_snapshot(source, destination, committed):
    source = Path(source)
    destination = Path(destination)
    if committed:
        if (not destination.is_file() or destination.is_symlink()
                or digest(destination) != digest(source)):
            raise RunnerError("trusted build evidence snapshot missing or changed: " + str(destination))
        return
    copy_immutable(source, destination)


def run_build(root, output, config, alloc, cases, repetitions, min_time, base,
              identity_digest, records, expected, phase="execute", resume=False,
              fault_hook=None, boundary=None, allow_unprepared=False):
    if phase not in ("prepare", "catalog", "execute"):
        raise RunnerError("unknown build phase: " + phase)
    label = config + ("-alloc" if alloc else "-timing")
    build_record_ids = [
        record_id for record_id in ordered_measurement_ids(expected)
        if record_id.startswith(label + "/")
    ]
    directory = output / label
    if resume and not directory.is_dir():
        if not allow_unprepared:
            raise RunnerError("trusted build configuration directory missing: " + label)
        directory.mkdir(exist_ok=True)
    elif not resume:
        directory.mkdir(exist_ok=True)
    build = directory / "build"
    configure = ["cmake", "--preset", "benchmark", "-B", str(build),
                 "-DCMAKE_BUILD_TYPE=" + config]
    if alloc:
        configure.append("-DCMAKE_CXX_FLAGS=-DGE_WORKLOAD_COUNT_NEW")
    build_args = ["cmake", "--build", str(build), "--target",
                  "GraphicsEngineBenchmarks", "--verbose"]
    identity_path = output / IDENTITY
    saved = read_json(identity_path, "identity")
    if (not isinstance(saved, dict) or set(saved) != set(base) | {"builds"}
            or not isinstance(saved.get("builds"), dict)
            or not set(saved["builds"]) <= {
                "Debug-timing", "Debug-alloc", "Release-timing", "Release-alloc"}):
        raise RunnerError("experiment identity/build provenance schema invalid")
    if {key: value for key, value in saved.items() if key != "builds"} != base:
        raise RunnerError("experiment identity changed")
    old = saved["builds"].get(label)
    if old is None:
        if resume and not allow_unprepared:
            raise RunnerError("trusted build provenance missing; refusing resume")
        if phase != "prepare":
            raise RunnerError("build provenance must be prepared before catalog/execute")
        if not (build / "CMakeCache.txt").exists():
            if boundary:
                boundary()
            run_isolated(configure, cwd=root, check=True)
        require_supported_cmake_generator(build)
        if boundary:
            boundary()
        build_log = command(build_args, root)
        write_immutable(directory / "build.log", build_log.encode())
    elif (not (build / "CMakeCache.txt").is_file()
          or not (build / "compile_commands.json").is_file()
          or not (directory / "build.log").is_file()):
        raise RunnerError("trusted build artifacts/log missing; refusing rebuild over recorded evidence")

    binaries = [path for path in build.rglob("GraphicsEngineBenchmarks")
                if path.is_file() and os.access(path, os.X_OK)]
    if len(binaries) != 1:
        raise RunnerError("expected exactly one executable benchmark binary")
    binary = binaries[0]
    listing = [str(binary), "--benchmark_list_tests=true",
               "--benchmark_filter=^BM_EcsWorkload"]
    cache, compile_db = build / "CMakeCache.txt", build / "compile_commands.json"
    if not cache.is_file() or not compile_db.is_file():
        raise RunnerError("trusted CMakeCache/compile_commands missing")
    compiler = compiler_state(cache.read_text())
    binary_state = {"path": str(binary.resolve()), "sha256": digest(binary)}
    if old is not None:
        static_evidence = {
            "configure": configure,
            "build": build_args,
            "listing": listing,
            "cmake_cache_sha256": digest(cache),
            "compile_commands_sha256": digest(compile_db),
            "compiler": compiler,
            "binary": binary_state,
            "build_log_sha256": digest(directory / "build.log"),
        }
        for field, value in static_evidence.items():
            if old.get(field) != value:
                raise RunnerError("trusted build evidence changed before dependency inspection: " + field)
    dependencies = dependency_state(build, binary)
    runtime_raw = dependencies.pop("runtime_inspection")
    runtime_log = directory / "runtime-inspection.txt"
    if old is None:
        write_immutable(runtime_log, runtime_raw.encode())
    elif not runtime_log.is_file():
        raise RunnerError("trusted runtime inspection evidence missing")
    provenance = {
        "configure": configure, "build": build_args, "listing": listing,
        "cmake_cache_sha256": digest(cache),
        "compile_commands_sha256": digest(compile_db),
        "compiler": compiler,
        "binary": binary_state,
        "build_log_sha256": digest(directory / "build.log"),
        "dependencies": dependencies,
    }
    if old is not None and old != provenance:
        raise RunnerError("linked build/runtime provenance changed")
    if old is None:
        saved["builds"][label] = provenance
    for trusted_source, snapshot in (
            (cache, directory / "CMakeCache.txt"),
            (compile_db, directory / "compile_commands.json")):
        preserve_build_snapshot(trusted_source, snapshot, committed=(old is not None))

    if old is None:
        atomic_write(identity_path, canonical(saved))
    if phase == "prepare":
        return
    if phase == "catalog":
        if boundary:
            boundary()
        benchmark_catalog(listing)
        return

    current_saved = read_json(identity_path, "identity")
    if current_saved.get("builds", {}).get(label) != provenance:
        raise RunnerError("build provenance changed immediately before execution")
    if alloc:
        probe_id = label + "/allocation-probe.json"
        if not build_record_ids or build_record_ids[0] != probe_id:
            raise RunnerError("allocation probe is not first in the canonical build measurement plan")
        if probe_id not in records:
            if boundary:
                boundary()
            if platform_name() == "darwin":
                transaction = begin_observed_transaction(
                    output, identity_digest, expected, records, probe_id,
                    "BM_EcsAllocationProbe", 0, provenance,
                )
                probe_path = output / transaction["staging_path"]
                args = [str(binary), "--benchmark_filter=^BM_EcsAllocationProbe$",
                        "--benchmark_min_time=0.01s", "--benchmark_repetitions=1",
                        "--benchmark_out_format=json", "--benchmark_out=" + str(probe_path)]
                provenance_info = run_observed_child(args, output, transaction, binary, provenance, boundary=boundary)
                result = read_json(probe_path, "allocation probe")
                validate_probe(result)
                commit_observed_result(
                    output, identity_digest, expected, records, transaction,
                    provenance_info["child_pid"], result, provenance_info,
                    sorted(cases), provenance,
                )
            else:
                probe_path = output / STAGING / (uuid.uuid4().hex + ".probe")
                args = [str(binary), "--benchmark_filter=^BM_EcsAllocationProbe$",
                        "--benchmark_min_time=0.01s", "--benchmark_repetitions=1",
                        "--benchmark_out_format=json", "--benchmark_out=" + str(probe_path)]
                run_isolated(args, check=True)
                result = read_json(probe_path, "allocation probe")
                validate_probe(result)
                probe_path.unlink()
                store_result(output, identity_digest, expected, records, probe_id, result,
                             cases=sorted(cases))
            if fault_hook:
                fault_hook(probe_id)
            if boundary:
                boundary()
    for record_id in build_record_ids:
        if record_id.endswith("/allocation-probe.json") or record_id in records:
            continue
        case, repetition = observed_record_case(record_id, sorted(cases))
            if boundary:
                boundary()
            transaction = None
            transaction_id = None
            if platform_name() == "darwin":
                transaction_id = uuid.uuid4().hex
                stage = output / STAGING / (transaction_id + ".benchmark")
            else:
                stage = output / STAGING / (uuid.uuid4().hex + ".benchmark")
            args = [str(binary), "--benchmark_filter=^" + re.escape(case) + "$",
                    "--benchmark_repetitions=1", "--benchmark_min_time=" + min_time,
                    "--benchmark_out_format=json", "--benchmark_out=" + str(stage)]
            stable_args = args[:-1] + ["--benchmark_out=<transaction-staging-path>"]
            command_record = {"case": case, "repetition": repetition, "command": stable_args}
            command_path = directory / f"{index:03d}-{repetition:02d}.command.json"
            if command_path.exists() and read_json(command_path, "saved command") != command_record:
                raise RunnerError("saved command differs from experiment")
            write_immutable(command_path, canonical(command_record))
            if platform_name() == "darwin":
                transaction = begin_observed_transaction(
                    output, identity_digest, expected, records, record_id,
                    case, repetition, provenance, transaction_id=transaction_id,
                )
                provenance_info = run_observed_child(
                    args, output, transaction, binary, provenance, boundary=boundary
                )
            else:
                run_isolated(args, check=True)
                provenance_info = None
            result = read_json(stage, "benchmark output")
            validate_record(result, case, alloc)
            if platform_name() == "darwin":
                commit_observed_result(
                    output, identity_digest, expected, records, transaction,
                    provenance_info["child_pid"], result, provenance_info,
                    sorted(cases), provenance,
                )
            else:
                stage.unlink()
                store_result(output, identity_digest, expected, records, record_id, result,
                             cases=sorted(cases))
            if fault_hook:
                fault_hook(record_id)
            if boundary:
                boundary()



def _main_legacy(argv=None, root_override=None, host_provider=None, git_provider=None,
         observations_provider=None, fault_hook=None, lifecycle_mode=None, lifecycle=None):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("output", type=Path)
    parser.add_argument("--repetitions", type=int, default=5)
    parser.add_argument("--min-time", default="0.1s")
    parser.add_argument("--smoke", action="store_true")
    parser.add_argument("--resume", action="store_true")
    parser.add_argument("--recover-stale-lock", action="store_true")
    args = parser.parse_args(argv)
    if args.smoke and args.repetitions != 1:
        parser.error("fixture smoke requires exactly one repetition")
    if not args.smoke and args.repetitions != 5:
        parser.error("full experiment acceptance requires exactly five repetitions")
    root = Path(root_override).resolve() if root_override else Path(__file__).resolve().parents[3]
    output = args.output.resolve()
    if lifecycle_mode == "prepare":
        output.mkdir(parents=True, exist_ok=True)
        args.resume = (output / IDENTITY).is_file()
    elif args.resume:
        if not output.is_dir():
            parser.error("--resume requires an existing output directory")
    else:
        output.mkdir(parents=True, exist_ok=False)

    def startup_pause_result():
        if lifecycle is None:
            raise RunnerError("startup pause requires an owner lifecycle")
        if lifecycle_mode == "verify":
            raise RunnerError(
                "verification interrupted at startup; read-only session state is unchanged"
            )
        identity_path = output / IDENTITY
        transaction_paths = (
            output / MANIFEST, output / JOURNAL, output / RAW, output / STAGING,
            output / PREPARATION, output / "host-observations.json",
            output / "Debug-timing", output / "Debug-alloc",
            output / "Release-timing", output / "Release-alloc",
        )
        if identity_path.exists() or identity_path.is_symlink():
            if identity_path.is_symlink() or not identity_path.is_file():
                raise RunnerError("startup pause found an unsafe identity path")
            saved = read_json(identity_path, "identity")
            if not isinstance(saved, dict) or "builds" not in saved:
                raise RunnerError("startup pause found an invalid existing identity")
            base = {key: value for key, value in saved.items() if key != "builds"}
            identity_digest = hashlib.sha256(canonical(base)).hexdigest()
            expected_values = base.get("expected_records")
            case_values = base.get("cases")
            repetitions = base.get("repetitions")
            if (not isinstance(expected_values, list)
                    or any(not isinstance(value, str) for value in expected_values)
                    or expected_values != sorted(set(expected_values))
                    or not isinstance(case_values, list)
                    or any(not isinstance(value, str) for value in case_values)
                    or case_values != sorted(set(case_values))
                    or not isinstance(repetitions, int) or isinstance(repetitions, bool)
                    or repetitions <= 0 or not case_values
                    or not set(case_values) <= matrix()
                    or expected_values != sorted(planned(set(case_values), repetitions))):
                raise RunnerError("startup pause cannot validate the existing measurement plan")
            expected = set(expected_values)
            lock.set_identity_digest(identity_digest)
            records = recover(
                output, identity_digest, expected, cases=case_values, apply=False,
                reject_pending=True,
                require_provenance=(platform_name() == "darwin"),
            )
        else:
            if any(path.exists() or path.is_symlink() for path in transaction_paths):
                raise RunnerError(
                    "startup pause found session evidence without its pinned identity"
                )
            startup_cases = smoke_matrix() if args.smoke else matrix()
            expected = set(planned(startup_cases, args.repetitions))
            state_path = output / LIFECYCLE_STATE
            if state_path.exists() or state_path.is_symlink():
                if state_path.is_symlink() or not state_path.is_file():
                    raise RunnerError("startup pause found an unsafe lifecycle state path")
                previous_state = read_json(state_path, "lifecycle state")
                if (not isinstance(previous_state, dict)
                        or previous_state.get("protocol_version") != VERSION
                        or previous_state.get("identity_digest") is not None):
                    raise RunnerError("startup pause found lifecycle state without its identity")
            identity_digest = None
            records = {}
        lifecycle.write_state(identity_digest, records, expected, "PAUSED")
        verify_layout(output)
        lifecycle.consume_request()
        result = {
            "complete": False, "actual_count": len(records),
            "expected_count": len(expected), "status": "PAUSED",
        }
        print("PAUSED_SAFE_TO_SHUT_DOWN")
        print(f"session={output}")
        print(f"identity={identity_digest or 'not-initialized'}")
        print(f"committed={len(records)}/{len(expected)}")
        print(f"next={next_record_id(expected, records) or 'none'}")
        print(f"reason={lifecycle.reason}")
        return result

    def startup_boundary():
        if lifecycle is None:
            return None
        try:
            lifecycle.boundary()
        except PauseRequested:
            return startup_pause_result()
        return None

    lock_type = ReadOnlyOutputLock if lifecycle_mode == "verify" else OutputLock
    with lock_type(output, "0" * 64, args.recover_stale_lock) as lock:
        verify_layout(output)
        startup_result = startup_boundary()
        if startup_result is not None:
            return startup_result
        host = host_provider() if host_provider else host_state()
        startup_result = startup_boundary()
        if startup_result is not None:
            return startup_result
        git = git_provider(root) if git_provider else git_state(root)
        startup_result = startup_boundary()
        if startup_result is not None:
            return startup_result
        cmake_version = command(["cmake", "--version"])
        startup_result = startup_boundary()
        if startup_result is not None:
            return startup_result
        if not cmake_version.strip():
            raise RunnerError("CMake version metadata unavailable")
        cases = smoke_matrix() if args.smoke else matrix()
        if not cases <= matrix():
            raise RunnerError("smoke case is not registered")
        expected = planned(cases, args.repetitions)
        expected_measurements = 5762 if not args.smoke else len(cases) * args.repetitions * 4 + 2
        if not args.smoke and (len(expected) != 5762 or expected_measurements != 5762):
            raise RunnerError("full experiment record count is not exactly 5,762")
        if args.smoke and (len(expected) != 38 or expected_measurements != 38):
            raise RunnerError("fixture smoke must plan exactly 38 records")
        base = {
            "protocol_version": VERSION, "git": git, "machine": host,
            "cmake_version": cmake_version, "python_version": sys.version,
            "environment": {key: os.environ.get(key) for key in ENV_KEYS},
            "runner_path": str(Path(__file__).resolve()), "runner_sha256": digest(__file__),
            "mode": "smoke" if args.smoke else "full", "repetitions": args.repetitions,
            "min_time": args.min_time, "cases": sorted(cases), "expected_records": sorted(expected),
            "expected_count": len(expected), "raw_measurement_count": expected_measurements,
            "build_configurations": ["Debug-timing", "Debug-alloc", "Release-timing", "Release-alloc"],
            "configure_options": {"preset": "benchmark", "instrumentation": "GE_WORKLOAD_COUNT_NEW"},
            "seed_policy": "No runner seed override; benchmark implementation is pinned by exact Git commit/tree.",
            "observer_protocol": "darwin-actual-child-v1" if platform_name() == "darwin" else "disabled",
        }
        identity_digest = hashlib.sha256(canonical(base)).hexdigest()
        lock.set_identity_digest(identity_digest)
        identity_path = output / IDENTITY
        if args.resume:
            saved = read_json(identity_path, "identity")
            required_builds = {
                "Debug-timing", "Debug-alloc", "Release-timing", "Release-alloc"
            }
            if (not isinstance(saved, dict) or set(saved) != set(base) | {"builds"}
                    or not isinstance(saved.get("builds"), dict)
                    or not set(saved["builds"]) <= required_builds
                    or (lifecycle_mode in ("run", "verify") and set(saved["builds"]) != required_builds)
                    or any(not isinstance(value, dict) for value in saved["builds"].values())):
                raise RunnerError("identity/build provenance schema invalid")
            if {key: value for key, value in saved.items() if key != "builds"} != base:
                raise RunnerError("revision/host/environment/workload identity mismatch")
            records = recover(
                output, identity_digest, expected, cases=sorted(cases), apply=False,
                allow_completed=(lifecycle_mode == "verify"),
                reject_pending=(lifecycle_mode == "verify"),
                require_provenance=(platform_name() == "darwin"),
            )
        else:
            (output / RAW).mkdir()
            (output / STAGING).mkdir()
            fsync_dir(output)
            observations = observations_provider() if observations_provider else host_observations()
            atomic_write(output / "host-observations.json", canonical(observations))
            atomic_write(identity_path, canonical({**base, "builds": {}}))
            write_manifest(output, identity_digest, {}, expected)
            records = {}

        configurations = list(itertools.product(("Debug", "Release"), (False, True)))
        labels = [config + ("-alloc" if alloc else "-timing") for config, alloc in configurations]
        def boundary():
            if lifecycle is not None:
                lifecycle.boundary()
        paused = False
        catalog_complete = False
        if lifecycle_mode in (None, "prepare") and not paused:
            for (config, alloc), label in zip(configurations, labels):
                try:
                    boundary()
                    run_build(root, output, config, alloc, cases, args.repetitions, args.min_time,
                              base, identity_digest, records, expected, phase="prepare",
                              resume=args.resume, boundary=boundary,
                              allow_unprepared=(lifecycle_mode == "prepare"))
                    if lifecycle_mode == "prepare":
                        commit_preparation_snapshot(output, identity_digest, label)
                    boundary()
                except PauseRequested:
                    paused = True
                    break
            if not paused:
                for config, alloc in configurations:
                    try:
                        boundary()
                        run_build(root, output, config, alloc, cases, args.repetitions, args.min_time,
                                  base, identity_digest, records, expected, phase="catalog",
                                  resume=True if lifecycle_mode else args.resume, boundary=boundary)
                        boundary()
                    except PauseRequested:
                        paused = True
                        break
                if not paused:
                    catalog_complete = True
        elif lifecycle_mode in ("run", "verify") and not paused:
            validate_preparation(output, identity_digest)
            for config, alloc in configurations:
                try:
                    boundary()
                    run_build(root, output, config, alloc, cases, args.repetitions, args.min_time,
                              base, identity_digest, records, expected, phase="catalog",
                              resume=True, boundary=boundary)
                    boundary()
                except PauseRequested:
                    paused = True
                    break
            if not paused:
                catalog_complete = True
        if lifecycle_mode == "prepare" and not paused:
            preparation = read_json(output / PREPARATION, "preparation manifest")
            if set(preparation.get("snapshots", {})) != set(labels):
                raise RunnerError("preparation incomplete; all four snapshots must commit")
        if lifecycle_mode in (None, "run", "verify") and not paused:
            records = recover(
                output, identity_digest, expected, cases=sorted(cases),
                apply=(lifecycle_mode != "verify"),
                allow_completed=(lifecycle_mode == "verify"),
                reject_pending=(lifecycle_mode == "verify"),
                require_provenance=(platform_name() == "darwin"),
            )
        if lifecycle_mode in (None, "run") and not paused:
            for config, alloc in configurations:
                try:
                    boundary()
                    run_build(root, output, config, alloc, cases, args.repetitions, args.min_time,
                              base, identity_digest, records, expected, phase="execute",
                              resume=True, fault_hook=fault_hook, boundary=boundary)
                    boundary()
                except PauseRequested:
                    paused = True
                    break
        if not paused:
            try:
                boundary()
            except PauseRequested:
                paused = True
        if paused:
            records = recover(
                output, identity_digest, expected, cases=sorted(cases),
                apply=(catalog_complete and lifecycle_mode != "verify"),
                allow_completed=(lifecycle_mode == "verify"),
                reject_pending=(lifecycle_mode == "verify"),
                require_provenance=(platform_name() == "darwin"),
            )
            result = {"complete": False, "actual_count": len(records),
                      "expected_count": len(expected), "status": "PAUSED"}
        elif lifecycle_mode in ("prepare", "verify"):
            result = {
                "complete": (lifecycle_mode == "verify" and set(records) == expected),
                "actual_count": len(records),
                "expected_count": len(expected),
                "status": "PREPARED" if lifecycle_mode == "prepare" else "VERIFIED",
            }
        else:
            result = write_manifest(output, identity_digest, records, expected)
        if lifecycle is not None and lifecycle_mode != "verify":
            if paused:
                lifecycle.write_state(identity_digest, records, expected, "PAUSED")
                lifecycle.consume_request()
            elif lifecycle_mode == "prepare":
                lifecycle.write_state(identity_digest, records, expected, "PREPARED")
            else:
                lifecycle.write_state(identity_digest, records, expected,
                                      "COMPLETE" if result["complete"] else "IN_PROGRESS")
        if lifecycle_mode not in ("prepare", "verify") and not paused:
            if not result["complete"] or result["actual_count"] != expected_measurements:
                raise RunnerError("experiment incomplete or raw record count invalid")
        verify_layout(output)
    if lifecycle is not None and paused:
        print("PAUSED_SAFE_TO_SHUT_DOWN")
        print(f"session={output}")
        print(f"identity={identity_digest}")
        print(f"committed={result['actual_count']}/{expected_measurements}")
        print(f"next={next_record_id(expected, records) or 'none'}")
        print(f"reason={lifecycle.reason}")
    return result


def main(argv=None, root_override=None, host_provider=None, git_provider=None,
         observations_provider=None, fault_hook=None):
    global _PAUSE_SIGNAL
    values = list(sys.argv[1:] if argv is None else argv)
    if values and values[0] in ("prepare", "run", "pause", "verify"):
        mode = values.pop(0)
        cli = argparse.ArgumentParser(description="Owner-operated ECS baseline session")
        cli.add_argument("--session", required=True, type=Path)
        cli.add_argument("--time-budget", type=parse_duration, default=None)
        cli.add_argument("--recover-stale-lock", action="store_true")
        parsed = cli.parse_args(values)
        session = parsed.session.expanduser().resolve()
        if mode == "pause":
            print(pause_session(session))
            return {"status": "PAUSE_REQUESTED"}
        if mode in ("run", "verify") and not session.is_dir():
            cli.error(mode + " requires an existing session")
        if mode == "prepare":
            session.mkdir(parents=True, exist_ok=True)
        _PAUSE_SIGNAL = False
        previous = {}
        def request_pause(signum, frame):
            global _PAUSE_SIGNAL
            _PAUSE_SIGNAL = True
        for signum in (signal.SIGINT, signal.SIGTERM):
            previous[signum] = signal.signal(signum, request_pause)
        lifecycle = Lifecycle(session, parsed.time_budget)
        try:
            legacy_args = [str(session), "--repetitions", "5", "--min-time", "0.1s"]
            if mode in ("run", "verify") or (mode == "prepare" and (session / IDENTITY).exists()):
                legacy_args.append("--resume")
            if parsed.recover_stale_lock:
                legacy_args.append("--recover-stale-lock")
            return _main_legacy(legacy_args, root_override=root_override,
                                host_provider=host_provider, git_provider=git_provider,
                                observations_provider=observations_provider, fault_hook=fault_hook,
                                lifecycle_mode=mode, lifecycle=lifecycle)
        finally:
            for signum, handler in previous.items():
                signal.signal(signum, handler)
    return _main_legacy(values, root_override=root_override, host_provider=host_provider,
                        git_provider=git_provider, observations_provider=observations_provider,
                        fault_hook=fault_hook)


if __name__ == "__main__":
    try:
        main()
    except (RunnerError, OSError, subprocess.CalledProcessError, ValueError) as error:
        print(f"baseline runner: {error}", file=sys.stderr)
        sys.exit(2)
