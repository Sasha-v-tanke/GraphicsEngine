#!/usr/bin/env python3
"""ECS baseline runner with durable checkpointing and strict same-host resume."""

import argparse
import fcntl
import hashlib
import itertools
import json
import math
import os
import platform
import re
import shlex
import shutil
import signal
import socket
import stat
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
DARWIN_SESSION_PROTOCOL = "darwin-declared-closure-v1"
_PAUSE_SIGNAL = False


def session_provenance_protocol():
    if platform_name() == "darwin":
        return DARWIN_SESSION_PROTOCOL
    return "disabled"


def require_compatible_darwin_session(output):
    """Reject incompatible sessions without modifying their contents."""
    if platform_name() != "darwin":
        return
    output = Path(output)
    if not output.exists():
        return
    if not output.is_dir():
        raise RunnerError("Darwin session is not a directory")
    identity_path = output / IDENTITY
    if identity_path.is_symlink():
        raise RunnerError("Darwin session identity must not be a symlink")
    if identity_path.exists():
        if not identity_path.is_file():
            raise RunnerError("Darwin session identity is not a regular file")
        identity = read_json(identity_path, "Darwin session identity")
        if (not isinstance(identity, dict)
                or type(identity.get("protocol_version")) is not int
                or identity["protocol_version"] != VERSION
                or identity.get("observer_protocol") != DARWIN_SESSION_PROTOCOL):
            raise RunnerError(
                "incompatible Darwin session provenance; create a new session"
            )
        return
    startup_entries = {LOCK, LOCK + ".guard", LIFECYCLE_STATE, PAUSE_REQUEST}
    for entry in output.iterdir():
        if entry.name not in startup_entries or entry.is_symlink():
            raise RunnerError(
                "uninitialized Darwin session contains incompatible artifacts"
            )
        if not entry.is_file():
            raise RunnerError("invalid Darwin startup artifact: " + entry.name)
    state_path = output / LIFECYCLE_STATE
    if state_path.exists():
        state = read_json(state_path, "Darwin startup lifecycle")
        if (not isinstance(state, dict)
                or state.get("observer_protocol") != DARWIN_SESSION_PROTOCOL):
            raise RunnerError("incompatible Darwin startup lifecycle")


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
            **({"observer_protocol": DARWIN_SESSION_PROTOCOL}
               if platform_name() == "darwin" else {}),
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
    require_compatible_darwin_session(output)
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
                  separate_stderr=False, env=None):
    if platform_name() == "darwin":
        pinned = darwin_child_environment()
        if env is not None and dict(env) != pinned:
            raise RunnerError("child environment differs from pinned Darwin environment")
        env = pinned
    environment = {"env": env} if env is not None else {}
    result = subprocess.run(
        args, cwd=cwd, check=False, text=True, **environment,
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


def darwin_measurement_argv(binary, stage, record_id, benchmark_case,
                            repetition, min_time):
    """Build the single canonical argv representation for a Darwin measurement."""
    binary_path = Path(binary).resolve(strict=True)
    stage_path = Path(stage).resolve()
    if (not binary_path.is_file()
            or stage_path.parent.name != STAGING
            or not re.fullmatch(r"[0-9a-f]{32}\.benchmark", stage_path.name)):
        raise RunnerError("Darwin measurement executable or staging path invalid")

    label, separator, filename = record_id.partition("/")
    if (not separator or label not in {
            "Debug-timing", "Debug-alloc", "Release-timing", "Release-alloc"}):
        raise RunnerError("Darwin measurement record identity invalid")

    if filename == "allocation-probe.json":
        if (not label.endswith("-alloc")
                or benchmark_case != "BM_EcsAllocationProbe"
                or repetition != 0):
            raise RunnerError("Darwin allocation probe identity invalid")
        return [
            str(binary_path),
            "--benchmark_filter=^BM_EcsAllocationProbe$",
            "--benchmark_min_time=0.01s",
            "--benchmark_repetitions=1",
            "--benchmark_out_format=json",
            "--benchmark_out=" + str(stage_path),
        ]

    if (not re.fullmatch(r"[0-9]{3}-[0-9]{2}\.json", filename)
            or not isinstance(benchmark_case, str)
            or not benchmark_case
            or type(repetition) is not int
            or not 0 <= repetition < 5):
        raise RunnerError("Darwin measurement case or repetition invalid")
    try:
        parse_duration(min_time)
    except (argparse.ArgumentTypeError, TypeError) as error:
        raise RunnerError("Darwin measurement min_time invalid") from error

    return [
        str(binary_path),
        "--benchmark_filter=^" + re.escape(benchmark_case) + "$",
        "--benchmark_repetitions=1",
        "--benchmark_min_time=" + min_time,
        "--benchmark_out_format=json",
        "--benchmark_out=" + str(stage_path),
    ]


def begin_darwin_transaction(output, identity_digest, expected, records,
                              record_id, benchmark_case, repetition,
                              build_provenance, args, environment,
                              transaction_id=None, boundary=None):
    """Durably record an ordinary Darwin child launch before spawning it."""
    output = Path(output)
    if (platform_name() != "darwin" or record_id not in expected
            or record_id in records or (output / JOURNAL).exists()):
        raise RunnerError("cannot begin an unexpected or overlapping Darwin measurement")
    if (not isinstance(identity_digest, str)
            or not re.fullmatch(r"[0-9a-f]{64}", identity_digest)):
        raise RunnerError("Darwin transaction identity digest invalid")
    if not isinstance(build_provenance, dict):
        raise RunnerError("Darwin build provenance is invalid")
    binary = build_provenance.get("binary", {})
    executable_sha256 = binary.get("sha256") if isinstance(binary, dict) else None
    executable_path = binary.get("path") if isinstance(binary, dict) else None
    if (not isinstance(executable_sha256, str)
            or not re.fullmatch(r"[0-9a-f]{64}", executable_sha256)
            or not isinstance(executable_path, str)):
        raise RunnerError("Darwin transaction executable identity invalid")
    if (not isinstance(args, (list, tuple)) or not args
            or any(not isinstance(value, str) for value in args)
            or any(value.startswith("--ge-observer-") for value in args)):
        raise RunnerError("Darwin child arguments are invalid or contain observer options")
    env = checked_darwin_environment(environment)
    if env != darwin_child_environment():
        raise RunnerError("Darwin child environment differs from pinned environment")
    if not isinstance(benchmark_case, str) or not benchmark_case:
        raise RunnerError("Darwin benchmark case is invalid")
    if type(repetition) is not int or repetition < 0:
        raise RunnerError("Darwin benchmark repetition is invalid")
    if digest(executable_path) != executable_sha256:
        raise RunnerError("Darwin executable changed before launch intent")
    transaction_id = transaction_id or uuid.uuid4().hex
    if (not isinstance(transaction_id, str)
            or not re.fullmatch(r"[0-9a-f]{32}", transaction_id)):
        raise RunnerError("Darwin transaction ID is invalid")
    label, filename = record_id.split("/", 1)
    staging_path = f"{STAGING}/{transaction_id}.benchmark"
    raw_path = f"{RAW}/{label}/{filename}"
    stage = output / staging_path
    raw = output / raw_path
    validate_darwin_launch_arguments(args, executable_path, stage)
    if (stage.exists() or stage.is_symlink() or raw.exists() or raw.is_symlink()
            or stage.parent.is_symlink() or raw.parent.is_symlink()):
        raise RunnerError("Darwin transaction destination exists or is symlinked")
    transaction = {
        "protocol_version": VERSION,
        "provenance_protocol": DARWIN_SESSION_PROTOCOL,
        "state": "RUNNING",
        "transaction_id": transaction_id,
        "identity_digest": identity_digest,
        "record_id": record_id,
        "staging_path": staging_path,
        "raw_path": raw_path,
        "record_sha256": None,
        "child_pid": 0,
        "return_code": None,
        "benchmark_case": benchmark_case,
        "repetition": repetition,
        "build_snapshot_id": hashlib.sha256(canonical(build_provenance)).hexdigest(),
        "executable_sha256": executable_sha256,
        "argv_sha256": hashlib.sha256(canonical(list(args))).hexdigest(),
        "environment_sha256": hashlib.sha256(canonical(env)).hexdigest(),
    }
    if boundary:
        boundary()
    atomic_write(output / JOURNAL, canonical(transaction))
    return transaction


def validate_darwin_launch_arguments(args, executable_path, stage):
    """Bind the ordinary child executable and output to the pinned intent."""
    executable = Path(executable_path).resolve(strict=True)
    if not Path(args[0]).is_absolute() or Path(args[0]) != executable:
        raise RunnerError("Darwin child argv executable differs from pinned binary")
    outputs = [
        value for value in args[1:]
        if value == "--benchmark_out" or value.startswith("--benchmark_out=")
    ]
    if outputs != ["--benchmark_out=" + str(Path(stage).resolve())]:
        raise RunnerError("Darwin child argv output differs from transaction staging path")
    if "--" in args[1:]:
        raise RunnerError("Darwin child argv contains an unsupported argument separator")


def record_darwin_child_pid(output, transaction, child_pid):
    """Persist the spawned PID before waiting; never erase an uncertain intent."""
    output = Path(output)
    journal_path = output / JOURNAL
    current = read_json(journal_path, "Darwin launch intent")
    if (not isinstance(current, dict) or current != transaction
            or current.get("state") != "RUNNING"
            or current.get("child_pid") != 0
            or type(child_pid) is not int or child_pid <= 0):
        raise RunnerError("Darwin launch intent changed or child PID is invalid")
    updated = dict(current)
    updated["child_pid"] = child_pid
    atomic_write(journal_path, canonical(updated))
    transaction.clear()
    transaction.update(updated)
    return updated


def prepare_darwin_transaction(output, transaction, child_pid, return_code,
                               cases, postflight):
    """Promote a naturally exited, validated child result to durable PREPARED."""
    output = Path(output)
    journal_path = output / JOURNAL
    current = read_json(journal_path, "Darwin launch intent")
    if (not isinstance(current, dict) or current != transaction
            or current.get("state") != "RUNNING"
            or current.get("provenance_protocol") != DARWIN_SESSION_PROTOCOL
            or current.get("child_pid") != child_pid
            or type(child_pid) is not int or child_pid <= 0
            or type(return_code) is not int or return_code != 0):
        raise RunnerError("Darwin child has no valid durable successful launch intent")
    if _process_is_alive(child_pid):
        raise RunnerError("Darwin benchmark child may still be running")
    if not callable(postflight):
        raise RunnerError("Darwin postflight identity verification is required")
    stage = output / current["staging_path"]
    raw = output / current["raw_path"]
    if (stage.is_symlink() or not stage.is_file() or raw.exists()
            or raw.is_symlink() or stage.parent.is_symlink()):
        raise RunnerError("Darwin benchmark result staging is missing or ambiguous")
    if not stage.resolve().is_relative_to(output.resolve()):
        raise RunnerError("Darwin benchmark staging escapes the session")
    if stage.stat().st_size > 64 * 1024 * 1024:
        raise RunnerError("Darwin benchmark result exceeds the size limit")
    initial_hash = digest(stage)
    result = read_json(stage, "Darwin benchmark result")
    validate_record_for_id(current["record_id"], result, cases)
    if digest(stage) != initial_hash:
        raise RunnerError("Darwin benchmark result changed during validation")
    postflight()
    if (stage.is_symlink() or not stage.is_file() or stage.parent.is_symlink()
            or raw.exists() or raw.is_symlink()):
        raise RunnerError("Darwin benchmark result staging changed during postflight")
    if digest(stage) != initial_hash:
        raise RunnerError("Darwin benchmark result changed during postflight")
    with stage.open("rb") as stream:
        os.fsync(stream.fileno())
    fsync_dir(stage.parent)
    if digest(stage) != initial_hash:
        raise RunnerError("Darwin benchmark result changed before durable prepare")
    if read_json(journal_path, "Darwin launch intent") != current:
        raise RunnerError("Darwin launch intent changed before durable prepare")
    prepared = dict(current)
    prepared["state"] = "PREPARED"
    prepared["return_code"] = 0
    prepared["record_sha256"] = initial_hash
    atomic_write(journal_path, canonical(prepared))
    transaction.clear()
    transaction.update(prepared)
    return result


def run_darwin_child(args, output, transaction, binary, build_provenance,
                     environment, cases, preflight, postflight):
    """Run one ordinary child under a durable, non-replayable launch intent."""
    if platform_name() != "darwin":
        raise RunnerError("Darwin child protocol requested on another platform")
    output = Path(output)
    binary = Path(binary).resolve(strict=True)
    env = checked_darwin_environment(environment)
    if env != darwin_child_environment():
        raise RunnerError("Darwin child environment differs from pinned environment")
    if not callable(preflight) or not callable(postflight):
        raise RunnerError("Darwin preflight and postflight verification are mandatory")
    if (not isinstance(args, (list, tuple)) or not args
            or any(not isinstance(value, str) for value in args)
            or any(value.startswith("--ge-observer-") for value in args)):
        raise RunnerError("Darwin child arguments contain invalid observer options")
    if (hashlib.sha256(canonical(list(args))).hexdigest()
            != transaction.get("argv_sha256")
            or hashlib.sha256(canonical(env)).hexdigest()
            != transaction.get("environment_sha256")
            or digest(binary) != transaction.get("executable_sha256")
            or str(binary) != build_provenance.get("binary", {}).get("path")):
        raise RunnerError("Darwin child launch inputs differ from durable intent")
    if (hashlib.sha256(canonical(build_provenance)).hexdigest()
            != transaction.get("build_snapshot_id")):
        raise RunnerError("Darwin build snapshot changed before launch")
    stage = output / transaction["staging_path"]
    validate_darwin_launch_arguments(args, binary, stage)
    if stage.exists() or stage.is_symlink() or stage.parent.is_symlink():
        raise RunnerError("Darwin result staging already exists")
    preflight()
    if (read_json(output / JOURNAL, "Darwin launch intent") != transaction
            or transaction.get("state") != "RUNNING"
            or transaction.get("provenance_protocol") != DARWIN_SESSION_PROTOCOL
            or transaction.get("child_pid") != 0
            or transaction.get("return_code") is not None
            or transaction.get("record_sha256") is not None):
        raise RunnerError("Darwin child launch intent is not a fresh RUNNING transaction")
    if digest(binary) != transaction["executable_sha256"]:
        raise RunnerError("Darwin executable changed during preflight")
    try:
        child = subprocess.Popen(
            list(args), env=env, start_new_session=True,
        )
    except OSError as error:
        # Retain RUNNING/pid=0: no uncertain intent is silently replayed.
        raise RunnerError("cannot launch Darwin benchmark child: " + str(error)) from error
    try:
        record_darwin_child_pid(output, transaction, child.pid)
    except BaseException:
        # The durable journal remains pid=0. Wait for this known child, but
        # never promote its result or remove the uncertain intent.
        child.wait()
        raise
    return_code = child.wait()
    if return_code != 0:
        raise RunnerError("Darwin benchmark child failed: " + str(return_code))
    return prepare_darwin_transaction(
        output, transaction, child.pid, return_code, cases, postflight,
    )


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
            match = re.fullmatch(r"(\d{3})-(\d{2})\.json", record_id[len(prefix):])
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


def darwin_os_identity():
    product = command(["sw_vers", "-productVersion"]).strip()
    build = command(["sw_vers", "-buildVersion"]).strip()
    if not re.fullmatch(r"[0-9]+(?:\.[0-9]+){1,2}", product):
        raise RunnerError("invalid macOS ProductVersion")
    if not re.fullmatch(r"[0-9]+[A-Z][0-9]+[a-z]?", build):
        raise RunnerError("invalid macOS BuildVersion")
    return {"product_version": product, "build_version": build}


def checked_darwin_environment(environment=None):
    result = dict(os.environ if environment is None else environment)
    overrides = sorted(key for key in result if key.startswith("DYLD_"))
    if overrides:
        raise RunnerError("unsupported DYLD overrides: " + ", ".join(overrides))
    # Preserve explicitly supported build inputs and OS/tool configuration.
    # HOME and PATH retain tool discovery semantics; temporary directory
    # and locale settings are experiment inputs, not login-session inputs.
    # Do not inherit SSH, authentication, shell counters or agent variables.
    allowed = set(ENV_KEYS) | {
        "PATH", "HOME", "USER", "LOGNAME",
        "LANG", "LC_ALL", "LC_CTYPE", "LC_COLLATE",
        "LC_MESSAGES", "LC_MONETARY", "LC_NUMERIC", "LC_TIME",
        "TMPDIR", "TMP", "TEMP",
        "DEVELOPER_DIR", "SDKROOT", "MACOSX_DEPLOYMENT_TARGET",
    }
    return {key: result[key] for key in sorted(allowed) if key in result}


_DARWIN_CHILD_ENV = None


def darwin_child_environment():
    global _DARWIN_CHILD_ENV
    if platform_name() != "darwin":
        return None
    current = checked_darwin_environment()
    if _DARWIN_CHILD_ENV is None:
        _DARWIN_CHILD_ENV = current
    elif current != _DARWIN_CHILD_ENV:
        raise RunnerError("Darwin child environment changed after preflight")
    return dict(_DARWIN_CHILD_ENV)


def darwin_environment_identity():
    """Return only the digest of the exact effective child environment."""
    if platform_name() != "darwin":
        return {}
    return {
        "darwin_child_environment_sha256": hashlib.sha256(
            canonical(darwin_child_environment())
        ).hexdigest(),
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
        if (cpu["physical_cpu_count"] <= 0
                or cpu["logical_cpu_count"] < cpu["physical_cpu_count"]
                or ram["bytes"] <= 0):
            raise RunnerError("invalid macOS CPU topology or RAM")
        os_identity = darwin_os_identity()
        darwin_child_environment()
        power_text = command(["pmset", "-g", "custom"])
        if not power_text.strip():
            raise RunnerError("macOS power policy unavailable")
        power = {"pmset_custom": power_text.strip()}
    else:
        raise RunnerError("only Linux and macOS are supported")
    if hasattr(os, "sched_getaffinity"):
        affinity = sorted(os.sched_getaffinity(0))
    elif platform_name() == "darwin":
        affinity = None
    else:
        raise RunnerError("process CPU affinity cannot be established")
    result = {"host": socket.gethostname(), "host_id": host_id(), "cpu": cpu, "ram": ram,
            "cpu_affinity": affinity, "power_policy": power, "os": platform.platform(),
            "kernel": platform.release(), "architecture": platform.machine(), "python": sys.version}
    if platform_name() == "darwin":
        result["cpu_affinity"] = None
        result["os_identity"] = os_identity
    return result


def darwin_power_state():
    """Read the current macOS power source and effective pmset mode."""
    if platform_name() != "darwin":
        raise RunnerError("Darwin power observation requires macOS")

    source_output = command(["pmset", "-g", "batt"])
    settings_output = command(["pmset", "-g", "live"])
    sources = re.findall(r"(?m)^Now drawing from '([^']+)'[ \t]*$", source_output)
    if len(sources) != 1 or sources[0] not in {
            "AC Power", "Battery Power", "UPS Power"}:
        raise RunnerError("macOS current power source is unavailable or ambiguous")

    sections = settings_output.split("Currently in use:")
    if len(sections) != 2 or not sections[1].strip():
        raise RunnerError("macOS effective power settings are unavailable or ambiguous")
    active = sections[1]
    allowed = {
        "powermode": {"0", "1", "2"},
        "lowpowermode": {"0", "1"},
        "highpowermode": {"0", "1"},
    }
    mode = {}
    for key, values_allowed in allowed.items():
        values = re.findall(rf"(?m)^[ \t]*{key}[ \t]+([^\s]+)[ \t]*$", active)
        if len(values) > 1:
            raise RunnerError("macOS effective power mode field is ambiguous: " + key)
        if values:
            if values[0] not in values_allowed:
                raise RunnerError("macOS effective power mode field is unsupported: " + key)
            mode[key] = values[0]
    # Hardware/macOS variants expose different mode keys. Accept only an
    # explicitly reported supported key; never infer or default a missing one.
    if not mode:
        raise RunnerError("macOS effective power mode is unavailable or unsupported")
    return {"source": sources[0], "effective_mode": mode}


def verify_darwin_power_state(output):
    """Verify the pinned observation's integrity and current power condition."""
    if platform_name() != "darwin":
        raise RunnerError("Darwin power verification requires macOS")
    output = Path(output)
    observations_path = output / "host-observations.json"
    identity_path = output / IDENTITY
    if (observations_path.is_symlink() or not observations_path.is_file()
            or identity_path.is_symlink() or not identity_path.is_file()):
        raise RunnerError("Darwin pinned power observation or identity is missing/unsafe")
    observations = read_json(observations_path, "Darwin host observations")
    identity = read_json(identity_path, "identity")
    pinned = observations.get("darwin_power_state") if isinstance(observations, dict) else None
    expected_digest = identity.get("power_observation_sha256") if isinstance(identity, dict) else None
    if (not isinstance(pinned, dict)
            or set(pinned) != {"source", "effective_mode"}
            or pinned.get("source") not in {"AC Power", "Battery Power", "UPS Power"}
            or not isinstance(pinned.get("effective_mode"), dict)
            or not pinned["effective_mode"]
            or not isinstance(expected_digest, str)
            or not re.fullmatch(r"[0-9a-f]{64}", expected_digest)):
        raise RunnerError("Darwin pinned power observation schema is invalid")
    actual_digest = hashlib.sha256(canonical(pinned)).hexdigest()
    if actual_digest != expected_digest:
        raise RunnerError("Darwin pinned power observation integrity mismatch")
    if darwin_power_state() != pinned:
        raise RunnerError("Darwin power condition changed since the session baseline")
    return pinned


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
        env = darwin_child_environment()
        environment = {"env": env} if env is not None else {}
        result = subprocess.run(
            [str(archiver), "-p", str(archive), member],
            cwd=build, capture_output=True, check=True, start_new_session=True,
            **environment,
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


def declared_darwin_dependencies(binary, *, architecture=None, environment=None):
    """Inspect declared dependencies, not actual runtime image mappings."""
    architecture = architecture or platform.machine()
    if architecture not in ("arm64", "x86_64"):
        raise RunnerError("unsupported Darwin architecture")
    if platform_name() != "darwin":
        raise RunnerError("Darwin dependency inspection requires macOS")
    env = darwin_child_environment()
    if environment is not None and checked_darwin_environment(environment) != env:
        raise RunnerError("dependency environment differs from pinned Darwin environment")
    os_identity = darwin_os_identity()
    try:
        executable = Path(binary).resolve(strict=True)
    except OSError as error:
        raise RunnerError("Darwin executable cannot be resolved") from error
    executable_dir = executable.parent
    images = {}
    edges = []
    visited = set()

    def inspect(path):
        key = str(path)
        if key in images:
            return images[key]
        if not path.is_file():
            raise RunnerError("Mach-O dependency is not a regular file: " + key)
        before = digest(path)
        run_isolated(
            ["lipo", "-verify_arch", architecture, key],
            env=env, check=True, capture_output=True,
        )
        result = run_isolated(
            ["otool", "-arch", architecture, "-l", key],
            env=env, check=True, capture_output=True,
        )
        metadata = result.stdout
        indices = re.findall(r"(?m)^Load command (\d+)\s*$", metadata)
        commands = re.split(r"(?m)^Load command \d+\s*$", metadata)[1:]
        if not commands or indices != [str(i) for i in range(len(commands))]:
            raise RunnerError("missing Mach-O load commands: " + key)
        dependencies = []
        rpaths = []
        supported = {
            "LC_LOAD_DYLIB", "LC_LOAD_WEAK_DYLIB",
            "LC_REEXPORT_DYLIB", "LC_LOAD_UPWARD_DYLIB",
        }
        for block in commands:
            names = re.findall(r"(?m)^\s*cmd\s+(\S+)\s*$", block)
            if len(names) != 1:
                raise RunnerError("malformed Mach-O command: " + key)
            kind = names[0]
            if kind in supported or kind == "LC_RPATH":
                field = "path" if kind == "LC_RPATH" else "name"
                values = re.findall(
                    rf"(?m)^\s*{field}\s+(.+?)\s+\(offset \d+\)\s*$",
                    block,
                )
                if len(values) != 1:
                    raise RunnerError("malformed Mach-O dependency: " + key)
                if not values[0] or "\x00" in values[0]:
                    raise RunnerError("invalid Mach-O dependency path: " + key)
                if kind == "LC_RPATH":
                    rpaths.append(values[0])
                else:
                    dependencies.append((kind, values[0]))
            elif kind in ("LC_LAZY_LOAD_DYLIB", "LC_DYLD_ENVIRONMENT"):
                raise RunnerError("unsupported Mach-O command: " + kind)
        package = None if path == executable else package_provenance(path)
        if path != executable and not package:
            raise RunnerError("external dependency package provenance unavailable: " + key)
        if digest(path) != before:
            raise RunnerError("Mach-O changed during inspection: " + key)
        record = {
            "path": key, "sha256": before, "architecture": architecture,
            "package": package, "dependencies": dependencies, "rpaths": rpaths,
        }
        images[key] = record
        return record

    def expand(value, loader):
        for token, base in (("@loader_path/", loader.parent),
                            ("@executable_path/", executable_dir)):
            if value.startswith(token):
                suffix = value[len(token):]
                if not suffix or suffix.startswith("/") or "@" in suffix:
                    raise RunnerError("invalid Mach-O relative path: " + value)
                return base / suffix
        if value.startswith("/"):
            return Path(value)
        raise RunnerError("unsupported Mach-O path: " + value)

    def system_name(value):
        # A declared absolute OS install name, not a physical mapping claim.
        return (
            value.startswith(("/usr/lib/", "/System/Library/"))
            and Path(value).as_posix() == value
            and ".." not in Path(value).parts
            and "." not in value.split("/")
            and "@" not in value
        )

    def resolve(name, loader, chain):
        if system_name(name):
            return "system", name, None
        if name.startswith("@rpath/"):
            suffix = name[len("@rpath/"):]
            if (not suffix or suffix.startswith("/") or "@" in suffix
                    or ".." in Path(suffix).parts):
                raise RunnerError("invalid @rpath dependency: " + name)
            candidates = [base / suffix for base in chain]
        else:
            candidates = [expand(name, loader)]
        found = {}
        for candidate in candidates:
            value = str(candidate)
            if system_name(value):
                raise RunnerError("derived dependency aliases system namespace: " + name)
            if candidate.is_file():
                path = candidate.resolve(strict=True)
                if system_name(str(path)):
                    raise RunnerError("external dependency aliases system path")
                found[("external", str(path))] = path
        if len(found) != 1:
            raise RunnerError("missing or ambiguous Darwin dependency: " + name)
        (kind, identity), path = next(iter(found.items()))
        return kind, identity, path

    def visit(path, inherited):
        record = inspect(path)
        local = [expand(value, path).resolve(strict=False)
                 for value in record["rpaths"]]
        chain = tuple(dict.fromkeys(local + list(inherited)))
        context = (str(path), chain)
        if context in visited:
            return
        if len(visited) >= 4096:
            raise RunnerError("Darwin dependency context limit exceeded")
        visited.add(context)
        for kind, name in record["dependencies"]:
            target_kind, identity, target = resolve(name, path, chain)
            edges.append({
                "loader": str(path), "runpaths": [str(item) for item in chain],
                "command": kind, "install_name": name,
                "kind": target_kind, "identity": identity,
            })
            if target is not None:
                visit(target, chain)

    try:
        visit(executable, ())
        for key, record in images.items():
            if digest(Path(key)) != record["sha256"]:
                raise RunnerError("Mach-O changed during closure inspection: " + key)
        darwin_child_environment()
    except (OSError, subprocess.CalledProcessError, RecursionError) as error:
        raise RunnerError("Darwin dependency inspection failed") from error
    return {
        "kind": "declared-darwin-closure-v1",
        "os": os_identity,
        "images": [images[key] for key in sorted(images)],
        "edges": sorted(edges, key=canonical),
    }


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
        declared_closure = declared_darwin_dependencies(binary)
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
        result["runtime_provenance"] = (
            "declared-link-closure; system libraries identified by exact OS build; "
            "no claim of runtime mapped images or dlopen coverage"
        )
        result["declared_darwin_closure"] = declared_closure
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
    ids, txids = [], []
    for entry in entries:
        if not isinstance(entry, dict) or set(entry) != base_fields:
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
    legacy_sidecar_fields = {
        "provenance_staging_path", "provenance_raw_path", "provenance_sha256",
    }
    if legacy_sidecar_fields.intersection(journal):
        raise RunnerError("legacy observer sidecar journal is incompatible")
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

    old = records.get(record_id)
    if old:
        expected_entry = {
            "record_id": record_id, "transaction_id": journal["transaction_id"],
            "sha256": journal["record_sha256"], "path": journal["raw_path"],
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


def validate_fresh_darwin_lock(output, identity_digest, lock):
    """Require the caller's actual, current OutputLock ownership."""
    output = Path(output).resolve()
    if (not isinstance(lock, OutputLock)
            or not getattr(lock, "owned", False)
            or getattr(lock, "guard_fd", None) is None
            or getattr(lock, "digest", None) != identity_digest
            or getattr(lock, "_darwin_recovery_validated", False) is not True):
        raise RunnerError(
            "fresh Darwin commit requires an owned lock after full recovery"
        )
    try:
        if (Path(lock.output).resolve() != output
                or Path(lock.path) != output / LOCK
                or Path(lock.guard_path) != output / (LOCK + ".guard")
                or lock.path.is_symlink() or lock.guard_path.is_symlink()):
            raise RunnerError("fresh Darwin output lock paths are invalid")
        fd_stat = os.fstat(lock.guard_fd)
        path_stat = os.stat(lock.guard_path, follow_symlinks=False)
        if (fd_stat.st_dev != path_stat.st_dev
                or fd_stat.st_ino != path_stat.st_ino):
            raise RunnerError("fresh Darwin output lock descriptor changed")
        current = read_json(lock.path, "owned output lock")
    except (OSError, AttributeError, TypeError) as error:
        raise RunnerError("fresh Darwin output lock is unavailable") from error
    if (not isinstance(current, dict)
            or current.get("token") != lock.token
            or current.get("pid") != os.getpid()
            or current.get("identity_digest") != identity_digest
            or current.get("host_id") != host_id()
            or current.get("process_start") != process_start(os.getpid())):
        raise RunnerError("fresh Darwin output lock ownership changed")


def commit_fresh_darwin_transaction(output, identity_digest, expected,
                                    cases, transaction, records, lock,
                                    fault=None):
    """Commit one new PREPARED transaction under an already-held session lock."""
    if not isinstance(transaction, dict) or not isinstance(records, dict):
        raise RunnerError("fresh Darwin transaction or records are invalid")
    return recover_darwin_session(
        output, identity_digest, expected, fault, cases,
        True, False, False,
        _fresh_transaction=transaction,
        _fresh_records=records,
        _output_lock=lock,
    )


def recover_darwin_session(output, identity_digest, expected, fault, cases,
                           apply, allow_completed, reject_pending,
                           _fresh_transaction=None, _fresh_records=None,
                           _output_lock=None):
    """Validate the declared-closure session before any recovery mutation."""
    output = Path(output)
    fresh_commit = _fresh_transaction is not None
    if fresh_commit != (_fresh_records is not None) or fresh_commit != (_output_lock is not None):
        raise RunnerError("fresh Darwin commit arguments must be supplied together")
    if fresh_commit:
        if not apply:
            raise RunnerError("fresh Darwin commit cannot use read-only recovery")
        validate_fresh_darwin_lock(output, identity_digest, _output_lock)
    require_compatible_darwin_session(output)
    if cases is None:
        raise RunnerError("Darwin recovery requires the canonical benchmark cases")
    identity_path = output / IDENTITY
    manifest_path = output / MANIFEST
    journal_path = output / JOURNAL
    staging = output / STAGING
    raw_root = output / RAW
    for path in (identity_path, manifest_path):
        if path.is_symlink() or not path.is_file():
            raise RunnerError("Darwin identity or manifest missing or symlinked")
    for path in (staging, raw_root):
        if path.is_symlink() or not path.is_dir():
            raise RunnerError("Darwin transaction directory missing or symlinked")
    identity = read_json(identity_path, "Darwin identity")
    if (not isinstance(identity, dict)
            or type(identity.get("protocol_version")) is not int
            or identity["protocol_version"] != VERSION
            or identity.get("observer_protocol") != DARWIN_SESSION_PROTOCOL
            or not isinstance(identity.get("builds"), dict)):
        raise RunnerError("Darwin recovery identity schema invalid")
    base = {key: value for key, value in identity.items() if key != "builds"}
    if hashlib.sha256(canonical(base)).hexdigest() != identity_digest:
        raise RunnerError("Darwin recovery identity digest mismatch")
    environment_sha256 = identity.get("darwin_child_environment_sha256")
    if (not isinstance(environment_sha256, str)
            or not re.fullmatch(r"[0-9a-f]{64}", environment_sha256)
            or environment_sha256 != darwin_environment_identity().get(
                "darwin_child_environment_sha256")):
        raise RunnerError("Darwin recovery pinned environment mismatch")
    builds = identity["builds"]
    labels = {"Debug-timing", "Debug-alloc", "Release-timing", "Release-alloc"}
    if not set(builds) <= labels:
        raise RunnerError("Darwin recovery build labels invalid")
    document = read_json(manifest_path, "Darwin manifest")
    records = validate_manifest(document, identity_digest, expected)
    if document["complete"] != (set(records) == expected):
        raise RunnerError("manifest completion flag inconsistent")
    if fresh_commit:
        if document["complete"] or records != _fresh_records:
            raise RunnerError("fresh Darwin caller records differ from the durable manifest")
        records = dict(records)

    def pinned_build(record_id):
        build = builds.get(record_id.split("/", 1)[0])
        binary = build.get("binary") if isinstance(build, dict) else None
        sha256 = binary.get("sha256") if isinstance(binary, dict) else None
        if (not isinstance(sha256, str)
                or not re.fullmatch(r"[0-9a-f]{64}", sha256)):
            raise RunnerError("Darwin recovery record has no pinned build identity")
        return build, sha256

    def validate_payload(path, sha256, record_id):
        if (path.is_symlink() or path.parent.is_symlink()
                or not path.is_file()
                or not path.resolve().is_relative_to(output.resolve())):
            raise RunnerError("Darwin recovery payload missing or unsafe")
        validate_raw(path, sha256)
        validate_record_for_id(record_id, read_json(path, "Darwin recovery payload"), cases)
        if digest(path) != sha256:
            raise RunnerError("Darwin recovery payload changed during validation")

    known_raw = set()
    for record_id, entry in records.items():
        if set(entry) != {"record_id", "transaction_id", "sha256", "path"}:
            raise RunnerError("legacy child provenance is incompatible with Darwin recovery")
        pinned_build(record_id)
        if not fresh_commit:
            validate_payload(output / entry["path"], entry["sha256"], record_id)
        known_raw.add(entry["path"])

    journal = None
    pending_stage = None
    if journal_path.is_symlink():
        raise RunnerError("Darwin transaction journal is symlinked")
    if journal_path.exists():
        if reject_pending:
            raise RunnerError("read-only verification refuses a pending Darwin transaction")
        if not journal_path.is_file():
            raise RunnerError("Darwin transaction journal is not a regular file")
        journal = read_json(journal_path, "Darwin transaction journal")
        if fresh_commit and journal != _fresh_transaction:
            raise RunnerError("fresh Darwin in-memory transaction differs from durable journal")
        fields = {
            "protocol_version", "provenance_protocol", "state",
            "transaction_id", "identity_digest", "record_id",
            "staging_path", "raw_path", "record_sha256", "child_pid",
            "return_code", "benchmark_case", "repetition",
            "build_snapshot_id", "executable_sha256", "argv_sha256",
            "environment_sha256",
        }
        if not isinstance(journal, dict) or set(journal) != fields:
            raise RunnerError("Darwin transaction journal schema invalid")
        if journal["state"] == "RUNNING":
            raise RunnerError("Darwin RUNNING intent is uncertain; refusing recovery or replay")
        txid, record_id = journal["transaction_id"], journal["record_id"]
        if (journal["state"] != "PREPARED"
                or type(journal["protocol_version"]) is not int
                or journal["protocol_version"] != VERSION
                or journal["provenance_protocol"] != DARWIN_SESSION_PROTOCOL
                or journal["identity_digest"] != identity_digest
                or not isinstance(txid, str)
                or not re.fullmatch(r"[0-9a-f]{32}", txid)
                or not isinstance(record_id, str) or record_id not in expected
                or type(journal["return_code"]) is not int
                or journal["return_code"] != 0
                or type(journal["child_pid"]) is not int
                or journal["child_pid"] <= 0):
            raise RunnerError("Darwin PREPARED transaction identity/state invalid")
        for field in ("record_sha256", "argv_sha256", "environment_sha256",
                      "build_snapshot_id", "executable_sha256"):
            if (not isinstance(journal[field], str)
                    or not re.fullmatch(r"[0-9a-f]{64}", journal[field])):
                raise RunnerError("Darwin PREPARED transaction hash invalid: " + field)
        if (journal["staging_path"] != f"{STAGING}/{txid}.benchmark"
                or journal["raw_path"] != f"{RAW}/{record_id}"):
            raise RunnerError("Darwin PREPARED transaction path invalid")
        benchmark_case, repetition = observed_record_case(record_id, cases)
        build, executable_sha256 = pinned_build(record_id)
        if (journal["benchmark_case"] != benchmark_case
                or type(journal["repetition"]) is not int
                or journal["repetition"] != repetition
                or journal["build_snapshot_id"] != hashlib.sha256(canonical(build)).hexdigest()
                or journal["executable_sha256"] != executable_sha256
                or journal["environment_sha256"] != environment_sha256):
            raise RunnerError("Darwin PREPARED transaction differs from pinned identity")
        expected_argv = darwin_measurement_argv(
            build["binary"]["path"],
            output / journal["staging_path"],
            record_id,
            benchmark_case,
            repetition,
            base.get("min_time"),
        )
        if hashlib.sha256(canonical(expected_argv)).hexdigest() != journal["argv_sha256"]:
            raise RunnerError("Darwin PREPARED argv differs from canonical measurement")
        if _process_is_alive(journal["child_pid"]):
            raise RunnerError("Darwin PREPARED child may still be alive")
        stage = output / journal["staging_path"]
        raw = output / journal["raw_path"]
        if (stage.is_symlink() or raw.is_symlink()
                or stage.parent.is_symlink() or raw.parent.is_symlink()
                or stage.exists() == raw.exists()):
            raise RunnerError("Darwin PREPARED artifacts missing or ambiguous")
        validate_payload(raw if raw.exists() else stage, journal["record_sha256"], record_id)
        entry = {
            "record_id": record_id, "transaction_id": txid,
            "sha256": journal["record_sha256"], "path": journal["raw_path"],
        }
        if any(item["transaction_id"] == txid and key != record_id
               for key, item in records.items()):
            raise RunnerError("Darwin PREPARED duplicate transaction ID")
        if record_id in records and (records[record_id] != entry or not raw.is_file()):
            raise RunnerError("Darwin PREPARED conflicts with committed manifest record")
        if fresh_commit and (
                record_id in records or raw.exists() or not stage.is_file()
                or not stage.resolve().is_relative_to(output.resolve())):
            raise RunnerError("fresh Darwin PREPARED transaction is not an uncommitted staging result")
        if raw.exists():
            known_raw.add(journal["raw_path"])
        else:
            pending_stage = journal["staging_path"]

    if fresh_commit:
        if journal is None or pending_stage is None:
            raise RunnerError("fresh Darwin commit requires exactly one staged PREPARED transaction")
    else:
        for path in raw_root.rglob("*"):
            relative = path.relative_to(output).as_posix()
            if path.is_symlink():
                raise RunnerError("Darwin recovery contains symlinked raw artifact")
            if path.is_dir():
                if path.parent != raw_root or path.name not in labels:
                    raise RunnerError("Darwin recovery contains unexpected raw directory")
            elif not path.is_file() or relative not in known_raw:
                raise RunnerError("Darwin recovery contains orphan raw artifact")
    for path in staging.iterdir():
        if (path.is_symlink() or not path.is_file()
                or path.relative_to(output).as_posix() != pending_stage):
            raise RunnerError("Darwin recovery contains orphan staging artifact")
    if journal is not None and apply:
        commit_transaction(output, journal, records, expected, fault)
    elif journal is None and document["complete"] and not allow_completed:
        raise RunnerError("completed experiment cannot be resumed or extended")
    return records


def recover(output, identity_digest, expected, fault=None, cases=None, apply=True,
            allow_completed=False, reject_pending=False, require_provenance=False):
    if platform_name() == "darwin":
        return recover_darwin_session(
            output, identity_digest, expected, fault, cases, apply,
            allow_completed, reject_pending,
        )
    if require_provenance:
        raise RunnerError("Darwin provenance recovery requested on a non-Darwin platform")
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
            raise RunnerError(
                "legacy observed-child journal is incompatible; refusing recovery"
            )
        else:
            fields = {"protocol_version", "transaction_id", "identity_digest", "record_id",
                      "staging_path", "raw_path", "record_sha256"}
            if not isinstance(journal, dict) or set(journal) != fields:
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
    pending_raw = journal["raw_path"] if journal_was_present else None
    pending_stage = journal["staging_path"] if journal_was_present else None
    if any(path.is_symlink() for path in raw_root.iterdir()):
        raise RunnerError("symlinked raw configuration directory")
    for path in raw_root.rglob("*"):
        relative = path.relative_to(output).as_posix()
        if path.is_file() and relative not in known and not (
                not apply and relative == pending_raw):
            raise RunnerError(f"orphan raw file: {path}")
    for path in staging.iterdir():
        relative = path.relative_to(output).as_posix()
        if not (not apply and journal_was_present
                and relative == pending_stage):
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
    if platform_name() == "darwin":
        raise RunnerError(
            "Darwin measurement requires durable PREPARED transaction recovery"
        )
    if provenance is not None:
        raise RunnerError("legacy child provenance is incompatible")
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
        self._darwin_recovery_validated = False

    def acquire(self):
        self._darwin_recovery_validated = False
        require_compatible_darwin_session(self.output)
        guard_flags = os.O_CREAT | os.O_RDWR | getattr(os, "O_NOFOLLOW", 0)
        self.guard_fd = os.open(self.guard_path, guard_flags, 0o600)
        try:
            fcntl.flock(self.guard_fd, fcntl.LOCK_EX | fcntl.LOCK_NB)
        except BlockingIOError as error:
            os.close(self.guard_fd)
            self.guard_fd = None
            raise RunnerError("output directory already has an active owner") from error
        try:
            require_compatible_darwin_session(self.output)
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
        self._darwin_recovery_validated = False
        current = read_json(self.path, "owned lock")
        if current.get("token") != self.token or current.get("pid") != os.getpid():
            raise RunnerError("lock ownership changed before identity update")
        current["identity_digest"] = identity_digest
        atomic_write(self.path, canonical(current))
        self.digest = identity_digest


    def release(self):
        self._darwin_recovery_validated = False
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
        require_compatible_darwin_session(self.output)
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
        try:
            require_compatible_darwin_session(self.output)
        except BaseException:
            self.release()
            raise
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


def verify_live_darwin_build(root, output, label, base, identity_digest,
                             provenance, *, host_provider=None, git_provider=None):
    """Revalidate pinned identity and the current build without changing evidence."""
    if platform_name() != "darwin":
        raise RunnerError("Darwin live verification requires Darwin")

    root = Path(root)
    output = Path(output)
    if label not in {
            "Debug-timing", "Debug-alloc", "Release-timing", "Release-alloc"}:
        raise RunnerError("invalid Darwin build configuration")

    if hashlib.sha256(canonical(base)).hexdigest() != identity_digest:
        raise RunnerError("Darwin pinned base identity digest changed")
    if base.get("observer_protocol") != DARWIN_SESSION_PROTOCOL:
        raise RunnerError("incompatible Darwin live verification protocol")

    identity_path = output / IDENTITY
    if identity_path.is_symlink() or not identity_path.is_file():
        raise RunnerError("Darwin pinned identity file missing or unsafe")
    saved = read_json(identity_path, "Darwin pinned identity")
    if (not isinstance(saved, dict)
            or set(saved) != set(base) | {"builds"}
            or {key: value for key, value in saved.items() if key != "builds"} != base
            or not isinstance(saved.get("builds"), dict)
            or saved["builds"].get(label) != provenance):
        raise RunnerError("Darwin pinned identity or build provenance changed")

    current = {
        "machine": host_provider() if host_provider else host_state(),
        "git": git_provider(root) if git_provider else git_state(root),
        "cmake_version": command(["cmake", "--version"]),
        "python_version": sys.version,
        "environment": {key: os.environ.get(key) for key in ENV_KEYS},
        "darwin_child_environment_sha256": darwin_environment_identity()["darwin_child_environment_sha256"],
        "runner_path": str(Path(__file__).resolve()),
        "runner_sha256": digest(__file__),
    }
    for field, value in current.items():
        if field not in base or base[field] != value:
            raise RunnerError("Darwin live base identity changed: " + field)

    directory = output / label
    build = directory / "build"
    config, instrumentation = label.split("-", 1)
    configure = ["cmake", "--preset", "benchmark", "-B", str(build),
                 "-DCMAKE_BUILD_TYPE=" + config]
    if instrumentation == "alloc":
        configure.append("-DCMAKE_CXX_FLAGS=-DGE_WORKLOAD_COUNT_NEW")
    build_args = ["cmake", "--build", str(build), "--target",
                  "GraphicsEngineBenchmarks", "--verbose"]

    cache = build / "CMakeCache.txt"
    compile_db = build / "compile_commands.json"
    build_log = directory / "build.log"
    runtime_log = directory / "runtime-inspection.txt"
    for path in (cache, compile_db, build_log, runtime_log):
        if path.is_symlink() or not path.is_file():
            raise RunnerError("Darwin immutable build evidence missing or unsafe: " + str(path))

    binaries = [path for path in build.rglob("GraphicsEngineBenchmarks")
                if path.is_file() and os.access(path, os.X_OK)]
    if len(binaries) != 1:
        raise RunnerError("expected exactly one executable benchmark binary")
    binary = binaries[0]
    listing = [str(binary), "--benchmark_list_tests=true",
               "--benchmark_filter=^BM_EcsWorkload"]
    current_build = {
        "configure": configure,
        "build": build_args,
        "listing": listing,
        "cmake_cache_sha256": digest(cache),
        "compile_commands_sha256": digest(compile_db),
        "compiler": compiler_state(cache.read_text()),
        "binary": {"path": str(binary.resolve()), "sha256": digest(binary)},
        "build_log_sha256": digest(build_log),
    }
    for field, value in current_build.items():
        if provenance.get(field) != value:
            raise RunnerError("Darwin live build evidence changed: " + field)

    preserve_build_snapshot(cache, directory / "CMakeCache.txt", committed=True)
    preserve_build_snapshot(compile_db, directory / "compile_commands.json", committed=True)
    dependencies = dependency_state(build, binary)
    runtime_raw = dependencies.pop("runtime_inspection")
    if runtime_log.read_bytes() != runtime_raw.encode():
        raise RunnerError("Darwin runtime inspection evidence changed")
    current_build["dependencies"] = dependencies
    if current_build != provenance:
        raise RunnerError("Darwin live build dependency provenance changed")

    if (darwin_environment_identity()["darwin_child_environment_sha256"]
            != base["darwin_child_environment_sha256"]):
        raise RunnerError("Darwin environment changed during live verification")
    if digest(binary) != provenance["binary"]["sha256"]:
        raise RunnerError("Darwin executable changed during live verification")
    if read_json(identity_path, "Darwin pinned identity") != saved:
        raise RunnerError("Darwin pinned identity changed during live verification")


def run_build(root, output, config, alloc, cases, repetitions, min_time, base,
              identity_digest, records, expected, phase="execute", resume=False,
              fault_hook=None, boundary=None, allow_unprepared=False, lock=None,
              host_provider=None, git_provider=None):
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

    def darwin_live_preflight(environment):
        pinned_environment = base.get("darwin_child_environment_sha256")
        environment_sha256 = hashlib.sha256(canonical(environment)).hexdigest()
        if (not isinstance(pinned_environment, str)
                or environment_sha256 != pinned_environment):
            raise RunnerError("Darwin child environment differs from pinned identity")

        def verify():
            validate_fresh_darwin_lock(output, identity_digest, lock)
            verify_darwin_power_state(output)
            current_environment = darwin_child_environment()
            if hashlib.sha256(canonical(current_environment)).hexdigest() != pinned_environment:
                raise RunnerError("Darwin child environment changed during measurement")
            verify_live_darwin_build(
                root, output, label, base, identity_digest, provenance,
                host_provider=host_provider, git_provider=git_provider,
            )
            verify_darwin_power_state(output)

        verify()
        return verify

    if alloc:
        probe_id = label + "/allocation-probe.json"
        if not build_record_ids or build_record_ids[0] != probe_id:
            raise RunnerError("allocation probe is not first in the canonical build measurement plan")
        if probe_id not in records:
            if boundary:
                boundary()
            if platform_name() == "darwin":
                transaction_id = uuid.uuid4().hex
                probe_path = output / STAGING / (transaction_id + ".benchmark")
                environment = darwin_child_environment()
                args = darwin_measurement_argv(
                    binary, probe_path, probe_id, "BM_EcsAllocationProbe",
                    0, min_time,
                )
                preflight = darwin_live_preflight(environment)
                transaction = begin_darwin_transaction(
                    output, identity_digest, expected, records, probe_id,
                    "BM_EcsAllocationProbe", 0, provenance, args, environment,
                    transaction_id=transaction_id,
                )
                result = run_darwin_child(
                    args, output, transaction, binary, provenance,
                    environment, sorted(cases), preflight, preflight,
                )
                validate_probe(result)
                committed = commit_fresh_darwin_transaction(
                    output, identity_digest, expected, sorted(cases),
                    transaction, records, lock,
                )
                records.clear()
                records.update(committed)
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
        environment = None
        preflight = None
        if platform_name() == "darwin":
            transaction_id = uuid.uuid4().hex
            stage = output / STAGING / (transaction_id + ".benchmark")
            environment = darwin_child_environment()
            args = darwin_measurement_argv(
                binary, stage, record_id, case, repetition, min_time,
            )
            preflight = darwin_live_preflight(environment)
        else:
            stage = output / STAGING / (uuid.uuid4().hex + ".benchmark")
            args = [str(binary), "--benchmark_filter=^" + re.escape(case) + "$",
                    "--benchmark_repetitions=1", "--benchmark_min_time=" + min_time,
                    "--benchmark_out_format=json", "--benchmark_out=" + str(stage)]
        stable_args = args[:-1] + ["--benchmark_out=<transaction-staging-path>"]
        command_record = {"case": case, "repetition": repetition, "command": stable_args}
        record_index = int(record_id.rsplit("/", 1)[1].split("-", 1)[0])
        command_path = directory / f"{record_index:03d}-{repetition:02d}.command.json"
        if command_path.exists() and read_json(command_path, "saved command") != command_record:
            raise RunnerError("saved command differs from experiment")
        write_immutable(command_path, canonical(command_record))
        if platform_name() == "darwin":
            transaction = begin_darwin_transaction(
                output, identity_digest, expected, records, record_id,
                case, repetition, provenance, args, environment,
                transaction_id=transaction_id,
            )
            result = run_darwin_child(
                args, output, transaction, binary, provenance,
                environment, sorted(cases), preflight, preflight,
            )
        else:
            run_isolated(args, check=True)
            result = read_json(stage, "benchmark output")
        validate_record(result, case, alloc)
        if platform_name() == "darwin":
            committed = commit_fresh_darwin_transaction(
                output, identity_digest, expected, sorted(cases),
                transaction, records, lock,
            )
            records.clear()
            records.update(committed)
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
    require_compatible_darwin_session(output)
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
        identity_path = output / IDENTITY
        saved_identity_for_power = (
            read_json(identity_path, "identity") if args.resume else None
        )
        initial_power_state = None
        power_observation_sha256 = None
        if platform_name() == "darwin":
            if args.resume:
                if not isinstance(saved_identity_for_power, dict):
                    raise RunnerError("Darwin resume identity is invalid")
                power_observation_sha256 = saved_identity_for_power.get("power_observation_sha256")
                if (not isinstance(power_observation_sha256, str)
                        or not re.fullmatch(r"[0-9a-f]{64}", power_observation_sha256)):
                    raise RunnerError("Darwin resume power-observation digest is missing or invalid")
            else:
                initial_power_state = darwin_power_state()
                power_observation_sha256 = hashlib.sha256(
                    canonical(initial_power_state)
                ).hexdigest()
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
            "observer_protocol": session_provenance_protocol(),
        }
        base.update(darwin_environment_identity())
        if platform_name() == "darwin":
            base["power_observation_sha256"] = power_observation_sha256
        identity_digest = hashlib.sha256(canonical(base)).hexdigest()
        lock.set_identity_digest(identity_digest)
        if args.resume:
            saved = saved_identity_for_power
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
            if platform_name() == "darwin":
                # recover(apply=False) above is deliberately read-only; only after
                # it validates pending evidence do we compare the live power state.
                verify_darwin_power_state(output)
        else:
            (output / RAW).mkdir()
            (output / STAGING).mkdir()
            fsync_dir(output)
            observations = observations_provider() if observations_provider else host_observations()
            if platform_name() == "darwin":
                if not isinstance(observations, dict) or initial_power_state is None:
                    raise RunnerError("Darwin host observations are invalid")
                observations = dict(observations)
                observations["darwin_power_state"] = initial_power_state
            atomic_write(output / "host-observations.json", canonical(observations))
            atomic_write(identity_path, canonical({**base, "builds": {}}))
            write_manifest(output, identity_digest, {}, expected)
            records = {}

        configurations = list(itertools.product(("Debug", "Release"), (False, True)))
        labels = [config + ("-alloc" if alloc else "-timing") for config, alloc in configurations]
        def boundary():
            if platform_name() == "darwin":
                verify_darwin_power_state(output)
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
                              allow_unprepared=(lifecycle_mode == "prepare"),
                              lock=lock, host_provider=host_provider, git_provider=git_provider)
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
                                  resume=True if lifecycle_mode else args.resume, boundary=boundary,
                                  lock=lock, host_provider=host_provider, git_provider=git_provider)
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
                              resume=True, boundary=boundary, lock=lock,
                              host_provider=host_provider, git_provider=git_provider)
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
            if platform_name() == "darwin" and lifecycle_mode != "verify":
                if not isinstance(lock, OutputLock) or not lock.owned:
                    raise RunnerError("Darwin execution requires the owned output lock")
                if (output / JOURNAL).exists():
                    raise RunnerError("Darwin full recovery left a pending transaction")
                lock._darwin_recovery_validated = True
        if lifecycle_mode in (None, "run") and not paused:
            for config, alloc in configurations:
                try:
                    boundary()
                    run_build(root, output, config, alloc, cases, args.repetitions, args.min_time,
                              base, identity_digest, records, expected, phase="execute",
                              resume=True, fault_hook=fault_hook, boundary=boundary,
                              lock=lock, host_provider=host_provider, git_provider=git_provider)
                    boundary()
                except PauseRequested:
                    paused = True
                    break
        if not paused:
            try:
                boundary()
            except PauseRequested:
                paused = True
        completed_pause = False
        if paused:
            if platform_name() == "darwin":
                manifest_document = read_json(output / MANIFEST, "Darwin pause manifest")
                completed_without_pending = (
                    manifest_document.get("complete") is True
                    and not (output / JOURNAL).exists()
                )
                if completed_without_pending:
                    records = recover(
                        output, identity_digest, expected, cases=sorted(cases),
                        apply=False, allow_completed=True, reject_pending=True,
                        require_provenance=True,
                    )
                    if set(records) != expected or len(records) != expected_measurements:
                        raise RunnerError(
                            "completed Darwin pause has an invalid committed record count"
                        )
                    completed_pause = True
                else:
                    records = recover(
                        output, identity_digest, expected, cases=sorted(cases),
                        apply=(catalog_complete and lifecycle_mode != "verify"),
                        allow_completed=(lifecycle_mode == "verify"),
                        reject_pending=(lifecycle_mode == "verify"),
                        require_provenance=True,
                    )
            else:
                records = recover(
                    output, identity_digest, expected, cases=sorted(cases),
                    apply=(catalog_complete and lifecycle_mode != "verify"),
                    allow_completed=(lifecycle_mode == "verify"),
                    reject_pending=(lifecycle_mode == "verify"),
                    require_provenance=False,
                )
            result = {
                "complete": completed_pause,
                "actual_count": len(records),
                "expected_count": len(expected),
                "status": "COMPLETE" if completed_pause else "PAUSED",
            }
        elif lifecycle_mode in ("prepare", "verify"):
            result = {
                "complete": (lifecycle_mode == "verify" and set(records) == expected),
                "actual_count": len(records),
                "expected_count": len(expected),
                "status": "PREPARED" if lifecycle_mode == "prepare" else "VERIFIED",
            }
        else:
            if platform_name() == "darwin":
                # One full, read-only audit after the final commit and before COMPLETE.
                records = recover(
                    output, identity_digest, expected, cases=sorted(cases),
                    apply=False, allow_completed=True, reject_pending=True,
                    require_provenance=True,
                )
                if set(records) != expected or len(records) != expected_measurements:
                    raise RunnerError("Darwin final completion audit found an incomplete record set")
            result = write_manifest(output, identity_digest, records, expected)
        if lifecycle is not None and lifecycle_mode != "verify":
            if paused and not completed_pause:
                lifecycle.write_state(identity_digest, records, expected, "PAUSED")
                lifecycle.consume_request()
            elif completed_pause:
                lifecycle.write_state(identity_digest, records, expected, "COMPLETE")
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
    if lifecycle is not None and paused and not completed_pause:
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
        require_compatible_darwin_session(session)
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
