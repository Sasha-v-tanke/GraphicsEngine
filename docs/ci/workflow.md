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
identity blocks a PASS; the raw job conclusion is retained separately. Changes to CI policy paths are
flagged as policy integrity failures rather than accepted as an ordinary
test failure. Such infrastructure changes need a separately reviewed
bootstrap procedure.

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
4. Configure a protected admission mechanism and a narrowly scoped,
   owner-only quality-rule bypass if required. Preserve squash-only PRs,
   deletion/force-push protection and review-thread resolution.
5. Merge Queue requires an organization-owned repository. GraphicsEngine
   is currently user-owned; merge-group triggers are future compatibility,
   not a deployable queue here. For this repository, use an independently
   authenticated merge controller as the exclusive normal merge actor,
   serializing admission and merge, and validate it against the actual
   strict current-base protection before replacing any existing checks.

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
