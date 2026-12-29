# SPDX-License-Identifier: BSD-3-Clause
"""Offline tests for the paired analyze.py report and compact log."""
from copy import deepcopy
from datetime import datetime, timedelta, timezone
import unittest

if __package__:
    from .check_cold_scroll import check
else:
    from check_cold_scroll import check


def event(second, start, pid=42, scene="com.apple.mobilecal-ABC", request="0xff", error=0):
    action = (f"Got FBSSceneSnapshotRequestTypePerform ({request})" if start
              else f"Snapshot request ({request}) complete with error: {error}")
    return (f"2026-12-28 21:02:{second:02d}.100 Df SpringBoard[{pid}:{'a' if start else 'b'}] "
            f"[com.apple.SpringBoard:SceneSnapshots] <requestor> [sceneID:{scene}] {action}\n")


class ColdScrollTest(unittest.TestCase):
    def setUp(self):
        def utc(second):
            return datetime(2026, 12, 28, 21, 2, second).astimezone(timezone.utc).isoformat()

        self.lines = [event(12, True), event(13, False)]
        self.window = dict(section="scroll", run=1, drift_ms=-.2, gaps=[],
                           begin_utc=utc(5), end_utc=utc(35))
        self.scroll = dict(callback_ms=dict(n=1800, maximum=17.3), link_ms=dict(n=1800),
                           cpu_ms=dict(n=1801), work_ms=dict(n=1801), callback_hz=60, over_25ms=0)
        self.report = dict(host=dict(section="scroll", runs=1, recording=False), included_runs=1,
                           excluded_external_recordings=[], windows=[self.window], scroll=self.scroll)

    def test_pass_at_threshold(self):
        self.scroll["callback_ms"]["maximum"] = 25
        result = check(self.report, self.lines)
        self.assertEqual(result["status"], "PASS")
        self.assertEqual(result["snapshot_ms"], [1000])

    def test_any_slow_indicator_fails(self):
        for field in ("maximum", "counter", "gap"):
            report = deepcopy(self.report)
            if field == "maximum":
                report["scroll"]["callback_ms"]["maximum"] = 25.001
            elif field == "counter":
                report["scroll"]["over_25ms"] = 1
            else:
                report["windows"][0]["gaps"] = [dict(gap_ms=750)]
            self.assertEqual(check(report, self.lines)["status"], "FAIL")

    def test_missing_intervals_with_and_without_a_measured_gap(self):
        self.scroll.update(callback_hz=1757 / 30, callback_ms=dict(n=1757, maximum=18),
                           link_ms=dict(n=1757), cpu_ms=dict(n=1758), work_ms=dict(n=1758))
        with self.assertRaisesRegex(ValueError, "60 Hz"):
            check(self.report, self.lines)
        self.scroll["callback_ms"]["maximum"] = 750
        self.scroll["over_25ms"] = 1
        self.window["gaps"] = [dict(gap_ms=750)]
        self.assertEqual(check(self.report, self.lines)["status"], "FAIL")

    def test_missing_trigger_is_inconclusive_even_with_slow_callbacks(self):
        self.scroll["over_25ms"] = 1
        for lines in ([], self.lines[:1], self.lines[1:], self.lines[::-1],
                      [event(4, True), event(8, False)], [event(33, True), event(35, False)],
                      [event(12, True), event(13, False, error=1)],
                      [event(12, True), event(13, False, pid=10)],
                      [event(12, True), event(13, False, request="0xaa")],
                      [event(12, True), event(13, False, scene="com.apple.mobilecal-DEF")],
                      [event(12, True, scene="other"), event(13, False, scene="other")]):
            with self.subTest(lines=lines), self.assertRaisesRegex(ValueError, "snapshot"):
                check(self.report, lines)

    def test_clock_must_be_reliable(self):
        for invalid in (dict(drift_ms=1), dict(drift_ms=-1), dict(drift_ms=float("nan")),
                        dict(drift_ms=None), dict(begin_utc=None), dict(end_utc=None),
                        dict(begin_utc="2026-12-28T21:02:05")):
            with self.subTest(invalid=invalid), self.assertRaises(ValueError):
                check(dict(self.report, windows=[dict(self.window, **invalid)]), self.lines)

    def test_incomplete_or_pooled_data(self):
        for invalid in (dict(link_ms=dict(n=1799)), dict(cpu_ms=dict(n=1800)),
                        dict(callback_hz=59), dict(over_25ms=-1)):
            with self.subTest(invalid=invalid), self.assertRaises(ValueError):
                check(dict(self.report, scroll=dict(self.scroll, **invalid)), self.lines)
        for invalid in (dict(included_runs=2), dict(windows=[]), dict(windows=[self.window] * 2)):
            with self.subTest(invalid=invalid), self.assertRaises(ValueError):
                check(dict(self.report, **invalid), self.lines)
        end = datetime.fromisoformat(self.window["end_utc"])
        self.window["end_utc"] = (end - timedelta(seconds=1)).isoformat()
        self.scroll["callback_hz"] = 1800 / 29
        with self.assertRaisesRegex(ValueError, "30 s"):
            check(self.report, self.lines)


if __name__ == "__main__":
    unittest.main()
