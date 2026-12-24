"""Validate benchmark evidence against independently retrieved GitHub metadata."""

import argparse
import os
import re
from pathlib import Path
from typing import Any

from admission import Revision
from github_admission import (
    BENCHMARK_BLOCK,
    JOB_KEYS,
    WORKFLOWS,
    GitHub,
    verified_checkout,
)

CI_PATH = ".github/workflows/ci.yml"


def validate_provenance(
    raw: str,
    run: dict[str, Any],
    jobs: list[dict[str, Any]],
    event_commit: dict[str, Any],
    *,
    run_id: int,
    attempt: int,
    repository_id: int,
    baseline: bool,
) -> None:
    """Reject inconsistent evidence; inputs other than raw must come from GitHub.

    Fetch the exact attempt and its complete job inventory, and resolve the
    recorded EventSHA through the Git commit API. Do not use artifact metadata
    as the source of the expected run, attempt or repository identity.
    """
    workflow, _ = WORKFLOWS[CI_PATH]
    job_name = BENCHMARK_BLOCK.removeprefix(workflow + "/")
    if (
        run_id <= 0
        or attempt <= 0
        or run["id"] != run_id
        or run["run_attempt"] != attempt
        or run["path"] != CI_PATH
        or run["name"] != workflow
        or run["repository"]["id"] != repository_id
        or run["status"] != "completed"
    ):
        raise ValueError("Unexpected benchmark workflow or attempt")
    matches = [job for job in jobs if job["name"] == job_name]
    if len(matches) != 1:
        raise ValueError("Expected exactly one benchmark catalog job")
    job = matches[0]
    head = run["head_sha"]
    if (
        job["run_id"] != run_id
        or job["run_attempt"] != attempt
        or job["head_sha"] != head
        or job["status"] != "completed"
        or job["conclusion"] != "success"
    ):
        raise ValueError("Benchmark catalog job did not succeed for this attempt")

    event_sha = event_commit["sha"]
    if not re.fullmatch(r"[0-9a-f]{40}", event_sha):
        raise ValueError("Invalid event commit SHA")
    event = run["event"]
    baseline_run = (
        event in {"push", "workflow_dispatch"}
        and run["head_repository"]["id"] == repository_id
    )
    if baseline and not baseline_run:
        raise ValueError("Baseline must originate from an eligible repository run")
    if event == "pull_request":
        parents = [parent["sha"] for parent in event_commit["parents"]]
        if len(parents) != 2 or parents[1] != head:
            raise ValueError("Unexpected pull request event commit")
        base = parents[0]
        if not any(
            pr["head"]["sha"] == head
            and pr["base"]["sha"] == base
            and pr["base"]["ref"] == "main"
            and pr["base"]["repo"]["id"] == repository_id
            for pr in run["pull_requests"]
        ):
            raise ValueError("Event commit does not match run pull request")
    elif event in {"push", "workflow_dispatch", "merge_group"}:
        if event_sha != head:
            raise ValueError("Event commit does not match run head")
        base = head
    else:
        raise ValueError("Unsupported benchmark event")

    # Benchmark jobs check out the PR head, not the event merge commit.
    if not verified_checkout(
        raw, BENCHMARK_BLOCK, run, Revision(head, base), event_sha, True
    ):
        raise ValueError("Benchmark revision metadata mismatch")
    if JOB_KEYS[BENCHMARK_BLOCK] != "benchmark-catalog-linux":
        raise ValueError("Unexpected benchmark job key")


def verify_download(
    api: GitHub, raw: str, run_id: int, attempt: int, *, baseline: bool
) -> None:
    """Check downloaded metadata against the selected attempt and identity artifact."""
    if run_id <= 0 or attempt <= 0:
        raise ValueError("Invalid run or attempt")
    repository_id = api.get("")["id"]
    path = f"/actions/runs/{run_id}/attempts/{attempt}"
    run = api.get(path)
    jobs = list(api.pages(f"{path}/jobs", "jobs"))
    name = f"ci-revision-{JOB_KEYS[BENCHMARK_BLOCK]}-{attempt}"
    artifacts = [
        item
        for item in api.pages(f"/actions/runs/{run_id}/artifacts", "artifacts")
        if item["name"] == name and not item["expired"]
    ]
    if len(artifacts) != 1:
        raise ValueError("Expected exactly one revision identity artifact")
    identity = api.revision_artifact(artifacts[0]["id"])
    if identity is None or identity != raw:
        raise ValueError("Downloaded revision differs from identity artifact")
    event_shas = re.findall(r"^EventSHA=([0-9a-f]{40})$", identity, re.MULTILINE)
    if len(event_shas) != 1:
        raise ValueError("Missing or ambiguous event SHA")
    event_commit = api.get(f"/git/commits/{event_shas[0]}")
    validate_provenance(
        raw,
        run,
        jobs,
        event_commit,
        run_id=run_id,
        attempt=attempt,
        repository_id=repository_id,
        baseline=baseline,
    )


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--run", type=int, required=True)
    parser.add_argument("--attempt", type=int, required=True)
    parser.add_argument("--revision", type=Path, required=True)
    parser.add_argument("--source", choices=("baseline", "candidate"), required=True)
    args = parser.parse_args()
    api = GitHub(os.environ["GITHUB_REPOSITORY"], os.environ["GH_TOKEN"])
    verify_download(
        api,
        args.revision.read_text(encoding="utf-8"),
        args.run,
        args.attempt,
        baseline=args.source == "baseline",
    )


if __name__ == "__main__":
    main()
