import unittest

from admission import Revision
from github_admission import (
    matches_run,
    parse_decision,
    policy_changed,
    report,
    verified_checkout,
)

HEAD = "a" * 40
BASE = "b" * 40
CANDIDATE = "c" * 40
TREE = "d" * 40
REVISION = Revision(HEAD, BASE)


def run(run_id=10, path=".github/workflows/ci.yml", base=BASE):
    return {
        "id": run_id,
        "path": path,
        "event": "pull_request",
        "head_sha": HEAD,
        "run_attempt": 2,
        "pull_requests": [
            {
                "number": 7,
                "head": {"sha": HEAD},
                "base": {"sha": base, "repo": {"id": 123}},
            }
        ],
    }


def comment(actor=42, operation="accept", base=BASE):
    return {
        "id": 1,
        "user": {"id": actor},
        "created_at": "2026-01-01T00:00:00Z",
        "updated_at": "2026-01-01T00:00:00Z",
        "body": (
            f"/ci {operation} CI/Small / Linux\nhead: {HEAD}"
            f"\nbase: {base}\nreason: Known issue"
        ),
    }


class FakeGitHub:
    def __init__(self):
        self.pr = {
            "state": "open",
            "head": {"sha": HEAD},
            "base": {"sha": BASE, "ref": "main"},
            "changed_files": 1,
            "merge_commit_sha": CANDIDATE,
        }
        self.runs = [run()]
        self.comments = [comment()]
        self.files = [{"filename": "math/matrix.cpp"}]
        self.artifacts = []
        self.raw_revision = None
        self.jobs = [
            {
                "name": "Small / Linux",
                "status": "completed",
                "conclusion": "failure",
                "id": 9,
                "html_url": "https://github.com/example/job/9",
            }
        ]

    def get(self, path):
        if path == "":
            return {"id": 123, "owner": {"id": 42}}
        if path == "/pulls/7":
            return self.pr
        if path == f"/git/commits/{CANDIDATE}":
            return {
                "sha": CANDIDATE,
                "tree": {"sha": TREE},
                "parents": [{"sha": BASE}, {"sha": HEAD}],
            }
        if path == f"/git/commits/{HEAD}":
            return {"tree": {"sha": TREE}}
        if path == "/git/ref/heads/main":
            return {"object": {"sha": BASE}}
        raise AssertionError(path)

    def revision_artifact(self, artifact_id):
        return self.raw_revision

    def pages(self, path, key=None):
        if path.startswith("/actions/runs?"):
            return iter(self.runs)
        if path == "/actions/runs/10/artifacts":
            return iter(self.artifacts)
        if path == "/actions/runs/10/attempts/2/jobs":
            return iter(self.jobs)
        if path == "/issues/7/comments":
            return iter(self.comments)
        if path == "/pulls/7/files":
            return iter(self.files)
        raise AssertionError(path)


class GitHubAdmissionTests(unittest.TestCase):
    def test_exact_run(self):
        self.assertTrue(matches_run(run(), REVISION, 7, 123))
        self.assertFalse(matches_run(run(base="c" * 40), REVISION, 7, 123))
        self.assertFalse(matches_run(run(), REVISION, 8, 123))
        self.assertFalse(matches_run(run(), REVISION, 7, 456))
        self.assertFalse(
            matches_run(run(path=".github/workflows/spoof.yml"), REVISION, 7, 123)
        )

    def test_success_without_exact_checkout_is_blocked(self):
        api = FakeGitHub()
        api.jobs[0]["conclusion"] = "success"
        api.comments = []
        result = report(api, 7)
        block = "CI/Small / Linux"
        self.assertEqual(result["blocks"][block]["execution"], "BLOCKED")
        self.assertEqual(result["sources"][block]["raw_execution"], "PASS")
        self.assertFalse(result["sources"][block]["checkout_verified"])

    def test_exact_checkout_proof(self):
        api = FakeGitHub()
        api.jobs[0]["conclusion"] = "success"
        api.comments = []
        api.artifacts = [
            {"id": 123, "name": "ci-revision-small-linux-2", "expired": False}
        ]
        api.raw_revision = (
            f"HEAD={CANDIDATE}\nParents={BASE} {HEAD}\nEventSHA={CANDIDATE}\n"
            "Run=10\nAttempt=2\nJob=small-linux\n"
        )
        result = report(api, 7)
        block = "CI/Small / Linux"
        self.assertEqual(result["candidate"], CANDIDATE)
        self.assertEqual(result["blocks"][block]["execution"], "PASS")
        self.assertTrue(result["sources"][block]["checkout_verified"])
        api.raw_revision = api.raw_revision.replace("Attempt=2", "Attempt=1")
        self.assertEqual(report(api, 7)["blocks"][block]["execution"], "BLOCKED")

    def test_benchmark_head_tree_must_match_candidate(self):
        raw = (
            f"HEAD={HEAD}\nParents=\nEventSHA={CANDIDATE}\n"
            "Run=10\nAttempt=2\nJob=benchmark-catalog-linux\n"
        )
        block = "CI/Benchmark catalog / Linux"
        self.assertTrue(verified_checkout(raw, block, run(), REVISION, CANDIDATE, True))
        self.assertFalse(
            verified_checkout(raw, block, run(), REVISION, CANDIDATE, False)
        )

    def test_candidate_changed(self):
        api = FakeGitHub()
        api.pr["base"]["sha"] = "e" * 40
        with self.assertRaises(RuntimeError):
            report(api, 7)

    def test_owner_and_revision(self):
        self.assertIsNotNone(parse_decision(comment(), REVISION, 42))
        self.assertIsNone(parse_decision(comment(actor=99), REVISION, 42))
        self.assertIsNone(parse_decision(comment(base="c" * 40), REVISION, 42))

    def test_edited_command_rejected(self):
        item = comment()
        item["updated_at"] = "2026-01-02T00:00:00Z"
        self.assertIsNone(parse_decision(item, REVISION, 42))

    def test_policy_rename(self):
        self.assertTrue(
            policy_changed(
                [
                    {
                        "filename": "unrelated.txt",
                        "previous_filename": ".github/workflows/ci.yml",
                    }
                ]
            )
        )

    def test_failed_job_remains_failed(self):
        result = report(FakeGitHub(), 7)
        block = result["blocks"]["CI/Small / Linux"]
        self.assertEqual(block["execution"], "FAIL")
        self.assertEqual(block["admission"], "WAIVED")
        self.assertFalse(result["admitted"])
        self.assertEqual(result["sources"]["CI/Small / Linux"]["attempt"], 2)

    def test_missing_coverage(self):
        api = FakeGitHub()
        api.pr["changed_files"] = 2
        self.assertFalse(report(api, 7)["policy_integrity"])

    def test_revocation(self):
        api = FakeGitHub()
        revoked = comment(operation="revoke")
        revoked["id"] = 2
        api.comments.append(revoked)
        self.assertEqual(
            report(api, 7)["blocks"]["CI/Small / Linux"]["admission"], "PENDING"
        )

    def test_stale_evidence_not_admitted(self):
        api = FakeGitHub()
        api.runs = [run(base="c" * 40)]
        api.comments = []
        block = report(api, 7)["blocks"]["CI/Small / Linux"]
        self.assertEqual(block["execution"], "NOT_RUN")
        self.assertEqual(block["admission"], "PENDING")


if __name__ == "__main__":
    unittest.main()
