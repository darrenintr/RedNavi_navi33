# SPDX-License-Identifier: BSD-3-Clause
import unittest

from poster_reload import PRIDE, analyze


def event(second, op, verb="Starting reload operation", pid=4, bundle=PRIDE):
    return dict(processImagePath="/Applications/PosterBoard.app/PosterBoard",
                timestamp=f"2026-12-29 11:06:{second:02d}.120001+0800", processID=pid,
                eventMessage=f"(<PBFPosterExtensionReloadDescriptorsOperation:0x{op} "
                             f"{bundle}>)  {verb}")


class ReloadTests(unittest.TestCase):
    def test_failure_in_overlapping_requests(self):
        result = analyze([event(1, "a"), event(2, "b"),
                          event(3, "b", "Finished unsuccessfully"),
                          event(4, "a", "Finished SUCCESSFULLY")])
        self.assertEqual(result["status"], "FAILED")
        self.assertEqual((result["failures"], result["overlaps"]), (1, 1))
        self.assertEqual([row["duration_ms"] for row in result["operations"]], [1000, 3000])

    def test_overlapping_successes_and_pointer_reuse(self):
        result = analyze([event(1, 4), event(1, 4, pid=9), event(1, 5),
                          event(1, 9, bundle="other"), event(2, 4, "Finished SUCCESSFULLY"),
                          event(3, 5, "Finished SUCCESSFULLY"), event(4, 4, "Finished SUCCESSFULLY", 9),
                          event(5, 4), event(6, 4, "Finished SUCCESSFULLY")])
        self.assertEqual((result["status"], result["overlaps"]), ("COMPLETE", 1))

    def test_same_address_and_clock_across_log_formats(self):
        finish = event(2, "0A", "Finished SUCCESSFULLY")
        finish["timestamp"] = "2026-12-29 03:06:02.120001+00:00"
        result = analyze([event(1, "a"), finish])
        self.assertEqual(result["operations"][0]["duration_ms"], 1000)
        with self.assertRaises(ValueError):
            analyze([event(1, "a"), event(2, "0A")])

    def test_invalid_operation_identity(self):
        for row in (None, event(1, 0), event(1, 1, pid=None), event(1, 1, pid=True)):
            with self.subTest(row=row), self.assertRaises(ValueError):
                analyze([row])

    def test_incomplete_or_invalid_evidence(self):
        for events in ([], [event(3, 1)], [event(3, 1, "Finished SUCCESSFULLY")]):
            self.assertEqual(analyze(events)["status"], "INCONCLUSIVE")
        for events in ([event(3, 1), event(1, 2)], [event(1, 1), event(2, 1)]):
            with self.assertRaises(ValueError):
                analyze(events)


if __name__ == "__main__":
    unittest.main()
