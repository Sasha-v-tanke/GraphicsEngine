import base64
import json
import os
import subprocess
import tempfile
import unittest
from copy import deepcopy
from datetime import UTC, datetime, timedelta
from pathlib import Path
from unittest.mock import patch

from protected_admission import (
    GITHUB_ACTIONS_APP_ID,
    LEDGER_BRANCH,
    NATIVE_REQUIRED_CHECKS,
    REVISION_KEYS,
    Ledger,
    append_fixture_reconciliation,
    canonical,
    digest,
    evidence_id,
    key_id,
    merge_admitted,
    protected_blocks,
    read_attested_ruleset,
    validate_decision,
    validate_native_gates,
    validate_ruleset,
    verify_deployment,
    verify_signature,
)
from test_github_admission import run

NOW = datetime(2026, 12, 21, tzinfo=UTC)
BLOCK = "CI/Small / Linux"
OPTIONAL = "CI/Heavy / MacOS"
REPOSITORY = "owner/repo"
APP = 456


def review(reviewer=20, state="APPROVED", head="a" * 40, review_id=1):
    return {
        "id": review_id,
        "user": {"id": reviewer, "type": "User", "login": f"user-{reviewer}"},
        "state": state,
        "commit_id": head,
        "submitted_at": NOW.isoformat(),
    }


def deployment_rules():
    def rule(rule_id, branch, types, bypass=None):
        return {
            "id": rule_id,
            "name": f"ruleset-{rule_id}",
            "source": REPOSITORY,
            "source_type": "Repository",
            "target": "branch",
            "enforcement": "active",
            "conditions": {
                "ref_name": {"include": [f"refs/heads/{branch}"], "exclude": []}
            },
            "rules": [
                {"type": kind} if isinstance(kind, str) else kind for kind in types
            ],
            "bypass_actors": [bypass] if bypass else [],
            "updated_at": NOW.isoformat(),
        }

    return {
        "1": rule(
            1,
            "main",
            ["update"],
            {
                "actor_type": "Integration",
                "actor_id": APP,
                "bypass_mode": "pull_request",
            },
        ),
        "2": rule(
            2,
            LEDGER_BRANCH,
            ["update"],
            {"actor_type": "Integration", "actor_id": APP, "bypass_mode": "always"},
        ),
        "3": rule(
            3,
            "main",
            [
                "deletion",
                "non_fast_forward",
                "required_linear_history",
                {
                    "type": "pull_request",
                    "parameters": {
                        "allowed_merge_methods": ["squash"],
                        "required_review_thread_resolution": True,
                        "required_approving_review_count": 1,
                        "dismiss_stale_reviews_on_push": True,
                        "require_last_push_approval": True,
                    },
                },
                {
                    "type": "required_status_checks",
                    "parameters": {
                        "strict_required_status_checks_policy": True,
                        "required_status_checks": [
                            {"context": check, "integration_id": GITHUB_ACTIONS_APP_ID}
                            for check in sorted(NATIVE_REQUIRED_CHECKS)
                        ],
                    },
                },
                {
                    "type": "code_scanning",
                    "parameters": {
                        "code_scanning_tools": [
                            {
                                "tool": "CodeQL",
                                "security_alerts_threshold": "high_or_higher",
                                "alerts_threshold": "errors",
                            }
                        ]
                    },
                },
            ],
        ),
        "4": rule(4, LEDGER_BRANCH, ["deletion", "non_fast_forward"]),
    }


class FakeLedgerAPI:
    def __init__(self):
        self.raw = b""
        self.blob = "initial"
        self.reviews = [review()]
        self.runs = [run()]
        self.rulesets = deployment_rules()
        self.merge_requests = []
        self.on_intent = None

    def get(self, path):
        if path == "":
            return {"default_branch": "main"}
        if path.startswith("/rulesets/"):
            return self.rulesets[path.rsplit("/", 1)[-1]]
        if path == "/pulls/7":
            return {
                "state": "open",
                "draft": False,
                "user": {"id": 10},
                "head": {"sha": "a" * 40},
                "base": {"sha": "b" * 40, "ref": "main"},
                "merge_commit_sha": "c" * 40,
            }
        if path == "/collaborators/user-20/permission":
            return {"permission": "write", "user": {"id": 20}}
        return {
            "type": "file",
            "encoding": "base64",
            "content": base64.b64encode(self.raw).decode("ascii"),
            "sha": self.blob,
        }

    def pages(self, path, key=None):
        if path.startswith("/actions/runs?") and key == "workflow_runs":
            return iter(self.runs)
        if path != "/pulls/7/reviews":
            raise AssertionError(path)
        return iter(self.reviews)

    def request(self, path, payload, *, method):
        if path == "/pulls/7/merge":
            self.merge_requests.append(payload)
            return {"merged": True}
        if method != "PUT" or payload["sha"] != self.blob:
            raise RuntimeError("Stale write")
        self.raw = base64.b64decode(payload["content"])
        self.blob = digest(self.raw.decode("ascii"))
        written = self.blob
        if (
            self.on_intent
            and json.loads(self.raw.splitlines()[-1])["payload"]["kind"]
            == "merge-intent"
        ):
            self.on_intent()
        return {"content": {"sha": written}}


class ProtectedAdmissionTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.directory = tempfile.TemporaryDirectory()
        private = Path(cls.directory.name) / "private.pem"
        public = Path(cls.directory.name) / "public.pem"
        subprocess.run(
            [
                "openssl",
                "ecparam",
                "-name",
                "prime256v1",
                "-genkey",
                "-out",
                str(private),
            ],
            check=True,
            capture_output=True,
        )
        subprocess.run(
            ["openssl", "pkey", "-in", str(private), "-pubout", "-out", str(public)],
            check=True,
            capture_output=True,
        )
        cls.private = private
        cls.public = public.read_text()

    @classmethod
    def tearDownClass(cls):
        cls.directory.cleanup()

    def setUp(self):
        self.api = FakeLedgerAPI()
        self.ledger = Ledger(self.api)
        self.snapshot = {
            "pr": 7,
            "head": "a" * 40,
            "base": "b" * 40,
            "candidate": "c" * 40,
            "blocks": {BLOCK: {"execution": "FAIL"}},
            "sources": {BLOCK: {"run_id": 10, "attempt": 2}},
        }

    def event(self, **changes):
        event = {
            "repository_id": 123,
            "pr": 7,
            "head": self.snapshot["head"],
            "base": self.snapshot["base"],
            "candidate": self.snapshot["candidate"],
            "block": BLOCK,
            "operation": "accept",
            "reason": "Known failure",
            "previous": None,
            "evidence": evidence_id(self.snapshot, BLOCK),
            "issued_at": NOW.isoformat(),
            "expires_at": (NOW + timedelta(hours=1)).isoformat(),
        }
        event.update(changes)
        return event

    def sign(self, event):
        result = subprocess.run(
            ["openssl", "dgst", "-sha256", "-sign", str(self.private)],
            input=canonical(event),
            capture_output=True,
            check=True,
        )
        return base64.b64encode(result.stdout).decode("ascii")

    def record(self, event):
        signature = self.sign(event)
        verify_signature(event, signature, self.public)
        validate_decision(event, self.snapshot, 123, self.ledger, NOW)
        self.ledger.append(
            {
                "kind": "decision",
                "event": event,
                "signature": signature,
                "key_id": key_id(self.public),
            }
        )

    def blocks(self, now=NOW):
        return protected_blocks(self.snapshot, 123, Ledger(self.api), self.public, now)

    def test_signed_accept_and_revoke(self):
        accepted = self.event()
        self.record(accepted)
        self.assertEqual(self.blocks()[BLOCK]["admission"], "WAIVED")
        self.assertEqual(self.blocks()[BLOCK]["execution"], "FAIL")
        self.record(self.event(operation="revoke", previous=digest(accepted)))
        self.assertEqual(self.blocks()[BLOCK]["admission"], "PENDING")
        with self.assertRaises(ValueError):
            validate_decision(accepted, self.snapshot, 123, self.ledger, NOW)

    def test_wrong_signature(self):
        event = self.event()
        signature = self.sign(event)
        event["reason"] = "Modified"
        with self.assertRaises(ValueError):
            verify_signature(event, signature, self.public)

    def test_attempt_change_invalidates_accept(self):
        self.record(self.event())
        self.snapshot["sources"][BLOCK]["attempt"] = 3
        self.assertEqual(self.blocks()[BLOCK]["admission"], "PENDING")

    def test_revision_change_invalidates_accept(self):
        self.record(self.event())
        self.snapshot["base"] = "d" * 40
        self.assertEqual(self.blocks()[BLOCK]["admission"], "PENDING")

    def test_expired_accept(self):
        self.record(self.event())
        self.assertEqual(
            self.blocks(NOW + timedelta(hours=2))[BLOCK]["admission"], "PENDING"
        )

    def test_stale_command(self):
        event = self.event()
        self.snapshot["sources"][BLOCK]["attempt"] = 3
        with self.assertRaises(ValueError):
            validate_decision(event, self.snapshot, 123, self.ledger, NOW)

    def test_ledger_tampering(self):
        self.record(self.event())
        records = json.loads(self.api.raw)
        records["payload"]["event"]["reason"] = "Modified"
        self.api.raw = canonical(records) + b"\n"
        with self.assertRaises(RuntimeError):
            Ledger(self.api)

    def test_stale_ledger_write(self):
        old = Ledger(self.api)
        self.record(self.event())
        with self.assertRaises(RuntimeError):
            old.append({"kind": "merge-intent"})

    def test_read_only_ruleset_requires_current_attestation(self):
        class ReadOnlyAPI:
            def __init__(self, value):
                self.value = value

            def get(self, path):
                return self.value

        live = {
            "id": 1,
            "name": "Exclusive writer",
            "source": "owner/repo",
            "source_type": "Repository",
            "target": "branch",
            "enforcement": "active",
            "conditions": {"ref_name": {"include": ["~DEFAULT_BRANCH"], "exclude": []}},
            "rules": [{"type": "update"}],
            "updated_at": "2026-12-21T00:00:00Z",
        }
        approved = {"1": {**live, "bypass_actors": []}}
        api = ReadOnlyAPI(live)
        self.assertEqual(read_attested_ruleset(api, 1, approved)["bypass_actors"], [])
        with self.assertRaises(RuntimeError):
            read_attested_ruleset(api, 1, {})
        live["updated_at"] = "2026-12-21T01:00:00Z"
        with self.assertRaises(RuntimeError):
            read_attested_ruleset(api, 1, approved)

    def test_ruleset_must_have_exact_bypass(self):
        rule = {
            "source": "owner/repo",
            "source_type": "Repository",
            "target": "branch",
            "enforcement": "active",
            "conditions": {"ref_name": {"include": ["~DEFAULT_BRANCH"], "exclude": []}},
            "bypass_actors": [],
            "rules": [{"type": "update"}],
        }
        validate_ruleset(rule, "owner/repo", "main", [], {"update"})
        rule["bypass_actors"] = [{"actor_type": "RepositoryRole"}]
        with self.assertRaises(RuntimeError):
            validate_ruleset(rule, "owner/repo", "main", [], {"update"})

    def passing_snapshot(self):
        self.snapshot["policy_integrity"] = True
        self.snapshot["run_attempts"] = {".github/workflows/ci.yml": (10, 2)}
        self.snapshot["blocks"].update(
            {f"CI/{check}": {"execution": "PASS"} for check in NATIVE_REQUIRED_CHECKS}
        )
        self.snapshot["blocks"][OPTIONAL] = {"execution": "PASS"}
        self.snapshot["sources"][OPTIONAL] = {"run_id": 10, "attempt": 2}
        return deepcopy(self.snapshot)

    def merge(self, *snapshots):
        env = {
            "CI_RULESET_ATTESTATION": json.dumps(deployment_rules()),
            "CI_MAIN_WRITER_RULESET": "1",
            "CI_LEDGER_WRITER_RULESET": "2",
            "CI_MAIN_CORE_RULESET": "3",
            "CI_LEDGER_CORE_RULESET": "4",
        }
        with (
            patch.dict(os.environ, env),
            patch("protected_admission.report", side_effect=snapshots),
            patch("protected_admission.utc_now", return_value=NOW),
        ):
            merge_admitted(
                self.api,
                7,
                {key: self.snapshot[key] for key in REVISION_KEYS},
                REPOSITORY,
                123,
                APP,
                self.ledger,
                self.public,
                "99",
            )

    def fixture_reconciliation(self):
        intent = {
            "kind": "merge-intent",
            "repository_id": 123,
            "pr": 7,
            "head": "a" * 40,
            "base": "b" * 40,
            "candidate": "c" * 40,
            "blocks": {"CI/Small / Linux": {"evidence": "d" * 64}},
            "approval": {"review_id": 1, "reviewer_id": 20},
            "run_attempts": {".github/workflows/ci.yml": (10, 2)},
        }
        self.ledger.append(intent)
        evidence = {
            "source": "github-merge-event-fixture",
            "repository_id": 123,
            "pr": 7,
            "head": "a" * 40,
            "base": "b" * 40,
            "candidate": "c" * 40,
            "merged": True,
            "merge_sha": "e" * 40,
            "event_id": 987,
            "fixture_id": "merge-event-positive-001",
        }
        event = {
            "operation": "fixture-reconciliation",
            "intent": digest(intent),
            "repository_id": 123,
            "pr": 7,
            "head": "a" * 40,
            "base": "b" * 40,
            "candidate": "c" * 40,
            "result": "merged",
            "evidence": digest(evidence),
            "previous": self.ledger.records[-1]["id"],
        }
        return event, evidence

    def test_fixture_reconciliation_appends_signed_audit_only(self):
        event, evidence = self.fixture_reconciliation()
        payload = append_fixture_reconciliation(
            self.ledger, event, self.sign(event), self.public, evidence
        )
        self.assertEqual(payload["kind"], "fixture-reconciliation")
        self.assertEqual(Ledger(self.api).records[-1]["payload"], payload)
        with self.assertRaisesRegex(RuntimeError, "Unresolved merge intent"):
            Ledger(self.api).require_resolved_intents(123, 7)

    def test_fixture_reconciliation_rejects_bad_signature_or_key(self):
        event, evidence = self.fixture_reconciliation()
        signature = self.sign(event)
        with self.assertRaisesRegex(ValueError, "signature"):
            append_fixture_reconciliation(
                self.ledger, event, "AAAA", self.public, evidence
            )
        other_key = Path(self.directory.name) / "other.pem"
        subprocess.run(
            [
                "openssl",
                "ecparam",
                "-name",
                "prime256v1",
                "-genkey",
                "-out",
                str(other_key),
            ],
            check=True,
            capture_output=True,
        )
        other_public = subprocess.run(
            ["openssl", "pkey", "-in", str(other_key), "-pubout"],
            capture_output=True,
            check=True,
            text=True,
        ).stdout
        with self.assertRaisesRegex(ValueError, "signature"):
            append_fixture_reconciliation(
                self.ledger, event, signature, other_public, evidence
            )

    def test_fixture_reconciliation_rejects_identity_and_evidence_mismatch(self):
        event, evidence = self.fixture_reconciliation()
        for changed_event, changed_evidence in (
            ({**event, "pr": 8}, evidence),
            ({**event, "intent": "0" * 64}, evidence),
            (event, {**evidence, "merge_sha": "f" * 40}),
            (event, {**evidence, "merged": None}),
            (event, {**evidence, "source": "untrusted"}),
        ):
            with (
                self.subTest(event=changed_event, evidence=changed_evidence),
                self.assertRaises(ValueError),
            ):
                append_fixture_reconciliation(
                    self.ledger,
                    changed_event,
                    self.sign(changed_event),
                    self.public,
                    changed_evidence,
                )

    def test_fixture_reconciliation_rejects_stale_ledger(self):
        event, evidence = self.fixture_reconciliation()
        stale = Ledger(self.api)
        Ledger(self.api).append({"kind": "concurrent-record"})
        with self.assertRaisesRegex(RuntimeError, "Ledger changed"):
            append_fixture_reconciliation(
                stale, event, self.sign(event), self.public, evidence
            )

    def test_fixture_reconciliation_rejects_replay_and_duplicate_terminal(self):
        event, evidence = self.fixture_reconciliation()
        signature = self.sign(event)
        append_fixture_reconciliation(
            self.ledger, event, signature, self.public, evidence
        )
        with self.assertRaisesRegex(ValueError, "terminal record"):
            append_fixture_reconciliation(
                Ledger(self.api), event, signature, self.public, evidence
            )

    def test_unknown_merge_outcome_and_production_hold_remain_blocked(self):
        event, evidence = self.fixture_reconciliation()
        unknown = {**evidence, "merged": None}
        event = {**event, "evidence": digest(unknown)}
        with self.assertRaisesRegex(ValueError, "Unknown or inconsistent"):
            append_fixture_reconciliation(
                self.ledger, event, self.sign(event), self.public, unknown
            )
        with self.assertRaisesRegex(RuntimeError, "Unresolved merge intent"):
            Ledger(self.api).require_resolved_intents(123, 7)
        self.assertEqual(len(Ledger(self.api).records), 1)

    def test_merge_requires_current_approval_by_independent_collaborator(self):
        snapshot = self.passing_snapshot()
        for reviews in (
            [],
            [review(reviewer=10)],
            [review(state="DISMISSED")],
            [review(head="e" * 40)],
            [review(), review(state="CHANGES_REQUESTED", review_id=2)],
        ):
            with (
                self.subTest(reviews=reviews),
                self.assertRaisesRegex(RuntimeError, "current HEAD"),
            ):
                self.api.reviews = reviews
                self.merge(snapshot)
        self.assertEqual(self.api.merge_requests, [])
        self.assertEqual(self.api.raw, b"")
        self.api.reviews = [review(), review(state="COMMENTED", review_id=2)]
        self.merge(snapshot, snapshot, snapshot)
        self.assertEqual(
            self.api.merge_requests,
            [{"sha": snapshot["head"], "merge_method": "squash"}],
        )
        intent, result = [record["payload"] for record in Ledger(self.api).records]
        self.assertEqual(intent["approval"], {"review_id": 1, "reviewer_id": 20})
        self.assertEqual(intent["prior_ledger_blob"], "initial")
        self.assertEqual(result["intent"], digest(intent))

    def test_native_review_and_actions_configuration_required(self):
        core = {rule["type"]: rule for rule in deployment_rules()["3"]["rules"]}
        for field, value in (
            ("required_approving_review_count", 0),
            ("dismiss_stale_reviews_on_push", False),
            ("require_last_push_approval", None),
        ):
            with (
                self.subTest(field=field),
                self.assertRaisesRegex(RuntimeError, "review gates"),
            ):
                rules = deepcopy(core)
                rules["pull_request"]["parameters"][field] = value
                validate_native_gates(rules)
        rules = deepcopy(core)
        del rules["required_status_checks"]
        with self.assertRaisesRegex(RuntimeError, "Strict GitHub Actions"):
            validate_native_gates(rules)
        core["required_status_checks"]["parameters"]["required_status_checks"][0][
            "integration_id"
        ] = 1
        with self.assertRaisesRegex(RuntimeError, "Strict GitHub Actions"):
            validate_native_gates(core)

    def test_pr_head_changes_after_intent(self):
        snapshot = self.passing_snapshot()
        changed = {**snapshot, "head": "e" * 40}
        with self.assertRaisesRegex(RuntimeError, "revision is stale"):
            self.merge(snapshot, snapshot, changed)
        self.assertEqual(self.api.merge_requests, [])

    def test_signed_waiver_cannot_satisfy_native_required_check(self):
        self.passing_snapshot()
        self.snapshot["blocks"][BLOCK]["execution"] = "FAIL"
        self.record(self.event())
        with self.assertRaisesRegex(RuntimeError, "Native required checks"):
            self.merge(self.snapshot)
        self.assertEqual(self.api.merge_requests, [])

    def test_evidence_changes_before_intent(self):
        snapshot = self.passing_snapshot()
        changed = deepcopy(snapshot)
        changed["sources"][OPTIONAL]["artifact_id"] = 99
        with self.assertRaisesRegex(RuntimeError, "changed before merge intent"):
            self.merge(snapshot, changed)
        self.assertEqual(self.api.raw, b"")
        self.assertEqual(self.api.merge_requests, [])

    def test_new_attempt_after_intent_blocks_merge_even_if_checks_pass(self):
        snapshot = self.passing_snapshot()
        changed = deepcopy(snapshot)
        changed["sources"][OPTIONAL]["attempt"] += 1
        with self.assertRaisesRegex(RuntimeError, "changed during merge"):
            self.merge(snapshot, snapshot, changed)
        self.assertEqual(len(Ledger(self.api).records), 1)
        self.assertEqual(self.api.merge_requests, [])

    def test_new_attempt_after_final_evidence_blocks_squash_request(self):
        snapshot = self.passing_snapshot()

        def verify_then_rerun(api, repository, app_id):
            verify_deployment(api, repository, app_id)
            self.api.runs[0]["run_attempt"] += 1

        with (
            patch(
                "protected_admission.verify_deployment", side_effect=verify_then_rerun
            ),
            self.assertRaisesRegex(
                RuntimeError, "attempt changed before merge request"
            ),
        ):
            self.merge(snapshot, snapshot, snapshot)
        self.assertEqual(len(Ledger(self.api).records), 1)
        self.assertEqual(self.api.merge_requests, [])

    def test_dismissal_after_final_evidence_blocks_merge(self):
        snapshot = self.passing_snapshot()
        observations = [iter(self.api.reviews) for _ in range(3)]
        observations.append(iter([review(state="DISMISSED")]))
        with (
            patch.object(self.api, "pages", side_effect=observations),
            self.assertRaisesRegex(RuntimeError, "current HEAD"),
        ):
            self.merge(snapshot, snapshot, snapshot)
        self.assertEqual(self.api.merge_requests, [])

    def test_ruleset_change_after_intent_blocks_merge(self):
        snapshot = self.passing_snapshot()
        self.api.on_intent = lambda: self.api.rulesets["3"].update(updated_at="changed")
        with self.assertRaisesRegex(RuntimeError, "Ruleset changed"):
            self.merge(snapshot, snapshot, snapshot)
        self.assertEqual(self.api.merge_requests, [])

    def test_ledger_change_after_intent_blocks_merge(self):
        snapshot = self.passing_snapshot()
        self.api.on_intent = lambda: Ledger(self.api).append({"kind": "other-write"})
        with self.assertRaisesRegex(RuntimeError, "ledger changed"):
            self.merge(snapshot, snapshot)
        self.assertEqual(self.api.merge_requests, [])

    def test_signed_revocation_during_merge_preparation_blocks_merge(self):
        self.passing_snapshot()
        self.snapshot["blocks"][OPTIONAL]["execution"] = "FAIL"
        evidence = evidence_id(self.snapshot, OPTIONAL)
        accepted = self.event(block=OPTIONAL, evidence=evidence)
        self.record(accepted)
        revoke = self.event(
            block=OPTIONAL,
            evidence=evidence,
            operation="revoke",
            previous=digest(accepted),
        )

        def record_revoke():
            Ledger(self.api).append(
                {
                    "kind": "decision",
                    "event": revoke,
                    "signature": self.sign(revoke),
                    "key_id": key_id(self.public),
                }
            )

        self.api.on_intent = record_revoke
        with self.assertRaisesRegex(RuntimeError, "ledger changed"):
            self.merge(self.snapshot, self.snapshot)
        self.assertEqual(self.api.merge_requests, [])

    def assert_retry_blocked(self):
        self.ledger = Ledger(self.api)
        with self.assertRaisesRegex(RuntimeError, "Unresolved merge intent"):
            self.merge()
        self.assertEqual(len(self.api.merge_requests), 1)

    def test_merge_timeout_blocks_retry(self):
        snapshot = self.passing_snapshot()
        original = self.api.request

        def timeout(path, payload, *, method):
            if path == "/pulls/7/merge":
                self.api.merge_requests.append(payload)
                raise TimeoutError("Merge outcome unknown")
            return original(path, payload, method=method)

        with (
            patch.object(self.api, "request", side_effect=timeout),
            self.assertRaises(TimeoutError),
        ):
            self.merge(snapshot, snapshot, snapshot)
        self.assertEqual(len(Ledger(self.api).records), 1)
        self.assert_retry_blocked()

    def test_ambiguous_merge_response_blocks_retry(self):
        snapshot = self.passing_snapshot()
        original = self.api.request

        def ambiguous(path, payload, *, method):
            if path == "/pulls/7/merge":
                self.api.merge_requests.append(payload)
                return {"merged": None}
            return original(path, payload, method=method)

        with (
            patch.object(self.api, "request", side_effect=ambiguous),
            self.assertRaisesRegex(RuntimeError, "Ambiguous merge response"),
        ):
            self.merge(snapshot, snapshot, snapshot)
        self.assertEqual(len(Ledger(self.api).records), 2)
        self.assert_retry_blocked()

    def test_definitive_refusal_allows_fresh_attempt(self):
        snapshot = self.passing_snapshot()
        original = self.api.request

        def refused(path, payload, *, method):
            if path == "/pulls/7/merge":
                self.api.merge_requests.append(payload)
                return {"merged": False, "message": "Refused"}
            return original(path, payload, method=method)

        with (
            patch.object(self.api, "request", side_effect=refused),
            self.assertRaisesRegex(RuntimeError, "GitHub refused"),
        ):
            self.merge(snapshot, snapshot, snapshot)
        self.ledger = Ledger(self.api)
        self.merge(snapshot, snapshot, snapshot)
        self.assertEqual(len(self.api.merge_requests), 2)
        self.assertEqual(len(Ledger(self.api).records), 4)

    def test_result_write_failure_blocks_retry(self):
        snapshot = self.passing_snapshot()
        original = self.api.request

        def fail_result(path, payload, *, method):
            if path != "/pulls/7/merge":
                raw = base64.b64decode(payload["content"])
                if (
                    json.loads(raw.splitlines()[-1])["payload"]["kind"]
                    == "merge-result"
                ):
                    raise OSError("Result write failed")
            return original(path, payload, method=method)

        with (
            patch.object(self.api, "request", side_effect=fail_result),
            self.assertRaisesRegex(OSError, "Result write failed"),
        ):
            self.merge(snapshot, snapshot, snapshot)
        self.assertEqual(len(Ledger(self.api).records), 1)
        self.assert_retry_blocked()

    def test_unresolved_intent_is_scoped_to_pr(self):
        self.ledger.append({"kind": "merge-intent", "repository_id": 123, "pr": 8})
        self.ledger.require_resolved_intents(123, 7)
        with self.assertRaisesRegex(RuntimeError, "Unresolved merge intent"):
            self.ledger.require_resolved_intents(123, 8)


if __name__ == "__main__":
    unittest.main()
