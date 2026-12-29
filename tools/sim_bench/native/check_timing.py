# SPDX-License-Identifier: BSD-3-Clause
"""Check the compiled observers offline, without device lookup or input."""
import argparse
import json
from pathlib import Path
import subprocess


def check_swipe(row):
    if row["action"] != "swipe" or not row["ok"] or row["planned_ms"] != 240:
        raise ValueError("missing offline swipe")
    moves = row["moves"]
    if len(moves) != 11:
        raise ValueError("a scheduled move was omitted")
    last_send = previous = row["down_done_ms"]
    packets = 2
    # Accept skipped moves on a busy machine. Check the same 16.1 ms guard
    # as the sender, allowing for rounding when subtracting timestamps.
    for k, item in enumerate(moves, start=1):
        wake = item["wake_ms"]
        if not (item["due_ms"] == 20*k <= wake and previous <= wake):
            raise ValueError("invalid move schedule")
        if item["status"] == "sent":
            send, done = item["send_ms"], item["done_ms"]
            if not (wake < 240 and wake <= send <= done and send-last_send >= 16.09999):
                raise ValueError("packet timing is inconsistent")
            packets += 1
            last_send, previous = send, done
        else:
            if item["send_ms"] is not None or item["done_ms"] is not None:
                raise ValueError("skipped move reported as delivered")
            if item["status"] == "spacing":
                if wake >= 240 or wake-last_send > 16.10001:
                    raise ValueError("unexpected spacing skip")
            elif item["status"] != "late" or wake < 240:
                raise ValueError("unexpected move status")
            previous = wake
    if not (packets == row["packets"] and
            max(previous, 240) <= row["up_send_ms"] <= row["actual_ms"]+.0005):
        raise ValueError("inconsistent release or packet count")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("build_dir", type=Path)
    root = parser.parse_args().build_dir.resolve()
    subprocess.run([root/"screen_changes", "--check"], check=True, timeout=30)
    output = subprocess.check_output([root/"sim-input", "--check"], text=True, timeout=30)
    home, swipe = (json.loads(line) for line in output.splitlines() if line.startswith("{"))
    if home["action"] != "home" or not home["ok"] or "moves" in home:
        raise ValueError("unexpected home event")
    check_swipe(swipe)
    print("Offline polling and gesture timing checks passed. No device accessed.")
