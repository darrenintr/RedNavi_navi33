# SPDX-License-Identifier: BSD-3-Clause
import json
import unittest

from swipes import analyze, load_actions


def stream(*events):
    return {"n": len(events), "events_ms": list(events)}


class SwipeTests(unittest.TestCase):
    def setUp(self):
        self.lcd = dict(start_epoch_s=5, duration_ms=1500, truncated=False, surface_swaps=0,
                        grid=dict(lost_lcd=False, skipped=0, samples=8),
                        fingerprint=stream(100, 916, 931), damage=stream(120, 248, 300),
                        duplicates=stream(155, 248), seed_poll_gaps_ms=[[80, 115], [900, 950]])
        self.swipe = dict(action="swipe", ok=True, epoch_s=5, up_send_ms=1000, actual_ms=1010,
                          moves=[dict(status="sent", send_ms=128), dict(status="spacing")],
                          packets=3)

    def test_boundaries_and_overlap(self):
        text = json.dumps({"action": "home"}) + "\n" + json.dumps(self.swipe)
        row = analyze(self.lcd, load_actions(text))["swipes"][0]
        self.assertEqual((row["index"], row["first_ms"], row["skipped_moves"]), (1, 100, 1))
        onset, gap, release = row["gaps_over_25ms"]
        self.assertEqual((onset["phase"], onset["gap_ms"]), ("onset", 100))
        self.assertEqual(gap, dict(phase="between_changes", from_ms=100, gap_ms=816,
                                   moves_sent=1, damage=3, duplicates=2, poll_overlap_ms=31))
        self.assertEqual((release["phase"], release["gap_ms"]), ("release", 69))

    def test_no_motion_and_legacy_telemetry(self):
        del self.lcd["seed_poll_gaps_ms"], self.swipe["moves"], self.swipe["up_send_ms"]
        self.lcd["fingerprint"] = stream()
        row = analyze(self.lcd, load_actions(json.dumps([self.swipe])))["swipes"][0]
        self.assertIsNone(row["first_ms"])
        gap, = row["gaps_over_25ms"]
        self.assertEqual((gap["phase"], gap["gap_ms"]), ("no_change", 1010))
        self.assertIsNone(gap["moves_sent"])
        self.assertIsNone(gap["poll_overlap_ms"])

    def test_invalid_capture(self):
        for change in (dict(truncated=True), dict(fingerprint=stream(800, 100)),
                       dict(seed_poll_gaps_ms=[[15, 35], [30, 60]])):
            with self.assertRaises(ValueError):
                analyze({**self.lcd, **change}, [self.swipe])
        for change in (dict(ok=False), dict(packets=4), dict(epoch_s=6)):
            with self.assertRaises(ValueError):
                analyze(self.lcd, [{**self.swipe, **change}])

    def test_keep_whole_uninterrupted_gap_across_release(self):
        self.swipe.update(up_send_ms=922)
        wait = dict(action="wait", epoch_s=5.923)
        row = analyze(self.lcd, [self.swipe, wait])["swipes"][0]
        self.assertEqual(row["changes"], 2)
        self.assertEqual(row["across_release"], dict(from_ms=916, gap_ms=15,
                                                       after_release_ms=9, poll_overlap_ms=15))
        for actions in ([self.swipe, wait, dict(action="home", epoch_s=5.925)],
                        [dict(self.swipe, up_send_ms=931)],
                        [dict(self.swipe, up_send_ms=250)]):
            self.assertIsNone(analyze(self.lcd, actions)["swipes"][0]["across_release"])


if __name__ == "__main__":
    unittest.main()
