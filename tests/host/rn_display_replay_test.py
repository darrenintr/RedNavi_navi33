# SPDX-License-Identifier: BSD-3-Clause
"""Recorded snapshots are the only inputs. No Mac or display is required."""
import contextlib
import io
import json
from pathlib import Path
import plistlib
import sys
import tempfile
import unittest
from unittest import mock

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / "tools"))
import rn_display_replay as replay  # noqa: E402


def snapshot():
    result = {"boot_session": "boot-a", "host_ns": 100, "IORegistryEntryID": 12345,
              "fb-width": 1920, "fb-height": 1080, "fb-pitch": 7680, "fb-depth-index": 0}
    for group, fields in replay.FIELDS.items():
        result[group] = dict.fromkeys(fields, 10)
    result[replay.TARGETS]["epoch"] = 3
    result[replay.TARGETS].update(dict.fromkeys(replay.TARGET_STATE, 0))
    result.update(dict.fromkeys(replay.ACCEL, 10))
    return result


class DisplayReplayTest(unittest.TestCase):
    def setUp(self):
        self.a = snapshot()
        self.b = snapshot()
        self.b["host_ns"] += 12_000_000_000

    def test_native_confirmation_independent_of_requests_and_system_flips(self):
        self.b[replay.TARGETS].update(native_planes=22, native_requests=21, pin_misses=11,
                                      acquired=20, native_acquired=19, native_ready=18, native_presented=17)
        self.b[replay.SCAN].update(latched=800, superseded=44)
        self.b[replay.PACING].update(cpu_flips=900, cpu_written_bytes=10 + 890 * 8294400)
        self.b[replay.ACCEL[0]] = 300
        result = replay.compare(self.a, self.b)
        self.assertEqual(result["native_latch"], "none")
        self.assertEqual(result["interval_ns"], 12_000_000_000)
        self.assertTrue(result["cpu_1080p_accounting_ok"])
        for key, expected in (("native_planes",12), ("native_requests",11), ("pin_misses",1),
                              ("acquired",10), ("native_acquired",9), ("native_ready",8),
                              ("native_presented",7), ("native_latched",0), ("latched",790),
                              ("cpu_flips",890), ("cpu_written_bytes",890 * 8294400)):
            self.assertEqual(result["delta"][key], expected)
        self.b[replay.TARGETS]["native_latched"] += 4
        confirmed = replay.compare(self.a, self.b)
        self.assertEqual(confirmed["native_latch"], "confirmed")
        self.assertEqual(confirmed["delta"]["native_latched"], 4)

    def test_missing_is_not_zero_and_exclusive_is_separate(self):
        del self.b[replay.TARGETS]["native_acquired"]
        del self.b[replay.TARGETS]["native_latched"]
        self.b[replay.TARGETS]["acquired"] += 2
        self.b[replay.TARGETS]["native_presented"] += 1
        result = replay.compare(self.a, self.b)
        self.assertEqual(result["native_latch"], "unknown")
        self.assertEqual(result["delta"]["acquired"], 2)
        self.assertIsNone(result["delta"]["native_acquired"])
        self.assertIsNone(result["delta"]["native_latched"])
        self.assertIn("native_latched", result["missing"])
        del self.b[replay.TARGETS]
        self.assertEqual(replay.compare(self.a, self.b)["native_latch"], "unknown")

    def test_reset_wrap_mode_and_clock_changes(self):
        for group, key, value in ((replay.TARGETS, "epoch", 4), (replay.TARGETS, "native_ready", 0),
                                  (replay.TARGETS, "native_latched", 1), (replay.PACING, "cpu_flips", 0),
                                  (replay.SCAN, "latched", 0), (None, "host_ns", 100),
                                  (None, "boot_session", "boot-b"), (None, "IORegistryEntryID", 45678),
                                  (None, "fb-depth-index", 1)):
            with self.subTest(group=group, key=key):
                b = snapshot()
                b["host_ns"] = 200
                b[replay.TARGETS]["native_latched"] += 3
                (b[group] if group else b)[key] = value
                result = replay.compare(self.a, b)
                self.assertIn(key, result["reset_or_change"])
                self.assertEqual(result["native_latch"], "unknown")
                self.assertIsNone(result["delta"]["native_latched"])
                self.assertIsNone(result["delta"]["cpu_written_bytes"])
        self.b[replay.ACCEL[1]] = 0
        result = replay.compare(self.a,self.b)
        self.assertIsNone(result["delta"][replay.ACCEL[1]])
        self.assertEqual(result["delta"]["cpu_flips"], 0)

    def test_invalid_and_sparse_counters(self):
        for bad in (False, True, 1.5, -1, 1 << 32, "11", None):
            self.b[replay.TARGETS]["native_latched"] = bad
            result = replay.compare(self.a,self.b)
            self.assertEqual(result["native_latch"], "unknown")
            self.assertIn("native_latched", result["invalid"])
        self.b[replay.TARGETS] = None
        self.b[replay.PACING]["cpu_skipped_bytes"] += 1
        result = replay.compare(self.a,self.b)
        self.assertFalse(result["cpu_1080p_accounting_ok"])
        self.assertIn(replay.TARGETS, result["invalid"])
        del self.b[replay.PACING]["cpu_skipped_bytes"]
        self.assertIsNone(replay.compare(self.a,self.b)["cpu_1080p_accounting_ok"])

    def test_acquire_reasons_do_not_imply_a_latch(self):
        self.b[replay.TARGETS].update(native_requests=25, native_unobserved=13,
                                      native_pin_misses=14, pin_misses=17,
                                      native_va_mismatches=11, native_blocked=15,
                                      native_acquired=12, acquired=17)
        report = replay.compare(self.a,self.b)
        self.assertEqual(report["native_latch"], "none")
        delta = report["delta"]
        self.assertEqual([delta[k] for k in ("native_requests", "native_unobserved",
            "native_pin_misses", "pin_misses", "native_va_mismatches", "native_blocked",
            "native_acquired", "acquired")], [15,3,4,7,1,5,2,7])
        del self.a[replay.TARGETS]["native_pin_misses"]
        self.assertIsNone(replay.compare(self.a,self.b)["delta"]["native_pin_misses"])

    def test_optional_miss_details_remain_diagnostic(self):
        old = replay.compare(self.a, self.b)
        self.assertNotIn("native_displaced", old["delta"])
        self.a[replay.TARGETS].update(dict.fromkeys(replay.DETAIL, 3))
        self.b[replay.TARGETS].update(dict.fromkeys(replay.DETAIL, 7))
        new = replay.compare(self.a, self.b)
        self.assertEqual(new["native_latch"], "none")
        for key in replay.DETAIL:
            self.assertEqual(new["delta"][key], 4)
        self.b[replay.TARGETS]["native_evicted"] = 1
        self.assertIn("native_evicted", replay.compare(self.a, self.b)["reset_or_change"])

    def test_state_can_recover_without_counter_reset(self):
        self.a[replay.TARGETS].update(revoked=1, awaiting_producer=1, unknown_hosts=3)
        self.b[replay.TARGETS].update(native_latched=11, unknown_hosts=2, direct_quarantined=1)
        report = replay.compare(self.a,self.b)
        self.assertEqual(report["native_latch"], "confirmed")
        self.assertTrue(report["identified_window"])
        self.assertEqual(report["reset_or_change"], [])
        self.assertEqual(report["target_state"]["awaiting_producer"], {"before": 1, "after": 0})
        self.assertEqual(report["target_state"]["unknown_hosts"], {"before": 3, "after": 2})
        self.assertEqual(report["target_state"]["direct_quarantined"], {"before": 0, "after": 1})
        self.assertNotIn("revoked", report["delta"])
        self.b[replay.TARGETS]["unknown_hosts"] = 33
        self.b[replay.TARGETS]["direct_quarantined"] = 4
        del self.a[replay.TARGETS]["revoked"]
        report = replay.compare(self.a,self.b)
        self.assertIsNone(report["target_state"]["unknown_hosts"]["after"])
        self.assertIn("after.unknown_hosts", report["invalid"])
        self.assertIn("after.direct_quarantined", report["invalid"])
        self.assertIn("before.revoked", report["missing"])

    def test_unidentified_delta_cannot_prove_latch(self):
        a = {replay.TARGETS: {"native_latched": 1}}
        b = {replay.TARGETS: {"native_latched": 10}}
        result = replay.compare(a,b)
        self.assertEqual(result["delta"]["native_latched"], 9)
        self.assertFalse(result["identified_window"])
        self.assertEqual(result["native_latch"], "unknown")
        a["IORegistryEntryID"] = b["IORegistryEntryID"] = 555
        self.assertEqual(replay.compare(a,b)["native_latch"], "confirmed")

    def test_other_cpu_stores_are_sampled_separately(self):
        fb, rejected = replay.ACCEL_BYTES
        self.a["accel2_entry_id"] = self.b["accel2_entry_id"] = 77
        self.b[fb] += 1024 * 8294400
        self.b[rejected] += 8294400 - 512
        result = replay.compare(self.a, self.b)
        self.assertEqual(result["delta"][fb], 1024 * 8294400)
        self.assertEqual(result["delta"][rejected], 8294400 - 512)
        self.assertIn(rejected, result["accel2_sampled_fields"])
        self.assertTrue(result["cpu_1080p_accounting_ok"])
        self.assertEqual(result["delta"]["cpu_written_bytes"], 0)
        self.b["accel2_entry_id"] += 1
        result = replay.compare(self.a, self.b)
        self.assertIsNone(result["delta"][fb])
        self.assertIsNone(result["delta"][rejected])
        self.assertEqual(result["delta"]["cpu_flips"], 0)
        self.assertIn("accel2_entry_id", result["reset_or_change"])

    def test_replay_json_and_binary_ioreg_without_commands(self):
        with tempfile.TemporaryDirectory() as td, mock.patch.object(replay.subprocess, "check_output") as run:
            a, b = Path(td, "before.plist"), Path(td, "after.json")
            a.write_bytes(plistlib.dumps([self.a], fmt=plistlib.FMT_BINARY))
            for increment, rc in ((0,1), (1,0)):
                self.b[replay.TARGETS]["native_latched"] += increment
                b.write_text(json.dumps(self.b), encoding="utf-8")
                out = io.StringIO()
                with contextlib.redirect_stdout(out):
                    self.assertEqual(replay.main([str(a), str(b), "--require-native"]), rc)
                self.assertEqual(json.loads(out.getvalue())["delta"]["native_latched"], increment)
            for raw in (b"not a plist", b"[]", b"[{}, {}]", b"{}", b"<plist><dict>"):
                b.write_bytes(raw)
                with contextlib.redirect_stderr(io.StringIO()):
                    self.assertEqual(replay.main([str(a), str(b)]), 2)
            run.assert_not_called()

    def test_capture_filters_unrelated_registry_properties(self):
        self.a["other"] = b"unrelated"
        self.a[replay.SCAN]["inuse_low"] = 123
        raw = plistlib.dumps([self.a])
        with mock.patch.object(sys, "platform", "darwin"), mock.patch.object(
                replay.time, "clock_gettime_ns", return_value=901000000) as clock, mock.patch.object(
                replay.subprocess, "check_output", side_effect=[raw,"test-boot\n",raw]):
            snap = replay.capture()
        clock.assert_called_once_with(replay.time.CLOCK_MONOTONIC)
        self.assertEqual(snap["host_ns"], 901000000)
        self.assertEqual(snap["host_clock"], "CLOCK_MONOTONIC")
        self.assertNotIn("other", snap)
        self.assertNotIn("inuse_low", snap[replay.SCAN])
        self.assertEqual(snap["boot_session"], "test-boot")
        self.assertEqual(snap["accel2_entry_id"], self.a["IORegistryEntryID"])
        self.assertEqual(snap[replay.TARGETS]["epoch"], 3)
        self.assertEqual(snap[replay.TARGETS]["awaiting_producer"], 0)
        self.assertEqual(snap[replay.ACCEL[1]], 10)

    def test_mixed_clock_origins_cannot_confirm_native(self):
        self.b["host_clock"] = "CLOCK_MONOTONIC"
        self.b[replay.TARGETS]["native_latched"] += 1
        result = replay.compare(self.a, self.b)
        self.assertIsNone(result["interval_ns"])
        self.assertEqual(result["native_latch"], "unknown")
        self.assertIn("host_clock", result["reset_or_change"])
        self.a["host_clock"] = self.b["host_clock"]
        self.assertEqual(replay.compare(self.a, self.b)["native_latch"], "confirmed")

    def test_capture_rejects_malformed_registry_group(self):
        self.a[replay.TARGETS] = "not a dictionary"
        raw = plistlib.dumps([self.a])
        with mock.patch.object(sys, "platform", "darwin"), mock.patch.object(
                replay.subprocess, "check_output", side_effect=[raw,"test-boot\n"]):
            with self.assertRaisesRegex(ValueError,"invalid registry group"):
                replay.capture()


if __name__ == "__main__":
    unittest.main()
