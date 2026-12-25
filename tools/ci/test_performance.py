import copy
import unittest

from performance import compare


def report(value=10, unit="ns"):
    return {
        "context": {
            "host_name": "dedicated-runner",
            "num_cpus": 8,
            "cpu_scaling_enabled": False,
            "caches": [],
            "library_build_type": "release",
        },
        "benchmarks": [
            {
                "run_name": "BM_Test/64",
                "aggregate_name": "median",
                "real_time": value,
                "time_unit": unit,
            }
        ],
    }


class PerformanceTests(unittest.TestCase):
    def test_equal(self):
        self.assertEqual(compare(report(), report(), 0)["status"], "PASS")

    def test_regression(self):
        result = compare(report(), report(12), 10)
        self.assertEqual(result["status"], "FAIL")
        self.assertAlmostEqual(result["cases"][0]["delta_percent"], 20)

    def test_units(self):
        self.assertEqual(compare(report(1000), report(1, "us"), 0)["status"], "PASS")

    def test_incompatible_host(self):
        changed = report()
        changed["context"]["host_name"] = "other"
        with self.assertRaises(ValueError):
            compare(report(), changed, 10)

    def test_missing_case(self):
        changed = report()
        changed["benchmarks"][0]["run_name"] = "BM_Other"
        with self.assertRaises(ValueError):
            compare(report(), changed, 10)

    def test_missing_median(self):
        changed = report()
        changed["benchmarks"][0]["aggregate_name"] = "mean"
        with self.assertRaises(ValueError):
            compare(report(), changed, 10)

    def test_partial_median_inventory(self):
        complete = report()
        second = copy.deepcopy(complete["benchmarks"][0])
        second["run_name"] = "BM_Test/128"
        complete["benchmarks"].append(second)
        partial = copy.deepcopy(complete)
        partial["benchmarks"][1]["aggregate_name"] = "mean"
        for baseline, candidate in (
            (complete, partial),
            (partial, complete),
            (partial, partial),
        ):
            with (
                self.subTest(baseline=baseline, candidate=candidate),
                self.assertRaisesRegex(ValueError, "Missing median: BM_Test/128"),
            ):
                compare(baseline, candidate, 10)
        self.assertEqual(len(compare(complete, complete, 10)["cases"]), 2)

    def test_duplicate(self):
        changed = report()
        changed["benchmarks"].append(copy.deepcopy(changed["benchmarks"][0]))
        with self.assertRaises(ValueError):
            compare(report(), changed, 10)

    def test_invalid_threshold(self):
        for threshold in (-1, float("nan"), float("inf")):
            with self.assertRaises(ValueError):
                compare(report(), report(), threshold)


if __name__ == "__main__":
    unittest.main()
