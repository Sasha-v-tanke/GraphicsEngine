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

class DarwinSessionProtocolTests(unittest.TestCase):
    @staticmethod
    def snapshot(output):
        return {
            str(path.relative_to(output)):
                None if path.is_dir() else path.read_bytes()
            for path in output.rglob("*")
        }

    def test_linux_discriminator_unchanged(self):
        import run
        with mock.patch("run.platform_name", return_value="linux"):
            self.assertEqual(run.session_provenance_protocol(), "disabled")

    def test_old_sessions_rejected_without_mutation(self):
        import json
        import tempfile
        from pathlib import Path
        import run

        for status in ("PREPARED", "PAUSED", "PARTIAL"):
            for pending in (False, True):
                for mode in ("prepare", "run", "verify", "pause", "legacy"):
                    with self.subTest(status=status, pending=pending, mode=mode):
                        with tempfile.TemporaryDirectory() as directory:
                            output = Path(directory)
                            (output / run.IDENTITY).write_text(json.dumps({
                                "protocol_version": run.VERSION,
                                "observer_protocol": "darwin-actual-child-v1",
                                "builds": {},
                            }))
                            (output / run.LIFECYCLE_STATE).write_text(
                                json.dumps({"status": status})
                            )
                            if pending:
                                (output / run.JOURNAL).write_text(
                                    '{"status":"RUNNING"}'
                                )
                                staging = output / run.STAGING
                                staging.mkdir()
                                (staging / "old.benchmark.provenance").write_bytes(
                                    b"old observer evidence"
                                )
                            before = self.snapshot(output)
                            args = (
                                [str(output), "--resume"] if mode == "legacy"
                                else [mode, "--session", str(output)]
                            )
                            with mock.patch("run.platform_name", return_value="darwin"):
                                with self.assertRaisesRegex(
                                        run.RunnerError, "incompatible Darwin"):
                                    run.main(args)
                            self.assertEqual(before, self.snapshot(output))

    def test_old_session_rejected_by_direct_lock_and_pause(self):
        import tempfile
        from pathlib import Path
        import run

        with tempfile.TemporaryDirectory() as directory:
            output = Path(directory)
            (output / run.IDENTITY).write_bytes(b"{}")
            before = self.snapshot(output)
            with mock.patch("run.platform_name", return_value="darwin"):
                for lock_type in (run.OutputLock, run.ReadOnlyOutputLock):
                    with self.assertRaisesRegex(run.RunnerError, "incompatible Darwin"):
                        lock_type(output, "0" * 64).acquire()
                    self.assertEqual(before, self.snapshot(output))
                with self.assertRaisesRegex(run.RunnerError, "incompatible Darwin"):
                    run.pause_session(output)
                self.assertEqual(before, self.snapshot(output))

    def test_new_identity_allows_concurrent_pause_request(self):
        import json
        import tempfile
        from pathlib import Path
        import run

        with tempfile.TemporaryDirectory() as directory:
            output = Path(directory)
            (output / run.IDENTITY).write_text(json.dumps({
                "protocol_version": run.VERSION,
                "observer_protocol": run.DARWIN_SESSION_PROTOCOL,
            }))
            with mock.patch("run.platform_name", return_value="darwin"):
                run.require_compatible_darwin_session(output)
                self.assertEqual(run.pause_session(output),
                                 "pause request durably recorded")
                self.assertEqual(run.pause_session(output),
                                 "pause already requested")
            self.assertTrue((output / run.PAUSE_REQUEST).is_file())
            self.assertFalse((output / run.LOCK).exists())
            self.assertFalse((output / (run.LOCK + ".guard")).exists())

    def test_uninitialized_startup_and_old_artifacts(self):
        import json
        import tempfile
        from pathlib import Path
        import run

        with tempfile.TemporaryDirectory() as directory:
            output = Path(directory)
            with mock.patch("run.platform_name", return_value="darwin"):
                run.require_compatible_darwin_session(output)
                state = output / run.LIFECYCLE_STATE
                state.write_text(json.dumps({
                    "status": "PAUSED",
                    "observer_protocol": run.DARWIN_SESSION_PROTOCOL,
                }))
                run.require_compatible_darwin_session(output)
                state.write_text('{"status":"PAUSED"}')
                before = self.snapshot(output)
                with self.assertRaisesRegex(run.RunnerError, "incompatible Darwin"):
                    run.require_compatible_darwin_session(output)
                self.assertEqual(before, self.snapshot(output))
                state.unlink()
                (output / run.JOURNAL).write_bytes(b"{}")
                before = self.snapshot(output)
                with self.assertRaisesRegex(run.RunnerError, "incompatible artifacts"):
                    run.require_compatible_darwin_session(output)
                self.assertEqual(before, self.snapshot(output))


class DarwinPinnedEnvironmentTests(unittest.TestCase):
    def setUp(self):
        self.addCleanup(mock.patch.stopall)
        mock.patch("run._DARWIN_CHILD_ENV", None).start()
        mock.patch("run.platform_name", return_value="darwin").start()
        mock.patch.dict(os.environ, {"PATH": "/usr/bin:/bin"}, clear=True).start()

    def test_environment_pin_returns_independent_copy(self):
        from run import darwin_child_environment
        first = darwin_child_environment()
        first["PATH"] = "/changed"
        self.assertEqual(darwin_child_environment(), {"PATH": "/usr/bin:/bin"})

    def test_environment_change_after_pin_is_rejected(self):
        from run import darwin_child_environment
        darwin_child_environment()
        os.environ["PATH"] = "/changed"
        with self.assertRaisesRegex(RunnerError, "environment changed"):
            darwin_child_environment()

    def test_override_is_rejected_before_spawn(self):
        from run import run_isolated
        os.environ["DYLD_INSERT_LIBRARIES"] = "/tmp/example.dylib"
        with mock.patch("run.subprocess.run") as spawn:
            with self.assertRaisesRegex(RunnerError, "DYLD overrides"):
                run_isolated(["sw_vers"])
            spawn.assert_not_called()

    def test_commands_use_pinned_environment(self):
        from run import run_isolated
        completed = subprocess.CompletedProcess(["sw_vers"], 0, "27.2.1", "")
        with mock.patch("run.subprocess.run", return_value=completed) as spawn:
            run_isolated(["sw_vers"], capture_output=True)
            self.assertEqual(spawn.call_args.kwargs["env"], dict(os.environ))
            run_isolated(["otool"], capture_output=True)
            self.assertEqual(spawn.call_args.kwargs["env"], dict(os.environ))

    def test_explicit_environment_mismatch_is_rejected(self):
        from run import run_isolated
        with mock.patch("run.subprocess.run") as spawn:
            with self.assertRaisesRegex(RunnerError, "differs from pinned"):
                run_isolated(["sw_vers"], env={"PATH": "/different"})
            spawn.assert_not_called()

    def test_linux_default_spawn_does_not_override_environment(self):
        from run import run_isolated
        completed = subprocess.CompletedProcess(["example"], 0)
        with mock.patch("run.platform_name", return_value="linux"):
            with mock.patch("run.subprocess.run", return_value=completed) as spawn:
                run_isolated(["example"])
                self.assertNotIn("env", spawn.call_args.kwargs)

    def test_host_identity_preserves_stable_fields(self):
        from run import host_state
        def capture(build, policy):
            outputs = [
                "MacFixture\n8\n8\n17179869184\n",
                "27.2.1\n",
                build + "\n",
                policy + "\n",
            ]
            with mock.patch("run.command", side_effect=outputs):
                with mock.patch("run.host_id", return_value="fixture-host-id"):
                    return host_state()

        first = capture("27C101", "AC Power: lowpowermode 0")
        self.assertEqual(first["host_id"], "fixture-host-id")
        self.assertEqual(first["cpu"]["physical_cpu_count"], 8)
        self.assertEqual(first["cpu"]["logical_cpu_count"], 8)
        self.assertEqual(first["ram"], {"bytes": 17179869184})
        self.assertIsNone(first["cpu_affinity"])
        self.assertEqual(first["os_identity"], {
            "product_version": "27.2.1", "build_version": "27C101",
        })
        for field in ("host", "os", "kernel", "architecture", "python"):
            self.assertTrue(first[field])
        self.assertEqual(canonical(first), canonical(
            capture("27C101", "AC Power: lowpowermode 0")))
        self.assertNotEqual(canonical(first), canonical(
            capture("27C102", "AC Power: lowpowermode 0")))
        self.assertNotEqual(canonical(first), canonical(
            capture("27C101", "AC Power: lowpowermode 1")))


class DeclaredDarwinDependencyTests(unittest.TestCase):
    def test_os_build_identity(self):
        from run import darwin_os_identity
        with mock.patch("run.command", side_effect=["27.2.1\n", "27C101\n"]):
            self.assertEqual(darwin_os_identity(), {
                "product_version": "27.2.1", "build_version": "27C101",
            })

    def test_unknown_os_build_is_rejected(self):
        from run import darwin_os_identity
        with mock.patch("run.command", side_effect=["27.2.1", "unknown"]):
            with self.assertRaises(RunnerError):
                darwin_os_identity()

    def test_loader_overrides_are_rejected(self):
        from run import checked_darwin_environment
        for key in ("DYLD_LIBRARY_PATH", "DYLD_INSERT_LIBRARIES",
                    "DYLD_FRAMEWORK_PATH", "DYLD_FALLBACK_LIBRARY_PATH"):
            with self.subTest(key=key):
                with self.assertRaises(RunnerError):
                    checked_darwin_environment({key: "/tmp/example"})

    def test_checked_environment_is_copied(self):
        from run import checked_darwin_environment
        source = {"PATH": "/usr/bin:/bin"}
        result = checked_darwin_environment(source)
        self.assertEqual(source, result)
        self.assertIsNot(source, result)

    def test_unknown_architecture_is_rejected(self):
        from run import declared_darwin_dependencies
        with self.assertRaises(RunnerError):
            declared_darwin_dependencies("unused", architecture="unknown",
                                         environment={})


class DarwinDeclaredClosureTests(unittest.TestCase):
    def setUp(self):
        import run
        self.run = run
        temporary = tempfile.TemporaryDirectory()
        self.addCleanup(temporary.cleanup)
        self.root = Path(temporary.name).resolve()
        self.exe = self.make_file("benchmark")
        self.lib = self.make_file("libfixture.dylib")
        self.inventories = {}
        self.receipt = {"version": "1.0", "receipt_sha256": "a" * 64}
        self.os_identity = {
            "product_version": "27.2.1", "build_version": "27C101",
        }
        self.environment = {"PATH": "/usr/bin:/bin"}
        self.commands = []
        patches = (
            mock.patch("run.platform_name", return_value="darwin"),
            mock.patch("run._DARWIN_CHILD_ENV", None),
            mock.patch.dict(os.environ, self.environment, clear=True),
            mock.patch("run.darwin_os_identity", side_effect=lambda: dict(self.os_identity)),
            mock.patch("run.package_provenance", side_effect=lambda path: dict(self.receipt)),
            mock.patch("run.run_isolated", side_effect=self.fake_command),
        )
        for patch in patches:
            patch.start()
            self.addCleanup(patch.stop)

    def make_file(self, name):
        path = self.root / name
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_bytes(name.encode("utf-8"))
        return path

    def fake_command(self, args, **kwargs):
        self.assertEqual(kwargs.get("env"), self.environment)
        self.commands.append(tuple(args))
        if args[0] == "lipo":
            self.assertEqual(args[1:3], ["-verify_arch", "arm64"])
            return subprocess.CompletedProcess(args, 0, "", "")
        self.assertEqual(args[:4], ["otool", "-arch", "arm64", "-l"])
        return subprocess.CompletedProcess(
            args, 0, self.inventories[args[-1]], "",
        )

    def inventory(self, path, *commands):
        blocks = []
        for index, (kind, value) in enumerate(commands):
            field = "path" if kind == "LC_RPATH" else "name"
            blocks.append(
                f"Load command {index}\n"
                f"          cmd {kind}\n"
                "      cmdsize 48\n"
                f"         {field} {value} (offset 24)\n"
            )
        if not blocks:
            blocks.append(
                "Load command 0\n"
                "      cmd LC_UUID\n"
                "  cmdsize 24\n"
                "     uuid 00000000-0000-0000-0000-000000000001\n"
            )
        self.inventories[str(path)] = str(path) + ":\n" + "".join(blocks)

    def resolve(self):
        return self.run.declared_darwin_dependencies(
            self.exe, architecture="arm64",
        )

    def test_absolute_dependency_and_cycle(self):
        self.inventory(self.exe, ("LC_LOAD_DYLIB", str(self.lib)))
        self.inventory(self.lib, ("LC_LOAD_DYLIB", str(self.exe)))
        result = self.resolve()
        self.assertEqual(len(result["images"]), 2)
        self.assertEqual(len(result["edges"]), 2)
        self.assertEqual(canonical(result), canonical(self.resolve()))
        self.assertIn(("lipo", "-verify_arch", "arm64", str(self.lib)), self.commands)

    def test_executable_and_loader_relative_dependencies(self):
        nested = self.make_file("nested/libnested.dylib")
        self.inventory(self.exe, ("LC_LOAD_DYLIB", "@executable_path/nested/libnested.dylib"))
        self.inventory(nested, ("LC_LOAD_DYLIB", "@loader_path/../libfixture.dylib"))
        self.inventory(self.lib)
        result = self.resolve()
        self.assertEqual(len(result["images"]), 3)
        self.assertEqual(len(result["edges"]), 2)

    def test_inherited_rpath_context(self):
        loader = self.make_file("Frameworks/libloader.dylib")
        target = self.make_file("Frameworks/libtarget.dylib")
        self.inventory(
            self.exe, ("LC_RPATH", "@executable_path/Frameworks"),
            ("LC_LOAD_DYLIB", "@rpath/libloader.dylib"),
        )
        self.inventory(loader, ("LC_LOAD_DYLIB", "@rpath/libtarget.dylib"))
        self.inventory(target)
        result = self.resolve()
        self.assertEqual(len(result["images"]), 3)
        edge = next(item for item in result["edges"] if item["loader"] == str(loader))
        self.assertEqual(edge["identity"], str(target))
        self.assertEqual(edge["runpaths"], [str(target.parent)])

    def test_missing_external_dependency(self):
        self.inventory(self.exe, ("LC_LOAD_WEAK_DYLIB", str(self.root / "missing.dylib")))
        with self.assertRaisesRegex(RunnerError, "missing or ambiguous"):
            self.resolve()

    def test_ambiguous_rpath_dependency(self):
        first = self.make_file("first/libduplicate.dylib")
        second = self.make_file("second/libduplicate.dylib")
        self.inventory(
            self.exe, ("LC_RPATH", str(first.parent)),
            ("LC_RPATH", str(second.parent)),
            ("LC_LOAD_DYLIB", "@rpath/libduplicate.dylib"),
        )
        with self.assertRaisesRegex(RunnerError, "missing or ambiguous"):
            self.resolve()

    def test_declared_system_install_name(self):
        name = "/usr/lib/libSystem.B.dylib"
        self.inventory(self.exe, ("LC_LOAD_DYLIB", name))
        result = self.resolve()
        self.assertEqual(len(result["images"]), 1)
        self.assertEqual(result["edges"][0]["kind"], "system")
        self.assertEqual(result["edges"][0]["identity"], name)

    def test_derived_system_namespace_is_rejected(self):
        self.inventory(
            self.exe, ("LC_RPATH", "/usr/lib"),
            ("LC_LOAD_DYLIB", "@rpath/libSystem.B.dylib"),
        )
        with self.assertRaisesRegex(RunnerError, "aliases system namespace"):
            self.resolve()

    def test_malformed_or_unsupported_commands(self):
        for kind, value in (
                ("LC_LOAD_DYLIB", "@unknown/lib.dylib"),
                ("LC_LOAD_DYLIB", "@rpath//lib.dylib"),
                ("LC_LAZY_LOAD_DYLIB", str(self.lib)),
                ("LC_DYLD_ENVIRONMENT", "DYLD_LIBRARY_PATH=/tmp")):
            with self.subTest(kind=kind, value=value):
                self.inventory(self.exe, (kind, value))
                with self.assertRaises(RunnerError):
                    self.resolve()
        self.inventories[str(self.exe)] = "Load command 0\ncmd LC_LOAD_DYLIB\n"
        with self.assertRaisesRegex(RunnerError, "malformed"):
            self.resolve()

    def test_architecture_validation_failure(self):
        self.inventory(self.exe)
        with mock.patch("run.run_isolated", side_effect=subprocess.CalledProcessError(
                1, ["lipo", "-verify_arch", "arm64"])):
            with self.assertRaisesRegex(RunnerError, "inspection failed"):
                self.resolve()

    def test_fingerprint_changes_with_hash_receipt_and_os(self):
        self.inventory(self.exe, ("LC_LOAD_DYLIB", str(self.lib)))
        self.inventory(self.lib)
        first = canonical(self.resolve())
        self.lib.write_bytes(b"changed library")
        second = canonical(self.resolve())
        self.assertNotEqual(first, second)
        self.receipt["version"] = "2.0"
        third = canonical(self.resolve())
        self.assertNotEqual(second, third)
        self.os_identity["build_version"] = "27C102"
        self.assertNotEqual(third, canonical(self.resolve()))

    def test_override_rejected_before_inspection(self):
        os.environ["DYLD_LIBRARY_PATH"] = "/tmp"
        with self.assertRaisesRegex(RunnerError, "DYLD overrides"):
            self.resolve()
        self.assertEqual(self.commands, [])



class DarwinEffectiveEnvironmentTests(unittest.TestCase):
    def setUp(self):
        self.environment = {
            "PATH": "/usr/bin:/bin",
            "HOME": "/Users/fixture",
            "LANG": "en_US.UTF-8",
            "TMPDIR": "/tmp/fixture",
            "CC": "/usr/bin/clang",
            "SSH_CONNECTION": "first-session",
            "SHLVL": "1",
            "GITHUB_TOKEN": "synthetic-secret",
        }

    def test_volatile_environment_is_not_inherited_or_hashed(self):
        from run import checked_darwin_environment
        first = checked_darwin_environment(self.environment)
        changed = dict(self.environment)
        changed.update({
            "SSH_CONNECTION": "second-session",
            "SHLVL": "9",
            "GITHUB_TOKEN": "different-synthetic-secret",
            "SSH_AUTH_SOCK": "/tmp/new-agent",
        })
        second = checked_darwin_environment(changed)
        self.assertEqual(first, second)
        self.assertEqual(first, {
            "PATH": "/usr/bin:/bin",
            "HOME": "/Users/fixture",
            "LANG": "en_US.UTF-8",
            "TMPDIR": "/tmp/fixture",
            "CC": "/usr/bin/clang",
        })

    def test_identity_digest_matches_effective_environment_across_processes(self):
        from run import canonical, darwin_environment_identity
        from run import checked_darwin_environment
        expected = hashlib.sha256(
            canonical(checked_darwin_environment(self.environment))
        ).hexdigest()
        with mock.patch("run.platform_name", return_value="darwin"):
            with mock.patch("run._DARWIN_CHILD_ENV", None), \
                 mock.patch.dict(os.environ, self.environment, clear=True):
                first = darwin_environment_identity()
            changed = dict(self.environment, SSH_CONNECTION="new", SHLVL="8")
            with mock.patch("run._DARWIN_CHILD_ENV", None), \
                 mock.patch.dict(os.environ, changed, clear=True):
                second = darwin_environment_identity()
        self.assertEqual(first, {"darwin_child_environment_sha256": expected})
        self.assertEqual(first, second)

    def test_relevant_environment_change_invalidates_identity(self):
        from run import darwin_environment_identity
        with mock.patch("run.platform_name", return_value="darwin"):
            with mock.patch("run._DARWIN_CHILD_ENV", None), \
                 mock.patch.dict(os.environ, self.environment, clear=True):
                saved = darwin_environment_identity()
                os.environ["CC"] = "/other/clang"
                with self.assertRaisesRegex(RunnerError, "environment changed"):
                    darwin_environment_identity()
            changed = dict(self.environment, CC="/other/clang")
            with mock.patch("run._DARWIN_CHILD_ENV", None), \
                 mock.patch.dict(os.environ, changed, clear=True):
                restarted = darwin_environment_identity()
        self.assertNotEqual(saved, restarted)

    def test_excluded_dyld_override_still_rejected(self):
        from run import checked_darwin_environment
        changed = dict(self.environment, DYLD_UNKNOWN_OVERRIDE="value")
        with self.assertRaisesRegex(RunnerError, "unsupported DYLD overrides"):
            checked_darwin_environment(changed)

    def test_actual_subprocess_receives_exact_effective_environment(self):
        from run import run_isolated, darwin_child_environment
        with mock.patch("run.platform_name", return_value="darwin"), \
             mock.patch("run._DARWIN_CHILD_ENV", None), \
             mock.patch.dict(os.environ, self.environment, clear=True), \
             mock.patch("run.subprocess.run") as child:
            child.return_value.returncode = 0
            run_isolated(["synthetic-command"])
            self.assertEqual(
                child.call_args.kwargs["env"], darwin_child_environment(),
            )
            self.assertNotIn("GITHUB_TOKEN", child.call_args.kwargs["env"])
            self.assertNotIn("SSH_CONNECTION", child.call_args.kwargs["env"])

    def test_linux_identity_has_no_additional_environment_fields(self):
        from run import darwin_environment_identity
        with mock.patch("run.platform_name", return_value="linux"), \
             mock.patch("run.darwin_child_environment") as child_environment:
            self.assertEqual(darwin_environment_identity(), {})
            child_environment.assert_not_called()


class DarwinLiveBuildVerificationTests(unittest.TestCase):
    def setUp(self):
        import run

        self.runner = run
        temporary = tempfile.TemporaryDirectory()
        self.addCleanup(temporary.cleanup)
        self.root = Path(temporary.name)
        self.output = self.root / "session"
        self.label = "Debug-timing"
        self.directory = self.output / self.label
        self.build = self.directory / "build"
        self.build.mkdir(parents=True)
        self.binary = self.build / "GraphicsEngineBenchmarks"
        self.binary.write_bytes(b"fixture executable")
        self.binary.chmod(0o755)
        self.cache = self.build / "CMakeCache.txt"
        self.cache.write_text("fixture cache\n")
        self.compile_db = self.build / "compile_commands.json"
        self.compile_db.write_text("[]\n")
        self.build_log = self.directory / "build.log"
        self.build_log.write_text("fixture build\n")
        self.runtime_log = self.directory / "runtime-inspection.txt"
        self.runtime_log.write_text("fixture runtime inspection\n")

        for source in (self.cache, self.compile_db):
            (self.directory / source.name).write_bytes(source.read_bytes())

        self.host = {"host": "fixture", "os_build": "27A100"}
        self.git = {"commit": "a" * 40, "tree": "b" * 40}
        self.environment = {"PATH": "/usr/bin:/bin"}
        self.environment_hash = hashlib.sha256(
            run.canonical(self.environment)
        ).hexdigest()
        self.compiler = {"path": "/fixture/clang", "version": "fixture"}
        self.dependencies = {
            "declared_darwin_closure": {
                "images": [{"path": "/fixture/lib.dylib", "sha256": "d" * 64}],
            },
        }

        self.base = {
            "protocol_version": run.VERSION,
            "observer_protocol": run.DARWIN_SESSION_PROTOCOL,
            "machine": dict(self.host),
            "git": dict(self.git),
            "cmake_version": "cmake version fixture\n",
            "python_version": sys.version,
            "environment": {key: os.environ.get(key) for key in run.ENV_KEYS},
            "darwin_child_environment_sha256": self.environment_hash,
            "runner_path": str(Path(run.__file__).resolve()),
            "runner_sha256": run.digest(run.__file__),
        }
        self.identity_digest = hashlib.sha256(canonical(self.base)).hexdigest()
        self.provenance = {
            "configure": [
                "cmake", "--preset", "benchmark", "-B", str(self.build),
                "-DCMAKE_BUILD_TYPE=Debug",
            ],
            "build": [
                "cmake", "--build", str(self.build), "--target",
                "GraphicsEngineBenchmarks", "--verbose",
            ],
            "listing": [
                str(self.binary), "--benchmark_list_tests=true",
                "--benchmark_filter=^BM_EcsWorkload",
            ],
            "cmake_cache_sha256": run.digest(self.cache),
            "compile_commands_sha256": run.digest(self.compile_db),
            "compiler": dict(self.compiler),
            "binary": {
                "path": str(self.binary.resolve()),
                "sha256": run.digest(self.binary),
            },
            "build_log_sha256": run.digest(self.build_log),
            "dependencies": json.loads(json.dumps(self.dependencies)),
        }
        self.identity_path = self.output / run.IDENTITY
        self.identity_path.write_bytes(canonical({
            **self.base, "builds": {self.label: self.provenance},
        }))

        for target, value in (
            ("platform_name", lambda: "darwin"),
            ("host_state", lambda: dict(self.host)),
            ("git_state", lambda root: dict(self.git)),
            ("command", lambda args: "cmake version fixture\n"),
            ("darwin_child_environment", lambda: dict(self.environment)),
            ("compiler_state", lambda cache: dict(self.compiler)),
            ("dependency_state", self.dependency_state),
        ):
            patcher = mock.patch.object(run, target, side_effect=value)
            patcher.start()
            self.addCleanup(patcher.stop)

    def dependency_state(self, build, binary):
        self.assertEqual(build, self.build)
        self.assertEqual(binary, self.binary)
        return {
            **json.loads(json.dumps(self.dependencies)),
            "runtime_inspection": "fixture runtime inspection\n",
        }

    def snapshot(self):
        return {
            str(path.relative_to(self.output)): path.read_bytes()
            for path in self.output.rglob("*")
            if path.is_file()
        }

    def verify(self, **providers):
        self.runner.verify_live_darwin_build(
            self.root, self.output, self.label, self.base,
            self.identity_digest, self.provenance, **providers,
        )

    def assert_rejected_unchanged(self, message):
        before = self.snapshot()
        with self.assertRaisesRegex(RunnerError, message):
            self.verify()
        self.assertEqual(self.snapshot(), before)

    def test_live_verification_is_read_only(self):
        before = self.snapshot()
        self.verify()
        self.verify()
        self.assertEqual(self.snapshot(), before)
        self.runner.host_state.assert_called()
        self.runner.git_state.assert_called_with(self.root)

    def test_explicit_fixture_providers(self):
        before = self.snapshot()
        self.verify(
            host_provider=lambda: dict(self.host),
            git_provider=lambda root: dict(self.git),
        )
        self.assertEqual(self.snapshot(), before)
        self.runner.host_state.assert_not_called()
        self.runner.git_state.assert_not_called()

    def test_changed_host_rejected(self):
        self.host["os_build"] = "27A101"
        self.assert_rejected_unchanged("identity changed: machine")

    def test_changed_git_rejected(self):
        self.git["tree"] = "e" * 40
        self.assert_rejected_unchanged("identity changed: git")

    def test_changed_environment_rejected(self):
        self.environment["PATH"] = "/changed/bin"
        self.assert_rejected_unchanged(
            "identity changed: darwin_child_environment_sha256"
        )

    def test_changed_runner_rejected(self):
        original_digest = self.runner.digest

        def changed_digest(path):
            if Path(path).resolve() == Path(self.runner.__file__).resolve():
                return "e" * 64
            return original_digest(path)

        with mock.patch.object(self.runner, "digest", side_effect=changed_digest):
            self.assert_rejected_unchanged("identity changed: runner_sha256")

    def test_changed_binary_rejected(self):
        self.binary.write_bytes(b"changed executable")
        self.assert_rejected_unchanged("build evidence changed: binary")

    def test_changed_cache_rejected(self):
        self.cache.write_text("changed cache\n")
        self.assert_rejected_unchanged("build evidence changed: cmake_cache_sha256")

    def test_changed_compile_database_rejected(self):
        self.compile_db.write_text("[{}]\n")
        self.assert_rejected_unchanged(
            "build evidence changed: compile_commands_sha256"
        )

    def test_changed_build_log_rejected(self):
        self.build_log.write_text("changed build\n")
        self.assert_rejected_unchanged("build evidence changed: build_log_sha256")

    def test_changed_runtime_inspection_rejected(self):
        self.runtime_log.write_text("changed runtime inspection\n")
        self.assert_rejected_unchanged("runtime inspection evidence changed")

    def test_changed_dependency_rejected(self):
        self.dependencies["declared_darwin_closure"]["images"][0]["sha256"] = "e" * 64
        self.assert_rejected_unchanged("dependency provenance changed")

    def test_changed_identity_rejected(self):
        saved = json.loads(self.identity_path.read_text())
        saved["machine"]["os_build"] = "27A101"
        self.identity_path.write_bytes(canonical(saved))
        self.assert_rejected_unchanged("pinned identity or build provenance changed")

    def test_environment_change_during_verification_rejected(self):
        self.runner.darwin_child_environment.side_effect = [
            dict(self.environment), {"PATH": "/changed/bin"},
        ]
        self.assert_rejected_unchanged(
            "environment changed during live verification"
        )


class DarwinPreparedRecoveryTests(unittest.TestCase):
    def setUp(self):
        from run import canonical, VERSION, DARWIN_SESSION_PROTOCOL
        from run import IDENTITY, write_manifest
        temporary = tempfile.TemporaryDirectory()
        self.addCleanup(temporary.cleanup)
        self.output = Path(temporary.name).resolve()
        (self.output / ".staging").mkdir()
        (self.output / "raw").mkdir()
        (self.output / ".runner.lock.guard").touch()
        self.binary = self.output / "GraphicsEngineBenchmarks"
        self.binary.write_bytes(b"synthetic executable")
        self.environment = {"PATH": "/usr/bin:/bin"}
        self.environment_sha256 = hashlib.sha256(
            canonical(self.environment)
        ).hexdigest()
        self.base = {
            "protocol_version": VERSION,
            "observer_protocol": DARWIN_SESSION_PROTOCOL,
            "darwin_child_environment_sha256": self.environment_sha256,
            "min_time": "0.1s",
        }
        self.identity_digest = hashlib.sha256(canonical(self.base)).hexdigest()
        self.build = {
            "binary": {
                "path": str(self.binary),
                "sha256": hashlib.sha256(self.binary.read_bytes()).hexdigest(),
            },
        }
        self.identity = {
            **self.base,
            "builds": {"Debug-timing": self.build},
        }
        (self.output / IDENTITY).write_bytes(canonical(self.identity))
        self.record_id = "Debug-timing/000-00.json"
        self.expected = {self.record_id}
        self.cases = [CASE]
        self.txid = "a" * 32
        self.stage = self.output / ".staging" / (self.txid + ".benchmark")
        self.raw = self.output / "raw" / self.record_id
        from run import darwin_measurement_argv
        self.args = darwin_measurement_argv(
            self.binary, self.stage, self.record_id, CASE, 0,
            self.base["min_time"],
        )
        write_manifest(self.output, self.identity_digest, {}, self.expected)
        for target, value in (
                ("run.platform_name", "darwin"),
                ("run.darwin_child_environment", self.environment),
                ("run._process_is_alive", False)):
            patcher = mock.patch(target, return_value=value)
            patcher.start()
            self.addCleanup(patcher.stop)

    def snapshot(self):
        return {
            path.relative_to(self.output).as_posix():
                path.read_bytes() if path.is_file() else None
            for path in self.output.rglob("*")
        }

    def prepare(self):
        from run import begin_darwin_transaction, record_darwin_child_pid
        from run import prepare_darwin_transaction
        transaction = begin_darwin_transaction(
            self.output, self.identity_digest, self.expected, {},
            self.record_id, CASE, 0, self.build, self.args,
            self.environment, transaction_id=self.txid,
        )
        self.stage.write_text(json.dumps(result_document(instrumented=False)))
        record_darwin_child_pid(self.output, transaction, 12345)
        prepare_darwin_transaction(
            self.output, transaction, 12345, 0, self.cases, lambda: None,
        )
        return transaction

    def recover(self, **kwargs):
        from run import recover
        return recover(
            self.output, self.identity_digest, self.expected,
            cases=self.cases, require_provenance=True, **kwargs,
        )

    def replace_journal(self, journal):
        from run import JOURNAL, canonical
        (self.output / JOURNAL).write_bytes(canonical(journal))

    def assert_rejected_unchanged(self, pattern, **kwargs):
        before = self.snapshot()
        with self.assertRaisesRegex(RunnerError, pattern):
            self.recover(**kwargs)
        self.assertEqual(self.snapshot(), before)

    def commit_fresh(self, transaction, records=None, lock=None):
        from run import commit_fresh_darwin_transaction
        from run import OutputLock
        if records is None:
            records = {}
        if lock is None:
            lock = OutputLock(self.output, self.identity_digest)
        with lock:
            lock._darwin_recovery_validated = True
            return commit_fresh_darwin_transaction(
                self.output, self.identity_digest, self.expected,
                self.cases, transaction, records, lock,
            )

    def test_locked_fresh_prepared_transaction_commits(self):
        from run import JOURNAL
        transaction = self.prepare()
        original_records = {}
        committed = self.commit_fresh(transaction, original_records)
        self.assertEqual(original_records, {})
        self.assertIn(self.record_id, committed)
        self.assertTrue(self.raw.is_file())
        self.assertFalse(self.stage.exists())
        self.assertFalse((self.output / JOURNAL).exists())
        self.assertEqual(committed[self.record_id]["transaction_id"], self.txid)

    def test_fresh_commit_without_owned_lock_is_rejected_unchanged(self):
        from run import commit_fresh_darwin_transaction, OutputLock
        transaction = self.prepare()
        before = self.snapshot()
        lock = OutputLock(self.output, self.identity_digest)
        with self.assertRaisesRegex(RunnerError, "owned lock after full recovery"):
            commit_fresh_darwin_transaction(
                self.output, self.identity_digest, self.expected,
                self.cases, transaction, {}, lock,
            )
        self.assertEqual(self.snapshot(), before)

    def test_fresh_commit_rejects_manifest_records_mismatch(self):
        transaction = self.prepare()
        before = self.snapshot()
        with self.assertRaisesRegex(RunnerError, "caller records"):
            self.commit_fresh(transaction, {"unexpected": {}})
        self.assertEqual(self.snapshot(), before)

    def test_fresh_commit_rejects_in_memory_journal_mismatch(self):
        transaction = self.prepare()
        before = self.snapshot()
        altered = dict(transaction)
        altered["state"] = "RUNNING"
        with self.assertRaisesRegex(RunnerError, "in-memory transaction"):
            self.commit_fresh(altered)
        self.assertEqual(self.snapshot(), before)

    def test_fresh_commit_rejects_corrupt_staging_payload(self):
        transaction = self.prepare()
        self.stage.write_text("{}")
        before = self.snapshot()
        with self.assertRaisesRegex(RunnerError, "hash mismatch|changed during validation|invalid"):
            self.commit_fresh(transaction)
        self.assertEqual(self.snapshot(), before)

    def test_fresh_commit_rejects_extra_staging_artifact(self):
        transaction = self.prepare()
        extra = self.output / ".staging" / "orphan.benchmark"
        extra.write_text("{}")
        before = self.snapshot()
        with self.assertRaisesRegex(RunnerError, "orphan staging"):
            self.commit_fresh(transaction)
        self.assertEqual(self.snapshot(), before)

    def test_fresh_commit_rejects_unowned_and_wrong_lock(self):
        from run import OutputLock, commit_fresh_darwin_transaction
        transaction = self.prepare()
        before = self.snapshot()
        lock = OutputLock(self.output, self.identity_digest)
        with self.assertRaisesRegex(RunnerError, "owned lock after full recovery"):
            commit_fresh_darwin_transaction(
                self.output, self.identity_digest, self.expected,
                self.cases, transaction, {}, lock,
            )
        self.assertEqual(self.snapshot(), before)

    def test_fresh_commit_rejects_wrong_lock_token(self):
        from run import OutputLock, commit_fresh_darwin_transaction
        transaction = self.prepare()
        lock = OutputLock(self.output, self.identity_digest)
        with lock:
            lock._darwin_recovery_validated = True
            original_token = lock.token
            lock.token = "f" * 32
            before = self.snapshot()
            with self.assertRaisesRegex(RunnerError, "ownership changed"):
                commit_fresh_darwin_transaction(
                    self.output, self.identity_digest, self.expected,
                    self.cases, transaction, {}, lock,
                )
            lock.token = original_token
            self.assertEqual(self.snapshot(), before)

    def test_fresh_commit_rejects_duplicate_transaction_id(self):
        from run import canonical, write_manifest
        previous_id = "Debug-timing/000-01.json"
        self.expected.add(previous_id)
        previous_path = self.output / "raw" / previous_id
        previous_path.parent.mkdir(parents=True, exist_ok=True)
        previous_payload = canonical(result_document(instrumented=False))
        previous_path.write_bytes(previous_payload)
        previous = {
            previous_id: {
                "record_id": previous_id,
                "transaction_id": self.txid,
                "sha256": hashlib.sha256(previous_payload).hexdigest(),
                "path": "raw/" + previous_id,
            },
        }
        write_manifest(
            self.output, self.identity_digest, previous, self.expected,
        )
        transaction = self.prepare()
        before = self.snapshot()
        with self.assertRaisesRegex(RunnerError, "duplicate transaction ID"):
            self.commit_fresh(transaction, previous)
        self.assertEqual(self.snapshot(), before)

    def test_fresh_commit_does_not_rehash_previous_raw_payloads(self):
        from run import canonical, write_manifest, digest
        previous_id = "Debug-timing/000-01.json"
        self.expected.add(previous_id)
        previous_path = self.output / "raw" / previous_id
        previous_path.parent.mkdir(parents=True, exist_ok=True)
        previous_payload = canonical(result_document(instrumented=False))
        previous_path.write_bytes(previous_payload)
        previous = {
            previous_id: {
                "record_id": previous_id,
                "transaction_id": "b" * 32,
                "sha256": hashlib.sha256(previous_payload).hexdigest(),
                "path": "raw/" + previous_id,
            },
        }
        write_manifest(
            self.output, self.identity_digest, previous, self.expected,
        )
        transaction = self.prepare()
        with mock.patch("run.digest", wraps=digest) as digest_spy:
            committed = self.commit_fresh(transaction, previous)
        hashed_paths = {
            Path(call.args[0]) for call in digest_spy.call_args_list
        }
        self.assertNotIn(previous_path, hashed_paths)
        self.assertIn(self.record_id, committed)

    def test_output_lock_recovery_validation_flag_lifecycle(self):
        from run import OutputLock
        lock = OutputLock(self.output, self.identity_digest)
        lock.acquire()
        try:
            self.assertFalse(lock._darwin_recovery_validated)
            lock._darwin_recovery_validated = True
            lock.set_identity_digest(self.identity_digest)
            self.assertFalse(lock._darwin_recovery_validated)
            lock._darwin_recovery_validated = True
        finally:
            lock.release()
        self.assertFalse(lock._darwin_recovery_validated)

    def test_canonical_timing_argv(self):
        from run import darwin_measurement_argv
        argv = darwin_measurement_argv(
            self.binary, self.stage, self.record_id, CASE, 0, "0.1s",
        )
        self.assertEqual(argv, self.args)
        self.assertEqual(argv[0], str(self.binary.resolve()))
        self.assertEqual(argv[-1], "--benchmark_out=" + str(self.stage.resolve()))

    def test_canonical_allocation_probe_argv(self):
        from run import darwin_measurement_argv
        argv = darwin_measurement_argv(
            self.binary,
            self.output / ".staging" / ("b" * 32 + ".benchmark"),
            "Debug-alloc/allocation-probe.json",
            "BM_EcsAllocationProbe", 0, "0.1s",
        )
        self.assertEqual(argv[1], "--benchmark_filter=^BM_EcsAllocationProbe$")
        self.assertIn("--benchmark_min_time=0.01s", argv)
        self.assertIn("--benchmark_repetitions=1", argv)

    def test_invalid_canonical_argv_inputs_rejected(self):
        from run import darwin_measurement_argv
        invalid = (
            (self.binary, self.stage, self.record_id, CASE, -1, "0.1s"),
            (self.binary, self.stage, self.record_id, CASE, 0, "invalid"),
            (self.binary, self.stage, self.record_id, "", 0, "0.1s"),
        )
        for arguments in invalid:
            with self.subTest(arguments=arguments[3:]):
                with self.assertRaises(RunnerError):
                    darwin_measurement_argv(*arguments)

    def test_recovery_rejects_noncanonical_argv_hash(self):
        transaction = self.prepare()
        self.replace_journal(dict(transaction, argv_sha256="0" * 64))
        self.assert_rejected_unchanged("argv differs from canonical measurement")

    def test_recovery_rejects_duplicate_transaction_id(self):
        from run import digest, write_manifest
        second_id = "Debug-timing/000-01.json"
        self.expected.add(second_id)
        second_raw = self.output / "raw" / second_id
        second_raw.parent.mkdir(parents=True, exist_ok=True)
        second_raw.write_text(json.dumps(result_document(instrumented=False)))
        entry = {
            "record_id": second_id,
            "transaction_id": self.txid,
            "sha256": digest(second_raw),
            "path": "raw/" + second_id,
        }
        write_manifest(
            self.output, self.identity_digest, {second_id: entry}, self.expected,
        )
        self.prepare()
        self.assert_rejected_unchanged("duplicate transaction ID")

    def test_recovery_rejects_conflicting_manifest_entry(self):
        from run import digest, write_manifest
        transaction = self.prepare()
        self.raw.parent.mkdir(parents=True, exist_ok=True)
        self.stage.rename(self.raw)
        conflicting = {
            self.record_id: {
                "record_id": self.record_id,
                "transaction_id": "b" * 32,
                "sha256": digest(self.raw),
                "path": transaction["raw_path"],
            },
        }
        write_manifest(
            self.output, self.identity_digest, conflicting, self.expected,
        )
        self.assert_rejected_unchanged("conflicts with committed manifest record")

    def test_prepared_staging_recovery(self):
        from run import JOURNAL, MANIFEST
        transaction = self.prepare()
        records = self.recover()
        self.assertEqual(set(records), self.expected)
        self.assertEqual(records[self.record_id]["sha256"], transaction["record_sha256"])
        self.assertEqual(set(records[self.record_id]), {
            "record_id", "transaction_id", "sha256", "path",
        })
        self.assertTrue(self.raw.is_file())
        self.assertFalse(self.stage.exists())
        self.assertFalse((self.output / JOURNAL).exists())
        self.assertTrue(json.loads((self.output / MANIFEST).read_text())["complete"])

    def test_prepared_read_only_validation(self):
        self.prepare()
        before = self.snapshot()
        self.assertEqual(self.recover(apply=False), {})
        self.assertEqual(self.snapshot(), before)
        self.assert_rejected_unchanged("pending Darwin transaction",
                                       apply=False, reject_pending=True)

    def test_raw_published_recovery(self):
        self.prepare()
        self.raw.parent.mkdir()
        self.stage.rename(self.raw)
        records = self.recover()
        self.assertEqual(set(records), self.expected)

    def test_manifest_committed_recovery(self):
        from run import JOURNAL, write_manifest
        transaction = self.prepare()
        self.raw.parent.mkdir()
        self.stage.rename(self.raw)
        records = {self.record_id: {
            "record_id": self.record_id, "transaction_id": self.txid,
            "sha256": transaction["record_sha256"], "path": transaction["raw_path"],
        }}
        write_manifest(self.output, self.identity_digest, records, self.expected)
        before = self.snapshot()
        self.assertEqual(self.recover(apply=False), records)
        self.assertEqual(self.snapshot(), before)
        self.assertEqual(self.recover(), records)
        self.assertFalse((self.output / JOURNAL).exists())
        self.assertEqual(self.recover(allow_completed=True), records)

    def test_running_intents_never_recover(self):
        transaction = self.prepare()
        transaction.update(state="RUNNING", return_code=None, record_sha256=None)
        for pid in (0, 12345):
            for alive in (False, True):
                with self.subTest(pid=pid, alive=alive):
                    transaction["child_pid"] = pid
                    self.replace_journal(transaction)
                    with mock.patch("run._process_is_alive", return_value=alive):
                        self.assert_rejected_unchanged("RUNNING intent")

    def test_invalid_prepared_fields_never_mutate(self):
        transaction = self.prepare()
        variants = {
            "record_sha256": "0" * 64,
            "identity_digest": "0" * 64,
            "build_snapshot_id": "0" * 64,
            "executable_sha256": "0" * 64,
            "environment_sha256": "0" * 64,
            "staging_path": ".staging/wrong.benchmark",
            "raw_path": "raw/wrong.json",
            "benchmark_case": "wrong-case",
            "repetition": 1,
            "child_pid": 0,
            "return_code": 1,
        }
        for field, value in variants.items():
            with self.subTest(field=field):
                self.replace_journal(dict(transaction, **{field: value}))
                self.assert_rejected_unchanged("Darwin|hash mismatch")

    def test_live_prepared_child_never_recovers(self):
        self.prepare()
        with mock.patch("run._process_is_alive", return_value=True):
            self.assert_rejected_unchanged("may still be alive")

    def test_changed_effective_environment_never_recovers(self):
        self.prepare()
        with mock.patch("run.darwin_child_environment", return_value={"PATH": "/other"}):
            self.assert_rejected_unchanged("pinned environment mismatch")

    def test_orphan_artifacts_rejected_before_commit(self):
        self.prepare()
        orphan = self.stage.parent / "legacy.benchmark.provenance"
        orphan.write_bytes(b"legacy sidecar")
        self.assert_rejected_unchanged("orphan staging artifact")
        orphan.unlink()
        self.raw.parent.mkdir()
        orphan = self.raw.parent / "orphan.json"
        orphan.write_bytes(b"orphan raw")
        self.assert_rejected_unchanged("orphan raw artifact")

    def test_legacy_or_unqualified_journal_rejected(self):
        transaction = self.prepare()
        self.replace_journal(dict(transaction, provenance_sha256="0" * 64))
        self.assert_rejected_unchanged("journal schema invalid")
        plain = {key: transaction[key] for key in (
            "protocol_version", "transaction_id", "identity_digest",
            "record_id", "staging_path", "raw_path", "record_sha256",
        )}
        self.replace_journal(plain)
        self.assert_rejected_unchanged("journal schema invalid")

    def test_store_result_cannot_bypass_darwin_intent(self):
        from run import store_result
        before = self.snapshot()
        for provenance in (None, {"sha256": "0" * 64}):
            with self.assertRaisesRegex(RunnerError, "durable PREPARED"):
                store_result(
                    self.output, self.identity_digest, self.expected, {},
                    self.record_id, result_document(instrumented=False),
                    cases=self.cases, provenance=provenance,
                )
        self.assertEqual(self.snapshot(), before)


class DarwinDurableLaunchIntentTests(unittest.TestCase):
    def setUp(self):
        self.temporary = tempfile.TemporaryDirectory()
        self.addCleanup(self.temporary.cleanup)
        self.output = Path(self.temporary.name).resolve()
        (self.output / ".staging").mkdir()
        (self.output / "raw").mkdir()
        self.binary = self.output / "GraphicsEngineBenchmarks"
        self.binary.write_bytes(b"pinned executable")
        self.provenance = {
            "binary": {
                "path": str(self.binary.resolve()),
                "sha256": hashlib.sha256(self.binary.read_bytes()).hexdigest(),
            },
            "build_marker": "synthetic-test-snapshot",
        }
        self.environment = {"PATH": "/usr/bin:/bin"}
        environment_patch = mock.patch(
            "run.darwin_child_environment", return_value=self.environment,
        )
        environment_patch.start()
        self.addCleanup(environment_patch.stop)
        self.args = [
            str(self.binary),
            "--benchmark_filter=^BM_EcsWorkloadScan/1000/2/8/0/real_time$",
            "--benchmark_out=" + str(self.output / ".staging" / ("a" * 32 + ".benchmark")),
        ]
        self.expected = {"Debug-timing/000-00.json"}
        self.cases = [CASE]
        self.record_id = "Debug-timing/000-00.json"

    def begin(self, boundary=None):
        from run import begin_darwin_transaction
        return begin_darwin_transaction(
            self.output, IDENTITY_DIGEST, self.expected, {},
            self.record_id, CASE, 0, self.provenance,
            self.args, self.environment, transaction_id="a" * 32, boundary=boundary,
        )

    def test_intent_is_durable_before_spawn_and_has_no_sidecar(self):
        from run import JOURNAL, begin_darwin_transaction
        with mock.patch("run.platform_name", return_value="darwin"):
            transaction = self.begin()
        journal = json.loads((self.output / JOURNAL).read_text())
        self.assertEqual(journal, transaction)
        self.assertEqual(journal["state"], "RUNNING")
        self.assertEqual(journal["child_pid"], 0)
        self.assertIsNone(journal["record_sha256"])
        self.assertFalse(any(path.name.endswith(".provenance")
                             for path in (self.output / ".staging").iterdir()))

    def test_pid_is_durably_recorded_before_child_wait(self):
        from run import JOURNAL, record_darwin_child_pid
        with mock.patch("run.platform_name", return_value="darwin"):
            transaction = self.begin()
        updated = record_darwin_child_pid(self.output, transaction, 12345)
        journal = json.loads((self.output / JOURNAL).read_text())
        self.assertEqual(journal["child_pid"], 12345)
        self.assertEqual(updated["state"], "RUNNING")
        self.assertIsNone(updated["record_sha256"])

    def test_uncertain_pid_zero_intent_cannot_be_prepared(self):
        from run import prepare_darwin_transaction
        with mock.patch("run.platform_name", return_value="darwin"):
            transaction = self.begin()
        with self.assertRaisesRegex(RunnerError, "successful launch intent"):
            prepare_darwin_transaction(
                self.output, transaction, 12345, 0, self.cases, lambda: None,
            )
        self.assertEqual(transaction["state"], "RUNNING")
        self.assertEqual(transaction["child_pid"], 0)

    def test_changed_executable_is_rejected_before_spawn(self):
        from run import run_darwin_child
        with mock.patch("run.platform_name", return_value="darwin"):
            transaction = self.begin()
        self.binary.write_bytes(b"changed executable")
        spawn = mock.Mock()
        with mock.patch("run.platform_name", return_value="darwin"), \
             mock.patch("run.subprocess.Popen", spawn):
            with self.assertRaisesRegex(RunnerError, "launch inputs"):
                run_darwin_child(
                    self.args, self.output, transaction, self.binary,
                    self.provenance, self.environment, self.cases,
                    lambda: None, lambda: None,
                )
        spawn.assert_not_called()

    def test_failed_child_retains_running_intent(self):
        from run import JOURNAL, record_darwin_child_pid, prepare_darwin_transaction
        with mock.patch("run.platform_name", return_value="darwin"):
            transaction = self.begin()
        record_darwin_child_pid(self.output, transaction, 12345)
        with mock.patch("run._process_is_alive", return_value=False):
            with self.assertRaisesRegex(RunnerError, "successful launch intent"):
                prepare_darwin_transaction(
                    self.output, transaction, 12345, 86,
                    self.cases, lambda: None,
                )
        journal = json.loads((self.output / JOURNAL).read_text())
        self.assertEqual(journal["state"], "RUNNING")
        self.assertEqual(journal["child_pid"], 12345)
        self.assertIsNone(journal["record_sha256"])

    def test_postflight_failure_never_prepares_result(self):
        from run import JOURNAL, record_darwin_child_pid, prepare_darwin_transaction
        with mock.patch("run.platform_name", return_value="darwin"):
            transaction = self.begin()
        stage = self.output / transaction["staging_path"]
        stage.write_text(json.dumps(result_document(instrumented=False)))
        record_darwin_child_pid(self.output, transaction, 12345)
        with mock.patch("run._process_is_alive", return_value=False):
            with self.assertRaisesRegex(RunnerError, "host identity changed"):
                prepare_darwin_transaction(
                    self.output, transaction, 12345, 0, self.cases,
                    lambda: (_ for _ in ()).throw(RunnerError("host identity changed")),
                )
        journal = json.loads((self.output / JOURNAL).read_text())
        self.assertEqual(journal["state"], "RUNNING")
        self.assertIsNone(journal["record_sha256"])

    def test_successful_ordinary_child_is_durably_prepared(self):
        from run import JOURNAL, run_darwin_child, digest
        document = result_document(instrumented=False)
        preflight = mock.Mock()
        postflight = mock.Mock()
        with mock.patch("run.platform_name", return_value="darwin"):
            transaction = self.begin()
            stage = self.output / transaction["staging_path"]
            child = mock.Mock(pid=12345)

            def spawn(args, **kwargs):
                journal = json.loads((self.output / JOURNAL).read_text())
                self.assertEqual(journal["state"], "RUNNING")
                self.assertEqual(journal["child_pid"], 0)
                self.assertEqual(args, self.args)
                self.assertEqual(kwargs["env"], self.environment)
                self.assertTrue(kwargs["start_new_session"])
                self.assertEqual(args[0], str(self.binary))
                self.assertIn("--benchmark_out=" + str(stage), args)
                preflight.assert_called_once_with()
                return child

            def wait():
                journal = json.loads((self.output / JOURNAL).read_text())
                self.assertEqual(journal["child_pid"], 12345)
                self.assertEqual(journal["state"], "RUNNING")
                stage.write_text(json.dumps(document))
                return 0

            child.wait.side_effect = wait
            with mock.patch("run.subprocess.Popen", side_effect=spawn) as popen, \
                 mock.patch("run._process_is_alive", return_value=False):
                result = run_darwin_child(
                    self.args, self.output, transaction, self.binary,
                    self.provenance, self.environment, self.cases,
                    preflight, postflight,
                )
            popen.assert_called_once()
            child.wait.assert_called_once_with()
            postflight.assert_called_once_with()
        self.assertEqual(result, document)
        journal = json.loads((self.output / JOURNAL).read_text())
        self.assertEqual(journal, transaction)
        self.assertEqual(journal["state"], "PREPARED")
        self.assertEqual(journal["return_code"], 0)
        self.assertEqual(journal["record_sha256"], digest(stage))
        self.assertFalse((self.output / journal["raw_path"]).exists())

    def test_wrong_argv_rejected_before_intent(self):
        from run import JOURNAL
        original = list(self.args)
        variants = [
            ["/usr/bin/true", *original[1:]],
            [*original[:-1], "--benchmark_out=/tmp/wrong.benchmark"],
            [*original, original[-1]],
            original[:-1],
        ]
        with mock.patch("run.platform_name", return_value="darwin"):
            for args in variants:
                with self.subTest(args=args):
                    self.args = args
                    with self.assertRaisesRegex(RunnerError, "argv"):
                        self.begin()
                    self.assertFalse((self.output / JOURNAL).exists())

    def test_unpinned_environment_rejected_before_intent(self):
        from run import JOURNAL
        with mock.patch("run.platform_name", return_value="darwin"), \
             mock.patch("run.darwin_child_environment", return_value={"PATH": "/other"}):
            with self.assertRaisesRegex(RunnerError, "pinned environment"):
                self.begin()
        self.assertFalse((self.output / JOURNAL).exists())

    def test_prelaunch_pause_leaves_no_intent(self):
        from run import JOURNAL, PauseRequested
        boundary = mock.Mock(side_effect=PauseRequested())
        with mock.patch("run.platform_name", return_value="darwin"):
            with self.assertRaises(PauseRequested):
                self.begin(boundary=boundary)
            self.assertFalse((self.output / JOURNAL).exists())
            transaction = self.begin()
        boundary.assert_called_once_with()
        self.assertEqual(transaction["child_pid"], 0)

    def test_postflight_result_mutation_never_prepares(self):
        from run import JOURNAL, record_darwin_child_pid, prepare_darwin_transaction
        with mock.patch("run.platform_name", return_value="darwin"):
            transaction = self.begin()
        stage = self.output / transaction["staging_path"]
        document = result_document(instrumented=False)
        stage.write_text(json.dumps(document))
        record_darwin_child_pid(self.output, transaction, 12345)

        def mutate():
            document["benchmarks"][0]["real_time"] = 20.0
            stage.write_text(json.dumps(document))

        with mock.patch("run._process_is_alive", return_value=False):
            with self.assertRaisesRegex(RunnerError, "changed during postflight"):
                prepare_darwin_transaction(
                    self.output, transaction, 12345, 0, self.cases, mutate,
                )
        journal = json.loads((self.output / JOURNAL).read_text())
        self.assertEqual(journal["state"], "RUNNING")
        self.assertIsNone(journal["record_sha256"])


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


class DarwinFakeLifecycleIntegrationTests(unittest.TestCase):
    def setUp(self):
        import run

        self.run = run
        self.fixture = FullRunnerFixtureIntegrationTests(
            "test_catalog_ignores_realistic_stderr_warnings"
        )
        self.fixture.setUp()
        self.addCleanup(self.fixture.tearDown)

        self.fixture.platform_patch.stop()
        self.fixture.platform_patch = mock.patch(
            "run.platform_name", return_value="darwin"
        )
        self.fixture.platform_patch.start()

        self.output = self.fixture.output
        self.root = self.fixture.root
        self.cases = sorted(run.matrix())
        self.smoke_cases = sorted(run.smoke_matrix())

        # Preserve the module-level child environment across tests.
        self._missing = object()
        previous = getattr(run, "_DARWIN_CHILD_ENV", self._missing)
        if isinstance(previous, dict):
            previous = dict(previous)
        self._previous_child_env = previous

        def restore_child_environment():
            if self._previous_child_env is self._missing:
                if hasattr(run, "_DARWIN_CHILD_ENV"):
                    delattr(run, "_DARWIN_CHILD_ENV")
            else:
                run._DARWIN_CHILD_ENV = self._previous_child_env

        self.addCleanup(restore_child_environment)

        self.host = json.loads(self.fixture.env["GE_FIXTURE_HOST"])
        self.git = json.loads(self.fixture.env["GE_FIXTURE_GIT"])

        self.providers = {
            "root_override": self.root,
            "host_provider": lambda: self.host,
            "git_provider": lambda ignored: self.git,
            "observations_provider": lambda: {"meminfo": "MemFree: 1"},
        }

        # The real Darwin environment projection excludes these fixture-only
        # variables. All fake tools therefore use embedded absolute paths.
        self.fixture.env = {
            key: value
            for key, value in self.fixture.env.items()
            if not key.startswith("DYLD_")
        }

        self._install_fake_cmake()
        self._install_fake_benchmark()

    def _install_fake_cmake(self):
        fixture = self.fixture
        compiler = str(fixture.compiler.resolve())
        archive = str(fixture.archive.resolve())
        binary_source = str(
            Path(fixture.env["GE_FIXTURE_BINARY_SOURCE"]).resolve()
        )

        script = textwrap.dedent(f"""\
            #!{sys.executable}
            import json
            import shutil
            import sys
            from pathlib import Path

            COMPILER = {compiler!r}
            ARCHIVE = {archive!r}
            BINARY_SOURCE = {binary_source!r}

            args = sys.argv[1:]

            if args == ["--version"]:
                print("cmake version 3.30.0-fixture")
                raise SystemExit(0)

            if "--preset" in args:
                build = Path(args[args.index("-B") + 1])
                build.mkdir(parents=True, exist_ok=True)

                (build / "CMakeCache.txt").write_text(
                    "CMAKE_CXX_COMPILER:FILEPATH=" + COMPILER + "\\n"
                    "CMAKE_GENERATOR:INTERNAL=Unix Makefiles\\n",
                    encoding="utf-8",
                )

                (build / "compile_commands.json").write_text(
                    json.dumps([{{
                        "directory": str(build),
                        "file": "fixture.cpp",
                        "command": COMPILER + " -std=c++23 -c fixture.cpp",
                    }}]),
                    encoding="utf-8",
                )

                print("configured")
                raise SystemExit(0)

            if "--build" in args:
                build = Path(args[args.index("--build") + 1])
                target = (
                    build / "CMakeFiles"
                    / "GraphicsEngineBenchmarks.dir"
                )
                target.mkdir(parents=True, exist_ok=True)

                binary = build / "GraphicsEngineBenchmarks"

                (target / "link.txt").write_text(
                    COMPILER + " -o " + str(binary) + " " + ARCHIVE,
                    encoding="utf-8",
                )

                shutil.copyfile(BINARY_SOURCE, binary)
                binary.chmod(0o755)

                print("built")
                raise SystemExit(0)

            raise SystemExit("unexpected fake CMake arguments: " + repr(args))
        """)

        fixture._write_tool("cmake", script)

    def _install_fake_benchmark(self):
        invocation_log = str(self.fixture.invocations.resolve())
        cases = self.cases

        script = textwrap.dedent(f"""\
            #!{sys.executable}
            import json
            import sys
            from pathlib import Path

            CASES = {cases!r}
            INVOCATIONS = {invocation_log!r}

            if "--benchmark_list_tests=true" in sys.argv:
                print("\\n".join(CASES))
                raise SystemExit(0)

            pattern = next(
                item.split("=", 1)[1]
                for item in sys.argv
                if item.startswith("--benchmark_filter=")
            )

            case = (
                "BM_EcsAllocationProbe"
                if "AllocationProbe" in pattern
                else pattern[1:-1]
            )

            output = Path(next(
                item.split("=", 1)[1]
                for item in sys.argv
                if item.startswith("--benchmark_out=")
            ))

            label = Path(__file__).parent.parent.name

            with open(INVOCATIONS, "a", encoding="utf-8") as stream:
                stream.write(label + ":" + case + "\\n")

            record = {{
                "name": case,
                "run_name": case,
                "run_type": "iteration",
                "iterations": 1,
                "error_occurred": False,
            }}

            if case != "BM_EcsAllocationProbe":
                instrumented = "-alloc" in label
                record.update({{
                    "real_time": 1.0,
                    "time_unit": "ns",
                    "items_per_second": 1.0,
                    "process_peak_rss_available": 1,
                    "process_peak_rss_bytes": 4096,
                    "allocations_available": int(instrumented),
                }})

                if instrumented:
                    record["cpp_new_calls_per_iteration"] = 0.0

            output.write_text(
                json.dumps({{"benchmarks": [record]}}),
                encoding="utf-8",
            )
        """)

        source = Path(self.fixture.env["GE_FIXTURE_BINARY_SOURCE"])
        source.write_text(script, encoding="utf-8")

    def _dependency_state(self, build, binary):
        return {
            "runtime_inspection": "synthetic Darwin dependency inspection\n",
            "dependencies": [
                {
                    "path": str(self.fixture.shared.resolve()),
                    "sha256": hashlib.sha256(
                        self.fixture.shared.read_bytes()
                    ).hexdigest(),
                },
            ],
        }

    def _invoke(self, mode, pause_after=None):
        self.run._PAUSE_SIGNAL = False

        args = [
            str(self.output),
            "--smoke",
            "--repetitions", "1",
            "--min-time", "0.001s",
        ]

        if mode != "prepare":
            args.append("--resume")

        def fault_hook(record_id):
            if record_id == pause_after:
                self.run.pause_session(self.output)

        return self.run._main_legacy(
            args,
            **self.providers,
            fault_hook=fault_hook if pause_after is not None else None,
            lifecycle_mode=mode,
            lifecycle=self.run.Lifecycle(self.output, None),
        )

    def test_prepare_pause_resume_final_pause_and_read_only_verify(self):
        run = self.run

        with mock.patch.dict(os.environ, self.fixture.env), \
             mock.patch(
                 "run.dependency_state",
                 side_effect=self._dependency_state,
             ):

            # 1. Preparation: four actual fake builds and catalog checks.
            prepared = self._invoke("prepare")
            self.assertEqual(prepared["status"], "PREPARED")
            self.assertEqual(prepared["actual_count"], 0)

            expected = run.planned(run.smoke_matrix(), 1)
            ordered = run.ordered_measurement_ids(expected)

            self.assertEqual(len(ordered), 38)

            # Nine Debug-timing records precede the Debug-alloc probe.
            first_timing = ordered[0]
            allocation_probe = next(
                record_id
                for record_id in ordered
                if record_id.endswith("/allocation-probe.json")
            )

            self.assertEqual(
                ordered.index(allocation_probe), 9
            )

            final_record = ordered[-1]

            # 2. First durable timing commit, then pause.
            first_pause = self._invoke(
                "run", pause_after=first_timing
            )

            self.assertEqual(first_pause["status"], "PAUSED")
            self.assertEqual(first_pause["actual_count"], 1)
            self.assertFalse(
                (self.output / run.JOURNAL).exists()
            )

            state = json.loads(
                (self.output / run.LIFECYCLE_STATE).read_text()
            )
            self.assertEqual(state["status"], "PAUSED")
            self.assertEqual(
                state["next_record_id"],
                ordered[1],
            )

            # 3. Resume through remaining timing records and allocation probe.
            second_pause = self._invoke(
                "run", pause_after=allocation_probe
            )

            self.assertEqual(second_pause["status"], "PAUSED")
            self.assertEqual(second_pause["actual_count"], 10)
            self.assertFalse(
                (self.output / run.JOURNAL).exists()
            )

            state = json.loads(
                (self.output / run.LIFECYCLE_STATE).read_text()
            )
            self.assertEqual(state["status"], "PAUSED")
            self.assertEqual(
                state["next_record_id"],
                ordered[10],
            )

            # 4. Final record requests pause after its durable commit.
            final_pause = self._invoke(
                "run", pause_after=final_record
            )

            self.assertTrue(final_pause["complete"])
            self.assertEqual(final_pause["status"], "COMPLETE")
            self.assertEqual(final_pause["actual_count"], 38)
            self.assertEqual(final_pause["expected_count"], 38)

            self.assertFalse(
                (self.output / run.JOURNAL).exists()
            )
            self.assertFalse(
                (self.output / run.PAUSE_REQUEST).exists()
            )
            self.assertEqual(
                list((self.output / run.STAGING).iterdir()),
                [],
            )

            state = json.loads(
                (self.output / run.LIFECYCLE_STATE).read_text()
            )
            self.assertEqual(state["status"], "COMPLETE")

            manifest = json.loads(
                (self.output / run.MANIFEST).read_text()
            )
            self.assertTrue(manifest["complete"])
            self.assertEqual(manifest["actual_count"], 38)

            raw_before = {
                path.relative_to(self.output).as_posix(): path.read_bytes()
                for path in (self.output / run.RAW).rglob("*")
                if path.is_file()
            }

            self.assertEqual(len(raw_before), 38)

            # Every manifest entry must be unique and point to a real file.
            transaction_ids = [
                entry["transaction_id"]
                for entry in manifest["records"]
            ]
            self.assertEqual(
                len(transaction_ids),
                len(set(transaction_ids)),
            )

            # 5. Full read-only verification.
            verified = self._invoke("verify")

            self.assertTrue(verified["complete"])
            self.assertEqual(verified["status"], "VERIFIED")
            self.assertEqual(verified["actual_count"], 38)

            raw_after = {
                path.relative_to(self.output).as_posix(): path.read_bytes()
                for path in (self.output / run.RAW).rglob("*")
                if path.is_file()
            }

            self.assertEqual(raw_after, raw_before)

            self.assertFalse(
                (self.output / run.JOURNAL).exists()
            )
            self.assertEqual(
                list((self.output / run.STAGING).iterdir()),
                [],
            )

        # Preparation and verification must not launch measurement children.
        invocations = self.fixture.invocations.read_text().splitlines()

        self.assertEqual(len(invocations), 38)
        self.assertEqual(len(invocations), len(set(invocations)))

        # Check that both allocation probes and all ordinary measurements ran.
        self.assertEqual(
            sum("BM_EcsAllocationProbe" in item for item in invocations),
            2,
        )
        self.assertEqual(
            sum("BM_EcsAllocationProbe" not in item for item in invocations),
            36,
        )

    def test_normal_run_performs_final_full_audit(self):
        run = self.run
        self._invoke("prepare")
        completed = self._invoke("run")
        self.assertTrue(completed["complete"])
        state = run.read_json(self.output / run.LIFECYCLE_STATE, "lifecycle state")
        self.assertEqual(state["status"], "COMPLETE")
        manifest = run.read_json(self.output / run.MANIFEST, "manifest")
        self.assertTrue(manifest["complete"])
        self.assertEqual(manifest["actual_count"], 38)

    def test_corrupt_early_raw_record_blocks_normal_completion(self):
        run = self.run
        self._invoke("prepare")
        ordered = run.ordered_measurement_ids(run.planned(run.smoke_matrix(), 1))
        corrupted = {}

        def corrupt_after_first_commit(record_id):
            if record_id != ordered[0] or corrupted:
                return
            manifest = run.read_json(self.output / run.MANIFEST, "manifest")
            entry = next(item for item in manifest["records"] if item["record_id"] == record_id)
            path = self.output / entry["path"]
            path.write_bytes(path.read_bytes() + b"\ncorrupted-after-commit")
            corrupted["path"] = path
            corrupted["bytes"] = path.read_bytes()

        args = [str(self.output), "--smoke", "--repetitions", "1", "--min-time", "0.001s", "--resume"]
        with self.assertRaisesRegex(RunnerError, "raw|payload|hash|checksum"):
            run._main_legacy(
                args, **self.providers, fault_hook=corrupt_after_first_commit,
                lifecycle_mode="run", lifecycle=run.Lifecycle(self.output, None),
            )
        self.assertTrue(corrupted)
        self.assertEqual(corrupted["path"].read_bytes(), corrupted["bytes"])
        state = run.read_json(self.output / run.LIFECYCLE_STATE, "lifecycle state")
        self.assertNotEqual(state["status"], "COMPLETE")
        self.assertFalse((self.output / run.JOURNAL).exists())
        self.assertEqual(list((self.output / run.STAGING).iterdir()), [])

    def test_power_source_change_during_child_blocks_commit(self):
        run = self.run
        def observed_power():
            invocations = self.fixture.invocations
            count = len(invocations.read_text().splitlines()) if invocations.exists() else 0
            source = "Battery Power" if count else "AC Power"
            return {"source": source, "effective_mode": {"powermode": "2"}}

        with mock.patch("run.darwin_power_state", side_effect=observed_power):
            self._invoke("prepare")
            with self.assertRaisesRegex(RunnerError, "power condition changed"):
                self._invoke("run")
        manifest = run.read_json(self.output / run.MANIFEST, "manifest")
        self.assertEqual(manifest["actual_count"], 0)
        self.assertEqual(list((self.output / run.RAW).rglob("*.json")), [])

    def test_power_mode_change_during_child_blocks_commit(self):
        run = self.run
        def observed_power():
            invocations = self.fixture.invocations
            count = len(invocations.read_text().splitlines()) if invocations.exists() else 0
            mode = "0" if count else "2"
            return {"source": "AC Power", "effective_mode": {"powermode": mode}}

        with mock.patch("run.darwin_power_state", side_effect=observed_power):
            self._invoke("prepare")
            with self.assertRaisesRegex(RunnerError, "power condition changed"):
                self._invoke("run")
        manifest = run.read_json(self.output / run.MANIFEST, "manifest")
        self.assertEqual(manifest["actual_count"], 0)
        self.assertEqual(list((self.output / run.RAW).rglob("*.json")), [])

    def test_resume_power_mismatch_follows_read_only_recovery(self):
        run = self.run
        self._invoke("prepare")
        manifest_before = (self.output / run.MANIFEST).read_bytes()
        original_recover = run.recover
        calls = []

        def observe_recover(*args, **kwargs):
            calls.append(dict(kwargs))
            return original_recover(*args, **kwargs)

        changed = {"source": "Battery Power", "effective_mode": {"powermode": "2"}}
        with mock.patch("run.recover", side_effect=observe_recover), \
             mock.patch("run.darwin_power_state", return_value=changed):
            with self.assertRaisesRegex(RunnerError, "power condition changed"):
                self._invoke("run")
        self.assertTrue(calls)
        self.assertTrue(all(call.get("apply") is False for call in calls))
        self.assertEqual((self.output / run.MANIFEST).read_bytes(), manifest_before)


# Inject a deterministic pmset-equivalent observation at the lifecycle fixture seam.
# Individual tests can still override run.darwin_power_state with a nested mock.patch.
_DarwinFakeLifecycleIntegrationTests_original_setUp = getattr(
    DarwinFakeLifecycleIntegrationTests, "setUp", unittest.TestCase.setUp
)

def _darwin_fake_lifecycle_setUp_with_power(self):
    _DarwinFakeLifecycleIntegrationTests_original_setUp(self)
    power_patch = mock.patch(
        "run.darwin_power_state",
        return_value={"source": "AC Power", "effective_mode": {"powermode": "2"}},
    )
    power_patch.start()
    self.addCleanup(power_patch.stop)
    environment_patch = mock.patch.dict(os.environ, self.fixture.env)
    environment_patch.start()
    self.addCleanup(environment_patch.stop)
    dependency_patch = mock.patch("run.dependency_state", side_effect=self._dependency_state)
    dependency_patch.start()
    self.addCleanup(dependency_patch.stop)

DarwinFakeLifecycleIntegrationTests.setUp = _darwin_fake_lifecycle_setUp_with_power


class DarwinPowerStateTests(unittest.TestCase):
    @staticmethod
    def outputs(source="AC Power", mode_line="powermode 2"):
        battery = f"Now drawing from '{source}'\n -InternalBattery-0 95%; AC attached; present: true\n"
        settings = "System-wide power settings:\n  SleepDisabled 0\nCurrently in use:\n  sleep 10\n  " + mode_line + "\n"
        return battery, settings

    def test_reads_powermode_variant(self):
        from run import darwin_power_state
        battery, settings = self.outputs()
        with mock.patch("run.platform_name", return_value="darwin"), \
             mock.patch("run.command", side_effect=[battery, settings]) as command:
            self.assertEqual(darwin_power_state(), {
                "source": "AC Power", "effective_mode": {"powermode": "2"},
            })
        self.assertEqual(command.call_args_list, [
            mock.call(["pmset", "-g", "batt"]), mock.call(["pmset", "-g", "live"]),
        ])

    def test_reads_low_power_mode_variant_without_guessing_powermode(self):
        from run import darwin_power_state
        battery, settings = self.outputs(mode_line="lowpowermode 1")
        with mock.patch("run.platform_name", return_value="darwin"), \
             mock.patch("run.command", side_effect=[battery, settings]):
            self.assertEqual(darwin_power_state()["effective_mode"], {"lowpowermode": "1"})

    def test_ac_to_battery_change_is_rejected(self):
        import run
        from run import canonical, verify_darwin_power_state
        with tempfile.TemporaryDirectory() as temporary:
            output = Path(temporary)
            pinned = {"source": "AC Power", "effective_mode": {"powermode": "2"}}
            (output / "host-observations.json").write_bytes(canonical({"darwin_power_state": pinned}))
            (output / run.IDENTITY).write_bytes(canonical({"power_observation_sha256": hashlib.sha256(canonical(pinned)).hexdigest()}))
            changed = {"source": "Battery Power", "effective_mode": {"powermode": "2"}}
            with mock.patch("run.platform_name", return_value="darwin"), \
                 mock.patch("run.darwin_power_state", return_value=changed):
                with self.assertRaisesRegex(RunnerError, "power condition changed"):
                    verify_darwin_power_state(output)

    def test_mode_change_is_rejected(self):
        import run
        from run import canonical, verify_darwin_power_state
        with tempfile.TemporaryDirectory() as temporary:
            output = Path(temporary)
            pinned = {"source": "AC Power", "effective_mode": {"powermode": "2"}}
            (output / "host-observations.json").write_bytes(canonical({"darwin_power_state": pinned}))
            (output / run.IDENTITY).write_bytes(canonical({"power_observation_sha256": hashlib.sha256(canonical(pinned)).hexdigest()}))
            changed = {"source": "AC Power", "effective_mode": {"powermode": "0"}}
            with mock.patch("run.platform_name", return_value="darwin"), \
                 mock.patch("run.darwin_power_state", return_value=changed):
                with self.assertRaisesRegex(RunnerError, "power condition changed"):
                    verify_darwin_power_state(output)

    def test_tampered_pinned_observation_is_rejected(self):
        import run
        from run import canonical, verify_darwin_power_state
        with tempfile.TemporaryDirectory() as temporary:
            output = Path(temporary)
            pinned = {"source": "AC Power", "effective_mode": {"powermode": "2"}}
            (output / "host-observations.json").write_bytes(canonical({"darwin_power_state": pinned}))
            digest = hashlib.sha256(canonical(pinned)).hexdigest()
            (output / run.IDENTITY).write_bytes(canonical({"power_observation_sha256": digest}))
            altered = {"source": "Battery Power", "effective_mode": {"powermode": "2"}}
            (output / "host-observations.json").write_bytes(canonical({"darwin_power_state": altered}))
            with mock.patch("run.platform_name", return_value="darwin"):
                with self.assertRaisesRegex(RunnerError, "integrity mismatch"):
                    verify_darwin_power_state(output)

    def test_malformed_or_unavailable_power_output_fails_closed(self):
        from run import darwin_power_state
        battery, settings = self.outputs()
        cases = (
            ("Now drawing from 'Unknown Power'\n", settings),
            (battery, "Currently in use:\n  sleep 10\n"),
            (battery, "Currently in use:\n  powermode 7\n"),
        )
        for source_output, settings_output in cases:
            with self.subTest(source=source_output, settings=settings_output):
                with mock.patch("run.platform_name", return_value="darwin"), \
                     mock.patch("run.command", side_effect=[source_output, settings_output]):
                    with self.assertRaises(RunnerError):
                        darwin_power_state()
        with mock.patch("run.platform_name", return_value="darwin"), \
             mock.patch("run.command", side_effect=RunnerError("pmset unavailable")):
            with self.assertRaisesRegex(RunnerError, "pmset unavailable"):
                darwin_power_state()



class DarwinRecoveryDispatchTests(unittest.TestCase):
    def test_darwin_recovery_cannot_be_bypassed_by_false_flag(self):
        import run

        marker = object()
        with (
            mock.patch("run.platform_name", return_value="darwin"),
            mock.patch("run.recover_darwin_session", return_value=marker) as recovery,
        ):
            result = run.recover(
                Path("unused-session"),
                "a" * 64,
                set(),
                require_provenance=False,
            )

        self.assertIs(result, marker)
        recovery.assert_called_once()

    def test_non_darwin_rejects_darwin_provenance_request_without_mutation(self):
        import run

        with tempfile.TemporaryDirectory() as temporary:
            output = Path(temporary) / "unused-session"

            with (
                mock.patch("run.platform_name", return_value="linux"),
                mock.patch("run.recover_darwin_session") as recovery,
            ):
                with self.assertRaisesRegex(
                    RunnerError, "non-Darwin platform"
                ):
                    run.recover(
                        output,
                        "a" * 64,
                        set(),
                        require_provenance=True,
                    )

            recovery.assert_not_called()
            self.assertFalse(output.exists())


class LegacyJournalRecoveryTests(TransactionFixture):
    def _snapshot_all(self):
        snapshot = {}
        for path in sorted(self.output.rglob("*")):
            relative = path.relative_to(self.output).as_posix()
            if path.is_symlink():
                snapshot[relative] = ("symlink", os.readlink(path))
            elif path.is_dir():
                snapshot[relative] = ("directory", None)
            elif path.is_file():
                snapshot[relative] = ("file", path.read_bytes())
            else:
                snapshot[relative] = ("other", None)
        return snapshot

    def test_legacy_observer_journal_is_rejected_without_mutation(self):
        import copy
        import run
        from run import JOURNAL, canonical, read_json

        def interrupt_after_durable_journal(event):
            if event == "journal-durable":
                raise RuntimeError("simulated interruption")

        with self.assertRaisesRegex(RuntimeError, "simulated interruption"):
            self.store(fault=interrupt_after_durable_journal)

        journal_path = self.output / JOURNAL
        original_journal_bytes = journal_path.read_bytes()
        original_journal = read_json(journal_path, "journal")

        legacy_fields = {
            "provenance_staging_path": "raw/legacy-sidecar.json",
            "provenance_raw_path": "raw/legacy-sidecar.json",
            "provenance_sha256": "0" * 64,
        }

        for field, value in legacy_fields.items():
            with self.subTest(field=field):
                journal = copy.deepcopy(original_journal)
                journal[field] = value
                journal_path.write_bytes(canonical(journal))

                before = self._snapshot_all()
                records_before = copy.deepcopy(self.records)

                for apply in (False, True):
                    with self.assertRaisesRegex(
                        RunnerError, "journal schema invalid"
                    ):
                        run.recover(
                            self.output,
                            IDENTITY_DIGEST,
                            self.expected,
                            apply=apply,
                        )

                    self.assertEqual(self._snapshot_all(), before)
                    self.assertEqual(self.records, records_before)

                events = []

                with self.assertRaisesRegex(
                    RunnerError,
                    "legacy observer sidecar journal is incompatible",
                ):
                    run.commit_transaction(
                        self.output,
                        journal,
                        self.records,
                        self.expected,
                        fault=lambda event: events.append(event),
                    )

                self.assertEqual(events, [])
                self.assertEqual(self._snapshot_all(), before)
                self.assertEqual(self.records, records_before)

        # Restore the authentic journal and prove ordinary Linux recovery
        # still commits the original durable transaction successfully.
        journal_path.write_bytes(original_journal_bytes)

        recovered = self.recover()

        record_id = "Debug-alloc/000-00.json"
        self.assertIn(record_id, recovered)
        self.assertEqual(recovered[record_id]["record_id"], record_id)

        committed_path = self.output / recovered[record_id]["path"]
        self.assertTrue(committed_path.is_file())
        self.assertFalse(
            (self.output / original_journal["staging_path"]).exists()
        )
        self.assertFalse(journal_path.exists())

        self.assertEqual(
            self.records,
            records_before,
        )


if __name__ == "__main__":
    unittest.main()
