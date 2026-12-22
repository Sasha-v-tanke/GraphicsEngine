"""Regression tests for benchmark evidence provenance."""

import unittest
from unittest.mock import Mock

from benchmark_provenance import validate_provenance, verify_download
from github_admission import GitHub

HEAD = "a" * 40
BASE = "b" * 40
MERGE = "c" * 40


class BenchmarkProvenanceTests(unittest.TestCase):
    def setUp(self) -> None:
        self.run = {
            "id": 101,
            "run_attempt": 2,
            "path": ".github/workflows/ci.yml",
            "name": "CI",
            "repository": {"id": 42},
            "head_repository": {"id": 42},
            "head_branch": "main",
            "head_sha": HEAD,
            "event": "push",
            "status": "completed",
            "pull_requests": [],
        }
        self.jobs = [
            {
                "id": 501,
                "name": "Benchmark catalog / Linux",
                "run_id": 101,
                "run_attempt": 2,
                "head_sha": HEAD,
                "status": "completed",
                "conclusion": "success",
            }
        ]
        self.commit = {"sha": HEAD, "parents": [{"sha": BASE}]}
        self.raw = (
            f"HEAD={HEAD}\nParents={BASE}\nEventSHA={HEAD}\n"
            "Run=101\nAttempt=2\nJob=benchmark-catalog-linux\n"
        )

    def validate(self, *, baseline: bool = True) -> None:
        validate_provenance(
            self.raw,
            self.run,
            self.jobs,
            self.commit,
            run_id=101,
            attempt=2,
            repository_id=42,
            baseline=baseline,
        )

    def test_explicit_baseline(self) -> None:
        self.validate()
        self.run.update(event="workflow_dispatch", head_branch="release")
        self.validate()

    def test_pr_candidate(self) -> None:
        self.run.update(
            event="pull_request",
            head_branch="feature",
            pull_requests=[
                {
                    "head": {"sha": HEAD},
                    "base": {"sha": BASE, "ref": "main", "repo": {"id": 42}},
                }
            ],
        )
        self.commit = {
            "sha": MERGE,
            "parents": [{"sha": BASE}, {"sha": HEAD}],
        }
        self.raw = self.raw.replace(f"EventSHA={HEAD}", f"EventSHA={MERGE}")
        self.validate(baseline=False)
        self.raw = self.raw.replace(f"EventSHA={MERGE}", f"EventSHA={HEAD}")
        with self.assertRaisesRegex(ValueError, "metadata mismatch"):
            self.validate(baseline=False)

    def test_wrong_run_identity(self) -> None:
        for key, value in (
            ("path", ".github/workflows/other.yml"),
            ("name", "Other"),
            ("repository", {"id": 43}),
            ("id", 102),
            ("run_attempt", 3),
            ("status", "in_progress"),
        ):
            original = self.run[key]
            with (
                self.subTest(key=key),
                self.assertRaisesRegex(ValueError, "workflow or attempt"),
            ):
                self.run[key] = value
                self.validate()
            self.run[key] = original

    def test_wrong_job_identity(self) -> None:
        for key, value in (
            ("run_id", 102),
            ("run_attempt", 3),
            ("head_sha", BASE),
            ("status", "in_progress"),
            ("conclusion", "failure"),
            ("conclusion", "skipped"),
        ):
            original = self.jobs[0][key]
            with (
                self.subTest(key=key, value=value),
                self.assertRaisesRegex(ValueError, "did not succeed"),
            ):
                self.jobs[0][key] = value
                self.validate()
            self.jobs[0][key] = original

    def test_missing_or_ambiguous_job(self) -> None:
        job = self.jobs[0]
        for jobs in ([], [job, dict(job, id=502)], [dict(job, name="Other")]):
            self.jobs = jobs
            with (
                self.subTest(jobs=jobs),
                self.assertRaisesRegex(ValueError, "exactly one"),
            ):
                self.validate()

    def test_wrong_revision_metadata(self) -> None:
        original = self.raw
        for old, new in (
            (f"HEAD={HEAD}", f"HEAD={BASE}"),
            (f"EventSHA={HEAD}", f"EventSHA={BASE}"),
            ("Run=101", "Run=102"),
            ("Attempt=2", "Attempt=3"),
            ("Job=benchmark-catalog-linux", "Job=small-linux"),
            ("Run=101", "Run=101\nRun=101"),
            ("Attempt=2\n", ""),
        ):
            self.raw = original.replace(old, new)
            with (
                self.subTest(old=old, new=new),
                self.assertRaisesRegex(ValueError, "metadata mismatch"),
            ):
                self.validate()

    def test_wrong_event_commit(self) -> None:
        self.commit["sha"] = MERGE
        with self.assertRaisesRegex(ValueError, "event|Event"):
            self.validate()

    def test_invalid_baseline_repository(self) -> None:
        self.run["head_repository"] = {"id": 43}
        with self.assertRaisesRegex(ValueError, "Baseline"):
            self.validate()

    def download_api(self) -> Mock:
        api = Mock(spec=GitHub)
        api.get.side_effect = {
            "": {"id": 42},
            "/actions/runs/101/attempts/2": self.run,
            f"/git/commits/{HEAD}": self.commit,
        }.__getitem__
        api.pages.side_effect = lambda path, key: {
            ("/actions/runs/101/attempts/2/jobs", "jobs"): self.jobs,
            ("/actions/runs/101/artifacts", "artifacts"): [
                {
                    "id": 601,
                    "name": "ci-revision-benchmark-catalog-linux-2",
                    "expired": False,
                }
            ],
        }[path, key]
        api.revision_artifact.return_value = self.raw
        return api

    def test_verify_download(self) -> None:
        api = self.download_api()
        verify_download(api, self.raw, 101, 2, baseline=True)
        api.revision_artifact.assert_called_once_with(601)
        api.get.assert_any_call("/actions/runs/101/attempts/2")
        api.pages.assert_any_call("/actions/runs/101/attempts/2/jobs", "jobs")

    def test_verify_download_rejects_mismatched_identity(self) -> None:
        api = self.download_api()
        api.revision_artifact.return_value = self.raw.replace("Attempt=2", "Attempt=1")
        with self.assertRaisesRegex(ValueError, "differs from identity"):
            verify_download(api, self.raw, 101, 2, baseline=True)

    def test_verify_download_rejects_unavailable_identity(self) -> None:
        api = self.download_api()
        api.revision_artifact.return_value = None
        with self.assertRaisesRegex(ValueError, "differs from identity"):
            verify_download(api, self.raw, 101, 2, baseline=False)

    def test_verify_download_rejects_missing_artifact(self) -> None:
        api = self.download_api()
        api.pages.side_effect = [self.jobs, []]
        with self.assertRaisesRegex(ValueError, "exactly one revision"):
            verify_download(api, self.raw, 101, 2, baseline=False)

    def test_verify_download_propagates_api_failure(self) -> None:
        api = self.download_api()
        api.get.side_effect = OSError("API unavailable")
        with self.assertRaisesRegex(OSError, "API unavailable"):
            verify_download(api, self.raw, 101, 2, baseline=False)


if __name__ == "__main__":
    unittest.main()
