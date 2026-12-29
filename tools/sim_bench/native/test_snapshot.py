# SPDX-License-Identifier: BSD-3-Clause
import unittest
from datetime import datetime

from snapshot import measure


class SnapshotTest(unittest.TestCase):
    def setUp(self):
        prefix = (" Df SpringBoard[101:beef] [com.apple.SpringBoard:SceneSnapshots] "
                  "<SBSceneSnapshotRequestor> [sceneID:com.apple.mobilecal-ABCDE] ")
        self.lines = [
            "2026-12-28 12:00:00.400" + prefix +
            "Got FBSSceneSnapshotRequestTypePerform (0x123)",
            "2026-12-28 12:00:00.500" + prefix +
            "Snapshot request (0x123) complete with error: 0",
        ]
        self.lcd = dict(start_epoch_s=datetime(2026, 12, 28, 12).timestamp(),
                        duration_ms=1200, max_poll_ms=2, truncated=0, surface_swaps=0,
                        grid=dict(lost_lcd=False, skipped=0),
                        damage=dict(events_ms=[200, 419, 475, 547], n=4),
                        fingerprint=dict(events_ms=[100, 916, 955], n=3))

    def test_stall_spanning_entire_snapshot(self):
        row = measure(self.lcd, self.lines)["snapshots"][0]
        self.assertEqual(row["fingerprint_max_ms"], 816)
        self.assertEqual(row["damage_max_ms"], 219)
        self.assertEqual(row["damage_gaps"], 3)

    def test_exact_first_and_last_sample(self):
        self.lines[0] = self.lines[0].replace("00.400", "00.100")
        self.lcd["damage"] = self.lcd["fingerprint"] = dict(n=2, events_ms=[100, 500])
        row, = measure(self.lcd, self.lines)["snapshots"]
        self.assertEqual((row["start_ms"], row["fingerprint_max_ms"]), (100, 400))

    def test_incomplete_evidence(self):
        for changes in (dict(surface_swaps=1), dict(truncated=True),
                        dict(damage=dict(n=1, events_ms=[420])),
                        dict(fingerprint=dict(n=2, events_ms=[100, 120])),
                        dict(fingerprint=dict(n=2, events_ms=[190, float("nan")]))):
            with self.subTest(changes=changes), self.assertRaises(ValueError):
                measure({**self.lcd, **changes}, self.lines)

    def test_reject_wrong_event(self):
        for original, alt in (("101", "102"), ("0x123", "0x321"),
                              ("ABCDE", "FFFFF"), ("error: 0", "error: 1")):
            with self.subTest(original=original), self.assertRaises(ValueError):
                measure(self.lcd, [self.lines[0], self.lines[1].replace(original, alt)])


if __name__ == "__main__":
    unittest.main()
