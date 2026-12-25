import copy
import json
import tempfile
from pathlib import Path
import unittest

from run import validate_probe, validate_record, write_manifest


CASE = "BM_EcsWorkloadScan/1000/2/8/0/real_time"


class ValidationTests(unittest.TestCase):
    def setUp(self):
        self.record = {
            "name": CASE, "run_name": CASE, "run_type": "iteration",
            "iterations": 10, "real_time": 100.0, "time_unit": "ns",
            "items_per_second": 1000.0, "process_peak_rss_available": 1,
            "process_peak_rss_bytes": 4096, "allocations_available": 1,
            "cpp_new_calls_per_iteration": 2.5,
        }

    def test_valid(self):
        self.assertEqual(validate_record({"benchmarks": [self.record]}, CASE, True), self.record)
        record = dict(self.record, allocations_available=0)
        del record["cpp_new_calls_per_iteration"]
        validate_record({"benchmarks": [record]}, CASE, False)

    def test_missing_fields(self):
        for key in self.record:
            with self.subTest(key=key):
                record = copy.copy(self.record)
                del record[key]
                with self.assertRaises(ValueError):
                    validate_record({"benchmarks": [record]}, CASE, True)

    def test_invalid_values(self):
        for key, value in (
            ("name", "wrong"), ("run_name", "wrong"), ("run_type", "aggregate"),
            ("iterations", 0), ("iterations", True), ("iterations", 1.5),
            ("real_time", float("nan")), ("real_time", float("inf")),
            ("real_time", -1), ("time_unit", "minutes"), ("items_per_second", 0),
            ("items_per_second", float("inf")), ("process_peak_rss_available", 0),
            ("process_peak_rss_bytes", 0), ("allocations_available", 0),
            ("cpp_new_calls_per_iteration", -1), ("cpp_new_calls_per_iteration", float("nan")),
            ("error_occurred", True),
        ):
            with self.subTest(key=key, value=value):
                record = dict(self.record)
                record[key] = value
                with self.assertRaises(ValueError):
                    validate_record({"benchmarks": [record]}, CASE, True)

    def test_malformed(self):
        for document in (None, [], {}, {"benchmarks": []}, {"benchmarks": [None]},
                         {"benchmarks": [self.record, self.record]}):
            with self.subTest(document=document):
                with self.assertRaises(ValueError):
                    validate_record(document, CASE, True)


class ProbeTests(unittest.TestCase):
    def test_identity(self):
        record = {"name": "BM_EcsAllocationProbe", "run_name": "BM_EcsAllocationProbe",
                  "run_type": "iteration", "iterations": 1}
        self.assertEqual(validate_probe({"benchmarks": [record]}), record)
        for key in record:
            invalid = dict(record)
            del invalid[key]
            with self.subTest(missing=key), self.assertRaises(ValueError):
                validate_probe({"benchmarks": [invalid]})
        for key, value in (("name", "wrong"), ("run_name", "wrong"),
                           ("run_type", "aggregate"), ("iterations", 0),
                           ("iterations", True), ("error_occurred", True)):
            invalid = dict(record)
            invalid[key] = value
            with self.subTest(key=key), self.assertRaises(ValueError):
                validate_probe({"benchmarks": [invalid]})
        for document in (None, {}, {"benchmarks": [None]}, {"benchmarks": [record, record]}):
            with self.assertRaises(ValueError):
                validate_probe(document)


class ManifestTests(unittest.TestCase):
    def test_partial_and_complete(self):
        with tempfile.TemporaryDirectory() as directory:
            output = Path(directory)
            expected = {"a.json", "b.json"}
            for actual in (set(), {"a.json"}, expected):
                complete = write_manifest(output, "revision", True, expected, actual)
                manifest = json.loads((output / "completion.json").read_text())
                self.assertEqual(complete, actual == expected)
                self.assertEqual(manifest["complete"], complete)
                self.assertEqual(manifest["mode"], "smoke")
                self.assertEqual(manifest["expected_count"], 2)
                self.assertEqual(manifest["actual_count"], len(actual))
                self.assertEqual(manifest["actual_records"], sorted(actual))
            with self.assertRaises(ValueError):
                write_manifest(output, "revision", False, expected, {"extra.json"})


if __name__ == "__main__":
    unittest.main()
