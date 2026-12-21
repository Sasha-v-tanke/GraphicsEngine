"""Collect revision-bound CI evidence and publish an advisory admission status."""

import argparse
import io
import json
import os
import re
import urllib.error
import urllib.request
import zipfile
from collections.abc import Iterable, Iterator
from typing import Any

from admission import Decision, Revision, admitted, evaluate

WORKFLOWS = {
    ".github/workflows/ci.yml": (
        "CI",
        (
            "Small / Linux",
            "ASan + UBSan / Linux",
            "Benchmark catalog / Linux",
            "Vulkan compute / Linux (lavapipe)",
            "Medium / MacOS",
            "Heavy / MacOS",
        ),
    ),
    ".github/workflows/codeql.yml": ("CodeQL", ("CodeQL / C++",)),
    ".github/workflows/performance-hub-backend.yml": (
        "Performance Hub backend",
        ("backend",),
    ),
    ".github/workflows/performance-hub-frontend.yml": (
        "Performance Hub frontend",
        ("frontend",),
    ),
    ".github/workflows/ci-infrastructure.yml": (
        "CI infrastructure",
        ("CI infrastructure / unit tests",),
    ),
}
CONCLUSIONS = {
    "success": "PASS",
    "failure": "FAIL",
    "cancelled": "CANCELLED",
    "skipped": "NOT_RUN",
    "timed_out": "FAIL",
    "action_required": "BLOCKED",
}
STATUS_CONTEXT = "CI / admission (advisory)"
JOB_KEYS = {
    "CI/Small / Linux": "small-linux",
    "CI/ASan + UBSan / Linux": "sanitizers-linux",
    "CI/Benchmark catalog / Linux": "benchmark-catalog-linux",
    "CI/Vulkan compute / Linux (lavapipe)": "vulkan-compute-linux",
    "CI/Medium / MacOS": "medium-macos",
    "CI/Heavy / MacOS": "heavy-macos",
    "CodeQL/CodeQL / C++": "analyze",
    "Performance Hub backend/backend": "backend",
    "Performance Hub frontend/frontend": "frontend",
    "CI infrastructure/CI infrastructure / unit tests": "unit-tests",
}
BENCHMARK_BLOCK = "CI/Benchmark catalog / Linux"


class GitHub:
    def __init__(self, repository: str, token: str) -> None:
        if not re.fullmatch(r"[A-Za-z0-9_.-]+/[A-Za-z0-9_.-]+", repository):
            raise ValueError("Invalid repository")
        self.root = "https://api.github.com/repos/" + repository
        self.token = token

    def request(
        self,
        path: str,
        payload: dict[str, Any] | None = None,
        *,
        method: str | None = None,
    ) -> Any:
        data = json.dumps(payload).encode() if payload is not None else None
        request = urllib.request.Request(
            self.root + path,
            data=data,
            method=method,
            headers={
                "Authorization": "Bearer " + self.token,
                "Accept": "application/vnd.github+json",
                "Content-Type": "application/json",
                "X-GitHub-Api-Version": "2022-11-28",
            },
        )
        with urllib.request.urlopen(request, timeout=30) as response:
            return json.load(response)

    def revision_artifact(self, artifact_id: int) -> str | None:
        request = urllib.request.Request(
            f"{self.root}/actions/artifacts/{artifact_id}/zip"
        )
        # The signed artifact URL is on another host. Do not forward the token.
        request.add_unredirected_header("Authorization", "Bearer " + self.token)
        try:
            with urllib.request.urlopen(request, timeout=30) as response:
                data = response.read(65537)
            if len(data) > 65536:
                return None
            with zipfile.ZipFile(io.BytesIO(data)) as archive:
                if archive.namelist() != ["revision.txt"]:
                    return None
                info = archive.getinfo("revision.txt")
                if info.file_size > 2048:
                    return None
                return archive.read(info).decode("utf-8")
        except urllib.error.HTTPError as error:
            if error.code not in {404, 410}:
                raise
            return None
        except (ValueError, RuntimeError, zipfile.BadZipFile):
            return None

    def get(self, path: str) -> Any:
        return self.request(path)

    def pages(self, path: str, key: str | None = None) -> Iterator[dict[str, Any]]:
        separator = "&" if "?" in path else "?"
        for page in range(1, 101):
            data = self.get(f"{path}{separator}per_page=100&page={page}")
            items = data[key] if key else data
            yield from items
            if len(items) < 100:
                return
        raise RuntimeError("Pagination limit exceeded")


def parse_decision(
    comment: dict[str, Any], revision: Revision, owner_id: int
) -> Decision | None:
    if (comment.get("user") or {}).get("id") != owner_id:
        return None
    if comment["created_at"] != comment["updated_at"]:
        return None
    match = re.fullmatch(
        r"/ci (accept|revoke) ([^\n]+)\nhead: ([0-9a-f]{40})\nbase: ([0-9a-f]{40})\nreason: (.+)",
        comment["body"].strip(),
        re.DOTALL,
    )
    if not match:
        return None
    operation, block, head, base, reason = match.groups()
    if Revision(head, base) != revision or not reason.strip():
        return None
    return Decision(revision, block.strip(), owner_id, reason.strip(), operation)


def matches_run(
    run: dict[str, Any], revision: Revision, number: int, repository_id: int
) -> bool:
    return (
        run.get("path") in WORKFLOWS
        and run.get("head_sha") == revision.head
        and run.get("event") == "pull_request"
        and any(
            item.get("number") == number
            and item.get("head", {}).get("sha") == revision.head
            and item.get("base", {}).get("sha") == revision.base
            and item.get("base", {}).get("repo", {}).get("id") == repository_id
            for item in run.get("pull_requests", [])
        )
    )


def policy_changed(files: Iterable[dict[str, Any]]) -> bool:
    return any(
        name.startswith((".github/", "tools/ci/", "tools/formatter/", "tests/common/"))
        or name.startswith("tests/test_") and name.endswith(".sh")
        or name in {"tests/run_sanitizers.sh", "CMakePresets.json"}
        for item in files
        for name in (item["filename"], item.get("previous_filename", ""))
    )


def candidate_commit(
    api: GitHub, pr: dict[str, Any], revision: Revision
) -> dict[str, Any]:
    candidate = pr.get("merge_commit_sha")
    if not candidate or not re.fullmatch(r"[0-9a-f]{40}", candidate):
        raise RuntimeError("Merge candidate unavailable")
    commit = api.get(f"/git/commits/{candidate}")
    if (
        commit["sha"] != candidate
        or [parent["sha"] for parent in commit["parents"]]
        != [revision.base, revision.head]
        or api.get("/git/ref/heads/main")["object"]["sha"] != revision.base
    ):
        raise RuntimeError("Merge candidate does not match current revision")
    return commit


def verified_checkout(
    raw: str | None,
    block: str,
    run: dict[str, Any],
    revision: Revision,
    candidate: str,
    head_tree_matches: bool,
) -> bool:
    if raw is None:
        return False
    expected = {
        "HEAD": revision.head if block == BENCHMARK_BLOCK else candidate,
        "EventSHA": candidate,
        "Run": str(run["id"]),
        "Attempt": str(run["run_attempt"]),
        "Job": JOB_KEYS[block],
    }
    try:
        pairs = [line.split("=", 1) for line in raw.splitlines()]
        values = dict(pairs)
    except ValueError:
        return False
    if len(pairs) != len(values) or set(values) != set(expected) | {"Parents"}:
        return False
    if any(values[key] != value for key, value in expected.items()):
        return False
    if block == BENCHMARK_BLOCK:
        return head_tree_matches
    return values["Parents"] == f"{revision.base} {revision.head}"


def report(
    api: GitHub, number: int, *, include_comments: bool = True
) -> dict[str, Any]:
    pr = api.get(f"/pulls/{number}")
    if pr["state"] != "open" or pr["base"]["ref"] != "main":
        raise ValueError("Only open PRs targeting main are supported")
    revision = Revision(pr["head"]["sha"], pr["base"]["sha"])
    candidate = candidate_commit(api, pr, revision)
    candidate_sha = candidate["sha"]
    head_tree_matches = (
        api.get(f"/git/commits/{revision.head}")["tree"]["sha"]
        == candidate["tree"]["sha"]
    )
    repository = api.get("")
    owner_id = repository["owner"]["id"]
    required = [
        f"{workflow}/{job}" for workflow, jobs in WORKFLOWS.values() for job in jobs
    ]
    evidence = {}
    sources = {}
    runs = list(api.pages(f"/actions/runs?head_sha={revision.head}", "workflow_runs"))
    seen = set()
    for run in sorted(runs, key=lambda item: item["id"], reverse=True):
        if not matches_run(run, revision, number, repository["id"]):
            continue
        path = run["path"]
        if path in seen:
            continue
        seen.add(path)
        workflow, expected = WORKFLOWS[path]
        artifacts = list(api.pages(f"/actions/runs/{run['id']}/artifacts", "artifacts"))
        for job in api.pages(
            f"/actions/runs/{run['id']}/attempts/{run['run_attempt']}/jobs", "jobs"
        ):
            block = f"{workflow}/{job['name']}"
            if job["name"] not in expected:
                continue
            if block in evidence:
                raise RuntimeError("Duplicate expected job")
            execution = (
                CONCLUSIONS.get(job["conclusion"], "BLOCKED")
                if job["status"] == "completed"
                else "RUNNING"
            )
            name = f"ci-revision-{JOB_KEYS[block]}-{run['run_attempt']}"
            matches = [
                artifact
                for artifact in artifacts
                if artifact["name"] == name and not artifact["expired"]
            ]
            raw = api.revision_artifact(matches[0]["id"]) if len(matches) == 1 else None
            verified = verified_checkout(
                raw, block, run, revision, candidate_sha, head_tree_matches
            )
            evidence[block] = (
                "BLOCKED" if execution == "PASS" and not verified else execution
            )
            sources[block] = {
                "run_id": run["id"],
                "attempt": run["run_attempt"],
                "job_id": job["id"],
                "url": job["html_url"],
                "raw_execution": execution,
                "checkout_verified": verified,
                "artifact_id": matches[0]["id"] if len(matches) == 1 else None,
            }
    decisions = []
    audit = []
    comments = api.pages(f"/issues/{number}/comments") if include_comments else ()
    for comment in sorted(comments, key=lambda item: item["id"]):
        decision = parse_decision(comment, revision, owner_id)
        if decision and decision.block in required:
            decisions.append(decision)
            audit.append(
                {
                    "comment_id": comment["id"],
                    "actor_id": owner_id,
                    "created_at": comment["created_at"],
                    "block": decision.block,
                    "operation": decision.operation,
                    "reason": decision.reason,
                }
            )
    files = list(api.pages(f"/pulls/{number}/files"))
    # GitHub's PR file API caps results at 3000 files.
    integrity = len(files) == pr["changed_files"] and not policy_changed(files)
    result = evaluate(revision, required, evidence, decisions, owner_id)
    current = api.get(f"/pulls/{number}")
    if (
        current["state"] != "open"
        or current["head"]["sha"] != revision.head
        or current["base"]["sha"] != revision.base
        or current.get("merge_commit_sha") != candidate_sha
        or api.get("/git/ref/heads/main")["object"]["sha"] != revision.base
    ):
        raise RuntimeError("PR revision changed during report")
    return {
        "head": revision.head,
        "base": revision.base,
        "candidate": candidate_sha,
        "pr": number,
        "admitted": admitted(result) and integrity,
        "policy_integrity": integrity,
        "blocks": result,
        "sources": sources,
        "decisions": audit,
    }


def publish(api: GitHub, result: dict[str, Any]) -> None:
    if os.environ.get("GITHUB_REF") != "refs/heads/main":
        raise RuntimeError("Publication requires trusted main")
    revision = Revision(result["head"], result["base"])
    current = api.get(f"/pulls/{result['pr']}")
    if (
        current["state"] != "open"
        or current["base"]["ref"] != "main"
        or current["head"]["sha"] != revision.head
        or current["base"]["sha"] != revision.base
        or candidate_commit(api, current, revision)["sha"] != result["candidate"]
    ):
        raise RuntimeError("Admission report is stale")
    api.request(
        f"/statuses/{result['candidate']}",
        {
            "state": "success" if result["admitted"] else "failure",
            "context": STATUS_CONTEXT,
            "description": (
                "All blocks admitted"
                if result["admitted"]
                else "Pending blocks or CI policy changes"
            ),
            "target_url": (
                os.environ["GITHUB_SERVER_URL"]
                + "/"
                + os.environ["GITHUB_REPOSITORY"]
                + "/actions/runs/"
                + os.environ["GITHUB_RUN_ID"]
            ),
        },
    )


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--pr", type=int)
    parser.add_argument("--publish", action="store_true")
    args = parser.parse_args()
    api = GitHub(os.environ["GITHUB_REPOSITORY"], os.environ["GITHUB_TOKEN"])
    numbers = (
        [args.pr]
        if args.pr
        else [pr["number"] for pr in api.pages("/pulls?state=open&base=main")]
    )
    reports = []
    for number in numbers:
        result = report(api, number)
        if args.publish:
            publish(api, result)
        reports.append(result)
    print(json.dumps(reports, indent=2))


if __name__ == "__main__":
    main()
