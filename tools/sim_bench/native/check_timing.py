# SPDX-License-Identifier: BSD-3-Clause
"""Check the compiled observers offline, without device lookup or input."""
import argparse
from decimal import Decimal
import json
from math import isfinite
from pathlib import Path
import subprocess


def number(value):
    if type(value) not in (int, float) or not isfinite(value) or value < 0:
        raise ValueError("invalid timestamp")
    # Keep the serialized clock values exact until the final report.
    return Decimal(str(value))


def check_swipe(row):
    if row["action"] != "swipe" or row["ok"] is not True or row["planned_ms"] != 240:
        raise ValueError("missing offline swipe")
    check_moves(row)


def check_moves(row):
    """Validate the schedule emitted by sim-input for any complete swipe."""
    planned = number(row["planned_ms"])
    moves = row["moves"]
    steps = len(moves) + 1
    if not 60 <= planned <= 5000 or steps != int(planned / 20):
        raise ValueError("invalid swipe duration or missing scheduled move")
    last_send = previous = number(row["down_done_ms"])
    sent = []
    # Accept skipped moves on a busy machine. Check the same 16.1 ms guard
    # as the sender, allowing for rounding when subtracting timestamps.
    for k, item in enumerate(moves, start=1):
        wake, due = number(item["wake_ms"]), number(item["due_ms"])
        # Both planned and due are printed to the nearest nanosecond.
        if abs(due - planned * k / steps) >= Decimal("0.000001") or wake < max(previous, due):
            raise ValueError("invalid move schedule")
        if item["status"] == "sent":
            send, done = number(item["send_ms"]), number(item["done_ms"])
            if not (wake < planned and wake <= send <= done
                    and send - last_send >= Decimal("16.09999")):
                raise ValueError("packet timing is inconsistent")
            sent.append(send)
            last_send, previous = send, done
        else:
            if item["send_ms"] is not None or item["done_ms"] is not None:
                raise ValueError("skipped move reported as delivered")
            if item["status"] == "spacing":
                if wake >= planned or wake - last_send > Decimal("16.10001"):
                    raise ValueError("unexpected spacing skip")
            elif item["status"] != "late" or wake < planned:
                raise ValueError("unexpected move status")
            previous = wake
    release = number(row["up_send_ms"])
    if (type(row["packets"]) is not int or len(sent) + 2 != row["packets"]
            or not max(previous, planned) <= release <= number(row["actual_ms"]) + Decimal("0.0005")):
        raise ValueError("inconsistent release or packet count")
    return sent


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
