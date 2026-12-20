"""Read-only admission report from trusted GitHub API metadata."""

import argparse
import json
import os
import re
import urllib.request

from admission import Decision, Revision, admitted, evaluate

WORKFLOWS = {
    "CI": ("Small / Linux", "ASan + UBSan / Linux", "Benchmark catalog / Linux",
           "Vulkan compute / Linux (lavapipe)", "Medium / MacOS", "Heavy / MacOS"),
    "CodeQL": ("CodeQL / C++",),
    "Performance Hub backend": ("backend",),
    "Performance Hub frontend": ("frontend",),
}
CONCLUSIONS = {"success": "PASS", "failure": "FAIL", "cancelled": "CANCELLED",
               "skipped": "NOT_RUN", "timed_out": "FAIL", "action_required": "BLOCKED"}


class GitHub:
    def __init__(self, repository, token):
        if not re.fullmatch(r"[A-Za-z0-9_.-]+/[A-Za-z0-9_.-]+", repository):
            raise ValueError("Invalid repository")
        self.root = "https://api.github.com/repos/" + repository
        self.token = token

    def get(self, path):
        request = urllib.request.Request(self.root + path, headers={
            "Authorization": "Bearer " + self.token,
            "Accept": "application/vnd.github+json",
            "X-GitHub-Api-Version": "2022-11-28",
        })
        with urllib.request.urlopen(request, timeout=30) as response:
            return json.load(response)

    def pages(self, path, key=None):
        separator = "&" if "?" in path else "?"
        for page in range(1, 101):
            data = self.get(f"{path}{separator}per_page=100&page={page}")
            items = data[key] if key else data
            yield from items
            if len(items) < 100:
                return
        raise RuntimeError("Pagination limit exceeded")


def parse_decision(comment, revision, owner_id):
    if comment["user"]["id"] != owner_id:
        return None
    if comment["created_at"] != comment["updated_at"]:
        return None
    match = re.fullmatch(
        r"/ci (accept|revoke) ([^\n]+)\nhead: ([0-9a-f]{40})\nbase: ([0-9a-f]{40})\nreason: (.+)",
        comment["body"].strip(), re.DOTALL,
    )
    if not match:
        return None
    operation, block, head, base, reason = match.groups()
    if Revision(head, base) != revision or not reason.strip():
        return None
    return Decision(revision, block.strip(), owner_id, reason.strip(), operation)


def report(api, number):
    pr = api.get(f"/pulls/{number}")
    revision = Revision(pr["head"]["sha"], pr["base"]["sha"])
    owner_id = api.get("")["owner"]["id"]
    required = [f"{workflow}/{job}" for workflow, jobs in WORKFLOWS.items() for job in jobs]
    evidence = {}
    sources = {}
    runs = list(api.pages(f"/actions/runs?head_sha={revision.head}", "workflow_runs"))
    for run in sorted(runs, key=lambda item: item["id"], reverse=True):
        if run["name"] not in WORKFLOWS or run["head_sha"] != revision.head:
            continue
        if run["event"] != "pull_request":
            continue
        if not any(
            item["number"] == number and item["base"]["sha"] == revision.base
            for item in run.get("pull_requests", [])
        ):
            continue
        for job in api.pages(
            f"/actions/runs/{run['id']}/attempts/{run['run_attempt']}/jobs", "jobs"
        ):
            block = f"{run['name']}/{job['name']}"
            if block not in required or block in evidence:
                continue
            evidence[block] = (
                CONCLUSIONS.get(job["conclusion"], "BLOCKED")
                if job["status"] == "completed" else "RUNNING"
            )
            sources[block] = {"run_id": run["id"], "attempt": run["run_attempt"],
                              "job_id": job["id"], "url": job["html_url"]}
    decisions = []
    audit = []
    for comment in sorted(api.pages(f"/issues/{number}/comments"), key=lambda item: item["id"]):
        decision = parse_decision(comment, revision, owner_id)
        if decision:
            decisions.append(decision)
            audit.append({"comment_id": comment["id"], "actor_id": owner_id,
                          "created_at": comment["created_at"], "block": decision.block,
                          "operation": decision.operation, "reason": decision.reason})
    result = evaluate(revision, required, evidence, decisions, owner_id)
    return {"head": revision.head, "base": revision.base, "pr": number,
            "admitted": admitted(result), "blocks": result, "sources": sources,
            "decisions": audit}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--pr", required=True, type=int)
    args = parser.parse_args()
    api = GitHub(os.environ["GITHUB_REPOSITORY"], os.environ["GITHUB_TOKEN"])
    print(json.dumps(report(api, args.pr), indent=2))


if __name__ == "__main__":
    main()
