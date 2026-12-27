import hashlib
import json
import multiprocessing
import os
import shlex
import subprocess
import struct
import shutil
import sys
import tempfile
import textwrap
import threading
import time
import unittest
from pathlib import Path
from unittest import mock

from run import (
    Lifecycle, OutputLock, RunnerError, canonical, matrix, next_record_id, planned,
    recover, smoke_matrix, local_link_origin, main, parse_linux_cpuinfo, store_result,
    validate_probe, validate_record, write_manifest, host_state,
)


CASE = "BM_EcsWorkloadScan/1000/2/8/0/real_time"
IDENTITY_DIGEST = "a" * 64


def result_document(case=CASE, instrumented=True):
    record = {
        "name": case, "run_name": case, "run_type": "iteration", "iterations": 3,
        "error_occurred": False, "real_time": 10.0, "time_unit": "ns",
        "items_per_second": 100.0, "process_peak_rss_available": 1,
        "process_peak_rss_bytes": 4096, "allocations_available": int(instrumented),
    }
    if instrumented:
        record["cpp_new_calls_per_iteration"] = 2.0
    return {"benchmarks": [record]}


class ValidationTests(unittest.TestCase):
    def test_matrix_is_unchanged(self):
        self.assertEqual(len(matrix()), 288)
        self.assertEqual(len(smoke_matrix()), 9)
        self.assertEqual(len(planned(matrix(), 5)), 5762)

    def test_lifecycle_next_record_matches_execution_order(self):
        cases = smoke_matrix()
        expected = planned(cases, 1)
        self.assertEqual(next_record_id(expected, {}), "Debug-timing/000-00.json")

        output = Path(tempfile.mkdtemp())
        self.addCleanup(shutil.rmtree, output, ignore_errors=True)
        lifecycle = Lifecycle(output, None)
        lifecycle.write_state(IDENTITY_DIGEST, {}, expected, "PREPARED")
        state = json.loads((output / "lifecycle.json").read_text())
        self.assertEqual(state["next_record_id"], "Debug-timing/000-00.json")

        records = {"Debug-timing/000-00.json"}
        self.assertEqual(next_record_id(expected, records), "Debug-timing/001-00.json")
        lifecycle.write_state(IDENTITY_DIGEST, records, expected, "PAUSED")
        state = json.loads((output / "lifecycle.json").read_text())
        self.assertEqual(state["next_record_id"], "Debug-timing/001-00.json")

        records.update(f"Debug-timing/{index:03d}-00.json" for index in range(len(cases)))
        self.assertEqual(next_record_id(expected, records), "Debug-alloc/allocation-probe.json")
        records.add("Debug-alloc/allocation-probe.json")
        self.assertEqual(next_record_id(expected, records), "Debug-alloc/000-00.json")

        records.update(f"Debug-alloc/{index:03d}-00.json" for index in range(len(cases)))
        self.assertEqual(next_record_id(expected, records), "Release-timing/000-00.json")
        records.update(f"Release-timing/{index:03d}-00.json" for index in range(len(cases)))
        self.assertEqual(next_record_id(expected, records), "Release-alloc/allocation-probe.json")
        records.add("Release-alloc/allocation-probe.json")
        self.assertEqual(next_record_id(expected, records), "Release-alloc/000-00.json")
        records.update(f"Release-alloc/{index:03d}-00.json" for index in range(len(cases)))
        self.assertIsNone(next_record_id(expected, records))

    def test_valid_timing_and_allocation_records(self):
        self.assertEqual(validate_record(result_document(), CASE, True)["iterations"], 3)
        self.assertEqual(validate_record(result_document(instrumented=False), CASE, False)["iterations"], 3)

    def test_allocation_probe_identity(self):
        probe = {"benchmarks": [{
            "name": "BM_EcsAllocationProbe", "run_name": "BM_EcsAllocationProbe",
            "run_type": "iteration", "iterations": 1,
        }]}
        self.assertEqual(validate_probe(probe)["iterations"], 1)
        for field in ("name", "run_name", "run_type", "iterations"):
            invalid = json.loads(json.dumps(probe))
            del invalid["benchmarks"][0][field]
            with self.subTest(field=field), self.assertRaises(ValueError):
                validate_probe(invalid)

    def test_invalid_metrics_fail_closed(self):
        for field, value in (("real_time", float("nan")), ("real_time", float("inf")),
                             ("items_per_second", 0), ("process_peak_rss_bytes", 0),
                             ("allocations_available", 0), ("iterations", True)):
            invalid = result_document()
            invalid["benchmarks"][0][field] = value
            with self.subTest(field=field), self.assertRaises(ValueError):
                validate_record(invalid, CASE, True)

    def test_malformed_and_wrong_identity_fail_closed(self):
        for invalid in (None, {}, {"benchmarks": []}, {"benchmarks": [None]},
                        {"benchmarks": [result_document()["benchmarks"][0]] * 2}):
            with self.subTest(invalid=invalid), self.assertRaises(ValueError):
                validate_record(invalid, CASE, True)


class TransactionFixture(unittest.TestCase):
    def setUp(self):
        self.platform_patch = mock.patch("run.platform_name", return_value="linux")
        self.platform_patch.start()
        self.temporary = tempfile.TemporaryDirectory()
        self.output = Path(self.temporary.name)
        (self.output / ".staging").mkdir()
        (self.output / "raw").mkdir()
        self.expected = {"Debug-alloc/000-00.json", "Debug-alloc/000-01.json",
                         "Debug-alloc/allocation-probe.json"}
        self.records = {}
        write_manifest(self.output, IDENTITY_DIGEST, self.records, self.expected)

    def tearDown(self):
        self.platform_patch.stop()
        self.temporary.cleanup()

    def recover(self):
        return recover(self.output, IDENTITY_DIGEST, self.expected)

    def store(self, fault=None):
        store_result(self.output, IDENTITY_DIGEST, self.expected, self.records,
                     "Debug-alloc/000-00.json", result_document(), fault)


class TransactionTests(TransactionFixture):
    def test_commit_and_recovery(self):
        self.store()
        self.assertEqual(set(self.recover()), {"Debug-alloc/000-00.json"})

    def test_crash_after_staging_before_journal_is_orphan(self):
        def fail(point):
            if point == "staging-fsynced":
                raise RuntimeError("injected crash")
        with self.assertRaises(RuntimeError):
            self.store(fail)
        with self.assertRaises(RunnerError):
            self.recover()

    def test_crash_after_durable_journal_recovers(self):
        def fail(point):
            if point == "journal-durable":
                raise RuntimeError("injected crash")
        with self.assertRaises(RuntimeError):
            self.store(fail)
        self.assertEqual(set(self.recover()), {"Debug-alloc/000-00.json"})

    def test_crash_after_raw_rename_before_manifest_recovers(self):
        def fail(point):
            if point == "raw-published":
                raise RuntimeError("injected crash")
        with self.assertRaises(RuntimeError):
            self.store(fail)
        self.assertEqual(set(self.recover()), {"Debug-alloc/000-00.json"})

    def test_crash_after_manifest_replace_before_journal_cleanup(self):
        def fail(point):
            if point == "manifest-committed":
                raise RuntimeError("injected crash")
        with self.assertRaises(RuntimeError):
            self.store(fail)
        self.assertEqual(set(self.recover()), {"Debug-alloc/000-00.json"})
        self.assertFalse((self.output / "transaction.json").exists())

    def test_crash_after_journal_cleanup_is_committed(self):
        def fail(point):
            if point == "journal-removed":
                raise RuntimeError("injected crash")
        with self.assertRaises(RuntimeError):
            self.store(fail)
        self.assertEqual(set(self.recover()), {"Debug-alloc/000-00.json"})

    def test_recovery_is_idempotent(self):
        self.store()
        self.assertEqual(self.recover(), self.recover())

    def test_final_regular_journal_recovery_is_complete_and_read_only_verifiable(self):
        self.expected = {"Debug-alloc/000-00.json"}
        write_manifest(self.output, IDENTITY_DIGEST, self.records, self.expected)

        def fail(point):
            if point == "journal-durable":
                raise RuntimeError("injected crash")

        with self.assertRaisesRegex(RuntimeError, "injected crash"):
            self.store(fail)
        self.assertTrue((self.output / "transaction.json").is_file())
        committed = self.recover()
        self.assertEqual(set(committed), self.expected)
        self.assertTrue(json.loads((self.output / "completion.json").read_text())["complete"])
        self.assertFalse((self.output / "transaction.json").exists())
        manifest_path = self.output / "completion.json"
        raw_path = self.output / committed["Debug-alloc/000-00.json"]["path"]
        before = {
            path: hashlib.sha256(path.read_bytes()).hexdigest()
            for path in (manifest_path, raw_path)
        }
        verified = recover(
            self.output, IDENTITY_DIGEST, self.expected,
            allow_completed=True, reject_pending=True,
        )
        self.assertEqual(verified, committed)
        self.assertEqual(
            recover(
                self.output, IDENTITY_DIGEST, self.expected,
                allow_completed=True, reject_pending=True,
            ),
            committed,
        )
        after = {
            path: hashlib.sha256(path.read_bytes()).hexdigest()
            for path in (manifest_path, raw_path)
        }
        self.assertEqual(after, before)
        with self.assertRaisesRegex(RunnerError, "cannot be resumed or extended"):
            self.recover()

    def test_corrupt_manifest_and_raw_are_rejected(self):
        self.store()
        manifest = self.output / "completion.json"
        original = manifest.read_bytes()
        manifest.write_text("{truncated")
        with self.assertRaises(RunnerError):
            self.recover()
        manifest.write_bytes(original)
        raw = next((self.output / "raw").rglob("*.json"))
        raw.write_text("{}")
        with self.assertRaises(RunnerError):
            self.recover()

    def test_orphan_raw_and_duplicate_ids_are_rejected(self):
        self.store()
        orphan = self.output / "raw" / "Debug-alloc" / "orphan.json"
        orphan.write_text("{}")
        with self.assertRaises(RunnerError):
            self.recover()
        orphan.unlink()
        manifest_path = self.output / "completion.json"
        manifest = json.loads(manifest_path.read_text())
        manifest["records"].append(manifest["records"][0])
        manifest_path.write_bytes(canonical(manifest))
        with self.assertRaises(RunnerError):
            self.recover()

    def test_orphan_staging_is_rejected(self):
        (self.output / ".staging" / "orphan.json").write_text("{}")
        with self.assertRaises(RunnerError):
            self.recover()


class LockTests(unittest.TestCase):
    def test_exclusive_lock_and_owner_release(self):
        with tempfile.TemporaryDirectory() as directory:
            first, second = OutputLock(directory, IDENTITY_DIGEST), OutputLock(directory, IDENTITY_DIGEST)
            first.acquire()
            try:
                with self.assertRaises((RunnerError, FileExistsError)):
                    second.acquire()
            finally:
                first.release()
            self.assertFalse((Path(directory) / ".runner.lock").exists())

    def test_lock_records_owner_and_experiment(self):
        with tempfile.TemporaryDirectory() as directory:
            lock = OutputLock(directory, IDENTITY_DIGEST)
            lock.acquire()
            try:
                value = json.loads((Path(directory) / ".runner.lock").read_text())
                self.assertEqual(value["identity_digest"], IDENTITY_DIGEST)
                self.assertEqual(value["pid"], os.getpid())
                self.assertTrue(value["process_start"])
            finally:
                lock.release()


class FakeExecutableTests(unittest.TestCase):
    def test_fake_benchmark_process_produces_valid_json_fixture(self):
        with tempfile.TemporaryDirectory() as directory:
            executable = Path(directory) / "fake_benchmark.py"
            executable.write_text(
                "import json,sys\nfrom pathlib import Path\n"
                "case='BM_EcsWorkloadScan/1000/2/8/0/real_time'\n"
                "out=next(a.split('=',1)[1] for a in sys.argv if a.startswith('--benchmark_out='))\n"
                "r={'name':case,'run_name':case,'run_type':'iteration','iterations':1,"
                "'real_time':1.0,'time_unit':'ns','items_per_second':1.0,"
                "'process_peak_rss_available':1,'process_peak_rss_bytes':4096,"
                "'allocations_available':1,'cpp_new_calls_per_iteration':0.0}\n"
                "Path(out).write_text(json.dumps({'benchmarks':[r]}))\n"
            )
            with tempfile.TemporaryDirectory() as output:
                target = Path(output) / "fixture.json"
                subprocess.run([sys.executable, str(executable), "--benchmark_out=" + str(target)], check=True)
                self.assertEqual(validate_record(json.loads(target.read_text()), CASE, True)["iterations"], 1)


class PreMutationValidationTests(TransactionFixture):

    def test_durable_commit_event_order(self):
        events = []
        store_result(self.output, IDENTITY_DIGEST, self.expected, self.records,
                     "Debug-alloc/000-00.json", result_document(),
                     fault=lambda event: events.append(event))
        self.assertEqual(events, [
            "staging-fsynced", "journal:fsynced", "journal:replaced",
            "journal-durable", "raw-published", "manifest-committed", "journal-removed",
        ])

    def test_non_finite_extra_json_metric_is_rejected_before_staging(self):
        invalid = result_document()
        invalid["benchmarks"][0]["unexpected_metric"] = float("nan")
        with self.assertRaises(ValueError):
            store_result(self.output, IDENTITY_DIGEST, self.expected, self.records,
                         "Debug-alloc/000-00.json", invalid)
        self.assertEqual(list((self.output / ".staging").iterdir()), [])
        self.assertFalse((self.output / "transaction.json").exists())

    def test_duplicate_json_object_keys_are_rejected(self):
        manifest = self.output / "completion.json"
        manifest.write_text('{"protocol_version":3,"protocol_version":3}')
        with self.assertRaises(RunnerError):
            self.recover()

    def test_invalid_record_is_rejected_before_staging_or_journal(self):
        invalid = result_document()
        invalid["benchmarks"][0]["name"] = "BM_WrongCase"
        with self.assertRaises(ValueError):
            store_result(self.output, IDENTITY_DIGEST, self.expected, self.records,
                         "Debug-alloc/000-00.json", invalid, cases=[CASE])
        self.assertEqual(list((self.output / ".staging").iterdir()), [])
        self.assertFalse((self.output / "transaction.json").exists())
        self.assertEqual(list((self.output / "raw").rglob("*")), [])


    def test_completed_experiment_cannot_be_extended_or_resumed(self):
        store_result(self.output, IDENTITY_DIGEST, self.expected, self.records,
                     "Debug-alloc/000-00.json", result_document())
        store_result(self.output, IDENTITY_DIGEST, self.expected, self.records,
                     "Debug-alloc/000-01.json", result_document())
        probe = {"benchmarks": [{
            "name": "BM_EcsAllocationProbe", "run_name": "BM_EcsAllocationProbe",
            "run_type": "iteration", "iterations": 1,
        }]}
        store_result(self.output, IDENTITY_DIGEST, self.expected, self.records,
                     "Debug-alloc/allocation-probe.json", probe)
        with self.assertRaises(RunnerError):
            self.recover()

    def test_wrong_journal_identity_fails_before_publication(self):
        transaction_id = "b" * 32
        record_id = "Debug-alloc/000-00.json"
        stage = self.output / ".staging" / (transaction_id + ".json")
        payload = canonical(result_document())
        stage.write_bytes(payload)
        journal = {
            "protocol_version": 3, "transaction_id": transaction_id,
            "identity_digest": "c" * 64, "record_id": record_id,
            "staging_path": ".staging/" + transaction_id + ".json",
            "raw_path": "raw/Debug-alloc/000-00.json",
            "record_sha256": __import__("hashlib").sha256(payload).hexdigest(),
        }
        (self.output / "transaction.json").write_bytes(canonical(journal))
        with self.assertRaises(RunnerError):
            self.recover()
        self.assertTrue(stage.is_file())
        self.assertFalse((self.output / "raw/Debug-alloc/000-00.json").exists())


class RepetitionAcceptanceTests(unittest.TestCase):
    def test_full_two_repetition_count_is_2306_but_not_accepted(self):
        self.assertEqual(len(planned(matrix(), 2)), 2306)
        with self.assertRaises(SystemExit):
            main(["/tmp/ge-0142-repetitions-2", "--repetitions", "2"])



class LinuxCpuInfoParserTests(unittest.TestCase):
    def cpu_record(self, processor, physical=0, core=0, vendor="GenuineIntel",
                   model_name="Example CPU", family="6", model="158", stepping="10",
                   separator=": ", key_suffix=""):
        values = (
            ("processor", str(processor)), ("vendor_id", vendor),
            ("model name", model_name), ("cpu family", family),
            ("model", model), ("stepping", stepping),
            ("physical id", str(physical)), ("core id", str(core)),
        )
        return "\n".join(f"{key}{key_suffix}{separator}{value}" for key, value in values)

    def test_realistic_tabs_and_whitespace_produce_canonical_identity(self):
        fixture = "\n\n".join((
            self.cpu_record(0, 0, 0, separator="\t:   ", key_suffix="\t"),
            self.cpu_record(2, 0, 0, separator=" \t: ", key_suffix=" "),
            self.cpu_record(7, 1, 3, separator="\t: ", key_suffix="\t"),
        ))
        parsed = parse_linux_cpuinfo(fixture)
        self.assertEqual(parsed["vendor"], "GenuineIntel")
        self.assertEqual(parsed["model"], "Example CPU")
        self.assertEqual(parsed["family"], "6")
        self.assertEqual(parsed["model_id"], "158")
        self.assertEqual(parsed["stepping"], "10")
        self.assertEqual(parsed["logical_cpu_ids"], ["0", "2", "7"])
        self.assertEqual(parsed["logical_cpu_count"], 3)
        self.assertEqual(parsed["physical_core_count"], 2)

    def test_single_space_fixture_has_same_canonical_result(self):
        ordinary = parse_linux_cpuinfo("\n\n".join((
            self.cpu_record(0, 0, 0), self.cpu_record(2, 0, 0),
            self.cpu_record(7, 1, 3),
        )))
        tabs = parse_linux_cpuinfo("\n\n".join((
            self.cpu_record(0, 0, 0, separator="\t: ", key_suffix="\t"),
            self.cpu_record(2, 0, 0, separator="\t: ", key_suffix="\t"),
            self.cpu_record(7, 1, 3, separator="\t: ", key_suffix="\t"),
        )))
        self.assertEqual(ordinary, tabs)

    def test_value_is_split_only_at_first_colon(self):
        fixture = self.cpu_record(0).replace(
            "model name: Example CPU", "model name: Example: CPU"
        )
        self.assertEqual(parse_linux_cpuinfo(fixture)["model"], "Example: CPU")

    def test_duplicate_normalized_key_fails_closed(self):
        fixture = self.cpu_record(0) + "\nprocessor\t: 1"
        with self.assertRaisesRegex(RunnerError, "duplicate.*processor"):
            parse_linux_cpuinfo(fixture)

    def test_every_required_field_is_mandatory_and_nonempty_in_each_record(self):
        fields = ("processor", "vendor_id", "model name", "cpu family",
                  "model", "stepping", "physical id", "core id")
        for field in fields:
            for empty in (False, True):
                second = self.cpu_record(1, 0, 1)
                if empty:
                    second = "\n".join(
                        f"{field}: " if line.startswith(field + ":") else line
                        for line in second.splitlines()
                    )
                else:
                    second = "\n".join(
                        line for line in second.splitlines()
                        if not line.startswith(field + ":")
                    )
                with self.subTest(field=field, empty=empty), self.assertRaises(RunnerError):
                    parse_linux_cpuinfo(self.cpu_record(0) + "\n\n" + second)

    def test_invalid_negative_and_non_numeric_integer_fields_fail_closed(self):
        values = {"processor": "0", "cpu family": "6", "model": "158",
                  "stepping": "10", "physical id": "0", "core id": "0"}
        for field, original in values.items():
            for value in ("-1", "x"):
                fixture = self.cpu_record(0).replace(
                    f"{field}: {original}", f"{field}: {value}"
                )
                with self.subTest(field=field, value=value), self.assertRaises(RunnerError):
                    parse_linux_cpuinfo(fixture)

    def test_duplicate_logical_processor_id_fails_but_sparse_ids_are_allowed(self):
        with self.assertRaisesRegex(RunnerError, "duplicate logical"):
            parse_linux_cpuinfo(self.cpu_record(4) + "\n\n" + self.cpu_record(4, 0, 1))
        parsed = parse_linux_cpuinfo(self.cpu_record(4) + "\n\n" + self.cpu_record(19, 0, 1))
        self.assertEqual(parsed["logical_cpu_ids"], ["19", "4"])
        self.assertEqual(parsed["logical_cpu_count"], 2)

    def test_conflicting_shared_identity_fields_fail_closed(self):
        originals = {"vendor_id": "GenuineIntel", "model name": "Example CPU",
                     "cpu family": "6", "model": "158", "stepping": "10"}
        alternatives = ("OtherVendor", "Other CPU", "7", "99", "2")
        for (field, original), value in zip(originals.items(), alternatives):
            second = self.cpu_record(1, 0, 1).replace(
                f"{field}: {original}", f"{field}: {value}"
            )
            with self.subTest(field=field), self.assertRaisesRegex(RunnerError, "conflicting CPU"):
                parse_linux_cpuinfo(self.cpu_record(0) + "\n\n" + second)

    def test_smt_siblings_share_one_physical_core(self):
        parsed = parse_linux_cpuinfo(
            self.cpu_record(0, 0, 0) + "\n\n" + self.cpu_record(1, 0, 0)
            + "\n\n" + self.cpu_record(2, 0, 1)
        )
        self.assertEqual(parsed["logical_cpu_count"], 3)
        self.assertEqual(parsed["physical_core_count"], 2)

    def test_empty_malformed_and_ambiguous_records_fail_closed(self):
        invalid = (
            "", " \t\n", self.cpu_record(0) + "\n\n\n" + self.cpu_record(1, 0, 1),
            self.cpu_record(0) + "\nnot-a-field",
            "\n".join(self.cpu_record(0).splitlines()[:3]),
        )
        for fixture in invalid:
            with self.subTest(fixture=fixture), self.assertRaises(RunnerError):
                parse_linux_cpuinfo(fixture)

    def test_host_state_linux_path_uses_production_parser(self):
        fixture = self.cpu_record(0)
        with mock.patch("run.platform_name", return_value="linux"), \
             mock.patch("run.parse_linux_cpuinfo", wraps=parse_linux_cpuinfo) as parser, \
             mock.patch("run.Path.read_text", return_value="MemTotal: 1024 kB\n"), \
             mock.patch("run.Path.glob", return_value=[]), \
             mock.patch("run.host_id", return_value="fixture-host-id"):
            with self.assertRaisesRegex(RunnerError, "power policy unavailable"):
                host_state(cpuinfo_text=fixture)
        parser.assert_called_once_with(fixture)

    def test_host_state_still_fails_closed_without_cpufreq_policy(self):
        fixture = self.cpu_record(0)
        with mock.patch("run.platform_name", return_value="linux"), \
             mock.patch("run.Path.read_text", return_value="MemTotal: 1024 kB\n"), \
             mock.patch("run.Path.glob", return_value=[]), \
             mock.patch("run.host_id", return_value="fixture-host-id"):
            with self.assertRaisesRegex(RunnerError, "power policy unavailable"):
                host_state(cpuinfo_text=fixture)

    def test_host_state_rejects_each_missing_cpufreq_requirement(self):
        fixture = self.cpu_record(0)
        required = ("scaling_governor", "scaling_min_freq", "scaling_max_freq")
        for missing in required:
            with tempfile.TemporaryDirectory() as directory:
                policy = Path(directory) / "policy0"
                policy.mkdir()
                for field in required:
                    if field != missing:
                        (policy / field).write_text("fixture\n")
                original_read_text = Path.read_text

                def read_fixture_text(path, *args, **kwargs):
                    if path == Path("/proc/meminfo"):
                        return "MemTotal: 1024 kB\n"
                    return original_read_text(path, *args, **kwargs)

                with (
                    mock.patch("run.platform_name", return_value="linux"),
                    mock.patch("run.Path.glob", return_value=[policy]),
                    mock.patch("run.Path.read_text", autospec=True, side_effect=read_fixture_text),
                ):
                    with self.subTest(missing=missing), self.assertRaisesRegex(
                        RunnerError, "CPU power policy field unavailable"
                    ):
                        host_state(cpuinfo_text=fixture)






    def test_committed_build_snapshot_is_never_recreated_or_overwritten(self):
        from run import preserve_build_snapshot, RunnerError
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            source = root / "build-cache"
            snapshot = root / "committed-cache"
            source.write_bytes(b"current build cache")
            with self.assertRaisesRegex(RunnerError, "snapshot missing or changed"):
                preserve_build_snapshot(source, snapshot, committed=True)
            self.assertFalse(snapshot.exists())
            snapshot.write_bytes(b"tampered committed snapshot")
            with self.assertRaisesRegex(RunnerError, "snapshot missing or changed"):
                preserve_build_snapshot(source, snapshot, committed=True)
            self.assertEqual(snapshot.read_bytes(), b"tampered committed snapshot")
            snapshot.unlink()
            preserve_build_snapshot(source, snapshot, committed=False)
            self.assertEqual(snapshot.read_bytes(), source.read_bytes())
            source.write_bytes(b"later build cache")
            with self.assertRaisesRegex(RunnerError, "trusted evidence would be overwritten"):
                preserve_build_snapshot(source, snapshot, committed=False)
            self.assertEqual(snapshot.read_bytes(), b"current build cache")

    def test_pause_request_survives_until_paused_state_is_durable(self):
        from run import Lifecycle, pause_session, PAUSE_REQUEST, LIFECYCLE_STATE
        with tempfile.TemporaryDirectory() as temporary:
            output = Path(temporary)
            (output / "identity.json").write_text("{}")
            pause_session(output)
            lifecycle = Lifecycle(output, None)
            expected = {"Debug-timing/000-00.json", "Debug-timing/001-00.json"}
            lifecycle.write_state("0" * 64, {}, expected, "PAUSED")
            state = json.loads((output / LIFECYCLE_STATE).read_text())
            self.assertEqual(state["status"], "PAUSED")
            self.assertTrue((output / PAUSE_REQUEST).exists())
            lifecycle.consume_request()
            self.assertFalse((output / PAUSE_REQUEST).exists())
            persisted = json.loads((output / LIFECYCLE_STATE).read_text())
            self.assertEqual(persisted["status"], "PAUSED")
            self.assertEqual(persisted["next_record_id"], "Debug-timing/000-00.json")
            with self.assertRaisesRegex(RunnerError, "outside the four execution configurations"):
                next_record_id({"a", "b"}, {})

class DarwinFormatParserTests(unittest.TestCase):
    @staticmethod
    def cache_blob(cache_uuid, *, cache_type=1, subcache=None, image=True, format_version=10,
                   image_flags=0x80000000, image_uuid=None, text_size=256, mapping_base=None,
                   install_id=""):
        data = bytearray(4096)
        data[:16] = b"dyld_v1  arm64e\0"
        struct.pack_into("<II", data, 16, 552, 1)
        data[88:104] = cache_uuid
        struct.pack_into("<Q", data, 104, cache_type)
        struct.pack_into("<I", data, 220, format_version)
        base = 0x100000000
        mapping_base = mapping_base or base
        struct.pack_into("<QQQ", data, 224, base, 0x100000, 0x10000)
        struct.pack_into("<QQQII", data, 552, mapping_base, 4096, 0, 7, 5)
        if image:
            image_uuid = image_uuid or (b"I" * 16)
            struct.pack_into("<QQ", data, 136, 600, 1)
            data[600:616] = image_uuid
            struct.pack_into("<QII", data, 616, mapping_base + 1024, text_size, 700)
            data[700:700 + len(b"/usr/lib/libfixture.dylib\0")] = b"/usr/lib/libfixture.dylib\0"
            install_bytes = install_id.encode("utf-8") + (b"\0" if install_id else b"")
            install_command_size = ((24 + len(install_bytes) + 7) // 8) * 8 if install_id else 0
            command_count = 2 if install_id else 1
            command_bytes = 24 + install_command_size
            struct.pack_into(
                "<IiiIIII", data, 1024, 0xFEEDFACF, 0x0100000C, 0, 6,
                command_count, command_bytes, image_flags,
            )
            struct.pack_into("<II", data, 1056, 0x1B, 24)
            data[1064:1080] = image_uuid
            if install_id:
                command_offset = 1080
                struct.pack_into(
                    "<IIIIII", data, command_offset, 0xD, install_command_size,
                    24, 0, 0, 0,
                )
                data[command_offset + 24:command_offset + 24 + len(install_bytes)] = install_bytes
        if subcache:
            struct.pack_into("<II", data, 392, 800, 1)
            data[800:816] = subcache[0]
            struct.pack_into("<Q", data, 816, 0x1000)
            suffix = subcache[1].encode("ascii")
            data[824:824 + len(suffix)] = suffix
        return bytes(data)

    def test_parse_current_supported_cache_and_macho_uuid(self):
        from run import parse_dyld_cache_blob
        parsed = parse_dyld_cache_blob(self.cache_blob(b"C" * 16))
        self.assertEqual(parsed["format_version"], 10)
        self.assertEqual(parsed["uuid"], (b"C" * 16).hex())
        self.assertEqual(parsed["images"][0]["uuid"], (b"I" * 16).hex())
        self.assertEqual(parsed["images"][0]["macho"]["filetype"], 6)
        self.assertTrue(parsed["images"][0]["macho"]["flags"] & 0x80000000)

    def test_parse_main_and_declared_subcache_inventory_with_file_identity(self):
        from run import inspect_dyld_cache_set
        with tempfile.TemporaryDirectory() as temporary:
            main = Path(temporary) / "dyld_shared_cache_arm64e"
            sub_uuid = b"S" * 16
            main.write_bytes(self.cache_blob(b"C" * 16, cache_type=2, subcache=(sub_uuid, ".01")))
            Path(str(main) + ".01").write_bytes(
                self.cache_blob(sub_uuid, cache_type=2, image=False, mapping_base=0x100001000)
            )
            result = inspect_dyld_cache_set(main)
            self.assertEqual([item["uuid"] for item in result["files"]],
                             [(b"C" * 16).hex(), sub_uuid.hex()])
            self.assertEqual(len(result["images"]), 1)
            self.assertEqual(len(result["files"][0]["sha256"]), 64)

    def test_cache_parser_rejects_unknown_version_truncation_and_mapping_overflow(self):
        from run import parse_dyld_cache_blob
        with self.assertRaisesRegex(RunnerError, "unsupported dyld cache formatVersion"):
            parse_dyld_cache_blob(self.cache_blob(b"C" * 16, format_version=11))
        with self.assertRaisesRegex(RunnerError, "truncated or unsupported"):
            parse_dyld_cache_blob(b"dyld_v1")
        malformed = bytearray(self.cache_blob(b"C" * 16))
        struct.pack_into("<I", malformed, 20, 0xFFFFFFFF)
        with self.assertRaisesRegex(RunnerError, "mapping table layout/count is unsupported"):
            parse_dyld_cache_blob(malformed)

    def test_cache_parser_rejects_macho_flag_uuid_mapping_and_suffix_errors(self):
        from run import parse_dyld_cache_blob
        mismatched_uuid = bytearray(self.cache_blob(b"C" * 16, image_uuid=b"X" * 16))
        mismatched_uuid[1064:1080] = b"Y" * 16
        cases = [
            (self.cache_blob(b"C" * 16, image_flags=0), "MH_DYLIB_IN_CACHE"),
            (bytes(mismatched_uuid), "LC_UUID does not match"),
            (self.cache_blob(b"C" * 16, text_size=8192), "text mapping is incomplete"),
            (self.cache_blob(b"C" * 16, cache_type=2, subcache=(b"S" * 16, "../escape")),
             "suffix/UUID/VM offset"),
        ]
        for blob, message in cases:
            with self.subTest(message=message), self.assertRaisesRegex(RunnerError, message):
                parse_dyld_cache_blob(blob)

    def test_dyld_all_image_infos_version_size_uuid_base_and_detached_checks(self):
        from run import parse_dyld_all_image_infos
        payload = bytearray(184)
        struct.pack_into("<I", payload, 0, 15)
        struct.pack_into("<Q", payload, 152, 0x4000)
        payload[160:176] = b"U" * 16
        struct.pack_into("<Q", payload, 176, 0x180000000)
        parsed = parse_dyld_all_image_infos(payload)
        self.assertEqual(parsed["shared_cache_uuid"], (b"U" * 16).hex())
        self.assertEqual(parsed["shared_cache_base_address"], 0x180000000)
        self.assertEqual(parsed["shared_cache_slide"], 0x4000)
        with self.assertRaisesRegex(RunnerError, "truncated"):
            parse_dyld_all_image_infos(payload[:180])
        struct.pack_into("<I", payload, 0, 14)
        with self.assertRaisesRegex(RunnerError, "lacks sharedCacheBaseAddress"):
            parse_dyld_all_image_infos(payload)
        struct.pack_into("<I", payload, 0, 15)
        payload[24] = 1
        with self.assertRaisesRegex(RunnerError, "detached from dyld shared cache"):
            parse_dyld_all_image_infos(payload)

    def test_child_provenance_never_substitutes_current_process_or_partial_evidence(self):
        from run import validate_child_sidecar
        fixture = CompiledObserverProtocolTests()
        with tempfile.TemporaryDirectory() as temporary:
            document, binary, provenance, identity, measurement, build_id = (
                fixture._sidecar_fixture(Path(temporary))
            )
            arguments = {
                "child_pid": 700, "binary": binary,
                "executable_sha256": document["executable_sha256"],
                "identity_digest": identity, "measurement_id": measurement,
                "build_snapshot_id": build_id, "benchmark_case": CASE,
                "repetition": 0, "build_provenance": provenance,
            }
            self.assertEqual(validate_child_sidecar(document, **arguments)["child_pid"], 700)
            invalid = json.loads(json.dumps(document))
            invalid["child_pid"] = 701
            with self.assertRaisesRegex(RunnerError, "pinned measurement identity"):
                validate_child_sidecar(invalid, **arguments)
            invalid = json.loads(json.dumps(document))
            invalid["events"] = []
            with self.assertRaisesRegex(RunnerError, "event journal sequence boundaries"):
                validate_child_sidecar(invalid, **arguments)
            invalid = json.loads(json.dumps(document))
            invalid["final_mappings"][0]["pid"] = 701
            invalid["mappings"] = invalid["final_mappings"]
            with self.assertRaisesRegex(RunnerError, "invalid PID/path/range"):
                validate_child_sidecar(invalid, **arguments)

    def test_cache_runtime_path_uses_image_text_not_relative_lc_id(self):
        from run import validate_child_sidecar

        fixture = CompiledObserverProtocolTests()
        parser_fixture = DarwinFormatParserTests()
        install_names = (
            "@rpath/libfixture.dylib",
            "@loader_path/libfixture.dylib",
            "@executable_path/libfixture.dylib",
            "/usr/lib/libfixture.dylib",
        )
        for install_name in install_names:
            with tempfile.TemporaryDirectory() as temporary:
                document, binary, provenance, identity, measurement, _ = (
                    fixture._sidecar_fixture(Path(temporary))
                )
                cache_path = Path(document["initial_images"][0]["path"])
                cache_path.write_bytes(
                    parser_fixture.cache_blob(b"C" * 16, install_id=install_name)
                )
                status = os.stat(cache_path, follow_symlinks=False)
                file_identity = {
                    "device": status.st_dev,
                    "inode": status.st_ino,
                    "size": status.st_size,
                    "mtime_seconds": status.st_mtime_ns // 1_000_000_000,
                    "mtime_nanoseconds": status.st_mtime_ns % 1_000_000_000,
                }
                for image in document["initial_images"] + document["final_images"]:
                    image["runtime_path"] = ""
                    image["install_id"] = install_name
                    image["file_identity"] = file_identity
                for mapping in (
                    document["initial_mappings"] + document["final_mappings"]
                    + document["mappings"]
                ):
                    mapping.update(file_identity)

                candidate_provenance = json.loads(json.dumps(provenance))
                candidate_provenance["dependencies"]["runtime_install_names"] = [install_name]
                candidate_build_id = hashlib.sha256(canonical(candidate_provenance)).hexdigest()
                document["build_snapshot_id"] = candidate_build_id
                arguments = {
                    "child_pid": 700,
                    "binary": binary,
                    "executable_sha256": document["executable_sha256"],
                    "identity_digest": identity,
                    "measurement_id": measurement,
                    "build_snapshot_id": candidate_build_id,
                    "benchmark_case": CASE,
                    "repetition": 0,
                    "build_provenance": candidate_provenance,
                }
                result = validate_child_sidecar(document, **arguments)
                resolved = result["final_images"][0]
                self.assertEqual(resolved["path"], "/usr/lib/libfixture.dylib")
                self.assertEqual(resolved["backing_path"], str(cache_path.resolve()))
                self.assertEqual(resolved["install_id"], install_name)

        with tempfile.TemporaryDirectory() as temporary:
            document, binary, provenance, identity, measurement, build_id = (
                fixture._sidecar_fixture(Path(temporary))
            )
            arguments = {
                "child_pid": 700,
                "binary": binary,
                "executable_sha256": document["executable_sha256"],
                "identity_digest": identity,
                "measurement_id": measurement,
                "build_snapshot_id": build_id,
                "benchmark_case": CASE,
                "repetition": 0,
                "build_provenance": provenance,
            }
            invalid = json.loads(json.dumps(document))
            invalid["initial_images"][0]["install_id"] = "/usr/lib/libother.dylib"
            invalid["final_images"][0]["install_id"] = "/usr/lib/libother.dylib"
            with self.assertRaisesRegex(RunnerError, "absolute cache LC_ID_DYLIB"):
                validate_child_sidecar(invalid, **arguments)

            invalid = json.loads(json.dumps(document))
            invalid["initial_images"][0]["install_id"] = "relative/libfixture.dylib"
            invalid["final_images"][0]["install_id"] = "relative/libfixture.dylib"
            with self.assertRaisesRegex(RunnerError, "unsupported relative cache LC_ID_DYLIB"):
                validate_child_sidecar(invalid, **arguments)

            invalid = json.loads(json.dumps(document))
            invalid["initial_images"][0]["runtime_path"] = "/usr/lib/libfixture.dylib"
            invalid["final_images"][0]["runtime_path"] = "/usr/lib/libfixture.dylib"
            with self.assertRaisesRegex(RunnerError, "runtime path is malformed"):
                validate_child_sidecar(invalid, **arguments)

            invalid = json.loads(json.dumps(document))
            for image in invalid["initial_images"] + invalid["final_images"]:
                image["file_identity"]["inode"] += 1
            with self.assertRaisesRegex(RunnerError, "backing-file identity changed"):
                validate_child_sidecar(invalid, **arguments)


    def test_child_provenance_requires_full_same_pid_cache_mapping_and_runtime_identity(self):
        from run import validate_child_sidecar
        fixture = CompiledObserverProtocolTests()
        with tempfile.TemporaryDirectory() as temporary:
            document, binary, provenance, identity, measurement, build_id = (
                fixture._sidecar_fixture(Path(temporary))
            )
            arguments = {
                "child_pid": 700, "binary": binary,
                "executable_sha256": document["executable_sha256"],
                "identity_digest": identity, "measurement_id": measurement,
                "build_snapshot_id": build_id, "benchmark_case": CASE,
                "repetition": 0, "build_provenance": provenance,
            }
            proof = validate_child_sidecar(document, **arguments)
            self.assertEqual(proof["child_pid"], 700)
            self.assertEqual(proof["shared_cache_uuid"], (b"C" * 16).hex())
            self.assertEqual(proof["cache_files"][0]["uuid"], (b"C" * 16).hex())
            invalid = json.loads(json.dumps(document))
            invalid["final_mappings"][0]["end"] -= 1
            invalid["mappings"] = invalid["final_mappings"]
            with self.assertRaisesRegex(RunnerError, "cache image __TEXT mapping"):
                validate_child_sidecar(invalid, **arguments)
            invalid = json.loads(json.dumps(document))
            invalid["shared_cache"]["slide"] = 0x20000
            with self.assertRaisesRegex(RunnerError, "base/slide differs"):
                validate_child_sidecar(invalid, **arguments)

    def test_current_process_task_adapter_fails_closed_off_macos(self):
        from run import current_process_task_dyld_info
        with mock.patch("run.platform_name", return_value="linux"):
            with self.assertRaisesRegex(RunnerError, "requires 64-bit macOS"):
                current_process_task_dyld_info()

class CompiledObserverProtocolTests(unittest.TestCase):
    def test_bounded_event_journal_compiles_and_checks_concurrency_boundaries(self):
        compiler = shutil.which("c++") or shutil.which("clang++")
        if compiler is None:
            self.skipTest("no C++ compiler available for deterministic observer protocol test")
        repository = Path(__file__).resolve().parents[3]
        observer_dir = repository / "benchmarks" / "main_executor"
        source = observer_dir / "dyld_observer.cpp"
        self.assertTrue(source.is_file())
        harness = r"""
#include <dyld_observer.h>
#include <array>
#include <atomic>
#include <cassert>
#include <memory>
#include <string>
#include <thread>
#include <vector>
using namespace NBenchmarks::NDyldObserver;
struct SDyldInfoBoundsFixture {
    uint32_t version = 17;
    bool processDetachedFromSharedRegion = false;
    uintptr_t sharedCacheBaseAddress = 1;
    uint64_t sharedCacheSlide = 0;
    std::array<uint8_t, 16> sharedCacheUUID{};
    uint32_t aotInfoCount = 0;
    uintptr_t aotInfoArray = 0;
    uintptr_t aotSharedCacheBaseAddress = 0;
    std::array<uint8_t, 16> aotSharedCacheUUID{};
};
int main() {
    constexpr std::size_t supportedVersionOnlySize =
            offsetof(SDyldInfoBoundsFixture, version) + sizeof(decltype(SDyldInfoBoundsFixture::version));
    constexpr std::size_t requiredDyldInfoSize =
            offsetof(SDyldInfoBoundsFixture, aotSharedCacheUUID) +
            sizeof(decltype(SDyldInfoBoundsFixture::aotSharedCacheUUID));
    const SDyldInfoBoundsFixture truncatedInfo{};
    assert(truncatedInfo.version == 17);
    assert(supportedVersionOnlySize < requiredDyldInfoSize);
    assert(!IsDyldInfoSizeSufficientForTesting(supportedVersionOnlySize, requiredDyldInfoSize));
    assert(!IsDyldInfoSizeSufficientForTesting(requiredDyldInfoSize - 1, requiredDyldInfoSize));
    assert(IsDyldInfoSizeSufficientForTesting(requiredDyldInfoSize, requiredDyldInfoSize));
    assert(IsDyldInfoSizeSufficientForTesting(requiredDyldInfoSize + 1, requiredDyldInfoSize));

    std::array<uint8_t, 16> uuid{};
    uuid[0] = 0x41;
    char boundedPath[PATH_CAPACITY]{};
    assert(CopyBoundedPath(boundedPath, sizeof(boundedPath), "/tmp/observer-image"));
    assert(std::string(boundedPath) == "/tmp/observer-image");
    std::string tooLongPath(PATH_CAPACITY, 'x');
    assert(!CopyBoundedPath(boundedPath, sizeof(boundedPath), tooLongPath.c_str()));
    assert(!CopyBoundedPath(boundedPath, sizeof(boundedPath), ""));
    const std::array<const char*, 4> installIds = {
        "@rpath/libfixture.dylib", "@loader_path/libfixture.dylib",
        "@executable_path/libfixture.dylib", "/usr/lib/libfixture.dylib"
    };
    for (const char* installId: installIds) {
        char runtimePath[PATH_CAPACITY]{};
        assert(SelectRuntimePath(true, "/System/Library/dyld/dyld_shared_cache_arm64e",
                                 installId, runtimePath, sizeof(runtimePath)));
        assert(runtimePath[0] == 0);
        assert(SelectRuntimePath(false, "/usr/lib/libfixture.dylib",
                                 installId, runtimePath, sizeof(runtimePath)));
        assert(std::string(runtimePath) == "/usr/lib/libfixture.dylib");
    }
    char invalidRuntimePath[PATH_CAPACITY]{};
    assert(!SelectRuntimePath(true, "relative/cache", "@rpath/libfixture.dylib",
                              invalidRuntimePath, sizeof(invalidRuntimePath)));
    auto journal = std::make_unique<CEventJournal>();
    journal->SetPhase(EPhase::RECONCILING);
    assert(journal->RecordForTesting(EEventKind::ADD, 0x1000, 0, uuid, 1, nullptr, nullptr));
    assert(journal->RecordForTesting(EEventKind::ADD, 0x2000, 0, uuid, 2, nullptr, nullptr));
    assert(journal->RecordForTesting(EEventKind::REMOVE, 0x1000, 0, uuid, 3, nullptr, nullptr));
    std::vector<SEvent> events;
    std::vector<SEvent> active;
    assert(journal->CopyEvents(events));
    assert(journal->Replay(events, active));
    assert(events.size() == 3 && active.size() == 1 && active[0].Header == 0x2000);

    auto duplicate = std::make_unique<CEventJournal>();
    duplicate->SetPhase(EPhase::RECONCILING);
    duplicate->RecordForTesting(EEventKind::ADD, 0x2100, 0, uuid, 6, nullptr, nullptr);
    duplicate->RecordForTesting(EEventKind::ADD, 0x2100, 0, uuid, 7, nullptr, nullptr);
    assert(duplicate->CopyEvents(events));
    assert(!duplicate->Replay(events, active));
    auto unmatched = std::make_unique<CEventJournal>();
    unmatched->SetPhase(EPhase::RECONCILING);
    unmatched->RecordForTesting(EEventKind::REMOVE, 0x2200, 0, uuid, 8, nullptr, nullptr);
    assert(unmatched->CopyEvents(events));
    assert(!unmatched->Replay(events, active));

    auto clean = std::make_unique<CEventJournal>();
    clean->SetPhase(EPhase::RECONCILING);
    assert(clean->RecordForTesting(EEventKind::ADD, 0x3000, 0, uuid, 4, nullptr, nullptr));
    uint64_t before = 0, boundary = 0, after = 0;
    assert(clean->TryStableSnapshot(before));
    clean->SetPhase(EPhase::TRANSITION);
    assert(clean->TryStableSnapshot(boundary) && boundary == before);
    clean->SetPhase(EPhase::MEASUREMENT_WINDOW);
    assert(clean->TryStableSnapshot(after) && after == boundary);
    clean->SetPhase(EPhase::TRANSITION);
    assert(clean->TryStableSnapshot(after) && after == before);
    clean->SetPhase(EPhase::FINALIZING);
    assert(clean->RecordForTesting(EEventKind::ADD, 0x3100, 0, uuid, 10, nullptr, nullptr));
    assert(!clean->IsFailed());

    auto during = std::make_unique<CEventJournal>();
    during->SetPhase(EPhase::MEASUREMENT_WINDOW);
    assert(!during->RecordForTesting(EEventKind::ADD, 0x4000, 0, uuid, 5, nullptr, nullptr));
    assert(during->IsFailed());
    auto transition = std::make_unique<CEventJournal>();
    transition->SetPhase(EPhase::TRANSITION);
    assert(!transition->RecordForTesting(EEventKind::ADD, 0x4100, 0, uuid, 9, nullptr, nullptr));
    assert(transition->IsFailed());

    auto concurrent = std::make_unique<CEventJournal>();
    std::atomic<uint32_t> entered{0};
    std::atomic<bool> release{false};
    auto record = [&](uintptr_t header) {
        concurrent->RecordForTesting(EEventKind::ADD, header, 0, uuid, header,
                                    &entered, &release);
    };
    std::thread first(record, 0x5000);
    std::thread second(record, 0x6000);
    while (entered.load(std::memory_order_acquire) != 2) {
        std::this_thread::yield();
    }
    release.store(true, std::memory_order_release);
    first.join();
    second.join();
    assert(concurrent->IsFailed());
    assert(concurrent->GetCount() == 2);
    assert(concurrent->CopyEvents(events));
    assert(events[0].Sequence == 0 && events[1].Sequence == 1);

    auto overflow = std::make_unique<CEventJournal>();
    for (uint64_t index = 0; index < EVENT_CAPACITY + 1; ++index) {
        overflow->RecordForTesting(EEventKind::ADD, 0x7000 + index, 0, uuid,
                                  index + 10, nullptr, nullptr);
    }
    assert(overflow->IsFailed() && overflow->GetCount() == EVENT_CAPACITY + 1);
    assert(!overflow->CopyEvents(events));

    auto unpublished = std::make_unique<CEventJournal>();
    unpublished->ReserveUnpublishedForTesting();
    assert(!unpublished->CopyEvents(events));

    auto metadata = std::make_unique<CEventJournal>();
    SEvent image{};
    image.Kind = EEventKind::ADD;
    image.Header = 0x9000;
    image.Slide = 0x1000;
    image.Uuid = uuid;
    image.Timestamp = 99;
    image.IsValid = true;
    image.FileType = 6;
    image.Flags = 0x80000000U;
    image.TextVmAddress = 0x8000;
    image.TextVmSize = 4096;
    image.TextFileOffset = 0;
    image.InstallId[0] = '/';
    image.InstallId[1] = 'x';
    image.InstallId[2] = 0;
    image.InstallIdLength = 2;
    assert(metadata->RecordImage(image));
    assert(metadata->CopyEvents(events) && events.size() == 1);
    assert(events[0].FileType == 6 && events[0].Flags == 0x80000000U);
    assert(events[0].TextVmAddress == 0x8000 && events[0].TextVmSize == 4096);
    assert(events[0].InstallIdLength == 2 && std::string(events[0].InstallId.data()) == "/x");
    return 0;
}
"""
        with tempfile.TemporaryDirectory() as temporary:
            directory = Path(temporary)
            harness_path = directory / "observer_protocol_test.cpp"
            executable = directory / "observer_protocol_test"
            harness_path.write_text(harness)
            subprocess.run([
                compiler, "-std=c++20", "-pthread", "-DGRAPHICS_ENGINE_DYLD_OBSERVER_TESTING",
                "-I", str(observer_dir), str(source), str(harness_path), "-o", str(executable),
            ], check=True, capture_output=True, text=True)
            subprocess.run([str(executable)], check=True, capture_output=True, text=True)

        cpp_source = source.read_text()
        bounds_check = cpp_source.split("const std::size_t requiredInfoSize", 1)[1].split(
            "mach_vm_address_t regionAddress", 1
        )[0]
        for field in (
            "version", "processDetachedFromSharedRegion", "sharedCacheBaseAddress",
            "sharedCacheSlide", "sharedCacheUUID", "aotInfoCount", "aotInfoArray",
            "aotSharedCacheBaseAddress", "aotSharedCacheUUID",
        ):
            self.assertIn(f"offsetof(dyld_all_image_infos, {field})", bounds_check)
            self.assertIn(f"sizeof(decltype(dyld_all_image_infos::{field}))", bounds_check)
        self.assertIn("IsDyldInfoSizeSufficient", bounds_check)
        region_validation = cpp_source.index("taskInfo.all_image_info_size > regionSize")
        info_cast = cpp_source.index("reinterpret_cast<const dyld_all_image_infos*>")
        aot_uuid_read = cpp_source.index("information->aotSharedCacheUUID")
        self.assertLess(region_validation, info_cast)
        self.assertLess(info_cast, aot_uuid_read)
        self.assertNotIn("taskInfo.all_image_info_size <", cpp_source[aot_uuid_read: aot_uuid_read + 500])
        callback = cpp_source.split("void CObserver::OnImage", 1)[1].split(
            "bool CObserver::Start", 1
        )[0]
        for forbidden in ("std::string", "std::mutex", "malloc(", "open(", "sha256",
                          "_dyld_image_count", "_dyld_get_image_name", "proc_pidinfo"):
            self.assertNotIn(forbidden, callback)
        self.assertNotIn("_dyld_image_count", cpp_source)
        self.assertNotIn("_dyld_get_image_header", cpp_source)
        self.assertNotIn("_dyld_get_image_vmaddr_slide", cpp_source)
        self.assertNotIn("_dyld_get_image_name", cpp_source)
        self.assertIn("SelectRuntimePath(image.IsCacheImage", cpp_source)
        self.assertIn("image.RuntimePath.assign(runtimePath.data())", cpp_source)
        self.assertIn("return isCacheImage || CopyBoundedPath(runtimePath, capacity, backingPath);",
                      cpp_source)
        self.assertIn("resolvedImage->IsCacheImage ? resolvedImage->BackingPath.c_str()",
                      cpp_source)
        callback_parser = cpp_source.split("bool ParseCallbackImage", 1)[1].split(
            "std::string JsonEscape", 1
        )[0]
        for forbidden in ("std::string", "std::vector", "std::mutex", "malloc(",
                          "new ", "open(", "proc_pidinfo", "mach_vm_region"):
            self.assertNotIn(forbidden, callback_parser)

    def _sidecar_fixture(self, directory):
        from run import digest
        cache_path = directory / "dyld_shared_cache_arm64e"
        cache_path.write_bytes(DarwinFormatParserTests.cache_blob(b"C" * 16))
        binary = directory / "benchmark-fixture"
        binary.write_bytes(b"immutable executable fixture")
        cache_status = os.stat(cache_path, follow_symlinks=False)
        binary_status = os.stat(binary, follow_symlinks=False)
        cache_identity = {
            "device": cache_status.st_dev, "inode": cache_status.st_ino,
            "size": cache_status.st_size, "mtime_seconds": cache_status.st_mtime_ns // 1_000_000_000,
            "mtime_nanoseconds": cache_status.st_mtime_ns % 1_000_000_000,
        }
        binary_identity = {
            "device": binary_status.st_dev, "inode": binary_status.st_ino,
            "size": binary_status.st_size, "mtime_seconds": binary_status.st_mtime_ns // 1_000_000_000,
            "mtime_nanoseconds": binary_status.st_mtime_ns % 1_000_000_000,
        }
        header = 0x100000400 + 0x4000
        image = {
            "header_address": header, "slide": 0x4000, "uuid": (b"I" * 16).hex(),
            "path": str(cache_path.resolve()), "runtime_path": "",
            "install_id": "", "filetype": 6,
            "flags": 0x80000000, "text_vmaddr": 0x100000400,
            "text_vmsize": 256, "text_fileoff": 0, "is_cache_image": True,
            "file_identity": cache_identity,
        }
        mapping = {
            "pid": 700, "path": str(cache_path.resolve()), "start": header,
            "end": header + 256, "file_offset": 1024,
            "device": cache_status.st_dev, "inode": cache_status.st_ino,
            "size": cache_status.st_size, "mtime_seconds": cache_status.st_mtime_ns // 1_000_000_000,
            "mtime_nanoseconds": cache_status.st_mtime_ns % 1_000_000_000,
        }
        identity_digest = "a" * 64
        measurement_id = "Debug-timing/000-00.json"
        build_provenance = {
            "binary": {"path": str(binary.resolve()), "sha256": digest(binary)},
            "dependencies": {"runtime_install_names": ["/usr/lib/libfixture.dylib"]},
        }
        build_snapshot_id = hashlib.sha256(canonical(build_provenance)).hexdigest()
        document = {
            "schema_version": 1, "observer_protocol_version": 1, "status": "QUALIFIED",
            "child_pid": 700, "identity_digest": identity_digest,
            "measurement_id": measurement_id, "build_snapshot_id": build_snapshot_id,
            "executable_sha256": digest(binary), "executable_path": str(binary.resolve()),
            "executable_file_identity": binary_identity,
            "benchmark_case": CASE, "repetition": 0, "repetition_count": 1,
            "dyld_info_version": 17,
            "shared_cache": {
                "uuid": (b"C" * 16).hex(), "base_address": 0x100004000,
                "slide": 0x4000, "detached": False, "translated": False, "aot_present": False,
            },
            "invocation_start_sequence": 1, "invocation_end_sequence": 1,
            "final_sequence": 1, "event_log_complete": True,
            "events": [{
                "sequence": 0, "timestamp": 10, "clock_domain": "mach_absolute_time",
                "kind": "ADD", "phase": 0, "header_address": header, "slide": 0x4000,
                "uuid": (b"I" * 16).hex(), "path": str(cache_path.resolve()),
            }],
            "initial_images": [image], "final_images": [image],
            "initial_mappings": [mapping], "final_mappings": [mapping], "mappings": [mapping],
            "failure_flags": [], "benchmark_exit_status": 0,
        }
        return document, binary, build_provenance, identity_digest, measurement_id, build_snapshot_id

    def test_actual_child_sidecar_positive_and_tamper_negatives(self):
        from run import validate_child_sidecar
        with tempfile.TemporaryDirectory() as temporary:
            directory = Path(temporary)
            document, binary, provenance, identity, measurement, build_id = self._sidecar_fixture(directory)
            arguments = {
                "child_pid": 700, "binary": binary,
                "executable_sha256": document["executable_sha256"],
                "identity_digest": identity, "measurement_id": measurement,
                "build_snapshot_id": build_id, "benchmark_case": CASE,
                "repetition": 0, "build_provenance": provenance,
            }
            result = validate_child_sidecar(document, **arguments)
            self.assertEqual(result["child_pid"], 700)
            self.assertEqual(result["shared_cache_uuid"], (b"C" * 16).hex())
            self.assertEqual(result["final_images"][0]["path"], "/usr/lib/libfixture.dylib")
            envelope = {
                "wrapper_version": 1, "child_sidecar": document,
                "child_sidecar_sha256": hashlib.sha256(canonical(document)).hexdigest(),
                "file_hashes": result["file_hashes"],
                "resolved_dependencies": result["resolved_dependencies"],
                "cache_files": result["cache_files"],
            }
            self.assertEqual(validate_child_sidecar(envelope, **arguments), result)
            tampered_envelope = json.loads(json.dumps(envelope))
            cache_path = next(iter(tampered_envelope["file_hashes"]))
            tampered_envelope["file_hashes"][cache_path] = "0" * 64
            with self.assertRaisesRegex(RunnerError, "envelope differs"):
                validate_child_sidecar(tampered_envelope, **arguments)

            invalid = json.loads(json.dumps(document))
            invalid["child_pid"] = 701
            with self.assertRaisesRegex(RunnerError, "pinned measurement identity"):
                validate_child_sidecar(invalid, **arguments)

            invalid = json.loads(json.dumps(document))
            invalid["events"][0]["phase"] = 3
            with self.assertRaisesRegex(RunnerError, "event record contains invalid"):
                validate_child_sidecar(invalid, **arguments)

            invalid = json.loads(json.dumps(document))
            invalid["final_mappings"][0]["file_offset"] += 1
            invalid["mappings"] = invalid["final_mappings"]
            with self.assertRaisesRegex(RunnerError, "cache image __TEXT mapping"):
                validate_child_sidecar(invalid, **arguments)

            invalid = json.loads(json.dumps(document))
            invalid["invocation_end_sequence"] = 2
            with self.assertRaisesRegex(RunnerError, "sequence boundaries"):
                validate_child_sidecar(invalid, **arguments)

    def test_file_backed_child_image_requires_matching_macho_and_vm_file_offset(self):
        from run import digest, validate_child_sidecar
        with tempfile.TemporaryDirectory() as temporary:
            directory = Path(temporary)
            document, binary, provenance, identity, measurement, _ = self._sidecar_fixture(directory)
            external = directory / "libfixture_external.dylib"
            uuid = b"F" * 16
            install_name = b"/usr/lib/libfixture_external.dylib\0"
            data = bytearray(4096)
            sizeofcmds = 24 + 72 + 64
            struct.pack_into("<IiiIIIII", data, 0, 0xFEEDFACF, 0x0100000C, 0, 6, 3,
                             sizeofcmds, 0, 0)
            cursor = 32
            struct.pack_into("<II", data, cursor, 0x1B, 24)
            data[cursor + 8:cursor + 24] = uuid
            cursor += 24
            struct.pack_into("<II16sQQQQiiII", data, cursor, 0x19, 72, b"__TEXT",
                             0x200000000, 4096, 0, 4096, 7, 5, 0, 0)
            cursor += 72
            struct.pack_into("<IIIIII", data, cursor, 0x0D, 64, 24, 0, 0, 0)
            data[cursor + 24:cursor + 24 + len(install_name)] = install_name
            external.write_bytes(data)
            status = os.stat(external, follow_symlinks=False)
            file_identity = {
                "device": status.st_dev, "inode": status.st_ino, "size": status.st_size,
                "mtime_seconds": status.st_mtime_ns // 1_000_000_000,
                "mtime_nanoseconds": status.st_mtime_ns % 1_000_000_000,
            }
            header = 0x200001000
            image = {
                "header_address": header, "slide": 0x1000, "uuid": uuid.hex(),
                "path": str(external.resolve()), "runtime_path": str(external.resolve()),
                "install_id": install_name[:-1].decode(),
                "filetype": 6, "flags": 0, "text_vmaddr": 0x200000000,
                "text_vmsize": 4096, "text_fileoff": 0, "is_cache_image": False,
                "file_identity": file_identity,
            }
            mapping = {
                "pid": 700, "path": str(external.resolve()), "start": header,
                "end": header + 4096, "file_offset": 0, "device": status.st_dev,
                "inode": status.st_ino, "size": status.st_size,
                "mtime_seconds": status.st_mtime_ns // 1_000_000_000,
                "mtime_nanoseconds": status.st_mtime_ns % 1_000_000_000,
            }
            document["initial_images"].append(image)
            document["final_images"].append(image)
            document["events"].append({
                "sequence": 1, "timestamp": 11, "clock_domain": "mach_absolute_time",
                "kind": "ADD", "phase": 1, "header_address": header, "slide": 0x1000,
                "uuid": uuid.hex(), "path": str(external.resolve()),
            })
            document["initial_mappings"].append(mapping)
            document["final_mappings"].append(mapping)
            document["mappings"] = document["final_mappings"]
            document["invocation_start_sequence"] = 2
            document["invocation_end_sequence"] = 2
            document["final_sequence"] = 2
            provenance["dependencies"]["runtime_install_names"].append(
                "/usr/lib/libfixture_external.dylib"
            )
            build_id = hashlib.sha256(canonical(provenance)).hexdigest()
            document["build_snapshot_id"] = build_id
            result = validate_child_sidecar(
                document, child_pid=700, binary=binary,
                executable_sha256=digest(binary), identity_digest=identity,
                measurement_id=measurement, build_snapshot_id=build_id,
                benchmark_case=CASE, repetition=0,
                build_provenance=provenance,
            )
            self.assertEqual(len(result["final_images"]), 2)
            self.assertIn("/usr/lib/libfixture_external.dylib",
                          [item["install_name"] for item in result["resolved_dependencies"]])

    def test_pause_at_observed_child_launch_boundary_removes_unstarted_intent(self):
        import run
        with tempfile.TemporaryDirectory() as temporary:
            output = Path(temporary)
            (output / ".staging").mkdir()
            (output / "raw").mkdir()
            expected = {"Debug-timing/000-00.json"}
            records = {}
            write_manifest(output, IDENTITY_DIGEST, records, expected)
            document, binary, build_provenance, identity, measurement, build_id = (
                self._sidecar_fixture(output)
            )
            with mock.patch.object(run, "platform_name", return_value="darwin"):
                transaction = run.begin_observed_transaction(
                    output, identity, expected, records, measurement,
                    CASE, 0, build_provenance,
                )
                def pause_boundary():
                    raise RunnerError("pause requested before child launch")
                with mock.patch("run.subprocess.Popen") as popen:
                    with self.assertRaisesRegex(RunnerError, "pause requested before child launch"):
                        run.run_observed_child(
                            ["benchmark", "--benchmark_out=" + str(output / transaction["staging_path"])],
                            output, transaction, binary, build_provenance,
                            boundary=pause_boundary,
                        )
                popen.assert_not_called()
            self.assertFalse((output / run.JOURNAL).exists())
            self.assertFalse((output / transaction["staging_path"]).exists())
            self.assertFalse((output / transaction["provenance_staging_path"]).exists())

    def test_observed_child_waits_for_natural_completion_and_commits_on_pause_signal(self):
        import run
        with tempfile.TemporaryDirectory() as temporary:
            output = Path(temporary)
            (output / ".staging").mkdir()
            (output / "raw").mkdir()
            expected = {"Debug-timing/000-00.json"}
            records = {}
            write_manifest(output, IDENTITY_DIGEST, records, expected)
            document, binary, build_provenance, identity, measurement, build_id = (
                self._sidecar_fixture(output)
            )
            (output / "identity.json").write_bytes(canonical({
                "builds": {"Debug-timing": build_provenance},
            }))
            with mock.patch.object(run, "platform_name", return_value="darwin"):
                transaction = run.begin_observed_transaction(
                    output, identity, expected, records, measurement,
                    CASE, 0, build_provenance,
                )
            child_document = json.loads(json.dumps(document))
            child_document["child_pid"] = 700
            child_document["benchmark_case"] = CASE
            for key in ("initial_mappings", "final_mappings", "mappings"):
                for mapping in child_document[key]:
                    mapping["pid"] = 700

            class FakeChild:
                pid = 700
                wait_calls = 0

                def __init__(self, args, **kwargs):
                    self.args = args
                    self.kwargs = kwargs

                def wait(self):
                    self.wait_calls += 1
                    run._PAUSE_SIGNAL = True
                    benchmark_path = next(
                        item.split("=", 1)[1] for item in self.args
                        if item.startswith("--benchmark_out=")
                    )
                    sidecar_path = next(
                        item.split("=", 1)[1] for item in self.args
                        if item.startswith("--ge-observer-sidecar=")
                    )
                    Path(benchmark_path).write_bytes(
                        canonical(result_document(instrumented=False))
                    )
                    Path(sidecar_path).write_bytes(canonical(child_document))
                    return 0

            child = FakeChild([])
            def fake_popen(args, **kwargs):
                child.args = args
                child.kwargs = kwargs
                return child

            prior_pause = run._PAUSE_SIGNAL
            run._PAUSE_SIGNAL = False
            try:
                with mock.patch.object(run, "platform_name", return_value="darwin"), \
                     mock.patch("run.subprocess.Popen", side_effect=fake_popen):
                    provenance_info = run.run_observed_child(
                        ["benchmark", "--benchmark_out=" + str(output / transaction["staging_path"])],
                        output, transaction, binary, build_provenance
                    )
                    raw_result = run.read_json(output / transaction["staging_path"], "fake child output")
                    run.commit_observed_result(
                        output, identity, expected, records, transaction, child.pid,
                        raw_result, provenance_info, [CASE], build_provenance,
                    )
                self.assertEqual(child.wait_calls, 1)
                self.assertTrue(child.kwargs["start_new_session"])
                self.assertTrue(run._PAUSE_SIGNAL)
                self.assertIn(measurement, records)
                self.assertTrue((output / records[measurement]["path"]).is_file())
                self.assertTrue((output / records[measurement]["provenance_path"]).is_file())
                self.assertFalse((output / run.JOURNAL).exists())
            finally:
                run._PAUSE_SIGNAL = prior_pause

    def test_observed_running_intent_recovers_only_after_child_exit_without_reexecution(self):
        import run
        with tempfile.TemporaryDirectory() as temporary:
            output = Path(temporary)
            (output / ".staging").mkdir()
            (output / "raw").mkdir()
            expected = {"Debug-timing/000-00.json"}
            records = {}
            write_manifest(output, IDENTITY_DIGEST, records, expected)
            document, binary, build_provenance, identity, measurement, build_id = (
                self._sidecar_fixture(output)
            )
            (output / "identity.json").write_bytes(canonical({
                "builds": {"Debug-timing": build_provenance},
            }))
            with mock.patch.object(run, "platform_name", return_value="darwin"):
                transaction = run.begin_observed_transaction(
                    output, identity, expected, records, measurement,
                    CASE, 0, build_provenance,
                )
            child_pid = 99999999
            document["child_pid"] = child_pid
            document["benchmark_case"] = CASE
            for key in ("initial_mappings", "final_mappings", "mappings"):
                for mapping in document[key]:
                    mapping["pid"] = child_pid
            from run import digest, validate_child_sidecar
            summary = validate_child_sidecar(
                document, child_pid=child_pid, binary=binary,
                executable_sha256=digest(binary), identity_digest=identity,
                measurement_id=measurement, build_snapshot_id=build_id,
                benchmark_case=CASE, repetition=0, build_provenance=build_provenance,
            )
            envelope = {
                "wrapper_version": 1, "child_sidecar": document,
                "child_sidecar_sha256": hashlib.sha256(canonical(document)).hexdigest(),
                "file_hashes": summary["file_hashes"],
                "resolved_dependencies": summary["resolved_dependencies"],
                "cache_files": summary["cache_files"],
            }
            (output / transaction["staging_path"]).write_bytes(
                canonical(result_document(instrumented=False))
            )
            (output / transaction["provenance_staging_path"]).write_bytes(canonical(envelope))
            with mock.patch.object(run, "_process_is_alive", return_value=False):
                unchanged = recover(
                    output, identity, expected, cases=[CASE], apply=False,
                    require_provenance=True,
                )
                self.assertEqual(unchanged, {})
                journal = json.loads((output / run.JOURNAL).read_text())
                self.assertEqual(journal["state"], "RUNNING")
                committed = recover(
                    output, identity, expected, cases=[CASE], apply=True,
                    require_provenance=True,
                )
            entry = committed[measurement]
            self.assertTrue((output / entry["path"]).is_file())
            self.assertTrue((output / entry["provenance_path"]).is_file())
            self.assertFalse((output / run.JOURNAL).exists())
            self.assertTrue(run.read_json(output / run.MANIFEST, "completed manifest")["complete"])
            manifest_path = output / run.MANIFEST
            raw_path = output / entry["path"]
            provenance_path = output / entry["provenance_path"]
            before = {
                path: hashlib.sha256(path.read_bytes()).hexdigest()
                for path in (manifest_path, raw_path, provenance_path)
            }
            verified = recover(
                output, identity, expected, cases=[CASE], apply=False,
                allow_completed=True, reject_pending=True, require_provenance=True,
            )
            self.assertEqual(verified, committed)
            self.assertEqual(
                recover(
                    output, identity, expected, cases=[CASE], apply=False,
                    allow_completed=True, reject_pending=True, require_provenance=True,
                ),
                committed,
            )
            after = {
                path: hashlib.sha256(path.read_bytes()).hexdigest()
                for path in (manifest_path, raw_path, provenance_path)
            }
            self.assertEqual(after, before)
            with self.assertRaisesRegex(RunnerError, "cannot be resumed or extended"):
                recover(
                    output, identity, expected, cases=[CASE],
                    require_provenance=True,
                )

    def test_observed_running_intent_refuses_a_live_child_or_missing_sidecar(self):
        import run
        with tempfile.TemporaryDirectory() as temporary:
            output = Path(temporary)
            (output / ".staging").mkdir()
            (output / "raw").mkdir()
            expected = {"Debug-timing/000-00.json"}
            records = {}
            write_manifest(output, IDENTITY_DIGEST, records, expected)
            document, binary, build_provenance, identity, measurement, build_id = (
                self._sidecar_fixture(output)
            )
            (output / "identity.json").write_bytes(canonical({
                "builds": {"Debug-timing": build_provenance},
            }))
            with mock.patch.object(run, "platform_name", return_value="darwin"):
                transaction = run.begin_observed_transaction(
                    output, identity, expected, records, measurement,
                    CASE, 0, build_provenance,
                )
            (output / transaction["staging_path"]).write_bytes(
                canonical(result_document(instrumented=False))
            )
            document["child_pid"] = 99999999
            document["benchmark_case"] = CASE
            for key in ("initial_mappings", "final_mappings", "mappings"):
                for mapping in document[key]:
                    mapping["pid"] = 99999999
            from run import digest, validate_child_sidecar
            summary = validate_child_sidecar(
                document, child_pid=99999999, binary=binary,
                executable_sha256=digest(binary), identity_digest=identity,
                measurement_id=measurement, build_snapshot_id=build_id,
                benchmark_case=CASE, repetition=0, build_provenance=build_provenance,
            )
            envelope = {
                "wrapper_version": 1, "child_sidecar": document,
                "child_sidecar_sha256": hashlib.sha256(canonical(document)).hexdigest(),
                "file_hashes": summary["file_hashes"],
                "resolved_dependencies": summary["resolved_dependencies"],
                "cache_files": summary["cache_files"],
            }
            (output / transaction["provenance_staging_path"]).write_bytes(canonical(envelope))
            with mock.patch.object(run, "_process_is_alive", return_value=True):
                with self.assertRaisesRegex(RunnerError, "may still be running"):
                    recover(output, identity, expected, cases=[CASE], require_provenance=True)
            (output / transaction["provenance_staging_path"]).unlink()
            with mock.patch.object(run, "_process_is_alive", return_value=False):
                with self.assertRaisesRegex(RunnerError, "incomplete artifacts"):
                    recover(output, identity, expected, cases=[CASE], require_provenance=True)

    def test_observed_raw_and_sidecar_transaction_recovery_boundaries(self):
        from run import store_result
        for boundary in ("raw-published", "provenance-published",
                         "manifest-committed", "journal-removed"):
            with self.subTest(boundary=boundary), tempfile.TemporaryDirectory() as temporary:
                output = Path(temporary)
                (output / ".staging").mkdir()
                (output / "raw").mkdir()
                expected = {"Debug-alloc/000-00.json", "Debug-alloc/000-01.json",
                            "Debug-alloc/allocation-probe.json"}
                records = {}
                write_manifest(output, IDENTITY_DIGEST, records, expected)
                sidecar_name = "b" * 32 + ".benchmark.provenance"
                sidecar_relative = ".staging/" + sidecar_name
                sidecar_payload = canonical({
                    "status": "QUALIFIED", "identity_digest": IDENTITY_DIGEST,
                    "measurement_id": "Debug-alloc/000-00.json",
                })
                (output / sidecar_relative).write_bytes(sidecar_payload)
                provenance = {
                    "staging_path": sidecar_relative,
                    "sha256": hashlib.sha256(sidecar_payload).hexdigest(),
                }
                def fault(name):
                    if name == boundary:
                        raise RuntimeError("injected " + name)
                with self.assertRaisesRegex(RuntimeError, "injected"):
                    store_result(
                        output, IDENTITY_DIGEST, expected, records,
                        "Debug-alloc/000-00.json", result_document(),
                        fault=fault, provenance=provenance,
                    )
                recovered = recover(output, IDENTITY_DIGEST, expected, apply=True)
                entry = recovered["Debug-alloc/000-00.json"]
                self.assertIn("provenance_sha256", entry)
                self.assertTrue((output / entry["path"]).is_file())
                self.assertEqual(
                    hashlib.sha256((output / entry["provenance_path"]).read_bytes()).hexdigest(),
                    entry["provenance_sha256"],
                )


class LifecycleContractTests(unittest.TestCase):
    def test_read_only_output_lock_never_creates_or_changes_session_metadata(self):
        from run import ReadOnlyOutputLock, RunnerError, LOCK
        with tempfile.TemporaryDirectory() as temporary:
            output = Path(temporary)
            guard = output / (LOCK + ".guard")
            with self.assertRaisesRegex(RunnerError, "existing regular lock guard"):
                with ReadOnlyOutputLock(output, "0" * 64):
                    pass
            self.assertEqual(list(output.iterdir()), [])
            guard.write_bytes(b"")
            before = (guard.stat().st_ino, guard.stat().st_size, guard.stat().st_mtime_ns)
            lock_path = output / LOCK
            with ReadOnlyOutputLock(output, "0" * 64):
                self.assertFalse(lock_path.exists())
                self.assertEqual(
                    (guard.stat().st_ino, guard.stat().st_size, guard.stat().st_mtime_ns),
                    before,
                )
            self.assertFalse(lock_path.exists())
            self.assertEqual(
                (guard.stat().st_ino, guard.stat().st_size, guard.stat().st_mtime_ns),
                before,
            )


    def test_time_budget_parser_is_strict(self):
        import argparse
        from run import parse_duration
        self.assertEqual(parse_duration("45m"), 2700.0)
        self.assertEqual(parse_duration("30s"), 30.0)
        self.assertEqual(parse_duration("2h"), 7200.0)
        for value in ("0s", "-1m", "5", "1d", "nanm"):
            with self.subTest(value=value), self.assertRaises(argparse.ArgumentTypeError):
                parse_duration(value)

    def test_budget_expiry_is_observed_only_at_safe_boundary(self):
        from run import Lifecycle, PauseRequested
        with tempfile.TemporaryDirectory() as temporary:
            with mock.patch("run.time.monotonic", side_effect=(100.0, 161.0)):
                lifecycle = Lifecycle(temporary, 60.0)
                self.assertIsNone(lifecycle.reason)
                with self.assertRaises(PauseRequested):
                    lifecycle.boundary()
                self.assertEqual(lifecycle.reason, "time-budget")

    def test_signal_is_only_a_pause_flag(self):
        import run
        from run import Lifecycle, PauseRequested
        with tempfile.TemporaryDirectory() as temporary:
            old_signal = run._PAUSE_SIGNAL
            try:
                run._PAUSE_SIGNAL = True
                lifecycle = Lifecycle(temporary, None)
                with self.assertRaises(PauseRequested):
                    lifecycle.boundary()
                self.assertEqual(lifecycle.reason, "signal")
            finally:
                run._PAUSE_SIGNAL = old_signal

    def test_pause_request_is_durable_and_idempotent(self):
        from run import pause_session, PAUSE_REQUEST
        with tempfile.TemporaryDirectory() as temporary:
            output = Path(temporary)
            (output / "identity.json").write_text("{}")
            self.assertIn("durably", pause_session(output))
            self.assertEqual(pause_session(output), "pause already requested")
            request = json.loads((output / PAUSE_REQUEST).read_text())
            from run import VERSION
            self.assertEqual(request["protocol_version"], VERSION)

    def test_previous_protocol_manifest_version_is_rejected(self):
        from run import (
            VERSION, PREPARATION, IDENTITY, commit_preparation_snapshot,
            validate_preparation,
        )
        self.assertGreater(VERSION, 1)
        with tempfile.TemporaryDirectory() as temporary:
            output = Path(temporary)
            labels = ("Debug-timing", "Debug-alloc", "Release-timing", "Release-alloc")
            builds = {}
            for label in labels:
                directory = output / label
                build = directory / "build"
                build.mkdir(parents=True)
                for name in ("build.log", "CMakeCache.txt", "compile_commands.json",
                             "runtime-inspection.txt"):
                    (directory / name).write_text(label + ":" + name)
                binary = build / "GraphicsEngineBenchmarks"
                binary.write_text(label + ":binary")
                binary.chmod(0o755)
                builds[label] = {
                    "configure": ["cmake", "--preset", "benchmark"],
                    "build": ["cmake", "--build", str(build)],
                    "compiler": {"path": "fixture-cxx"},
                    "binary": {
                        "path": str(binary),
                        "sha256": hashlib.sha256(binary.read_bytes()).hexdigest(),
                    },
                }
            (output / IDENTITY).write_bytes(canonical({"builds": builds}))
            for label in labels:
                commit_preparation_snapshot(output, IDENTITY_DIGEST, label)

            valid_manifest = validate_preparation(output, IDENTITY_DIGEST)
            self.assertEqual(set(valid_manifest["snapshots"]), set(labels))
            valid_manifest["protocol_version"] = VERSION - 1
            (output / PREPARATION).write_bytes(canonical(valid_manifest))
            with self.assertRaisesRegex(
                RunnerError, "^all four independently committed build snapshots are required$"
            ):
                validate_preparation(output, IDENTITY_DIGEST)

    def test_preparation_manifest_pins_four_snapshots_and_rejects_tampering(self):
        from run import commit_preparation_snapshot, validate_preparation, RunnerError
        with tempfile.TemporaryDirectory() as temporary:
            output = Path(temporary)
            labels = ("Debug-timing", "Debug-alloc", "Release-timing", "Release-alloc")
            builds = {}
            for label in labels:
                directory = output / label
                build = directory / "build"
                build.mkdir(parents=True)
                for name in ("build.log", "CMakeCache.txt", "compile_commands.json",
                             "runtime-inspection.txt"):
                    (directory / name).write_text(label + ":" + name)
                binary = build / "GraphicsEngineBenchmarks"
                binary.write_text(label + ":binary")
                binary.chmod(0o755)
                builds[label] = {
                    "configure": ["cmake", "--preset", "benchmark"],
                    "build": ["cmake", "--build", str(build)],
                    "compiler": {"path": "fixture-cxx"},
                    "binary": {"path": str(binary), "sha256": hashlib.sha256(binary.read_bytes()).hexdigest()},
                }
            (output / "identity.json").write_bytes(canonical({"builds": builds}))
            for label in labels:
                commit_preparation_snapshot(output, IDENTITY_DIGEST, label)
            manifest = validate_preparation(output, IDENTITY_DIGEST)
            self.assertEqual(set(manifest["snapshots"]), set(labels))
            binary = Path(builds["Debug-timing"]["binary"]["path"])
            binary.write_text("tampered")
            with self.assertRaisesRegex(RunnerError, "pinned build artifact changed"):
                validate_preparation(output, IDENTITY_DIGEST)

    def test_child_process_is_started_in_its_own_session(self):
        from run import run_isolated
        with mock.patch("run.subprocess.run") as mocked:
            mocked.return_value.returncode = 0
            run_isolated(["fake-child"])
            self.assertTrue(mocked.call_args.kwargs["start_new_session"])




def _stale_takeover_worker(output, barrier, release, results):
    lock = OutputLock(output, IDENTITY_DIGEST, recover_stale=True)
    barrier.wait()
    try:
        lock.acquire()
        results.put(("winner", lock.token))
        release.wait()
        lock.release()
    except RunnerError as error:
        results.put(("loser", str(error)))


class StaleTakeoverConcurrencyTests(unittest.TestCase):
    def test_two_recovery_contenders_are_serialized_and_winner_survives(self):
        with tempfile.TemporaryDirectory() as directory:
            output = Path(directory)
            stale = {"token": "d" * 32, "host_id": __import__("run").host_id(),
                     "pid": 2**30, "process_start": "dead-process-start",
                     "identity_digest": IDENTITY_DIGEST}
            (output / ".runner.lock").write_bytes(canonical(stale))
            context = multiprocessing.get_context("fork")
            barrier = context.Barrier(3)
            release = context.Event()
            results = context.Queue()
            workers = [context.Process(target=_stale_takeover_worker,
                                       args=(directory, barrier, release, results))
                       for _ in range(2)]
            for worker in workers:
                worker.start()
            barrier.wait()
            outcomes = [results.get(timeout=10), results.get(timeout=10)]
            winners = [value for value in outcomes if value[0] == "winner"]
            losers = [value for value in outcomes if value[0] == "loser"]
            self.assertEqual(len(winners), 1)
            self.assertEqual(len(losers), 1)
            metadata = json.loads((output / ".runner.lock").read_text())
            self.assertEqual(metadata["token"], winners[0][1])
            release.set()
            for worker in workers:
                worker.join(timeout=10)
                self.assertEqual(worker.exitcode, 0)
            self.assertFalse((output / ".runner.lock").exists())


class StrictManifestTests(TransactionFixture):
    def test_duplicate_transaction_id_is_rejected_before_raw_mutation(self):
        self.store()
        path = self.output / "completion.json"
        value = json.loads(path.read_text())
        duplicate = dict(value["records"][0])
        duplicate["record_id"] = "Debug-alloc/000-01.json"
        duplicate["path"] = "raw/Debug-alloc/000-01.json"
        value["records"].append(duplicate)
        value["actual_count"] = 2
        path.write_bytes(canonical(value))
        with self.assertRaises(RunnerError):
            self.recover()

    def test_truncated_journal_is_rejected_without_touching_raw(self):
        (self.output / "transaction.json").write_text("{truncated")
        before = list((self.output / "raw").rglob("*"))
        with self.assertRaises(RunnerError):
            self.recover()
        self.assertEqual(list((self.output / "raw").rglob("*")), before)




class LinkedDependencyProvenanceTests(unittest.TestCase):
    def test_archive_command_parser_accepts_newline_and_and_without_shell_evaluation(self):
        from run import _shell_command_segments

        archive = [
            "/usr/bin/ar", "qc", "libGraphicsEngineApplication.a", "object.o",
        ]
        ranlib = [
            "/opt/homebrew/opt/llvm/bin/llvm-ranlib", "libGraphicsEngineApplication.a",
        ]
        self.assertEqual(
            _shell_command_segments(
                shlex.join(archive) + "\n" + shlex.join(ranlib) + "\n"
            ),
            [archive, ranlib],
        )
        self.assertEqual(
            _shell_command_segments(
                shlex.join(archive) + " && " + shlex.join(ranlib) + " && :"
            ),
            [archive, ranlib],
        )
        with self.assertRaisesRegex(RunnerError, "unsupported shell operator"):
            _shell_command_segments("ar qc archive.a object.o & ranlib archive.a")

    def setUp(self):
        self.platform_patch = mock.patch("run.platform_name", return_value="linux")
        self.platform_patch.start()

    def tearDown(self):
        self.platform_patch.stop()

    def test_unix_makefiles_is_the_only_supported_link_command_generator(self):
        from run import require_supported_cmake_generator

        with tempfile.TemporaryDirectory() as directory:
            build = Path(directory)
            cache = build / "CMakeCache.txt"
            cache.write_text("CMAKE_GENERATOR:INTERNAL=Unix Makefiles\n")
            self.assertEqual(require_supported_cmake_generator(build), "Unix Makefiles")
            cache.write_text("CMAKE_GENERATOR:INTERNAL=Ninja\n")
            with self.assertRaisesRegex(RunnerError, "requires CMake generator 'Unix Makefiles'"):
                require_supported_cmake_generator(build)
            cache.write_text("CMAKE_CXX_COMPILER:FILEPATH=/fixture/cxx\n")
            with self.assertRaisesRegex(RunnerError, "found unknown"):
                require_supported_cmake_generator(build)

    def test_homebrew_receipt_proves_formula_stable_version_and_tap(self):
        from run import package_provenance

        with tempfile.TemporaryDirectory() as directory:
            keg = Path(directory) / "opt" / "homebrew" / "Cellar" / "glm" / "1.0.2"
            library = keg / "lib" / "libglm.dylib"
            library.parent.mkdir(parents=True)
            library.write_bytes(b"fixture Homebrew dylib")
            receipt = {
                "homebrew_version": "6.0.22-287-g0a365ff",
                "loaded_from_api": True,
                "loaded_from_internal_api": True,
                "source": {
                    "spec": "stable",
                    "versions": {"stable": "1.0.2"},
                    "path": ("/Users/fixture/Library/Caches/Homebrew/api/internal/"
                             "packages.arm64_golden_gate.jws.json"),
                    "tap": "homebrew/core",
                },
                "poured_from_bottle": True,
            }
            receipt_path = keg / "INSTALL_RECEIPT.json"
            receipt_path.write_text(json.dumps(receipt))
            with mock.patch("run.platform_name", return_value="darwin"):
                evidence = package_provenance(library)
            self.assertEqual(evidence["manager"], "homebrew")
            self.assertEqual(evidence["package"], "glm")
            self.assertEqual(evidence["version"], "1.0.2")
            self.assertEqual(evidence["tap"], "homebrew/core")
            self.assertEqual(evidence["spec"], "stable")
            self.assertEqual(evidence["source_kind"], "internal-packages-api")
            self.assertEqual(
                evidence["receipt_sha256"],
                hashlib.sha256(receipt_path.read_bytes()).hexdigest(),
            )

    def test_homebrew_receipt_mismatch_and_symlink_fail_closed(self):
        from run import package_provenance

        with tempfile.TemporaryDirectory() as directory:
            keg = Path(directory) / "opt" / "homebrew" / "Cellar" / "glm" / "1.0.2"
            library = keg / "lib" / "libglm.dylib"
            library.parent.mkdir(parents=True)
            library.write_bytes(b"fixture Homebrew dylib")
            receipt_path = keg / "INSTALL_RECEIPT.json"
            receipt = {
                "homebrew_version": "6.0.22-287-g0a365ff",
                "loaded_from_internal_api": True,
                "source": {
                    "spec": "stable",
                    "versions": {"stable": "1.0.1"},
                    "path": ("/Users/fixture/Library/Caches/Homebrew/api/internal/"
                             "packages.arm64_golden_gate.jws.json"),
                    "tap": "homebrew/core",
                },
            }
            receipt_path.write_text(json.dumps(receipt))
            with mock.patch("run.platform_name", return_value="darwin"):
                with self.assertRaisesRegex(RunnerError, "does not prove formula"):
                    package_provenance(library)

            receipt["source"]["versions"]["stable"] = "1.0.2"
            receipt["source"]["tap"] = ""
            receipt_path.write_text(json.dumps(receipt))
            with mock.patch("run.platform_name", return_value="darwin"):
                with self.assertRaisesRegex(RunnerError, "does not prove formula"):
                    package_provenance(library)

            receipt_path.unlink()
            receipt_path.symlink_to(library)
            with mock.patch("run.platform_name", return_value="darwin"):
                with self.assertRaisesRegex(RunnerError, "missing or symlinked"):
                    package_provenance(library)

    def test_homebrew_internal_api_source_path_requires_exact_shape_and_flag(self):
        from run import package_provenance

        with tempfile.TemporaryDirectory() as directory:
            keg = Path(directory) / "opt" / "homebrew" / "Cellar" / "glm" / "1.0.2"
            library = keg / "lib" / "libglm.dylib"
            library.parent.mkdir(parents=True)
            library.write_bytes(b"fixture Homebrew dylib")
            receipt_path = keg / "INSTALL_RECEIPT.json"
            receipt = {
                "homebrew_version": "6.0.22-287-g0a365ff",
                "loaded_from_internal_api": True,
                "source": {
                    "spec": "stable",
                    "versions": {"stable": "1.0.2"},
                    "path": ("/Users/fixture/Library/Caches/Homebrew/api/internal/"
                             "packages.arm64_golden_gate.jws.json"),
                    "tap": "homebrew/core",
                },
            }
            receipt_path.write_text(json.dumps(receipt))
            with mock.patch("run.platform_name", return_value="darwin"):
                self.assertEqual(package_provenance(library)["version"], "1.0.2")

            invalid_paths = (
                "/Users/fixture/Library/Caches/Homebrew/api/packages.arm64_golden_gate.jws.json",
                "/Users/fixture/Library/Caches/Homebrew/api/internal/packages..jws.json",
                "/Users/fixture/Library/Caches/Homebrew/api/internal/packages.arm64-golden_gate.jws.json",
                "/Users/fixture/Library/Caches/Homebrew/api/internal/../packages.arm64_golden_gate.jws.json",
                "api/internal/packages.arm64_golden_gate.jws.json",
            )
            for invalid_path in invalid_paths:
                receipt["source"]["path"] = invalid_path
                receipt_path.write_text(json.dumps(receipt))
                with mock.patch("run.platform_name", return_value="darwin"):
                    with self.subTest(path=invalid_path), self.assertRaisesRegex(
                        RunnerError, "does not prove formula"
                    ):
                        package_provenance(library)

            receipt["source"]["path"] = (
                "/Users/fixture/Library/Caches/Homebrew/api/internal/"
                "packages.arm64_golden_gate.jws.json"
            )
            receipt["loaded_from_internal_api"] = False
            receipt_path.write_text(json.dumps(receipt))
            with mock.patch("run.platform_name", return_value="darwin"):
                with self.assertRaisesRegex(RunnerError, "does not prove formula"):
                    package_provenance(library)

    def test_homebrew_formula_api_source_path_remains_supported(self):
        from run import package_provenance

        with tempfile.TemporaryDirectory() as directory:
            keg = Path(directory) / "Cellar" / "glm" / "1.0.2"
            library = keg / "lib" / "libglm.dylib"
            library.parent.mkdir(parents=True)
            library.write_bytes(b"fixture Homebrew dylib")
            receipt = {
                "homebrew_version": "4.6.18-fixture",
                "loaded_from_api": True,
                "source": {
                    "spec": "stable",
                    "versions": {"stable": "1.0.2"},
                    "path": "/Users/fixture/Library/Caches/Homebrew/api/formula.jws.json",
                    "tap": "homebrew/core",
                },
            }
            (keg / "INSTALL_RECEIPT.json").write_text(json.dumps(receipt))
            with mock.patch("run.platform_name", return_value="darwin"):
                self.assertEqual(package_provenance(library)["manager"], "homebrew")

    def test_homebrew_formula_source_is_bound_to_the_receipt_tap(self):
        from run import package_provenance

        with tempfile.TemporaryDirectory() as directory:
            keg = Path(directory) / "Cellar" / "glm" / "1.0.2"
            library = keg / "lib" / "libglm.dylib"
            library.parent.mkdir(parents=True)
            library.write_bytes(b"fixture Homebrew dylib")
            formula_source = (
                "/opt/homebrew/Library/Taps/homebrew/homebrew-core/Formula/g/glm.rb"
            )
            receipt = {
                "homebrew_version": "4.6.18-fixture",
                "source": {
                    "spec": "stable",
                    "versions": {"stable": "1.0.2"},
                    "path": formula_source,
                    "tap": "homebrew/core",
                },
            }
            (keg / "INSTALL_RECEIPT.json").write_text(json.dumps(receipt))
            with mock.patch("run.platform_name", return_value="darwin"):
                self.assertEqual(package_provenance(library)["source_kind"], "formula-ruby")

            receipt["source"]["path"] = (
                "/opt/homebrew/Library/Taps/other/homebrew-core/Formula/g/glm.rb"
            )
            (keg / "INSTALL_RECEIPT.json").write_text(json.dumps(receipt))
            with mock.patch("run.platform_name", return_value="darwin"):
                with self.assertRaisesRegex(RunnerError, "does not prove formula"):
                    package_provenance(library)

    def _project_archive_fixture(self, directory):
        root = Path(directory)
        source = root / "source"
        build = root / "build"
        source.mkdir()
        build.mkdir()
        compiler_text = (
            shutil.which("c++") or shutil.which("clang++") or shutil.which("g++")
        )
        archiver_text = shutil.which("ar")
        ranlib_text = shutil.which("ranlib")
        if not compiler_text or not archiver_text or not ranlib_text:
            self.skipTest("system C++ compiler/ar/ranlib tools are unavailable")
        compiler = Path(compiler_text).resolve(strict=True)
        archiver = Path(archiver_text).resolve(strict=True)
        ranlib = Path(ranlib_text).resolve(strict=True)

        subprocess.run(["git", "init", "-q", str(source)], check=True, capture_output=True)
        subprocess.run(["git", "-C", str(source), "config", "user.name", "Fixture"],
                       check=True, capture_output=True)
        subprocess.run(["git", "-C", str(source), "config", "user.email", "fixture@example.invalid"],
                       check=True, capture_output=True)
        sources = []
        objects = []
        target_dir = (
            build / "CMakeFiles" / "GraphicsEngineApplication.dir" / "application"
        )
        target_dir.mkdir(parents=True, exist_ok=True)
        sources_to_compile = (
            ("main.cpp", "int main_fixture = 1;\n"),
            ("render.cpp", "int render_fixture = 2;\n"),
        )
        for name, content in sources_to_compile:
            source_file = source / "application" / name
            source_file.parent.mkdir(parents=True, exist_ok=True)
            source_file.write_text(content)
            sources.append(source_file)
            object_file = target_dir / (name + ".o")
            subprocess.run(
                [str(compiler), "-c", str(source_file), "-o", str(object_file)],
                cwd=build, check=True, capture_output=True,
            )
            objects.append(object_file)
        subprocess.run(["git", "-C", str(source), "add", "."], check=True, capture_output=True)
        subprocess.run(["git", "-C", str(source), "commit", "-qm", "fixture sources"],
                       check=True, capture_output=True)

        cache = (
            "CMAKE_GENERATOR:INTERNAL=Unix Makefiles\n"
            "CMAKE_HOME_DIRECTORY:INTERNAL=" + str(source) + "\n"
            "CMAKE_CXX_COMPILER:FILEPATH=" + str(compiler) + "\n"
            "CMAKE_AR:FILEPATH=" + str(archiver) + "\n"
            "CMAKE_RANLIB:FILEPATH=" + str(ranlib) + "\n"
        )
        (build / "CMakeCache.txt").write_text(cache)
        relative_objects = [str(path.relative_to(build)) for path in objects]
        compile_entries = [
            {
                "directory": str(build),
                "file": str(source_file),
                "command": shlex.join([
                    str(compiler), "-c", str(source_file), "-o", relative_object
                ]),
            }
            for source_file, relative_object in zip(sources, relative_objects)
        ]
        (build / "compile_commands.json").write_text(json.dumps(compile_entries))
        archive_name = "libGraphicsEngineApplication.a"
        subprocess.run([str(archiver), "qc", archive_name, *relative_objects],
                       cwd=build, check=True, capture_output=True)
        subprocess.run([str(ranlib), archive_name], cwd=build, check=True, capture_output=True)
        target_dir = build / "CMakeFiles" / "GraphicsEngineApplication.dir"
        target_dir.mkdir(parents=True, exist_ok=True)
        archive_command = shlex.join([str(archiver), "qc", archive_name, *relative_objects])
        ranlib_command = shlex.join([str(ranlib), archive_name])
        (target_dir / "link.txt").write_text(
            archive_command + "\n" + ranlib_command + "\n"
        )
        return build / archive_name, build, {
            "path": str(compiler), "version": "fixture compiler"
        }, objects, sources

    def test_project_static_archive_requires_cmake_archive_and_compile_provenance(self):
        with tempfile.TemporaryDirectory() as directory:
            archive, build, compiler, objects, sources = self._project_archive_fixture(directory)
            evidence = local_link_origin(archive, build, compiler)
            self.assertEqual(evidence["kind"], "project-static-archive")
            self.assertEqual(evidence["target"], "GraphicsEngineApplication")
            self.assertEqual(evidence["source_root"], str((Path(directory) / "source").resolve()))
            self.assertEqual(evidence["archive_object_members"], [path.name for path in objects])
            self.assertLessEqual(len(evidence["archive_symbol_table_members"]), 1)
            if sys.platform == "darwin":
                self.assertTrue(evidence["archive_symbol_table_members"])
            else:
                self.assertFalse(evidence["archive_symbol_table_members"])
            self.assertEqual([item["source"] for item in evidence["objects"]],
                             [str(path.resolve()) for path in sources])
            self.assertEqual(
                evidence["archive_sha256"], hashlib.sha256(archive.read_bytes()).hexdigest()
            )
            self.assertEqual(len(evidence["source_git"]["commit"]), 40)
            self.assertEqual(len(evidence["source_git"]["tree"]), 40)

    def test_arbitrary_build_root_archive_and_filename_only_are_rejected(self):
        with tempfile.TemporaryDirectory() as directory:
            archive, build, compiler, _, _ = self._project_archive_fixture(directory)
            (build / "CMakeFiles" / "GraphicsEngineApplication.dir" / "link.txt").unlink()
            with self.assertRaisesRegex(RunnerError, "exactly one actual CMake archive"):
                local_link_origin(archive, build, compiler)

        with tempfile.TemporaryDirectory() as directory:
            archive, build, compiler, _, _ = self._project_archive_fixture(directory)
            (build / "CMakeCache.txt").unlink()
            with self.assertRaisesRegex(RunnerError, "requires regular CMakeCache"):
                local_link_origin(archive, build, compiler)

    def test_project_archive_rejects_uncompiled_objects_and_unexpected_members(self):
        with tempfile.TemporaryDirectory() as directory:
            archive, build, compiler, objects, _ = self._project_archive_fixture(directory)
            compile_db = build / "compile_commands.json"
            entries = json.loads(compile_db.read_text())
            compile_db.write_text(json.dumps(entries[:1]))
            with self.assertRaisesRegex(RunnerError, "no matching CMake compile entry"):
                local_link_origin(archive, build, compiler)

        with tempfile.TemporaryDirectory() as directory:
            archive, build, compiler, objects, _ = self._project_archive_fixture(directory)
            extra_source = Path(directory) / "extra.cpp"
            extra_source.write_text("int unexpected_fixture = 3;\n")
            extra = build / "CMakeFiles" / "GraphicsEngineApplication.dir" / "extra.cpp.o"
            compiler_path = Path(compiler["path"])
            subprocess.run(
                [str(compiler_path), "-c", str(extra_source), "-o", str(extra)],
                cwd=build, check=True, capture_output=True,
            )
            archiver = Path(shutil.which("ar")).resolve(strict=True)
            subprocess.run([str(archiver), "q", archive.name, str(extra.relative_to(build))],
                           cwd=build, check=True, capture_output=True)
            subprocess.run([shutil.which("ranlib"), archive.name], cwd=build,
                           check=True, capture_output=True)
            with self.assertRaisesRegex(RunnerError, "members differ"):
                local_link_origin(archive, build, compiler)

    def test_project_archive_rejects_duplicate_or_misplaced_symbol_table_metadata(self):
        import run

        with tempfile.TemporaryDirectory() as directory:
            archive, build, compiler, _, _ = self._project_archive_fixture(directory)
            original_command = run.command
            actual_listing = original_command(
                [str(Path(shutil.which("ar")).resolve()), "-t", str(archive)], cwd=build
            )
            with mock.patch(
                "run.command",
                side_effect=lambda args, cwd=None: (
                    actual_listing + "__.SYMDEF SORTED\n"
                    if len(args) > 1 and args[1] == "-t"
                    else original_command(args, cwd=cwd)
                ),
            ):
                with self.assertRaisesRegex(
                    RunnerError, "duplicate or misplaced symbol-table"
                ):
                    local_link_origin(archive, build, compiler)

        with tempfile.TemporaryDirectory() as directory:
            archive, build, compiler, objects, _ = self._project_archive_fixture(directory)
            actual_listing = [path.name for path in objects]
            synthetic_listing = (
                actual_listing[0] + "\n__.SYMDEF SORTED\n"
                + "\n".join(actual_listing[1:]) + "\n"
            )
            original_command = run.command

            def misplaced_symbol_table(args, cwd=None):
                if len(args) > 1 and args[1] == "-t":
                    return synthetic_listing
                return original_command(args, cwd=cwd)

            with mock.patch("run.command", side_effect=misplaced_symbol_table):
                with self.assertRaisesRegex(
                    RunnerError, "duplicate or misplaced symbol-table"
                ):
                    local_link_origin(archive, build, compiler)

        with tempfile.TemporaryDirectory() as directory:
            archive, build, compiler, objects, _ = self._project_archive_fixture(directory)
            original_command = run.command
            listing = [path.name for path in objects]
            duplicated_listing = "\n".join(listing + [listing[-1]]) + "\n"

            def duplicate_object_member(args, cwd=None):
                if len(args) > 1 and args[1] == "-t":
                    return duplicated_listing
                return original_command(args, cwd=cwd)

            with mock.patch("run.command", side_effect=duplicate_object_member):
                with self.assertRaisesRegex(RunnerError, "members differ"):
                    local_link_origin(archive, build, compiler)

    def test_project_archive_rejects_source_outside_git_root_and_object_byte_mismatch(self):
        with tempfile.TemporaryDirectory() as directory:
            archive, build, compiler, objects, sources = self._project_archive_fixture(directory)
            compile_db = build / "compile_commands.json"
            entries = json.loads(compile_db.read_text())
            outside = Path(directory) / "outside.cpp"
            outside.write_text("int outside_fixture = 3;\n")
            entries[0]["file"] = str(outside)
            compile_db.write_text(json.dumps(entries))
            with self.assertRaisesRegex(RunnerError, "escaped the CMake source root"):
                local_link_origin(archive, build, compiler)

        with tempfile.TemporaryDirectory() as directory:
            archive, build, compiler, objects, _ = self._project_archive_fixture(directory)
            objects[0].write_bytes(b"modified after archive creation")
            with self.assertRaisesRegex(RunnerError, "member bytes differ"):
                local_link_origin(archive, build, compiler)

    def test_fetchcontent_archive_requires_version_and_hashes_source_tree(self):
        with tempfile.TemporaryDirectory() as directory:
            build = Path(directory) / "build"
            source = build / "_deps" / "googlebenchmark-src"
            output = build / "_deps" / "googlebenchmark-build" / "libbenchmark.a"
            source.mkdir(parents=True)
            output.parent.mkdir(parents=True)
            (source / "CMakeLists.txt").write_text(
                "project(benchmark VERSION 1.9.0 LANGUAGES CXX)\n")
            (source / "benchmark.cpp").write_text("int benchmark_fixture = 1;\n")
            output.write_bytes(b"fixture archive")
            compiler = {"path": "/fixture/cxx", "version": "fixture compiler"}
            evidence = local_link_origin(output, build, compiler)
            self.assertEqual(evidence["kind"], "fetchcontent")
            self.assertEqual(evidence["name"], "googlebenchmark")
            self.assertEqual(evidence["version"], "1.9.0")
            first_hash = evidence["source_tree_sha256"]
            (source / "benchmark.cpp").write_text("int benchmark_fixture = 2;\n")
            changed = local_link_origin(output, build, compiler)
            self.assertNotEqual(changed["source_tree_sha256"], first_hash)

    def test_fetchcontent_without_proven_version_fails_closed(self):
        with tempfile.TemporaryDirectory() as directory:
            build = Path(directory) / "build"
            source = build / "_deps" / "googlebenchmark-src"
            output = build / "_deps" / "googlebenchmark-build" / "libbenchmark.a"
            source.mkdir(parents=True)
            output.parent.mkdir(parents=True)
            (source / "CMakeLists.txt").write_text("project(benchmark LANGUAGES CXX)\n")
            output.write_bytes(b"fixture archive")
            with self.assertRaises(RunnerError):
                local_link_origin(output, build, {"path": "/fixture/cxx", "version": "fixture"})


class FullRunnerFixtureIntegrationTests(unittest.TestCase):
    def _pause_while_fake_child_is_running(self, phase):
        marker = self.root / (phase + ".pid")
        release = self.root / (phase + ".release")
        self.env["GE_FIXTURE_CHILD_PHASE"] = phase
        self.env["GE_FIXTURE_CHILD_STARTED"] = str(marker)
        self.env["GE_FIXTURE_CHILD_RELEASE"] = str(release)
        observed = threading.Event()

        def request_pause():
            deadline = time.monotonic() + 10
            while not marker.exists() and time.monotonic() < deadline:
                time.sleep(0.005)
            if not marker.exists():
                return
            child_pid = int(marker.read_text())
            os.kill(child_pid, 0)
            import run
            run._PAUSE_SIGNAL = True
            observed.set()
            release.touch()

        thread = threading.Thread(target=request_pause, daemon=True)
        thread.start()
        return thread, observed

    def setUp(self):
        self.platform_patch = mock.patch("run.platform_name", return_value="linux")
        self.platform_patch.start()
        self.temporary = tempfile.TemporaryDirectory()
        self.root = Path(self.temporary.name)
        self.fake_bin = self.root / "fake-bin"
        self.fake_bin.mkdir()
        self.output = self.root / "output"
        self.archive = self.root / "libbenchmark.a"
        self.shared = self.root / "libfixture.so"
        self.archive.write_bytes(b"fixture archive v1")
        self.shared.write_bytes(b"fixture runtime library v1")
        self.compiler = self.fake_bin / "fake-cxx"
        self.compiler.write_text("#!/bin/sh\necho 'Fake C++ compiler 17.0'\n")
        self.compiler.chmod(0o755)
        self.invocations = self.root / "invocations.log"
        self.driver = self.root / "drive.py"
        self.driver.write_text(textwrap.dedent("""\
            import json
            import os
            import run

            # Inject the fixture platform without changing the host identity used by OutputLock.
            run.platform_name = lambda: "linux"
            from pathlib import Path

            root = Path(os.environ["GE_FIXTURE_ROOT"])
            output = Path(os.environ["GE_FIXTURE_OUTPUT"])
            host = json.loads(os.environ["GE_FIXTURE_HOST"])
            if os.environ.get("GE_FIXTURE_HOST_CHANGED") == "1":
                host["cpu"]["model"] = "different-cpu"
            git = json.loads(os.environ["GE_FIXTURE_GIT"])
            args = [str(output), "--smoke", "--repetitions", "1", "--min-time", "0.001s"]
            if os.environ.get("GE_FIXTURE_RESUME") == "1":
                args.extend(["--resume", "--recover-stale-lock"])
            fault = None
            if os.environ.get("GE_FIXTURE_CRASH") == "1":
                fault = lambda record_id: os._exit(73)
            run.main(args, root_override=root, host_provider=lambda: host,
                     git_provider=lambda ignored: git,
                     observations_provider=lambda: {
                "meminfo": os.environ.get("GE_FIXTURE_VOLATILE", "volatile observation")
            },
                     fault_hook=fault)
            """))
        self.env = os.environ.copy()
        self.env.update({
            "PATH": str(self.fake_bin) + os.pathsep + self.env.get("PATH", ""),
            "PYTHONPATH": str(Path(__file__).resolve().parent) + os.pathsep + self.env.get("PYTHONPATH", ""),
            "GE_FIXTURE_ROOT": str(self.root),
            "GE_FIXTURE_OUTPUT": str(self.output),
            "GE_FIXTURE_HOST": json.dumps({
                "host": "fixture-host", "host_id": "fixture-host-id",
                "cpu": {"model": "fixture-cpu", "logical_cpu_count": 8},
                "ram": {"mem_total_kib": 1024 * 1024},
                "power_policy": {"governor": "performance"},
                "os": "Linux-fixture", "kernel": "6.1-fixture",
                "architecture": "x86_64", "python": "3.fixture",
            }),
            "GE_FIXTURE_GIT": json.dumps({
                "commit": "1" * 40, "tree": "2" * 40, "status": "",
            }),
            "GE_FIXTURE_ARCHIVE": str(self.archive),
            "GE_FIXTURE_SHARED": str(self.shared),
            "GE_FIXTURE_COMPILER": str(self.compiler),
            "GE_FIXTURE_INVOCATIONS": str(self.invocations),
            "GE_FIXTURE_CATALOG": str(self.root / "catalog.log"),
            "GE_FIXTURE_VOLATILE": "MemFree: 1",
        })
        self._write_fake_tools()

    def tearDown(self):
        self.platform_patch.stop()
        self.temporary.cleanup()

    def _write_tool(self, name, content):
        path = self.fake_bin / name
        path.write_text(content)
        path.chmod(0o755)

    def _write_fake_tools(self):
        self._write_tool("cmake", textwrap.dedent("""\
            #!/usr/bin/env python3
            import json
            import os
            import pathlib
            import sys
            import time
            def wait_for_parent_release(phase):
                if os.environ.get("GE_FIXTURE_CHILD_PHASE") != phase:
                    return
                marker = pathlib.Path(os.environ["GE_FIXTURE_CHILD_STARTED"])
                release = pathlib.Path(os.environ["GE_FIXTURE_CHILD_RELEASE"])
                marker.write_text(str(os.getpid()))
                deadline = time.monotonic() + 10
                while not release.exists() and time.monotonic() < deadline:
                    time.sleep(0.005)
                if not release.exists():
                    raise SystemExit("fixture child release timed out")
            args = sys.argv[1:]
            if args == ["--version"]:
                print("cmake version 3.30.0-fixture")
            elif "--preset" in args:
                build = pathlib.Path(args[args.index("-B") + 1])
                build.mkdir(parents=True, exist_ok=True)
                compiler = os.environ["GE_FIXTURE_COMPILER"]
                (build / "CMakeCache.txt").write_text(
                    "CMAKE_CXX_COMPILER:FILEPATH=" + compiler + "\\n"
                    + "CMAKE_GENERATOR:INTERNAL="
                    + os.environ.get("GE_FIXTURE_GENERATOR", "Unix Makefiles") + "\\n")
                (build / "compile_commands.json").write_text(json.dumps([
                    {"directory": str(build), "file": "fixture.cpp",
                     "command": compiler + " -std=c++23 -c fixture.cpp"}]))
                wait_for_parent_release("configure")
                print("configured")
            elif "--build" in args:
                build = pathlib.Path(args[args.index("--build") + 1])
                target_dir = build / "CMakeFiles" / "GraphicsEngineBenchmarks.dir"
                target_dir.mkdir(parents=True, exist_ok=True)
                binary = build / "GraphicsEngineBenchmarks"
                (target_dir / "link.txt").write_text(
                    "fake-cxx -o " + str(binary) + " " + os.environ["GE_FIXTURE_ARCHIVE"])
                source = pathlib.Path(os.environ["GE_FIXTURE_BINARY_SOURCE"]).read_text()
                binary.write_text(source)
                binary.chmod(0o755)
                wait_for_parent_release("build")
                print("built")
            else:
                raise SystemExit("unexpected fake cmake arguments: " + repr(args))
            """))
        self._write_tool("ldd", textwrap.dedent("""\
            #!/usr/bin/env python3
            import os
            print("libfixture.so => " + os.environ["GE_FIXTURE_SHARED"] + " (" + hex(os.getpid()) + ")")
            """))
        self._write_tool("dpkg-query", textwrap.dedent("""\
            #!/usr/bin/env python3
            import sys
            if sys.argv[1] == "-S":
                print("fixture-package: " + sys.argv[-1])
            elif sys.argv[1] == "-W":
                print("1.2.3-fixture")
            else:
                raise SystemExit(2)
            """))
        binary = textwrap.dedent("""\
            #!/usr/bin/env python3
            import json
            import os
            import re
            import sys
            import time
            from pathlib import Path
            from run import matrix
            def wait_for_parent_release(phase):
                if os.environ.get("GE_FIXTURE_CHILD_PHASE") != phase:
                    return
                marker = Path(os.environ["GE_FIXTURE_CHILD_STARTED"])
                release = Path(os.environ["GE_FIXTURE_CHILD_RELEASE"])
                marker.write_text(str(os.getpid()))
                deadline = time.monotonic() + 10
                while not release.exists() and time.monotonic() < deadline:
                    time.sleep(0.005)
                if not release.exists():
                    raise SystemExit("fixture child release timed out")
            if "--benchmark_list_tests=true" in sys.argv:
                with open(os.environ["GE_FIXTURE_CATALOG"], "a") as catalog:
                    catalog.write(str(Path(__file__).parent.parent.name) + "\\n")
                if os.environ.get("GE_FIXTURE_CATALOG_STDERR") == "1":
                    print("The number of inputs is very large. BM_EcsAcceptanceTraversal "
                          "will be repeated at least 180 times.", file=sys.stderr)
                    print("The number of inputs is very large. BM_EcsWorkloadMixed108",
                          file=sys.stderr)
                catalog_cases = sorted(matrix())
                if os.environ.get("GE_FIXTURE_CATALOG_UNEXPECTED_STDOUT") == "1":
                    print("unexpected diagnostic on stdout")
                print("\\n".join(catalog_cases))
                if os.environ.get("GE_FIXTURE_CATALOG_DUPLICATE_STDOUT") == "1":
                    print(catalog_cases[0])
                raise SystemExit(0)
            pattern = next(arg.split("=", 1)[1] for arg in sys.argv
                           if arg.startswith("--benchmark_filter="))
            case = "BM_EcsAllocationProbe" if "AllocationProbe" in pattern else pattern[1:-1]
            output = Path(next(arg.split("=", 1)[1] for arg in sys.argv
                               if arg.startswith("--benchmark_out=")))
            with open(os.environ["GE_FIXTURE_INVOCATIONS"], "a") as stream:
                stream.write(str(Path(__file__).parent.parent.name) + ":" + case + "\\n")
            if case == "BM_EcsAllocationProbe":
                record = {"name": case, "run_name": case, "run_type": "iteration", "iterations": 1}
            else:
                alloc = "-alloc" in str(Path(__file__).parent.parent)
                record = {"name": case, "run_name": case, "run_type": "iteration",
                          "iterations": 1, "error_occurred": False, "real_time": 1.0,
                          "time_unit": "ns", "items_per_second": 1.0,
                          "process_peak_rss_available": 1, "process_peak_rss_bytes": 4096,
                          "allocations_available": int(alloc)}
                if alloc:
                    record["cpp_new_calls_per_iteration"] = 0.0
            wait_for_parent_release("measurement")
            output.write_text(json.dumps({"benchmarks": [record]}))
            """)
        self.env["GE_FIXTURE_BINARY_SOURCE"] = str(self.root / "binary-source.py")
        Path(self.env["GE_FIXTURE_BINARY_SOURCE"]).write_text(binary)

    def _run(self, **overrides):
        environment = dict(self.env)
        environment.update({key: str(value) for key, value in overrides.items()})
        return subprocess.run([sys.executable, str(self.driver)], env=environment,
                              stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)

    def test_catalog_ignores_realistic_stderr_warnings(self):
        result = self._run(GE_FIXTURE_CATALOG_STDERR="1")
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(len((self.root / "catalog.log").read_text().splitlines()), 4)

    def test_catalog_rejects_unexpected_stdout(self):
        result = self._run(GE_FIXTURE_CATALOG_UNEXPECTED_STDOUT="1")
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("unexpected=", result.stderr)
        self.assertIn("unexpected diagnostic on stdout", result.stderr)
        self.assertFalse(self.invocations.exists())

    def test_catalog_rejects_duplicate_stdout_entry(self):
        result = self._run(GE_FIXTURE_CATALOG_DUPLICATE_STDOUT="1")
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("benchmark catalog contains duplicate entries", result.stderr)
        self.assertFalse(self.invocations.exists())

    def test_ninja_generator_is_rejected_after_configure_before_build(self):
        result = self._run(GE_FIXTURE_GENERATOR="Ninja")
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("requires CMake generator 'Unix Makefiles'", result.stderr)
        build = self.output / "Debug-timing" / "build"
        self.assertTrue((build / "CMakeCache.txt").is_file())
        self.assertFalse((build / "CMakeFiles" / "GraphicsEngineBenchmarks.dir" / "link.txt").exists())
        self.assertFalse((build / "GraphicsEngineBenchmarks").exists())

    def test_real_main_run_build_resume_with_fake_tools_and_process_termination(self):
        first = self._run(GE_FIXTURE_CRASH="1")
        self.assertEqual(first.returncode, 73, first.stderr)
        first_count = len(self.invocations.read_text().splitlines())
        self.assertEqual(first_count, 1)
        manifest = json.loads((self.output / "completion.json").read_text())
        self.assertEqual(manifest["actual_count"], 1)
        initial_catalogs = (self.root / "catalog.log").read_text().splitlines()
        self.assertEqual(len(initial_catalogs), 4)
        self.assertEqual(set(initial_catalogs), {
            "Debug-timing", "Debug-alloc", "Release-timing", "Release-alloc"})

        changed_host = self._run(GE_FIXTURE_RESUME="1", GE_FIXTURE_HOST_CHANGED="1",
                                 GE_FIXTURE_VOLATILE="MemFree: 2")
        self.assertNotEqual(changed_host.returncode, 0)
        self.assertEqual(len(self.invocations.read_text().splitlines()), first_count)
        self.assertEqual(len((self.root / "catalog.log").read_text().splitlines()), 4)

        original_library = self.shared.read_bytes()
        self.shared.write_bytes(b"fixture runtime library changed")
        changed_dependency = self._run(GE_FIXTURE_RESUME="1", GE_FIXTURE_VOLATILE="MemFree: 3")
        self.assertNotEqual(changed_dependency.returncode, 0)
        self.assertEqual(len(self.invocations.read_text().splitlines()), first_count)
        self.assertEqual(len((self.root / "catalog.log").read_text().splitlines()), 4)
        self.shared.write_bytes(original_library)

        binary = self.output / "Debug-timing" / "build" / "GraphicsEngineBenchmarks"
        original_binary = binary.read_bytes()
        binary.write_bytes(original_binary + b"\n# changed executable evidence")
        changed_binary = self._run(GE_FIXTURE_RESUME="1")
        self.assertNotEqual(changed_binary.returncode, 0)
        self.assertEqual(len(self.invocations.read_text().splitlines()), first_count)
        self.assertEqual(len((self.root / "catalog.log").read_text().splitlines()), 4)
        binary.write_bytes(original_binary)

        identity_path = self.output / "identity.json"
        identity_bytes = identity_path.read_bytes()
        identity = json.loads(identity_bytes)
        identity["builds"]["Release-timing"]["binary"]["sha256"] = "0" * 64
        identity_path.write_bytes(canonical(identity))
        corrupt_provenance = self._run(GE_FIXTURE_RESUME="1")
        self.assertNotEqual(corrupt_provenance.returncode, 0)
        self.assertEqual(len(self.invocations.read_text().splitlines()), first_count)
        self.assertEqual(len((self.root / "catalog.log").read_text().splitlines()), 4)
        identity_path.write_bytes(identity_bytes)

        resumed = self._run(GE_FIXTURE_RESUME="1", GE_FIXTURE_VOLATILE="MemFree: 999")
        self.assertEqual(resumed.returncode, 0, resumed.stderr)
        manifest = json.loads((self.output / "completion.json").read_text())
        self.assertTrue(manifest["complete"])
        self.assertEqual(manifest["actual_count"], 38)
        observations = json.loads((self.output / "host-observations.json").read_text())
        self.assertEqual(observations["meminfo"], "MemFree: 1")
        invocations = self.invocations.read_text().splitlines()
        self.assertEqual(len(invocations), 38)
        self.assertEqual(len(set(invocations)), 38)
        self.assertEqual(invocations.count(invocations[0]), 1)
        catalog_runs = (self.root / "catalog.log").read_text().splitlines()
        self.assertEqual(len(catalog_runs), 8)
        self.assertEqual({
            label: catalog_runs.count(label)
            for label in ("Debug-timing", "Debug-alloc", "Release-timing", "Release-alloc")
        }, {
            "Debug-timing": 2, "Debug-alloc": 2,
            "Release-timing": 2, "Release-alloc": 2,
        })


    def test_fresh_run_completes_exact_fixture_matrix_without_resume(self):
        completed = self._run()
        self.assertEqual(completed.returncode, 0, completed.stderr)
        manifest = json.loads((self.output / "completion.json").read_text())
        self.assertTrue(manifest["complete"])
        self.assertEqual(manifest["actual_count"], 38)
        invocations = self.invocations.read_text().splitlines()
        self.assertEqual(len(invocations), 38)
        self.assertEqual(len(set(invocations)), 38)
        catalogs = (self.root / "catalog.log").read_text().splitlines()
        self.assertEqual(len(catalogs), 4)
        self.assertEqual(set(catalogs), {
            "Debug-timing", "Debug-alloc", "Release-timing", "Release-alloc"
        })

    def test_changed_build_does_not_apply_durable_journal_or_mutate_checkpoint(self):
        first = self._run(GE_FIXTURE_CRASH="1")
        self.assertEqual(first.returncode, 73, first.stderr)
        identity_path = self.output / "identity.json"
        identity_before = identity_path.read_bytes()
        identity = json.loads(identity_before)
        identity_digest = hashlib.sha256(canonical({
            key: value for key, value in identity.items() if key != "builds"
        })).hexdigest()
        cases = sorted(smoke_matrix())
        expected = planned(set(cases), 1)
        records = recover(self.output, identity_digest, expected, cases=cases)
        record_id = "Debug-timing/001-00.json"
        with self.assertRaisesRegex(RuntimeError, "durable fixture interruption"):
            store_result(
                self.output, identity_digest, expected, records, record_id,
                result_document(case=cases[1], instrumented=False),
                fault=lambda point: (
                    (_ for _ in ()).throw(RuntimeError("durable fixture interruption"))
                    if point == "journal-durable" else None
                ),
                cases=cases,
            )
        journal_path = self.output / "transaction.json"
        self.assertTrue(journal_path.is_file())
        journal_before = journal_path.read_bytes()
        manifest_path = self.output / "completion.json"
        manifest_before = manifest_path.read_bytes()
        stage_path = self.output / json.loads(journal_before)["staging_path"]
        stage_before = stage_path.read_bytes()
        raw_before = {
            path.relative_to(self.output).as_posix(): path.read_bytes()
            for path in (self.output / "raw").rglob("*") if path.is_file()
        }
        invocations_before = self.invocations.read_bytes()
        catalogs_before = (self.root / "catalog.log").read_bytes()
        binary = self.output / "Debug-timing" / "build" / "GraphicsEngineBenchmarks"
        original_binary = binary.read_bytes()
        binary.write_bytes(original_binary + b"\n# tampered")
        rejected = self._run(GE_FIXTURE_RESUME="1")
        self.assertNotEqual(rejected.returncode, 0)
        self.assertEqual(journal_path.read_bytes(), journal_before)
        self.assertEqual(manifest_path.read_bytes(), manifest_before)
        self.assertEqual(identity_path.read_bytes(), identity_before)
        self.assertEqual(stage_path.read_bytes(), stage_before)
        self.assertEqual(
            {path.relative_to(self.output).as_posix(): path.read_bytes()
             for path in (self.output / "raw").rglob("*") if path.is_file()},
            raw_before,
        )
        self.assertEqual(self.invocations.read_bytes(), invocations_before)
        self.assertEqual((self.root / "catalog.log").read_bytes(), catalogs_before)
        binary.write_bytes(original_binary)

    def test_active_writer_rejects_runner_before_benchmark_invocation(self):
        self.output.mkdir()
        owner = OutputLock(self.output, IDENTITY_DIGEST)
        owner.acquire()
        try:
            rejected = self._run(GE_FIXTURE_RESUME="1")
            self.assertNotEqual(rejected.returncode, 0)
            self.assertFalse(self.invocations.exists())
        finally:
            owner.release()

    def test_full_experiment_rejects_two_repetitions(self):
        with self.assertRaises(SystemExit):
            main(["/tmp/not-created", "--repetitions", "2"],
                 root_override=self.root,
                 host_provider=lambda: {},
                 git_provider=lambda root: {},
                 observations_provider=lambda: {})


    def test_startup_pause_stops_each_prepare_and_run_boundary_and_resumes(self):
        import run

        self.addCleanup(setattr, run, "_PAUSE_SIGNAL", False)
        run._PAUSE_SIGNAL = False
        host = json.loads(self.env["GE_FIXTURE_HOST"])
        git = json.loads(self.env["GE_FIXTURE_GIT"])
        providers = {
            "root_override": self.root,
            "host_provider": lambda: host,
            "git_provider": lambda ignored: git,
            "observations_provider": lambda: {"meminfo": "MemFree: 1"},
        }
        args = ["--smoke", "--repetitions", "1", "--min-time", "0.001s"]

        class PauseAtBoundary(run.Lifecycle):
            def __init__(self, path, target):
                super().__init__(path, None)
                self.target = target
                self.calls = 0

            def boundary(self):
                self.calls += 1
                if self.calls == self.target:
                    run._PAUSE_SIGNAL = True
                super().boundary()

        def invoke(mode, output, target, resume=False):
            run._PAUSE_SIGNAL = False
            calls = {"host": 0, "git": 0}
            mode_providers = dict(providers)

            def host_provider():
                calls["host"] += 1
                return host

            def git_provider(root):
                calls["git"] += 1
                return git

            mode_providers["host_provider"] = host_provider
            mode_providers["git_provider"] = git_provider
            lifecycle = PauseAtBoundary(output, target)
            cli_args = [str(output)] + args
            if resume:
                cli_args.append("--resume")
            with mock.patch.dict(os.environ, self.env):
                with mock.patch("run.command", wraps=run.command) as cmake_command:
                    with mock.patch(
                        "run.run_isolated", wraps=run.run_isolated
                    ) as child_process:
                        result = run._main_legacy(
                            cli_args, **mode_providers,
                            lifecycle_mode=mode, lifecycle=lifecycle,
                        )
            child_commands = [call.args[0] for call in child_process.call_args_list]
            identity_commands = []
            startup_commands = []
            for child_command in child_commands:
                if child_command == ["ioreg", "-rd1", "-c", "IOPlatformExpertDevice"]:
                    identity_commands.append(child_command)
                elif (
                    len(child_command) == 5
                    and child_command[:4] == ["ps", "-o", "lstart=", "-p"]
                    and child_command[4].isdigit()
                ):
                    identity_commands.append(child_command)
                elif child_command == ["cmake", "--version"]:
                    startup_commands.append(child_command)
                else:
                    self.fail("unexpected child process before startup boundary: "
                              + repr(child_command))
            if sys.platform == "darwin":
                self.assertTrue(
                    identity_commands, "real Darwin host/process identity was not observed"
                )
            else:
                self.assertFalse(
                    identity_commands, "synthetic Linux fixture invoked Darwin identity tools"
                )
            self.assertEqual(
                startup_commands, [["cmake", "--version"]] if target == 4 else []
            )
            self.assertEqual(lifecycle.calls, target)
            self.assertEqual(calls["host"], int(target >= 2))
            self.assertEqual(calls["git"], int(target >= 3))
            cmake_version_calls = [
                call for call in cmake_command.call_args_list
                if call.args[0] == ["cmake", "--version"]
            ]
            self.assertEqual(len(cmake_version_calls), int(target >= 4))
            self.assertEqual(result["status"], "PAUSED")
            self.assertFalse((output / run.PAUSE_REQUEST).exists())
            self.assertFalse((output / run.LOCK).exists())
            state = run.read_json(output / run.LIFECYCLE_STATE, "lifecycle state")
            self.assertEqual(state["status"], "PAUSED")
            return result

        fresh = self.root / "startup-prepare"
        first = invoke("prepare", fresh, 1)
        self.assertEqual(first["actual_count"], 0)
        self.assertEqual(first["expected_count"], 38)
        self.assertFalse((fresh / run.IDENTITY).exists())
        self.assertIsNone(
            run.read_json(fresh / run.LIFECYCLE_STATE, "startup lifecycle state")[
                "identity_digest"
            ]
        )

        run._PAUSE_SIGNAL = False
        with mock.patch.dict(os.environ, self.env):
            prepared = run._main_legacy(
                [str(fresh)] + args, **providers,
                lifecycle_mode="prepare", lifecycle=run.Lifecycle(fresh, None),
            )
        self.assertEqual(prepared["status"], "PREPARED")
        identity_before = hashlib.sha256((fresh / run.IDENTITY).read_bytes()).hexdigest()

        for target in range(1, 5):
            invoke("prepare", fresh, target, resume=True)
            self.assertEqual(
                hashlib.sha256((fresh / run.IDENTITY).read_bytes()).hexdigest(),
                identity_before,
            )

        invocations_before = (
            self.invocations.read_text().splitlines() if self.invocations.exists() else []
        )
        for target in range(1, 5):
            invoke("run", fresh, target, resume=True)
            self.assertEqual(
                hashlib.sha256((fresh / run.IDENTITY).read_bytes()).hexdigest(),
                identity_before,
            )
            current = (
                self.invocations.read_text().splitlines() if self.invocations.exists() else []
            )
            self.assertEqual(current, invocations_before)

        journal = fresh / run.JOURNAL
        journal.write_text("{}")
        prior_state = (fresh / run.LIFECYCLE_STATE).read_bytes()
        lifecycle = PauseAtBoundary(fresh, 1)
        with mock.patch.dict(os.environ, self.env):
            with self.assertRaisesRegex(
                run.RunnerError, "ambiguous pending transaction journal"
            ):
                run._main_legacy(
                    [str(fresh)] + args + ["--resume"], **providers,
                    lifecycle_mode="run", lifecycle=lifecycle,
                )
        self.assertEqual(journal.read_text(), "{}")
        self.assertEqual((fresh / run.LIFECYCLE_STATE).read_bytes(), prior_state)
        journal.unlink()

        run._PAUSE_SIGNAL = False
        with mock.patch.dict(os.environ, self.env):
            completed = run._main_legacy(
                [str(fresh)] + args + ["--resume"], **providers,
                lifecycle_mode="run", lifecycle=run.Lifecycle(fresh, None),
            )
        self.assertTrue(completed["complete"])
        self.assertEqual(completed["actual_count"], 38)
        self.assertEqual(
            hashlib.sha256((fresh / run.IDENTITY).read_bytes()).hexdigest(),
            identity_before,
        )


    def test_owner_lifecycle_prepare_pause_resume_verify_uses_pinned_builds(self):
        import run
        run._PAUSE_SIGNAL = False
        host = json.loads(self.env["GE_FIXTURE_HOST"])
        git = json.loads(self.env["GE_FIXTURE_GIT"])
        observations = {"meminfo": "MemFree: 1"}
        args = [str(self.output), "--smoke", "--repetitions", "1", "--min-time", "0.001s"]
        providers = {
            "root_override": self.root,
            "host_provider": lambda: host,
            "git_provider": lambda ignored: git,
            "observations_provider": lambda: observations,
        }
        with mock.patch.dict(os.environ, self.env):
            with mock.patch("run.run_isolated", wraps=run.run_isolated) as prepare_children:
                prepared = run._main_legacy(
                    args, **providers, lifecycle_mode="prepare",
                    lifecycle=run.Lifecycle(self.output, None),
                )
            self.assertEqual(prepared["status"], "PREPARED")
            prepare_args = [call.args[0] for call in prepare_children.call_args_list]
            self.assertEqual(sum("--preset" in command for command in prepare_args), 4)
            self.assertEqual(sum("--build" in command for command in prepare_args), 4)
            self.assertEqual(set(json.loads((self.output / "preparation.json").read_text())["snapshots"]), {
                "Debug-timing", "Debug-alloc", "Release-timing", "Release-alloc"
            })
            self.assertFalse(self.invocations.exists())

            thread, observed = self._pause_while_fake_child_is_running("measurement")
            run._PAUSE_SIGNAL = False
            with mock.patch.dict(os.environ, self.env):
                with mock.patch("run.run_isolated", wraps=run.run_isolated) as run_children:
                    paused = run._main_legacy(
                        args + ["--resume"], **providers, lifecycle_mode="run",
                        lifecycle=run.Lifecycle(self.output, None),
                    )
            thread.join(timeout=10)
            self.assertTrue(observed.is_set(), "pause was not requested while measurement child was alive")
            self.assertEqual(paused["status"], "PAUSED")
            self.assertEqual(paused["actual_count"], 1)
            self.assertEqual(len(self.invocations.read_text().splitlines()), 1)
            run_args = [call.args[0] for call in run_children.call_args_list]
            self.assertFalse(any("--preset" in command or "--build" in command for command in run_args))

            run._PAUSE_SIGNAL = False
            with mock.patch("run.run_isolated", wraps=run.run_isolated) as resumed_children:
                completed = run._main_legacy(
                    args + ["--resume"], **providers, lifecycle_mode="run",
                    lifecycle=run.Lifecycle(self.output, None),
                )
            self.assertTrue(completed["complete"])
            self.assertEqual(completed["actual_count"], 38)
            invocation_ids = self.invocations.read_text().splitlines()
            self.assertEqual(len(invocation_ids), 38)
            self.assertEqual(len(set(invocation_ids)), 38)
            resumed_args = [call.args[0] for call in resumed_children.call_args_list]
            self.assertFalse(any("--preset" in command or "--build" in command for command in resumed_args))

            def session_digest():
                return {
                    path.relative_to(self.output).as_posix(): hashlib.sha256(path.read_bytes()).hexdigest()
                    for path in sorted(self.output.rglob("*"))
                    if path.is_file() and not path.is_symlink()
                }

            before_verify = session_digest()
            guard = self.output / (run.LOCK + ".guard")
            guard_stat = guard.stat()
            self.assertFalse((self.output / run.LOCK).exists())
            journal = self.output / run.JOURNAL
            journal.write_text("{}")
            with self.assertRaisesRegex(run.RunnerError, "ambiguous pending transaction journal"):
                run._main_legacy(
                    args + ["--resume"], **providers, lifecycle_mode="verify",
                    lifecycle=run.Lifecycle(self.output, None),
                )
            journal.unlink()
            self.assertEqual(session_digest(), before_verify)
            verified = run._main_legacy(
                args + ["--resume"], **providers, lifecycle_mode="verify",
                lifecycle=run.Lifecycle(self.output, None),
            )
            self.assertTrue(verified["complete"])
            self.assertEqual(verified["actual_count"], 38)
            self.assertEqual(verified["status"], "VERIFIED")
            self.assertEqual(session_digest(), before_verify)
            self.assertEqual((guard.stat().st_ino, guard.stat().st_size, guard.stat().st_mtime_ns),
                             (guard_stat.st_ino, guard_stat.st_size, guard_stat.st_mtime_ns))
            self.assertFalse((self.output / run.LOCK).exists())
            self.assertEqual(len(self.invocations.read_text().splitlines()), 38)

            with self.assertRaisesRegex(run.RunnerError, "completed experiment cannot be resumed or extended"):
                run._main_legacy(
                    args + ["--resume"], **providers, lifecycle_mode="run",
                    lifecycle=run.Lifecycle(self.output, None),
                )
            self.assertEqual(session_digest(), before_verify)



    def test_each_of_four_partial_snapshot_commits_resumes_without_rebuild(self):
        import run
        run._PAUSE_SIGNAL = False
        args_suffix = ["--smoke", "--repetitions", "1", "--min-time", "0.001s"]
        host = json.loads(self.env["GE_FIXTURE_HOST"])
        git = json.loads(self.env["GE_FIXTURE_GIT"])
        providers = {
            "root_override": self.root,
            "host_provider": lambda: host,
            "git_provider": lambda ignored: git,
            "observations_provider": lambda: {"meminfo": "MemFree: 1"},
        }
        labels = ("Debug-timing", "Debug-alloc", "Release-timing", "Release-alloc")
        original_output = self.env["GE_FIXTURE_OUTPUT"]
        try:
            for committed_count in range(1, 5):
                output = self.root / ("partial-" + str(committed_count))
                self.env["GE_FIXTURE_OUTPUT"] = str(output)
                args = [str(output)] + args_suffix

                class PauseAfterSnapshot(run.Lifecycle):
                    def __init__(self, path):
                        super().__init__(path, None)
                        self.boundaries = 0

                    def boundary(self):
                        self.boundaries += 1
                        if self.boundaries == 4 + committed_count * 4:
                            self.reason = "fixture-after-snapshot-" + str(committed_count)
                            raise run.PauseRequested(self.reason)

                with mock.patch.dict(os.environ, self.env):
                    paused = run._main_legacy(
                        args, **providers, lifecycle_mode="prepare",
                        lifecycle=PauseAfterSnapshot(output),
                    )
                    self.assertEqual(paused["status"], "PAUSED")
                    preparation = json.loads((output / "preparation.json").read_text())
                    self.assertEqual(
                        set(preparation["snapshots"]), set(labels[:committed_count])
                    )

                    with mock.patch("run.run_isolated", wraps=run.run_isolated) as resumed_children:
                        prepared = run._main_legacy(
                            args + ["--resume"], **providers, lifecycle_mode="prepare",
                            lifecycle=run.Lifecycle(output, None),
                        )
                    self.assertEqual(prepared["status"], "PREPARED")
                    commands = [call.args[0] for call in resumed_children.call_args_list]
                    for label in labels[:committed_count]:
                        self.assertFalse(any(
                            ("--preset" in command or "--build" in command)
                            and label in " ".join(command)
                            for command in commands
                        ), label + " was rebuilt after its snapshot commit")
                    preparation = json.loads((output / "preparation.json").read_text())
                    self.assertEqual(set(preparation["snapshots"]), set(labels))
        finally:
            self.env["GE_FIXTURE_OUTPUT"] = original_output


    def test_pause_during_fake_configure_waits_for_child_then_resumes_without_reconfigure(self):
        import run
        run._PAUSE_SIGNAL = False
        host = json.loads(self.env["GE_FIXTURE_HOST"])
        git = json.loads(self.env["GE_FIXTURE_GIT"])
        providers = {
            "root_override": self.root,
            "host_provider": lambda: host,
            "git_provider": lambda ignored: git,
            "observations_provider": lambda: {"meminfo": "MemFree: 1"},
        }
        args = [str(self.output), "--smoke", "--repetitions", "1", "--min-time", "0.001s"]
        thread, observed = self._pause_while_fake_child_is_running("configure")
        with mock.patch.dict(os.environ, self.env):
            paused = run._main_legacy(
                args, **providers, lifecycle_mode="prepare",
                lifecycle=run.Lifecycle(self.output, None),
            )
        thread.join(timeout=10)
        self.assertTrue(observed.is_set(), "pause was not requested while configure child was alive")
        self.assertEqual(paused["status"], "PAUSED")
        build_dir = self.output / "Debug-timing" / "build"
        self.assertTrue((build_dir / "CMakeCache.txt").is_file())
        self.assertFalse((self.output / "preparation.json").exists())
        run._PAUSE_SIGNAL = False
        with mock.patch.dict(os.environ, self.env):
            with mock.patch("run.run_isolated", wraps=run.run_isolated) as resumed_children:
                prepared = run._main_legacy(
                    args + ["--resume"], **providers, lifecycle_mode="prepare",
                    lifecycle=run.Lifecycle(self.output, None),
                )
        self.assertEqual(prepared["status"], "PREPARED")
        resumed = [call.args[0] for call in resumed_children.call_args_list]
        self.assertFalse(any("--preset" in command and "Debug-timing" in " ".join(command)
                             for command in resumed))
        self.assertTrue(any("--build" in command and "Debug-timing" in " ".join(command)
                            for command in resumed))


    def test_pause_during_fake_build_commits_snapshot_before_resume(self):
        import run
        run._PAUSE_SIGNAL = False
        host = json.loads(self.env["GE_FIXTURE_HOST"])
        git = json.loads(self.env["GE_FIXTURE_GIT"])
        providers = {
            "root_override": self.root,
            "host_provider": lambda: host,
            "git_provider": lambda ignored: git,
            "observations_provider": lambda: {"meminfo": "MemFree: 1"},
        }
        args = [str(self.output), "--smoke", "--repetitions", "1", "--min-time", "0.001s"]
        thread, observed = self._pause_while_fake_child_is_running("build")
        with mock.patch.dict(os.environ, self.env):
            paused = run._main_legacy(
                args, **providers, lifecycle_mode="prepare",
                lifecycle=run.Lifecycle(self.output, None),
            )
        thread.join(timeout=10)
        self.assertTrue(observed.is_set(), "pause was not requested while build child was alive")
        self.assertEqual(paused["status"], "PAUSED")
        preparation = json.loads((self.output / "preparation.json").read_text())
        self.assertEqual(set(preparation["snapshots"]), {"Debug-timing"})
        run._PAUSE_SIGNAL = False
        with mock.patch.dict(os.environ, self.env):
            with mock.patch("run.run_isolated", wraps=run.run_isolated) as resumed_children:
                prepared = run._main_legacy(
                    args + ["--resume"], **providers, lifecycle_mode="prepare",
                    lifecycle=run.Lifecycle(self.output, None),
                )
        self.assertEqual(prepared["status"], "PREPARED")
        resumed = [call.args[0] for call in resumed_children.call_args_list]
        committed = "Debug-timing"
        remaining = ("Debug-alloc", "Release-timing", "Release-alloc")
        configure_commands = [
            command for command in resumed
            if "--preset" in command and any(label in " ".join(command) for label in remaining)
        ]
        build_commands = [
            command for command in resumed
            if "--build" in command and any(label in " ".join(command) for label in remaining)
        ]
        self.assertFalse(any(
            ("--preset" in command or "--build" in command)
            and committed in " ".join(command)
            for command in resumed
        ))
        for label in remaining:
            self.assertEqual(sum(label in " ".join(command) for command in configure_commands), 1)
            self.assertEqual(sum(label in " ".join(command) for command in build_commands), 1)
        self.assertEqual(len(configure_commands), 3)
        self.assertEqual(len(build_commands), 3)


    def test_stale_pause_request_is_acknowledged_only_after_durable_state(self):
        import run
        run._PAUSE_SIGNAL = False
        host = json.loads(self.env["GE_FIXTURE_HOST"])
        git = json.loads(self.env["GE_FIXTURE_GIT"])
        providers = {
            "root_override": self.root,
            "host_provider": lambda: host,
            "git_provider": lambda ignored: git,
            "observations_provider": lambda: {"meminfo": "MemFree: 1"},
        }
        args = [str(self.output), "--smoke", "--repetitions", "1", "--min-time", "0.001s"]
        with mock.patch.dict(os.environ, self.env):
            prepared = run._main_legacy(
                args, root_override=self.root, host_provider=lambda: host,
                git_provider=lambda ignored: git,
                observations_provider=lambda: {"meminfo": "MemFree: 1"},
                lifecycle_mode="prepare", lifecycle=run.Lifecycle(self.output, None),
            )
            self.assertEqual(prepared["status"], "PREPARED")
            run.pause_session(self.output)
            paused = run._main_legacy(
                args + ["--resume"], **providers, lifecycle_mode="run",
                lifecycle=run.Lifecycle(self.output, None),
            )
            self.assertEqual(paused["status"], "PAUSED")
            state = json.loads((self.output / run.LIFECYCLE_STATE).read_text())
            self.assertEqual(state["status"], "PAUSED")
            self.assertFalse((self.output / run.PAUSE_REQUEST).exists())
            run._PAUSE_SIGNAL = False
            completed = run._main_legacy(
                args + ["--resume"], **providers, lifecycle_mode="run",
                lifecycle=run.Lifecycle(self.output, None),
            )
            self.assertTrue(completed["complete"])
            self.assertEqual(completed["actual_count"], 38)


if __name__ == "__main__":
    unittest.main()
