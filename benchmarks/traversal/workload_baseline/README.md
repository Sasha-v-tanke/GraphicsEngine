# ECS workload baseline (IMPROVE-0086)

Run on a dedicated Linux or macOS CPU machine with the repository's C++23 toolchain,
CMake >= 3.31, Python 3 and sufficient RAM for one million entities. From a clean
checkout:

```sh
python3 benchmarks/traversal/workload_baseline/run.py /absolute/path/to/new-results --repetitions 5
```

Before the full run, execute:

```sh
python3 -m unittest discover -s benchmarks/traversal/workload_baseline -p 'test_*.py'
python3 benchmarks/traversal/workload_baseline/run.py /absolute/path/to/new-smoke --smoke --repetitions 1 --min-time 0.01s
```

Smoke checks all 288 registered cases in each build, runs nine representative
cases per build (including 1M dense scan), and requires the allocation control
probe in both instrumented builds. The probe expects four successful allocation
calls on the owner and on a separate thread, with no change outside the active
window. Inspect all raw metrics and RSS before starting the full run.

The runner configures the existing benchmark preset into separate build directories,
overrides CMAKE_BUILD_TYPE for Debug and Release, and builds GraphicsEngineBenchmarks.
Allocation builds additionally define GE_WORKLOAD_COUNT_NEW. No runtime library
allocator implementation or CI workflow is changed. The replacement allocation
functions are linked only into the opt-in benchmark executable; do not use that
binary for latency comparisons or unrelated benchmark families.

## Matrix and cost model

All cases use seed 86, entity counts 1000/10000/100000/1000000, density 0/1/2
(empty/sparse/dense), and component mix 2/4/8. Empty means live entities without
components; sparse has independent 25% component presence; dense has all requested
components. Approximately 25% of entities are disabled initially.

| Family | Final argument | Cases | Timed work |
| --- | --- | ---: | --- |
| Scan | 0 legacy, 1 range | 72 | Query plus checksum and match count |
| Mixed | 1/2/8 workers | 108 | Typed system scheduling, reads, writes and completion |
| Structural | 0 churn, 1 enabled | 72 | Deferred command submission and owner commit |
| Hierarchy | none | 36 | Child traversal of a prebuilt four-way tree |

Total 288 cases per configuration/instrumentation mode. Sequential cases do not
have a worker dimension. Mixed has mix/2 independent systems; worker count is
pool configuration, not measured concurrency. Setup and reference comparisons
are outside benchmark timing. Items processed means entity visits offered to
the workload (entity count times system count for Mixed), not matching rows or
actual memory accesses. Churn alternates complement and original membership;
enabled toggles entity and present component flags. Hierarchy setup and snapshot
acquisition are excluded.

## Metrics

Use real_time and its time_unit from each raw JSON record as mean elapsed time
per iteration, not per-entity latency or a tail percentile. Individual repetitions
are separate processes; report their distribution without pooling allocation
build timing with ordinary timing. RSS is process-lifetime high-water resident
bytes, including fixture setup, validation, executable, scheduler and worker
stacks. It is not incremental ECS memory. Linux ru_maxrss is converted from KiB;
macOS reports bytes. Each repetition has a fresh process.

Allocation builds count successful replaceable C++ scalar/array new calls,
including aligned calls, across threads while the workload operation is active.
Setup, reference validation and teardown are excluded. This is a process-wide
window, not a component allocator attribution; unrelated background allocations
may be included. Direct malloc/calloc/realloc, custom pools and allocation
elision are not counted. The counter reports calls per iteration, not bytes or
live allocations. The ordinary timing build reports allocation availability zero.
Instrumentation overhead makes allocation-build latency unsuitable for comparison.

## Evidence

Each configuration stores CMakeCache.txt, compile_commands.json, binary SHA256,
Git SHA, seed, machine identity, exact configure/build/list commands and individual
case commands and raw JSON. Google Benchmark context supplies CPU details.
Compiler version, RAM and CPU topology are captured automatically with exact commands and raw output. Do not combine results from
different revisions or hardware. The runner rejects missing cases and reported
benchmark errors. No performance threshold is imposed.

No actual baseline results are included until the runner has completed on a
suitable machine. The opt-in allocation build and full matrix require execution
verification; ordinary catalog CI does not establish either.
