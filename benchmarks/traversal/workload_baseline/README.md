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

The runner currently supports **Unix Makefiles only**. It records the actual target linker
command from CMake's CMakeFiles/GraphicsEngineBenchmarks.dir/link.txt; Ninja does not
produce that file. The runner validates CMAKE_GENERATOR from the generated cache after
configure and before build, then fails closed for any other generator. It never switches
generators or fabricates a linker command. The generator is part of the pinned CMake cache
identity; use a new session if the generator changes.

Homebrew dependency receipts are validated against Homebrew's documented keg tab fields.
The source path accepts a tap formula Ruby source under its `Taps/<owner>/homebrew-<repo>/Formula`
tree, the legacy formula API JWS, or the current internal packages API path
`api/internal/packages.<bottle-tag>.jws.json`.
For the internal API form, the receipt must also say `loaded_from_internal_api: true`;
the bottle tag is constrained to Homebrew's `Utils::Bottles::Tag` token alphabet.
The source tap, stable spec and stable version must agree with the keg identity. Receipt
contents are hashed; the path alone is never treated as package/version proof.

Run requires all four snapshots and never invokes CMake; it resumes at the first
uncommitted measurement ID in execution order: Debug-timing records, the Debug-alloc
allocation probe followed by its numbered records, Release-timing records, then the
Release-alloc allocation probe followed by its numbered records. The lifecycle
`next_record_id` reports this same order (including both allocation probes), not a
lexicographic sort of record filenames.
Verify checks the pinned snapshots, runtime provenance and
transaction recovery state without launching measurements. Verify is read-only: it uses
an existing lock guard without creating lock metadata, does not update lifecycle state,
and can validate a completed session. Run still rejects a completed session; verification
never applies a pending transaction journal.

Darwin uses a declared dependency-closure protocol rather than a
runtime dyld observer. The pinned identity records the macOS product/build version,
stable host identity, CPU and power configuration, relevant effective child environment,
runner identity and exact build provenance. Each build snapshot includes the executable,
CMake cache, compile database, build log, compiler identity and declared dependency closure.

The dependency closure is derived from the actual linker command, resolved link inputs,
content hashes, package receipts and static install-name inventory from `otool -L`.
Homebrew dependencies require matching hashed receipts. System libraries are identified
against the exact pinned macOS BuildVersion. This is static declared-link evidence; it
does not establish the set of images mapped inside a running process and does not prove
coverage of runtime `dlopen` activity or later image substitution.

Every Darwin benchmark child uses ordinary benchmark arguments and the exact pinned
executable, staging path and effective environment. A durable RUNNING launch intent is
written before spawn, and the actual PID is recorded before waiting. PREPARED is permitted
only after natural child exit, successful result validation, stable result hashing and
successful pre/post checks of the pinned host, runner, build and dependency evidence.

A RUNNING intent with PID zero, an unknown process outcome, a possibly live child, missing
result evidence or incomplete postflight validation is uncertain. It is never replayed
automatically and remains a recovery HOLD with its journal and staging evidence intact.
Only a validated PREPARED transaction can be committed. A changed host, environment,
binary, build snapshot or dependency closure requires a new experiment; resume never
repins an existing session.

The owner operates the session and controls pause and shutdown. There is no daemon,
automatic restart or hidden benchmark scheduling. Pause is acknowledged only after the
current child has exited naturally and its valid transaction has reached a durable state.
Native macOS qualification remains a separate requirement; synthetic tests do not establish
native benchmark qualification.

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
The declared dependency-closure protocol does not claim runtime dyld mapping or dlopen coverage. Native macOS qualification and actual benchmark measurements remain separate from deterministic implementation tests.

Keep the session directory intact, preserve free space and back it up before cleaning it.
Do not move it to another host or change its identity.


This is single-host checkpoint tooling for one immutable experiment. It does not shard or
combine outputs. Stage B remains separate and is not part of this support task.

## Commands

The deterministic test suite uses temporary directories and fake CMake, compiler, linker,
runtime inspection and benchmark executables. Its synthetic integration subprocesses
explicitly emulate the Linux runner/platform contract on every host; Darwin dependency-closure, durable launch-intent, recovery and lifecycle behavior
is tested with synthetic fixtures. These tests do not qualify native macOS execution.
It exercises the real runner entry point,
four build configurations, all 288 catalog entries per configuration, crash/recovery and
resume without executing workload measurements:

Benchmark catalog discovery validates stdout as an exact set of registered names, including
duplicate rejection. Google Benchmark warnings on stderr are captured separately and do not
contaminate the catalog; unexpected stdout text remains a hard failure. Build command logs
retain their existing combined stdout/stderr behavior.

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
actual link command and resolved link inputs, package versions/paths/hashes,
Linux runtime-loaded library paths/package versions/hashes, Darwin declared dynamic
dependency closure, workload/case IDs, seed policy, repetition count,
runner protocol, timing options and relevant environment variables.

Volatile telemetry is deliberately not part of identity. Linux MemFree/available memory,
CPU current MHz and other changing /proc observations are stored separately in
host-observations.json. Raw ldd/otool output is retained as diagnostic evidence separately;
ASLR addresses are not compared. The identity compares normalized resolved paths, package
versions and content hashes instead. Missing mandatory stable CPU, RAM, power, toolchain,
link or runtime evidence is an error, never a wildcard.

On Darwin, the current power source and effective pmset mode are recorded separately in host-observations.json. Only its SHA-256 pin is bound to the session identity, so the observation cannot be silently replaced while the actual value remains separate from stable host identity. The runner requires the same supported observation at resume and at safe segment/child boundaries; these point-in-time checks do not claim uninterrupted observation.

On Linux, CPU identity is read from stable /proc/cpuinfo fields, MemTotal and the configured
cpufreq policy (governor/min/max); current frequencies and free-memory counters are excluded.
The runner does not depend on lscpu output. If required policy metadata is unavailable, the
host is not qualified and the runner fails closed.

On macOS, linked files resolved inside a Homebrew Cellar are attributed only when the keg's
INSTALL_RECEIPT.json proves the formula, stable version and tap; the receipt itself is hashed
into dependency provenance. A Cellar-looking path without a matching regular receipt fails closed.
On macOS, `otool -L` supplies a static install-name inventory, not runtime mapping
proof. External linked dependencies are resolved and hashed, with Homebrew receipt
validation where applicable. System-library identity is tied to the exact macOS
BuildVersion. No claim is made about images loaded later through `dlopen`, runtime
mapping coverage or resistance to malicious substitution after validation.

The Darwin effective child environment is explicitly projected and pinned in immutable
session identity. Volatile login/session variables are excluded; DYLD overrides are
rejected. A changed effective environment, host identity, runner, executable, CMake
evidence or declared dependency closure blocks resume instead of silently repinning.

A durable RUNNING intent is not evidence that a benchmark completed. PID zero, an
unknown child outcome, a live child, missing result bytes or failed postflight checks
leave the session on HOLD. Such an intent is not replayed or deleted automatically.
Only a naturally exited child with a validated result and successful postflight can
become PREPARED and enter the ordinary raw/manifest commit protocol. The owner remains
responsible for pause and shutdown. Native macOS qualification is still outstanding.

A project-built static archive outside CMakeFiles is accepted only when one exact
CMakeFiles/<target>.dir/link.txt proves the archive creation and ranlib commands, the
CMakeCache pins the source root/compiler/archive tools, and compile_commands maps every
archive object to a source file inside that source root. The runner compares the actual
archive member list and extracted member bytes with those compiled objects, and records
the source Git identity plus command/cache/compile-database hashes. A build-root .a file
or matching filename alone is never provenance. FetchContent archives retain their
separate version and source-tree SHA256 checks.

The CMake archive command parser accepts either the normal newline-separated
archive/ranlib commands or the equivalent explicit `&&` form. It tokenizes quoted
arguments without evaluating shell syntax. On Apple archive formats, only one leading
known symbol-table member (`__.SYMDEF`, `__.SYMDEF SORTED`, or the corresponding
64-bit form) is treated as archive metadata; every remaining member must match the
CMake object list exactly, with no duplicates, and its extracted bytes must match
the compiled object.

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
also carry their declared source version and a source-tree SHA256.
On Linux, runtime-loaded shared-library paths, package versions and hashes are
recorded, and ldd paths are normalized so ASLR addresses do not affect identity.
On Darwin, the pinned declared dynamic-link closure is recorded separately.
It is not represented as runtime-loaded image evidence. Unresolved link inputs, unknown package versions or runtime dependencies
that cannot be hashed block the experiment. compile_commands alone is not proof of link
closure.

RSS is process-lifetime high-water resident memory, not incremental ECS memory. Allocation
builds count replaceable C++ new calls while the measured operation is active; their latency
is not comparable to ordinary timing builds. No performance threshold is imposed.

This task does not run Stage B. No matrix reduction, sharding, seed change, workload modification, CI/settings change,
production change or performance measurement is included. CMake changes are limited to
using the standard `benchmark::benchmark_main` target. No custom benchmark main or dyld
observer is built.
