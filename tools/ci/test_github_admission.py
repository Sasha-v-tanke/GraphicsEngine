import unittest

from admission import Revision
from github_admission import matches_run, parse_decision, policy_changed, report

HEAD = "a" * 40
BASE = "b" * 40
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
        }
        self.runs = [run()]
        self.comments = [comment()]
        self.files = [{"filename": "math/matrix.cpp"}]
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
        raise AssertionError(path)

    def pages(self, path, key=None):
        if path.startswith("/actions/runs?"):
            return iter(self.runs)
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
