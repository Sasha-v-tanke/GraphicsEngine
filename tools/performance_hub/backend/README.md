# Performance Hub local backend

Local FastAPI host for the Performance Hub, with an optional CPU benchmark runner.

## Quick start

From this directory, using Python 3.11 or newer:

```sh
python -m venv .venv
source .venv/bin/activate
python -m pip install --no-deps -r requirements.lock
python -m pip install --no-build-isolation --no-deps -e '.[dev]'
python -m pip check
cp .env.example .env
python -m performance_hub
```

The lock fixes both runtime and development dependencies, including transitive
packages and the editable-build backend. Use a fresh virtual environment when
switching lock versions. To update the lock, resolve the project in a clean
virtual environment, update every affected pin, and run CI and `pip check`.

On Windows use `.venv\Scripts\Activate.ps1` and copy `.env.example` to `.env`.
Paths in the environment are resolved relative to the startup working directory.
The supported launcher binds IPv4 loopback only; do not expose this service
through a remote proxy. No HTTP request can select an executable or filesystem path.

Open http://127.0.0.1:8000/docs. GET /health returns HTTP 200 with a typed
`ok` or `degraded` state; the latter means the native storage is unavailable.
To serve the optional web UI from the same origin, run `npm ci && npm run build`
in `tools/performance_hub/frontend` before starting the backend. The backend
reads `tools/performance_hub/frontend/dist` under `PERFORMANCE_HUB_REPOSITORY_ROOT`;
its `/`, `/status`, `/benchmarks`, `/run-presets` and `/runs` routes serve the
SPA entry point and `/assets` serves the compiled files. Without a build these
routes are unavailable while `/health` and `/api/v1` continue to work.
Without a configured runner, the Jobs list exposes `available: false` and creation,
lookup and cancellation return typed 503 responses.

For a separate frontend dev server, set
`PERFORMANCE_HUB_ALLOWED_ORIGINS=["http://localhost:5173"]` explicitly.

## Storage

The optional native probe uses the existing Storage::Open contract, including
migration and schema validation. It requires only a C++23 compiler, CMake and
SQLite3 development headers, not a GraphicsEngine build:

```sh
cmake -S native -B build-storage
cmake --build build-storage
```

Set `PERFORMANCE_HUB_STORAGE_PROBE` in .env to the absolute path of the resulting
`performance-hub-storage-probe` executable (on Windows, locate the .exe in the
configuration subdirectory). Startup invokes this operator-configured executable
without a shell and closes it before accepting requests. If absent or failing,
storage remains degraded. Python opens short-lived read-only connections to check
the migrated schema version, schema snapshot, and run metadata readability.
Python never creates or migrates native tables.

## Google Benchmark JSON import

Build `GraphicsEngineBenchmarkImport` with
`GRAPHICS_ENGINE_BUILD_PERFORMANCE_HUB=ON`, then run from the backend directory:

```sh
python -m performance_hub.application.import_service report.json \
  --storage-root /path/to/performance-hub-data \
  --native-import /path/to/GraphicsEngineBenchmarkImport
```

This is an offline, CPU-only import, not an HTTP endpoint or a benchmark runner.
It prints the immutable Run ID. Reimporting identical report bytes returns the
same ID; a changed report creates another Run. The original JSON is kept as a
Run artifact. The native storage layer publishes metadata, case outcomes,
metric descriptors, samples, aggregates, and the artifact together on completion.
Failed imports never publish a partially completed Run.

The parser accepts Google Benchmark JSON schema v1 and explicit time units
`ns`, `us`, `ms`, `s`. Time samples and time aggregates are normalized to `ns`.
The `cv` percentage-display aggregate is stored separately as a unitless ratio,
including for counters. The known throughput rates use `bytes/s` and `items/s`.
Each iteration is a separate sample; `mean`/`median`/`stddev`/`cv` are aggregate
rows, not extra samples. Known time metrics are minimized, throughput metrics
maximized, and unknown numeric counters are neutral. Unknown JSON fields remain
available in the raw artifact. Malformed JSON, unsupported units/schema,
non-finite values, and inconsistent repetitions produce typed errors.

For application code, `read_import_snapshot(root, run_id, case_key=...)` returns
the descriptor catalog and normalized samples/aggregates for a completed
Google Benchmark import, optionally filtered by case. Descriptors expose
source and dimension; each observation exposes its original unit, even if
different repetitions of the same metric use different units. The native v1
catalog remains unchanged: import-specific metadata is versioned inside the
immutable Run snapshot (`source='import'`, `origin='google-benchmark-json'`),
not added to preset or runner configuration. The raw report remains available
as a separate artifact.

## API boundary

Versioned routes use /api/v1. Jobs pages use zero-based offset, limit 1–100
(default 50), and sort created_at or -created_at (default descending).
Errors use a single ErrorResponse object with error.code and error.message.
Timestamps are UTC; IDs are UUIDs. Job DTOs include `kind`, `build_profile`,
`preset_id` and `revision` for measurement provenance; Build jobs set preset
identity to null. Failed jobs expose a structured `failure` with a safe step
and message, never raw command lines or host paths. Create a measurement job
with `preset_id` and `revision`.

GET /api/v1/runs lists published completed imports. It
uses `limit` 1–100 (default 50) and an opaque version-1 keyset `cursor`,
ordered by `started_at` descending then `run_id` descending. A cursor is
specific to this order and must be treated as opaque. Only published completed imports are listed; staged/failed Runs are excluded.
Offline imports without a runner snapshot remain visible with null JobId, preset
identity, revision and build profile, and their detail has a null RunConfig.
No JobId or provenance is inferred from an offline import digest. Each immutable
summary contains RunId, JobId when available, source/status, timestamps, preset
revision, recorded Git commit, build profile and case count.

GET /api/v1/runs/{run_id} returns the immutable stored RunConfig projection and
a bounded page of canonical cases. `case_limit` is 1–100 (default 50);
`case_cursor` is an opaque version-1 keyset cursor ordered by canonical
`case_key`. Each case includes its outcome and an overview of at most eight
distinct metrics; `metrics_truncated` indicates additional metric identities.
For each metric, a stored mean aggregate is preferred; otherwise the first
stored repetition is labelled as a sample. If no sample exists, a stored
aggregate is labelled by its aggregate name. No aggregate is calculated by
the API. Values retain canonical and original units, and missing observations
are not represented as zero. Invalid, malformed or
unsupported cursors and out-of-range limits return typed HTTP 422 errors.
Run reads use the canonical native SQLite repository and do not query current
preset state, so editing or deleting a preset does not alter historical Runs.

GET /api/v1/jobs/events uses SSE. Each new connection, including one carrying
Last-Event-ID, receives a refresh event; the client then retrieves a fresh jobs
snapshot. Committed job state changes also trigger a refresh. The server coalesces
refreshes for slow clients. Heartbeat comments do not represent progress. The number
of simultaneous streams is bounded. The local launcher closes live
streams before Uvicorn drains requests during shutdown. Active HTTP requests
are limited in ASGI middleware (typed 503); the body deadline is five seconds
(typed 408), including chunked requests. Protocol-level server failures before
ASGI dispatch are outside the JSON error contract.
Examples for frontend development are in contracts/fixtures.json.

Export the OpenAPI contract and generate TypeScript types from the backend directory:

```sh
python -m performance_hub.export_openapi > openapi.json
npx --yes openapi-typescript@7.6.1 openapi.json -o api.generated.ts
```

Frontend code can consume the generated paths using openapi-fetch. The frontend
owner controls where the generated client is installed; this backend does not edit
frontend files.

## Run presets

`/api/v1/presets` provides create, list, get, update, delete, clone and validation.
Updates and deletes require `If-Match: "<revision>"`; successful reads and writes
return an ETag. A stale revision yields typed 409, and a missing precondition yields
428. `GET /api/v1/presets/{id}/revisions/{revision}/resolve` returns the immutable
selection and measurement snapshot persisted with that revision, including the
exact filter, catalog version and benchmark binary fingerprint. Deleted presets
disappear from the list, but old revision snapshots stay readable. This is a
configuration snapshot; the runner verifies the binary fingerprint before it
executes the selected cases and saves the snapshot with the published Run.

A new preset database starts with 16 editable presets defined in
[`starter_presets.json`](../starter_presets.json). They appear before the
`benchmark` build is available. The first successful resolution of each starter
preset validates its exact case selection against the ready build and saves the
usual immutable snapshot. After rebuilding, save a new revision if the catalog
or binary fingerprint changed. Startup preserves existing databases and never
restores a deleted preset.

Saving a new or edited preset requires its cases to match a ready catalog for
the chosen CMake build preset. Extra Google Benchmark flags and workload
references are currently unsupported. The preset service records
`build_if_needed` and the runner acts on it.
Presets live in a separate versioned
`presets.sqlite3` database under the configured data directory; the native Run
storage schema remains owned by the C++ storage module.

## Job Runner

The runner requires a POSIX Python build that exposes `os.waitid`. On macOS,
verify the interpreter before creating the virtual environment:

```sh
python3 -c 'import os; assert hasattr(os, "waitid")'
```

If the check fails, use a Python build with `waitid` (for example Homebrew
Python 3.13). The backend can serve the UI and storage without this capability,
but the benchmark catalog and runner need it.

On a POSIX host with process-group supervision, set `PERFORMANCE_HUB_NATIVE_IMPORT`
to the built `GraphicsEngineBenchmarkImport` executable. The runner uses the
repository's ready benchmark binary. For a missing or stale binary, a preset with
`build_if_needed` authorizes configure and build of the benchmark target. The
result must still match the stored fingerprint for the requested revision.

The runner processes one job at a time, with a lock shared by local backend
instances on the host. `PERFORMANCE_HUB_JOB_TIMEOUT_SECONDS` applies
to each managed command, including configure, build, and measurement. An active
cancel request returns the current job state while the process group stops.
During atomic import, cancellation returns `409 job_importing`. After restart,
queued jobs remain queued, abandoned measurement work is interrupted, and a
job already publishing its Run resumes the idempotent import.

`jobs.sqlite3` stores states, errors, preset snapshots, and Run IDs. The raw
report and command logs are under `jobs/<job-id>/` in the data directory. The
event stream preserves refresh and heartbeat for clients without a selection.
Pass `job_id` to receive `log_reset`, `log` and `log_end` for that job's
configure, build and benchmark stdout/stderr. Each connection starts a new
view with at most 64 KiB of recent bytes per file. `Last-Event-ID` has no cursor
semantics. Apply offsets separately per source and stream. The projected text
may differ in length from the raw byte range because of UTF-8 replacement and
redaction. Incomplete lines wait for a newline or terminal drain, and overlong
lines are marked as omitted. Get authoritative job status from REST.

## Verification

```sh
python -m pytest
ruff check .
ruff format --check .
```

Set HUB_TEST_STORAGE_PROBE to the built native executable to enable the real
storage integration test. Set HUB_TEST_BENCHMARK_IMPORT to the native import
executable to enable the import integration tests. For the real runner test,
build the repository's `benchmark` preset and set HUB_TEST_RUNNER_IMPORT to the
native import executable and HUB_TEST_RUNNER_CASES to a JSON array of full case
names listed by `GraphicsEngineBenchmarks --benchmark_list_tests`.


## Run History API version 2

The additive history API is mounted at /api/v2/runs; the existing /api/v1/runs and /api/v1/runs/{run_id} contract remains separate and unchanged. V2 lists only terminal measurement Runs (completed, failed, interrupted, cancelled); queued/active jobs remain in the Jobs API, and build/unsupported jobs do not create Runs.

GET /api/v2/runs?limit=50&sort=-started_at&filters={...}&cursor=... accepts a JSON filter object. Supported fields are started_at (from/to, inclusive RFC3339 timestamps), source, status, preset_id with optional preset_revision, exact canonical case, git_branch, git_revision, nullable git_dirty, build_profile, and tags. Tag predicates are ANDed between keys and ORed across values of the same key. Unknown filter fields, duplicate JSON keys, invalid ranges, and unsupported sorts are rejected.

Sorts are allowlisted (started_at, ended_at, status, source, optionally prefixed with - for descending); history_seq and run_id provide stable tie-breakers and unknown timestamps sort last. History pages are bounded to 1–100 items. Continuation cursors are HMAC-SHA256 signed, bind the canonical filter digest, sort and page size, and carry a high-water history_seq captured with the first page. Later Runs cannot enter an existing traversal.

GET /api/v2/runs/{run_id} returns the immutable stored config snapshot, recorded provenance and terminal outcome. Case inventory, metric overview, aggregates and artifact inventory are four independent pages: case_limit (1–100, default 50), metric_limit (1–100, default 100), aggregate_limit (1–100, default 100), and artifact_limit (1–25, default 10). Each has its own *_cursor query parameter and returns {items, next_cursor, availability}. Case items carry case identity, outcome and observed sample count. Metric and aggregate items include case_key, so pages can be joined to the case inventory without embedding unbounded nested arrays. A non-null next_cursor is the only continuation signal; no collection is silently truncated. Every cursor is signed and bound to API version, collection kind, RunId, page size and (for sample collections) case identity. Its continuation position is an explicit native identity plus a SHA-256 fingerprint of the logical natural key; sample cursors bind the full case identity by a fixed-size digest. Missing or changed anchors return typed HTTP 409 `cursor_anchor_missing`. Valid long identities are returned unchanged and do not inflate cursor tokens.

GET /api/v2/runs/{run_id}/cases/{case_id}/samples returns raw repetitions ordered by (repetition, metric_id) and original metric units. Sample pages accept limit (1–1000, default 200) and a signed cursor. Stored aggregates have their own independent aggregate_limit (1–100, default 100) and aggregate_cursor. Both collections return an explicit availability state and continuation cursor; absent samples remain absent and are never zero-filled.

GET /api/v2/runs/{run_id}/artifacts lists only native-registered artifacts in pages of 1–25 (default 10), with a signed cursor. Availability is available, missing, partial, corrupt, or unsupported. The opaque artifact ID signs the API version, RunId, explicit artifact identity and a SHA-256 fingerprint of the stored RunId, relative path, content digest, byte size and type. It contains no relative path and cannot select a client-supplied path. Before reading a file, the download route checks the registered metadata fingerprint, then applies no-follow path traversal checks, regular-file and recorded-size validation, a 64 MiB ceiling and FNV-1a-64 checksum verification. The response identifies the checksum algorithm explicitly; FNV-1a-64 is not cryptographic. Unknown IDs, missing files, unsafe paths and corrupt content return typed errors.

All JSON collection responses are capped at 1 MiB and fail with a typed response_too_large error rather than truncating. Artifact inventory verifies at most 64 MiB of registered content per page; if the requested page exceeds that verification budget, it returns a typed error and the caller can request a smaller page. Each downloaded artifact remains capped at 64 MiB. The signing key is created once in the configured data root as .run-history-cursor.key with private file permissions; do not copy it between data roots or delete it while clients hold cursors.

The v2 API is a read-only projection of the native-owned Run database. It does not modify native schema, infer missing provenance, or synthesize timestamps, tags, samples, aggregates or artifacts. Failed, interrupted and cancelled Runs retain their terminal status; only validated cases with outcome measured contribute to metric overviews and aggregates. Unknown provenance remains null. The backend opens this database read-only; native C++ Storage::Open remains the sole owner of schema migration and Run writes.

Native schema v3 adds durable `INTEGER PRIMARY KEY AUTOINCREMENT` identities to cases, metric descriptors, samples, aggregates and artifacts. Their existing natural keys remain unique and keep the same lookup semantics. Native startup migrates v1 through v2 to v3 in one transaction, or migrates v2 to v3 directly. Backups must include the five explicit identity columns and `sqlite_sequence`; a logical restore must keep each sequence at least as high as its largest imported identity before accepting new writes. `VACUUM` and SQLite logical dumps preserve these identities and sequence high-water marks.

## Job and native Run lifecycle

Every measurement Job reserves a stable `run_link_id` when the JobStore row is
created. The reservation is not itself a Run and is never exposed as a published
`run_id` until native Storage has committed the matching Run. JobStore schema
v4 permits a terminal measurement Job to publish that reserved RunId for
`completed`, `failed`, `interrupted` and `cancelled`; build and unsupported Jobs
do not acquire synthetic Runs.

Native Storage owns the Run lifecycle. A normal import creates or resumes the
reserved staged Run and commits the report, samples, aggregates, registered
artifact and terminal `completed` status in the native transaction. A failure
before import, a queued cancellation, or recovery of abandoned work uses the
native terminal operation to ensure the same reservation and finalize it as
`failed`, `cancelled` or `interrupted`. These terminal Runs contain no invented
cases, samples, aggregates or artifacts. Missing provenance remains SQL NULL;
a terminal Run records only its immutable Job snapshot and provenance actually
known from that snapshot.

The cross-database order is deliberate:

1. JobStore commits the reservation.
2. Native Storage ensures the reserved Run and commits its terminal/import
   state.
3. JobStore atomically publishes the same RunId with the observed terminal
   Job state.

A crash after step 1 leaves an unpublished reservation that startup can safely
reconcile. A crash after native Run creation but before finalization leaves a
staged Run; startup finalizes it according to the observed Job outcome. A crash
after native terminal/import commit but before step 3 is recovered from the
native Run's canonical JobId, RunId, immutable runner snapshot and terminal
status. A completed native Run is never downgraded or rewritten. `importing`
Jobs replay the same immutable import and reservation; native idempotency
prevents a second Run.

Startup opens native Storage first, so native schema migration and integrity
checks remain authoritative. Import, ensure, reconcile and terminal commands
use the bounded NUL-delimited native protocol v2; the native CLI rejects an
unknown protocol version before opening or mutating storage. Startup then
reconciles JobStore reservations against native Run metadata before admitting
new work. A legacy import Run is promoted
to a canonical Job link only when JobId, RunId, source, terminal state and the
entire immutable runner snapshot agree. Orphaned, duplicated or ambiguous
runner-backed links fail closed. Offline imports without runner evidence remain
offline imports and are not guessed to be Jobs. The JobStore v3-to-v4 table
rebuild is transactional, preserves row identities and reservations, and
allows RunId publication for terminal measurement outcomes without changing
historical timestamps.

Native Run creation writes provenance and normalized tags together with the
Run row. Report context supplies git revision/branch/dirty state and available
machine, OS, architecture, compiler, CPU and GPU metadata; the immutable
RunConfig supplies preset identity, revision and build profile. The import
protocol trims and NFC-normalizes tag values; native Storage trims and
lowercases ASCII keys, validates the bounded UTF-8 keys/values, collapses
duplicate normalized pairs, and derives canonical JSON mapping each key to a
sorted value array. It inserts the normalized `run_tags` rows in the same
transaction as the Run. The v2 history filters consume those native tag rows.
A SQL NULL tag projection means unknown; an explicit empty tag set is stored as
`[]`, while non-empty tags use the canonical key-to-sorted-values object.
Unknown values are left null; no host, compiler, git state or tag is inferred.

The v2 history/detail/sample/artifact reads remain read-only projections.
The legacy v1 Runs projection remains unchanged; Job lifecycle publication does
not backfill or synthesize fields in old Runs.

## Numeric Run Comparison API

POST /api/v1/comparisons/query accepts ordered selected_run_ids (2–10 unique Run UUIDs), with optional case_keys and metric_ids filters (up to 100 values each). Case filters use the canonical JSON pair [benchmark name, time source]. The result preserves selected Run order and returns the union of measured case/metric rows found in those Runs. Missing cases and metrics have null values and typed statuses, never zero. Manual comparisons do not require matching platform, build, machine or other environment provenance.

Schema version 1 uses arithmetic mean over raw metric_samples repetitions for each Run/case/metric. Persisted metric_aggregates rows are never included in the sample set, so a stored mean cannot be counted twice. A descriptor that does not allow mean yields unsupported_aggregation rather than a substituted statistic; an aggregate-only observation without raw repetitions is reported as no_repetitions. Values use the descriptor's canonical unit. The response includes sample count, optimization direction, all exact ties, absolute delta and percentage delta; percentage delta is null when the best value is zero. Neutral descriptors have no winner. Means use exact accumulation of stored binary64 values and one correctly rounded conversion. If an absolute or percentage delta is outside the finite binary64 range, the query returns HTTP 422 `comparison_numeric_range`; non-finite JSON numbers are never emitted.

Rows are aligned by canonical case key, metric ID, canonical unit and source/dimension from the immutable Run metric snapshot. Environment differences are not compatibility gates. The stored metric group path is projected to subsystem, benchmark, case (including time source), and metric.

The query opens native storage read-only and uses parameterized SQL. Bounds: 10 Runs, 100 filter values per dimension, 50,000 case rows, 50,000 raw repetitions, 5,000 aggregate rows, 5,000 result rows, 1 MiB JSON response and a shared 5,000,000-op SQLite virtual-machine budget per request. Case and sample reads use the native `(run_id, case_key)` and `(run_id, case_key, metric_id)` lookup indexes; SQL does not sort intermediate result sets. Each bounded result is fetched at most limit + 1, then sorted deterministically in application memory. Sparse filters that require excessive index traversal are interrupted by the SQLite progress handler and return typed HTTP 413 rather than running without a work bound. Native schema, existing v1/v2 routes and frontend contracts are unchanged.
