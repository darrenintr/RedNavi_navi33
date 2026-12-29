# SPDX-License-Identifier: BSD-3-Clause
import json
import subprocess
import threading
import unittest
from unittest.mock import patch

import boot_ui as b

UDID = "A0000000-0000-0000-0000-000000000001"


def devices(state="Shutdown", runtime="iOS-26-5", available=True):
    name = "com.apple.CoreSimulator.SimRuntime." + runtime
    return json.dumps({"devices": {name: [dict(udid=UDID, state=state, isAvailable=available)]}})


class BootTests(unittest.TestCase):
    @patch("boot_ui.subprocess.run")
    @patch("boot_ui.subprocess.check_output")
    def test_requires_shutdown_guest(self, inventory, run):
        for case in [devices("Booted"), devices(available=False), devices(runtime="watchOS-26-5"),
                     devices().replace(UDID, "another")]:
            inventory.return_value = case
            with self.assertRaises(ValueError):
                b.boot(UDID, True)
        run.assert_not_called()

    @patch("boot_ui.subprocess.run")
    @patch("boot_ui.subprocess.check_output")
    def test_never_restart_or_change_preferences(self, inventory, run):
        inventory.side_effect = [devices(), devices("Booted")]
        run.return_value = subprocess.CompletedProcess([], 0, "123\n")
        result = b.boot(UDID, True)
        self.assertEqual(result["chronod_pid"], 123)
        self.assertCountEqual([call.args[0] for call in run.call_args_list], [
            b.SIMCTL + ["boot", UDID],
            b.SIMCTL + ["spawn", UDID, "launchctl", "kickstart", "-p",
                        "user/foreground/com.apple.chronod"],
            ["/usr/bin/open", "-g", "-a", "Simulator", "--args", "-CurrentDeviceUDID", UDID],
            b.SIMCTL + ["bootstatus", UDID],
        ])

    @patch("boot_ui.time")
    @patch("boot_ui.subprocess.run")
    @patch("boot_ui.subprocess.check_output")
    def test_control_time_and_bootstatus_timeout(self, inventory, run, clock):
        inventory.side_effect = [devices(), devices("Booted"), devices()]
        clock.monotonic.side_effect = [100, 102.3456, 200]
        self.assertEqual(b.boot(UDID), dict(udid=UDID, bootstatus_s=2.346,
                                           early_request=False, widget_request_ms=None,
                                           chronod_pid=None))
        run.side_effect = [None, None, subprocess.TimeoutExpired("bootstatus", 120)]
        with self.assertRaises(subprocess.TimeoutExpired):
            b.boot(UDID)
        run.assert_called_with(b.SIMCTL + ["bootstatus", UDID], check=True, timeout=120)

    @patch("boot_ui.subprocess.run")
    def test_service_unavailable(self, run):
        run.side_effect = [subprocess.CompletedProcess([], 1, "123"),
                           subprocess.CompletedProcess([], 0, "unavailable"),
                           subprocess.TimeoutExpired("launchctl", 12)]
        for _ in range(3):
            self.assertIsNone(b.request_widgets(UDID))

    @patch("boot_ui.subprocess.run")
    @patch("boot_ui.subprocess.check_output")
    def test_interrupted_control_boot(self, inventory, run):
        inventory.return_value = devices()
        with self.assertRaises(ValueError):
            b.boot(UDID, False)
        self.assertFalse(any("spawn" in c.args[0] for c in run.call_args_list))

    @patch("boot_ui.subprocess.run")
    @patch("boot_ui.subprocess.check_output")
    def test_request_can_overlap_boot(self, inventory, run):
        inventory.side_effect = [devices(), devices("Booted")]
        requested = threading.Event()

        def command(cmd, **kwargs):
            if "boot" in cmd:
                self.assertTrue(requested.wait(2))
            elif "spawn" in cmd:
                self.assertNotIn("-k", cmd)
                self.assertEqual(cmd[3], UDID)
                requested.set()
            return subprocess.CompletedProcess(cmd, 0, "812\n")

        run.side_effect = command
        result = b.boot(UDID, overlap_ms=5)
        self.assertEqual(result["chronod_pid"], 812)
        self.assertGreaterEqual(result["widget_request_ms"], 5)
        self.assertEqual(sum("spawn" in c.args[0] for c in run.call_args_list), 1)

    @patch("boot_ui.subprocess.run")
    @patch("boot_ui.subprocess.check_output")
    def test_no_late_request_after_finish_or_failure(self, inventory, run):
        inventory.side_effect = [devices(), devices("Booted"), devices()]
        result = b.boot(UDID, overlap_ms=60000)
        self.assertIsNone(result["widget_request_ms"])
        run.side_effect = subprocess.CalledProcessError(1, "boot")
        with self.assertRaises(subprocess.CalledProcessError):
            b.boot(UDID, overlap_ms=60000)
        self.assertFalse(any("spawn" in c.args[0] for c in run.call_args_list))

    def test_conflicting_or_invalid_schedule(self):
        for opts in (dict(early=True, overlap_ms=620), dict(overlap_ms=-1), dict(overlap_ms=0)):
            with self.assertRaises(ValueError):
                b.boot(UDID, **opts)


if __name__ == "__main__":
    unittest.main()
