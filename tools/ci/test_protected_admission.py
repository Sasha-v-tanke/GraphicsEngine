import base64
import json
import subprocess
import tempfile
import unittest
from datetime import UTC, datetime, timedelta
from pathlib import Path

from protected_admission import (
    Ledger,
    canonical,
    digest,
    evidence_id,
    key_id,
    protected_blocks,
    read_attested_ruleset,
    validate_decision,
    validate_ruleset,
    verify_signature,
)

NOW = datetime(2026, 12, 21, tzinfo=UTC)
BLOCK = "CI/Small / Linux"


class FakeLedgerAPI:
    def __init__(self):
        self.raw = b""
        self.blob = "initial"

    def get(self, path):
        return {
            "type": "file",
            "encoding": "base64",
            "content": base64.b64encode(self.raw).decode("ascii"),
            "sha": self.blob,
        }

    def request(self, path, payload, *, method):
        if method != "PUT" or payload["sha"] != self.blob:
            raise RuntimeError("Stale write")
        self.raw = base64.b64decode(payload["content"])
        self.blob = digest(self.raw.decode("ascii"))
        return {"content": {"sha": self.blob}}


class ProtectedAdmissionTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.directory = tempfile.TemporaryDirectory()
        private = Path(cls.directory.name) / "private.pem"
        public = Path(cls.directory.name) / "public.pem"
        subprocess.run(
            ["openssl", "ecparam", "-name", "prime256v1", "-genkey", "-out", str(private)],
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
        return protected_blocks(
            self.snapshot, 123, Ledger(self.api), self.public, now
        )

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


if __name__ == "__main__":
    unittest.main()
