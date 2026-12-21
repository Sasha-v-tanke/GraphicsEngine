"""Collect revision-bound CI evidence and publish an advisory admission status."""

import argparse
import json
import os
import re
import urllib.request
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


class GitHub:
    def __init__(self, repository: str, token: str) -> None:
        if not re.fullmatch(r"[A-Za-z0-9_.-]+/[A-Za-z0-9_.-]+", repository):
            raise ValueError("Invalid repository")
        self.root = "https://api.github.com/repos/" + repository
        self.token = token

    def request(self, path: str, payload: dict[str, Any] | None = None) -> Any:
        data = json.dumps(payload).encode() if payload is not None else None
        request = urllib.request.Request(
            self.root + path,
            data=data,
            headers={
                "Authorization": "Bearer " + self.token,
                "Accept": "application/vnd.github+json",
                "Content-Type": "application/json",
                "X-GitHub-Api-Version": "2022-11-28",
            },
        )
        with urllib.request.urlopen(request, timeout=30) as response:
            return json.load(response)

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
        name.startswith((".github/", "tools/ci/"))
        or name in {"tests/common/common.sh", "CMakePresets.json"}
        for item in files
        for name in (item["filename"], item.get("previous_filename", ""))
    )


def report(api: GitHub, number: int) -> dict[str, Any]:
    pr = api.get(f"/pulls/{number}")
    if pr["state"] != "open" or pr["base"]["ref"] != "main":
        raise ValueError("Only open PRs targeting main are supported")
    revision = Revision(pr["head"]["sha"], pr["base"]["sha"])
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
        for job in api.pages(
            f"/actions/runs/{run['id']}/attempts/{run['run_attempt']}/jobs", "jobs"
        ):
            block = f"{workflow}/{job['name']}"
            if job["name"] not in expected:
                continue
            if block in evidence:
                raise RuntimeError("Duplicate expected job")
            evidence[block] = (
                CONCLUSIONS.get(job["conclusion"], "BLOCKED")
                if job["status"] == "completed"
                else "RUNNING"
            )
            sources[block] = {
                "run_id": run["id"],
                "attempt": run["run_attempt"],
                "job_id": job["id"],
                "url": job["html_url"],
            }
    decisions = []
    audit = []
    for comment in sorted(
        api.pages(f"/issues/{number}/comments"), key=lambda item: item["id"]
    ):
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
    ):
        raise RuntimeError("PR revision changed during report")
    return {
        "head": revision.head,
        "base": revision.base,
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
    api.request(
        f"/statuses/{result['head']}",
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
