# SPDX-License-Identifier: BSD-3-Clause
import json
import unittest

from check_timing import check_swipe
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

    def test_epoch_alignment_at_both_edges(self):
        self.lcd.update(start_epoch_s=1700000000)
        for offset in (100, 200):  # float cancellation in opposite directions
            with self.subTest(offset=offset):
                action = dict(action="swipe", ok=True, epoch_s=1700000000 + offset / 1000,
                              up_send_ms=1000, actual_ms=1001)
                self.lcd.update(duration_ms=offset + 1000,
                                fingerprint=stream(offset, offset + 25, offset + 1000))
                row = analyze(self.lcd, [action])["swipes"][0]
                self.assertEqual((row["first_ms"], row["changes"]), (0, 2))
                self.assertIsNone(row["across_release"])
                self.assertEqual([g["phase"] for g in row["gaps_over_25ms"]], ["release"])
                json.dumps(row, allow_nan=False)

    def test_inclusive_tail_unless_another_action_starts(self):
        self.lcd.update(duration_ms=1130, fingerprint=stream(990, 1130))
        row = analyze(self.lcd, [self.swipe])["swipes"][0]
        self.assertEqual(row["across_release"]["after_release_ms"], 130)
        following = dict(action="home", epoch_s=6.13)
        self.assertIsNone(analyze(self.lcd, [self.swipe, following])["swipes"][0]["across_release"])

    def test_account_for_initial_seed_and_failed_sample(self):
        self.lcd["grid"].update(samples=6, skipped=1)
        self.lcd["seed"] = stream(99, 154, 247, 400, 915, 930)
        self.assertEqual(analyze(self.lcd, [self.swipe])["skipped_samples"], 1)
        for broken in (dict(seed=stream(99, 154, 247, 915, 930)), dict(duplicates=stream(155)),
                       dict(fingerprint=stream(100, 100, 931)), dict(duplicates=stream(100, 248))):
            with self.subTest(broken=broken), self.assertRaises(ValueError):
                analyze(dict(self.lcd, **broken), [self.swipe])

    def test_last_seed_read_cannot_extend_the_window(self):
        self.lcd["grid"].update(samples=3)
        self.lcd.update(duration_ms=1050, max_seed_poll_ms=2, seed=stream(915, 1050.001),
                        fingerprint=stream(916, 1050.002), duplicates=stream(),
                        seed_poll_gaps_ms=[])
        row, = analyze(self.lcd, [self.swipe])["swipes"]
        self.assertEqual((row["changes"], row["across_release"]), (1, None))
        with self.assertRaises(ValueError):
            analyze(self.lcd, [dict(self.swipe, up_send_ms=1050.001, actual_ms=1051)])
        with self.assertRaises(ValueError):
            analyze(dict(self.lcd, seed=stream(915, 1053)), [self.swipe])

    def test_complete_schedule_and_offline_check(self):
        moves = [dict(due_ms=t, wake_ms=t, status="sent", send_ms=t, done_ms=t + 1)
                 for t in range(20, 240, 20)]
        action = dict(self.swipe, planned_ms=240, down_done_ms=1, up_send_ms=240.0035,
                      actual_ms=240.003, packets=13, moves=moves)
        check_swipe(action)
        row, = analyze(self.lcd, [action])["swipes"]
        self.assertEqual(row["gaps_over_25ms"][0]["moves_sent"], 4)
        for changes in (dict(ok="false"), dict(actual_ms=.24), dict(actual_ms=float("inf")),
                        dict(moves=moves[:-1], packets=12), dict(moves=moves[::-1]),
                        dict(down_done_ms=-1), dict(up_send_ms=240.003501)):
            bad = dict(action, **changes)
            with self.subTest(changes=changes):
                with self.assertRaises(ValueError):
                    check_swipe(bad)
                with self.assertRaises(ValueError):
                    analyze(self.lcd, [bad])

    def test_fractional_schedule_and_stalled_sender(self):
        moves = [dict(due_ms=21.5, wake_ms=22, status="sent", send_ms=22, done_ms=23),
                 dict(due_ms=43, wake_ms=100, status="late", send_ms=None, done_ms=None)]
        action = dict(self.swipe, planned_ms=64.5, down_done_ms=1, up_send_ms=101,
                      actual_ms=102, moves=moves)
        row, = analyze(self.lcd, [action])["swipes"]
        self.assertEqual(row["skipped_moves"], 1)
        with self.assertRaises(ValueError):
            check_swipe(action)  # --check still requires exactly 240 ms
        action["epoch_s"] = 5.5
        for following in (dict(action="tap", epoch_s=5.55), dict(action, epoch_s=5.1)):
            with self.assertRaises(ValueError):
                analyze(self.lcd, [action, following])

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
