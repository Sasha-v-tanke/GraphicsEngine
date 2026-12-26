# ECS workload baseline (IMPROVE-0086)

## Owner-operated local session lifecycle

Use one durable session directory for preparation and every subsequent invocation:

```sh
python3 benchmarks/traversal/workload_baseline/run.py prepare --session /absolute/path/to/ecs-stage-b-session --time-budget 30m
python3 benchmarks/traversal/workload_baseline/run.py verify --session /absolute/path/to/ecs-stage-b-session
python3 benchmarks/traversal/workload_baseline/run.py run --session /absolute/path/to/ecs-stage-b-session --time-budget 45m
python3 benchmarks/traversal/workload_baseline/run.py pause --session /absolute/path/to/ecs-stage-b-session
```

Preparation independently commits Debug-timing, Debug-alloc, Release-timing and
Release-alloc snapshots. Repeating prepare verifies committed snapshots and continues
only at a configuration without a committed snapshot. Each snapshot pins build inputs,
the executable, CMake cache, compile database, build log and runtime-inspection hashes.
Run requires all four snapshots and never invokes CMake; it resumes at the first
uncommitted measurement ID. Verify checks the pinned snapshots, runtime provenance and
transaction recovery state without launching measurements. Verify is read-only: it uses
an existing lock guard without creating lock metadata, does not update lifecycle state,
and can validate a completed session. Run still rejects a completed session; verification
never applies a pending transaction journal.

Darwin qualification is fail-closed. The runner contains a bounded parser for the
public dyld cache formatVersion 10 (main/subcache UUIDs, mappings, image-text paths,
Mach-O LC_UUID and MH_DYLIB_IN_CACHE) and a version/size-checked TASK_DYLD_INFO
reader for the runner process itself. Runner-process dyld metadata is not evidence
for a separate benchmark child. Until actual DYLD_PRINT_LIBRARIES and vmmap mappings
are captured for the same live benchmark PID and independently validated without
perturbing measured workload timing, Darwin shared-cache runtime provenance is
unsupported and preparation must stop. Rosetta/AOT and unknown cache formats fail closed.

The optional time budget is a soft bound. Active child operations run in separate process
sessions and finish naturally; the runner validates and commits their completed result
before reporting PAUSED. SIGINT/SIGTERM handlers only request pause. The separate pause
command writes a durable request. The request is acknowledged only after the
PAUSED lifecycle state and checkpoint recovery are durable; if the runner exits
before acknowledgement, the next invocation honors the request again. Shut down
only after PAUSED_SAFE_TO_SHUT_DOWN.

A repeated prepare verifies already committed snapshots and never rebuilds or
recreates their evidence. It continues only with configurations that have no
committed snapshot. PAUSED is not baseline completion. COMPLETE remains exactly
5,762/5,762 measurements.
Darwin shared-cache provenance remains fail-closed until its supported adapter is
implemented and natively qualified. No Mac qualification or baseline is performed by
the implementation tests.

Keep the session directory intact, preserve free space and back it up before cleaning it.
Do not move it to another host or change its identity.


This is single-host checkpoint tooling for one immutable experiment. It does not shard or
combine outputs. Stage B remains separate and is not part of this support task.

## Commands

The deterministic test suite uses temporary directories and fake CMake, compiler, linker,
runtime inspection and benchmark executables. It exercises the real runner entry point,
four build configurations, all 288 catalog entries per configuration, crash/recovery and
resume without executing workload measurements:

```sh
python3 -m py_compile benchmarks/traversal/workload_baseline/run.py benchmarks/traversal/workload_baseline/test_run.py
python3 -m unittest discover -s benchmarks/traversal/workload_baseline -p 'test_*.py' -v
```

Fixture smoke is part of the test suite. Do not use the real --smoke option to validate this
tooling change: the real smoke mode invokes representative benchmark cases, including the
1,000,000-entity case.

The separately qualified Stage B run requires exactly five repetitions:

```sh
python3 benchmarks/traversal/workload_baseline/run.py /absolute/path/to/new-results --repetitions 5
```

Resume only the same incomplete experiment on the same host with identical arguments:

```sh
python3 benchmarks/traversal/workload_baseline/run.py /absolute/path/to/results --resume --repetitions 5
```

A completed experiment cannot be resumed or extended. Full acceptance is exactly 5,760
workload records plus two allocation probes (5,762 measurements). The tiny fixture smoke
uses one repetition and exactly 38 records (nine cases in each of four configurations plus
two allocation probes); it is not a performance result.

## Stable identity and raw observations

The canonical identity includes exact Git commit/tree and clean tracked/untracked state,
stable host ID, CPU model/vendor/family/stepping and logical/physical topology, total physical
RAM, OS/kernel/architecture, CPU power policy, Python and CMake versions, compiler realpath
and version, build/configuration commands and flags, exact benchmark binary path/hash,
actual link command and resolved link inputs, package versions/paths/hashes, runtime-loaded
library paths/package versions/hashes, workload/case IDs, seed policy, repetition count,
runner protocol, timing options and relevant environment variables.

Volatile telemetry is deliberately not part of identity. Linux MemFree/available memory,
CPU current MHz and other changing /proc observations are stored separately in
host-observations.json. Raw ldd/otool output is retained as diagnostic evidence separately;
ASLR addresses are not compared. The identity compares normalized resolved paths, package
versions and content hashes instead. Missing mandatory stable CPU, RAM, power, toolchain,
link or runtime evidence is an error, never a wildcard.

On Linux, CPU identity is read from stable /proc/cpuinfo fields, MemTotal and the configured
cpufreq policy (governor/min/max); current frequencies and free-memory counters are excluded.
The runner does not depend on lscpu output. If required policy metadata is unavailable, the
host is not qualified and the runner fails closed.

On macOS, the current implementation rejects @rpath/@loader_path install names, framework
link inputs and dyld shared-cache system libraries. It does not infer a resolved path or
represent an install name/shared-cache stub as proven runtime provenance. Package receipts
are required for absolute third-party dependencies whose version cannot otherwise be
established. This is intentionally fail-closed rather than a claim of complete macOS
dependency support.

## Lock, journal and recovery

The output directory is exclusively owned by an OS advisory lock on a persistent guard file.
The advisory lock is held for the complete ownership interval, including stale-lock takeover.
A contender fails non-blocking before inspecting or mutating lock metadata; it cannot unlink a
new owner's lock. The metadata records host identity, PID, process-start identity and
experiment digest. Stale recovery is explicit and requires the same host, a valid process
start identity, a provably absent PID and serialized takeover. A live or reused PID, unknown
identity or active advisory lock fails closed.

The identity document is immutable except for the append-only per-build provenance map.
Each record is validated against its exact case/configuration/repetition before staging is
created. The canonical JSON is fsynced in .staging, read back and validated, hashed, and
described by one durable journal. The raw record is atomically renamed into raw/<configuration>
and its directory fsynced. The completion manifest is the commit index and is atomically
replaced/fsynced. Only then is the journal removed/fsynced.

Resume validates identity, exact manifest schema and expected membership, unique record and
transaction IDs, raw hashes and schemas, pending journal identity/path/hash/payload, and
all raw/staging files before running a benchmark. A valid journal can finish staging-to-raw
or raw-before-manifest publication. A manifest-committed journal is safely cleaned up.
Recovery is idempotent. Corrupt/truncated JSON, altered records, duplicate IDs, missing/extra
records, orphan files, symlinks, identity changes and ambiguous state fail closed.

Build artifacts and trusted evidence are not silently rebuilt or overwritten on resume.
CMakeCache, compile_commands, build log, compiler, binary and linked dependency evidence are
compared with the previously committed provenance.

Before any benchmark executable is invoked during resume, the runner validates all four
Debug/Release timing/allocation build configurations, including the saved executable SHA256
and static build evidence. It then validates each 288-case catalog. Pending transaction state
is first inspected read-only; a durable journal is applied only after every build and catalog
has passed validation. A changed executable or corrupted build provenance therefore cannot
trigger catalog execution, measurement, or journal recovery. Runtime inspection output is retained as
raw diagnostic evidence, but volatile addresses are excluded from canonical identity.

## Dependency closure and measurements

The runner records CMakeCache and compile_commands hashes, build logs and exact configure,
build and catalog commands; compiler path/version; binary SHA256; actual linker command;
resolved link input paths, package versions and hashes; FetchContent-built linked libraries
also carry their declared source version and a source-tree SHA256; and runtime-loaded
shared-library paths, package versions and hashes. On Linux, ldd paths are normalized so ASLR addresses do
not affect identity. Unresolved link inputs, unknown package versions or runtime dependencies
that cannot be hashed block the experiment. compile_commands alone is not proof of link
closure.

RSS is process-lifetime high-water resident memory, not incremental ECS memory. Allocation
builds count replaceable C++ new calls while the measured operation is active; their latency
is not comparable to ordinary timing builds. No performance threshold is imposed.

This task does not run Stage B. No matrix reduction, sharding, seed change, workload
modification, CI/CMake/production change or performance measurement is included.
