import unittest

from admission import Decision, Revision, admitted, evaluate


class AdmissionTests(unittest.TestCase):
    def setUp(self):
        self.revision = Revision("a" * 40, "b" * 40)

    def decision(self, **changes):
        values = {
            "revision": self.revision,
            "block": "build",
            "actor_id": 42,
            "reason": "Known environment failure",
            "operation": "accept",
        }
        values.update(changes)
        return Decision(**values)

    def evaluate(self, evidence, *decisions):
        return evaluate(self.revision, ["build", "test"], evidence, decisions, 42)

    def test_pass(self):
        self.assertTrue(admitted(self.evaluate({"build": "PASS", "test": "PASS"})))

    def test_missing_and_failed(self):
        self.assertFalse(admitted(self.evaluate({"build": "FAIL"})))

    def test_owner_acceptance_preserves_failure(self):
        result = self.evaluate({"build": "FAIL", "test": "PASS"}, self.decision())
        self.assertTrue(admitted(result))
        self.assertEqual(result["build"]["execution"], "FAIL")
        self.assertEqual(result["build"]["admission"], "WAIVED")

    def test_wrong_actor(self):
        self.assertFalse(
            admitted(self.evaluate({"test": "PASS"}, self.decision(actor_id=7)))
        )

    def test_stale_revision(self):
        for revision in (Revision("c" * 40, "b" * 40), Revision("a" * 40, "c" * 40)):
            self.assertFalse(
                admitted(
                    self.evaluate({"test": "PASS"}, self.decision(revision=revision))
                )
            )

    def test_revoke(self):
        self.assertFalse(
            admitted(
                self.evaluate(
                    {"test": "PASS"}, self.decision(), self.decision(operation="revoke")
                )
            )
        )

    def test_blank_reason(self):
        self.assertFalse(
            admitted(self.evaluate({"test": "PASS"}, self.decision(reason=" ")))
        )

    def test_other_block_still_required(self):
        self.assertFalse(admitted(self.evaluate({}, self.decision())))

    def test_invalid_inventory(self):
        with self.assertRaises(ValueError):
            evaluate(self.revision, [], {}, [], 42)


if __name__ == "__main__":
    unittest.main()
