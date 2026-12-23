# Git workflow and CI

CI is independent of task assignment and agent orchestration. The source of
truth for execution remains the GitHub Actions job, its tested revision and
its artifacts. An owner decision changes admission, not execution.

## Run profiles

The ordinary PR run retains Small/Linux, sanitizers, benchmark catalog,
Vulkan/lavapipe and Medium/macOS. The `ci-full` label also requests
Heavy/macOS on that PR. Adding or removing a label triggers a fresh CI run.
Main pushes and merge-group candidates run all six blocks.

Use Actions > CI > Run workflow to select `fast`, `full` or an individual
job. The default manual profile remains `heavy-macos`. Manual runs are
diagnostic: they do not prove the integration revision and are not silently
credited to a PR. Performance Hub frontend/backend, CodeQL and CI
infrastructure have separate workflows. The Hub workflows run for all PRs
and integration candidates; their main-push path filters remain intact.

CMake/CTest presets and the existing test commands remain authoritative.
CTest selections fail if no tests are registered. Raw logs, JUnit XML,
checkout SHA/parents and run identity are uploaded even on failure when
available. A small checkout identity artifact is uploaded before tests.
Parents are read from the raw Git object, including in shallow clones. Missing evidence is not a successful test. Compiler-object
caches are scoped by platform, job, build configuration and revision;
entire build trees are not cached.

## Owner decisions

Once Admission report is present on main, open the PR's comments and
create a new comment with exactly this form, using the full current SHAs
from the report (not the synthetic merge SHA):

```text
/ci accept CI/Heavy / MacOS
head: 1111111111111111111111111111111111111111
base: 2222222222222222222222222222222222222222
reason: Explain the specific risk and why it is accepted.
```

Replace `accept` with `revoke` to revoke the decision for that block. The
block names are listed in the JSON report; the syntax applies to every
inventory block, including compilation-related, sanitizer and CodeQL jobs.
Missing, failed, cancelled and running jobs may be accepted, but their
execution status remains unchanged. An accepted failing job is WAIVED,
not PASS. Other blocks must still pass or be accepted independently.
A new head or base invalidates old decisions. Edited comments are ignored;
create a fresh comment instead. Deleting a comment removes it from future
evaluation. Historical report artifacts retain prior snapshots only for
their retention lifetime. This is not an immutable audit log.

Only comments with the repository owner's numeric GitHub identity are
eligible. GitHub cannot distinguish the human owner from an integration
authenticated as that same identity. Implementers must not use owner
credentials to accept their own checks. Separate human credentials or
a dedicated approval service are needed for a technical separation.

The reporter uses main's trusted code, never PR checkout or execution in
its write-capable job. It accepts PR runs only with exact head, base and PR
identity, expected workflow paths and latest run attempts. It records
job URLs and owner decision IDs. Successful execution alone is not proof
of the current integration: the reporter validates the exact synthetic merge
commit's parents, run ID, attempt and job identity. The benchmark catalog
intentionally checks out the PR head; its result can be credited to the
candidate only if their Git trees match. Missing or mismatched checkout
identity blocks a PASS. The raw job conclusion is retained separately.
The reporter rechecks selected run IDs and attempt numbers after collecting
evidence. A new attempt supersedes the old one even before jobs or artifacts
appear.

Policy integrity checks both names of a renamed file and requires a complete
PR file list. Changes to these paths require a separately reviewed bootstrap:

- `.github/` and `tools/ci/` for workflows, actions, CodeQL, evidence and
  admission.
- `CMakeLists.txt`, CMake scripts and templates (`*.cmake`, `*.cmake.in`),
  and CMake presets. This includes `tests/tests.cmake`, per-module test
  registration, labels, CTest configuration, sanitizer flags, dependencies
  and installed consumer builds.
- Test shell scripts and `tests/common/` for CTest selection, exclusions
  and skips, plus `tools/formatter/`, Clang, EditorConfig and ShellCheck
  configuration.
- Python tooling and test discovery configuration (`pyproject.toml`, Ruff
  configuration, pytest configuration and `conftest.py`), the backend Python
  dependency lock, and the Hub frontend package, npm, ESLint, TypeScript,
  Vite and Vitest configuration.

If a PR has an unavailable or stale candidate, an API failure or a failed
status publication, its JSON entry records `BLOCKED`, the stage and the
error. The reporter still processes the other PRs and exits unsuccessfully
after writing the batch. A blocked entry does not publish a success or
overwrite a status on an unverified candidate. Authentication failures and
integrity errors such as duplicate expected jobs fail the run directly.

## Admission status and rollout

`CI / admission (advisory)` is an advisory status on the exact synthetic
merge candidate, never the PR head. It is
automatically recomputed for open main-targeting PRs after relevant workflow
runs, PR updates, owner comments and main pushes. It can also be refreshed
manually. A missing or invalid report is not permission to merge.

Do NOT configure this status as the sole required check yet. Publishing only on a verified merge candidate avoids reusing a status on
an unchanged PR head after the base changes. It does not make comment
revocation atomic with merging. The GitHub Actions
app identity is shared across workflows, and comments/artifacts are not
immutable. A privileged independent integration or protected required
workflow, plus integration-candidate enforcement and tested revocation,
are prerequisites for using an aggregate status as the exclusive gate.

The existing active Protect main ruleset (23476823) requires Small/Linux,
ASan+UBSan/Linux, Medium/macOS and CodeQL code-scanning thresholds, with
strict current-base status checks and no bypass actors. None of these
settings is changed by the branch. A WAIVED advisory report alone cannot
bypass these rules.

Recommended rollout:
1. Independently review and validate the changes on a full PR and a
   disposable integration candidate. Keep the existing ruleset active.
2. Merge the reviewed bootstrap using the existing protection.
3. Exercise the reporter from main with a test PR, positive and negative
   owner decisions, unauthorized comments, revocation and base changes.
4. Configure the protected admission mechanism with independent native
   reviews and the existing strict required checks and CodeQL thresholds.
5. Merge Queue requires an organization-owned repository. GraphicsEngine
   is currently user-owned; merge-group triggers are future compatibility,
   not a deployable queue here. For this repository, use an independently
   authenticated merge controller as the exclusive normal merge actor,
   serializing its own writes, and validate it against the actual strict
   current-base protection before enabling protected merges.

Changing repository rulesets requires administration access that the
current GitHub connector cannot use. The main ruleset is visible at
https://github.com/Sasha-v-tanke/GraphicsEngine/rules/23476823.

## Performance

The catalog job publishes typed ECS benchmark JSON alongside its revision
identity. On a stable machine, repeat exact cases, retain Google Benchmark
median aggregates and choose an approved baseline. Compare locally:

```sh
python3 tools/ci/performance.py --baseline baseline.json --candidate candidate.json --threshold-percent 10
```

The example threshold is illustrative, not project policy. Exit 0 is
PASS, 1 regression, 2 BLOCKED (invalid or incompatible evidence). Missing
cases, duplicate medians, incompatible benchmark contexts and invalid
timings do not pass. The Performance comparison workflow downloads
explicit run/attempt artifacts and preserves inputs and comparison.
Hosted runners are diagnostic, not stable performance baselines; no
automatic performance enforcement or automatic baseline replacement is
enabled. Performance Hub remains the measurement and history subsystem.

## SDK packages

SDK package builds release-configured Vulkan/GLFW SDK candidates on Linux
and macOS, runs the installed-package consumer test, then archives the
install tree with SHA-256 and revision identity. It is triggered manually,
for package-related PR changes, and for version tags. The artifacts are
release candidates, not an automatically published GitHub Release.
Review both platform packages and their test evidence before publication.

Specialized physical GPU runners and a dedicated performance baseline
machine are outside the repository configuration. Their absence must be
reported as unavailable coverage, not substituted with lavapipe or
unrelated CPU tests.

## Protected controller (administrative activation required)

The separate `Protected admission controller` workflow is the enforcement
path for a user-owned repository without a Merge Queue. It runs only on
trusted main, serializes operations, checks the current synthetic candidate,
and uses an independently installed GitHub App. Comments remain advisory
and are never consulted by the protected controller. A signed owner decision
is bound to the repository, PR, head, base, candidate, block, execution
evidence and the previous decision for that block. It expires within 24
hours; a rerun, changed candidate, revocation or key rotation invalidates an
acceptance. The original execution result is never changed.

Before provisioning, keep Protect main active. The owner must configure:

1. A dedicated repository-only GitHub App, with Actions read, Administration
   read, Contents write and Pull requests write. Do not share its key with
   implementation agents. Do not grant the App administration write.
2. A GitHub environment named `ci-admission-controller`, with deployment
   branches restricted to **main only**, containing the environment secret
   `CI_ADMISSION_APP_PRIVATE_KEY`. Configure the following environment
   variables: `CI_ADMISSION_APP_ID`, `CI_OWNER_PUBLIC_KEY` (PEM public key),
   `CI_MAIN_WRITER_RULESET`, `CI_MAIN_CORE_RULESET`,
   `CI_LEDGER_WRITER_RULESET`, `CI_LEDGER_CORE_RULESET`, and
   `CI_RULESET_ATTESTATION` (see below).
3. Initialize the separate branch `ci-admission-ledger` with an empty
   `admission-ledger.jsonl`. Its core ruleset must prevent deletion and
   non-fast-forward updates without bypass actors. Its separate writer
   ruleset must restrict updates to the App alone (always bypass for that
   rule). Never replace the audit file or reset the branch.
4. Create a separate main writer ruleset that restricts updates to the App
   alone, with PR-only bypass for that rule. The active main core ruleset
   must have an empty bypass list, squash-only PRs, resolved review threads,
   linear history, and deletion and force-push protection. Require at least
   one approving review, dismissal of stale approvals on push and approval
   of the latest reviewable push by another person. Preserve strict
   current-base checks for Small / Linux, ASan + UBSan / Linux and
   Medium / MacOS, each sourced from GitHub Actions (App ID 15368), and the
   existing CodeQL thresholds. The controller refuses to start without
   these gates. The current Protect main rule has zero required approvals
   and needs an owner configuration change before provisioning.
5. Stage the initial activation in a maintenance window or a disposable
   repository with equivalent rules; the exclusive writer rule blocks
   ordinary merges immediately. Set repository variable
   `CI_ADMISSION_PROVISIONED=true`. Inspect the controller on a disposable
   PR before enabling writes. Only after an
   independently reviewed integration trial set environment variable
   `CI_ADMISSION_ENABLED=true`. In the trial, use equivalent native
   protections and test all-pass, optional failed/waived, revocation,
   unauthorized signature, stale review/head/base/attempt, native merge
   denial, API failure and audit retention. Keep the required checks active.

GitHub's read-only ruleset API may hide bypass actors. Using the
administrator's own authenticated CLI, fetch each of the four rulesets
from `/repos/OWNER/REPO/rulesets/ID`, verify the full bypass lists, then
store a JSON object mapping each numeric ID (as a string) to its full
response in the protected environment variable `CI_RULESET_ATTESTATION`.
For example, after exporting four responses to `ruleset-*.json`:

```sh
python3 -c 'import glob,json; r=[json.load(open(p)) for p in glob.glob("ruleset-*.json")]; print(json.dumps({str(x["id"]):x for x in r}))'
```

The controller compares the live rule IDs, names, conditions, rules,
enforcement and update timestamps to that administrator attestation,
and compares the actual bypass list whenever the API exposes it. If the
list is hidden, the approved snapshot supplies the list; this is an
explicit administrative trust boundary, not a direct observation of
hidden actors. Refresh the attestation after any ruleset edit and verify
the actual configuration before enabling writes. Do not grant the
controller administration write just to reveal bypass actors.

For owner signing, generate a separate EC key locally, never in the
controller or the agent's environment:

```sh
openssl ecparam -name prime256v1 -genkey -noout -out ci-owner.pem
openssl pkey -in ci-owner.pem -pubout -out ci-owner-public.pem
```

Upload only the public key as the environment variable. Run the workflow
with operation `inspect` and the PR number. From its output construct the
decision JSON with fields `repository_id`, `pr`, `head`, `base`, `candidate`,
`block`, `operation` (accept/revoke), `reason`, `previous` (null or the
reported event ID), `evidence` (the block's reported digest), `issued_at`
and `expires_at` (UTC ISO timestamps, at most 24 hours apart). Sign exactly
the canonical JSON bytes:

```sh
python3 -c 'import json,sys; print(json.dumps(json.load(sys.stdin),sort_keys=True,separators=(",",":"),ensure_ascii=True),end="")' < decision.json > decision.canonical.json
openssl dgst -sha256 -sign ci-owner.pem -out decision.sig decision.canonical.json
base64 < decision.sig | tr -d '\n'
```

Dispatch `decision` with the canonical JSON and detached base64 signature.
The controller validates the signature, expiry, current evidence and prior
event before appending the audit record. A signed revoke is an additional
record, not deletion. All decisions, signatures, key fingerprints, workflow
run IDs and merge intents/results are retained in the protected Git history.
A failed or ambiguous merge request must be investigated using the recorded
intent and native GitHub PR merge event; never retry blindly.

Fixture-only reconciliation is a test harness, not a production recovery path.
A fixture observation is independently supplied by the test and explicitly
labelled as fixture evidence; it is not proof of a GitHub merge. The owner-signed
reconciliation event binds the complete digest of the original merge intent,
repository/PR/revision identity, result, evidence digest and previous ledger
record. The verifier checks the existing owner-signature contract, exact
intent uniqueness, evidence identity, fixture event identity, current ledger
blob and replay/terminal-record constraints before appending to the existing
hash-chained ledger. Unknown, contradictory, unavailable or stale evidence
remains HOLD. A fixture reconciliation record never resolves a production
merge intent in the controller and never enables retry, merge, provisioning
or controller activation. Fixture keys and observations are restricted to
unit tests.

Ledger capacity
is deliberately bounded; stop and perform an independently audited migration
before the limit, rather than resetting or truncating history.

Dispatch `merge` with the exact PR number, head, base and candidate. The
controller uses the GitHub review API to find a submitted approval of that
exact head by a human account with write access or higher. It compares
numeric user IDs to exclude the PR author. Dismissed approvals, old
commits and later changes-requested reviews by the same reviewer are
ineligible. A change to the head requires fresh approval. Dispatching the
workflow alone grants no approval. GitHub also enforces its native review
rules when processing the squash request.

The controller rejects draft and policy-changing PRs. Blocks have separate
execution and admission states. Verified successful execution is `PASS`.
A current signed acceptance can mark another execution result `WAIVED`
without changing the original conclusion. Otherwise admission is `PENDING`.
The three native required checks must each have verified passing evidence.
A waiver cannot satisfy them or override native CodeQL enforcement.

Merge intent records the exact revisions, block evidence and decision IDs,
the approving review and the previous ledger blob. The controller compares
fresh evidence before and after the intent write, re-reads the ledger and
rulesets, and rechecks the PR, approval, latest run attempts and waiver
expiry before calling GitHub with the expected head. The Contents API rejects a stale ledger
blob on append. Merge and decision workflows share a concurrency group.
A signed revocation becomes effective when its ledger append succeeds.
Pending or cancelled dispatches do not record a decision.

GitHub's squash endpoint can enforce the head SHA and native rules at the
merge itself. It has no conditional arguments for custom evidence, ledger
state, base SHA or administrator attestation. External CI reruns, changes to
artifacts or rulesets and administrative writes can occur after the final
reads. The controller's additional evidence and waivers are checked at
those reads. The mandatory native gates remain effective at merge as long
as administrators keep the protections in place. The controller publishes
no reusable protected success status. See the [GitHub merge API](https://docs.github.com/en/rest/pulls/pulls#merge-a-pull-request)
and [ruleset parameters](https://docs.github.com/en/rest/repos/rules#get-a-repository-ruleset).

On API, ledger or configuration errors, inspect the run and durable audit
record before retrying. If the merge call timed out or its result could not
be appended, reconcile the intent against the GitHub PR merge event before
starting a new operation. If attestation drifts, keep protected writes
disabled until an administrator verifies the live rules. Controller policy
changes require a separately reviewed administrative bootstrap.

The new workflow is disabled until provisioning. Neither deployment nor an
end-to-end protected merge is established merely by merging this source code.
