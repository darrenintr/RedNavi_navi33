#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-3-Clause
"""Overlap the initial widget service launch with a dedicated iOS simulator boot."""
import argparse
from concurrent.futures import ThreadPoolExecutor
import json
import os
import subprocess
import sys
import threading
import time
import uuid

SIMCTL = ["/usr/bin/xcrun", "simctl"]


def check_device(udid, state):
    data = json.loads(subprocess.check_output(SIMCTL + ["list", "devices", "-j"], timeout=15))
    matches = [d for runtime, group in data["devices"].items()
               if runtime.startswith("com.apple.CoreSimulator.SimRuntime.iOS-")
               for d in group if d["udid"] == udid and d.get("isAvailable")]
    if len(matches) != 1 or matches[0]["state"] != state:
        raise ValueError(f"Expected one available iOS simulator in state {state} for {udid}")


def request_widgets(udid):
    # Never pass -k. If the system already started chronod, leave it running.
    # Missing services on other runtimes can fall back to on-demand startup.
    try:
        proc = subprocess.run(SIMCTL + ["spawn", udid, "launchctl", "kickstart", "-p",
                                      "user/foreground/com.apple.chronod"],
                              text=True, capture_output=True, timeout=12)
    except (OSError, subprocess.TimeoutExpired):
        return None
    pid = proc.stdout.strip()
    return int(pid) if not proc.returncode and pid.isdecimal() and int(pid) > 1 else None


def boot(udid, early=False, *, overlap_ms=None):
    if overlap_ms is not None and (early or type(overlap_ms) is not int or overlap_ms <= 0):
        raise ValueError("Choose one widget launch mode and a positive offset in milliseconds")
    check_device(udid, "Shutdown")
    cancelled = threading.Event()
    start = time.monotonic()

    def request():
        if overlap_ms is not None:
            remaining = start + overlap_ms / 1000 - time.monotonic()
            if cancelled.wait(max(0, remaining)):
                return None, None
        sent = round((time.monotonic() - start) * 1000, 2)
        return sent, request_widgets(udid)

    with ThreadPoolExecutor(max_workers=1) as pool:
        # A slow simctl boot can consume most of the useful head start. Keep
        # the request off the critical path and skip it if boot finishes first.
        widget = pool.submit(request) if overlap_ms is not None else None
        try:
            subprocess.run(SIMCTL + ["boot", udid], check=True, timeout=60)
            if early:
                widget = pool.submit(request)
            subprocess.run(["/usr/bin/open", "-g", "-a", "Simulator", "--args",
                            "-CurrentDeviceUDID", udid], check=True, timeout=10)
            subprocess.run(SIMCTL + ["bootstatus", udid], check=True, timeout=120)
            elapsed = time.monotonic() - start
        finally:
            cancelled.set()
        # bootstatus can also end when a device shuts down during boot.
        check_device(udid, "Booted")
        sent, pid = widget.result() if widget else (None, None)
    return dict(udid=udid, bootstatus_s=round(elapsed, 3), early_request=widget is not None,
                widget_request_ms=sent, chronod_pid=pid)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--udid", required=True, type=uuid.UUID)
    timing = parser.add_mutually_exclusive_group()
    timing.add_argument("--early-widgets", action="store_true",
                        help="request chronod when simctl boot returns")
    timing.add_argument("--widgets-at-ms", type=int,
                        help="request chronod this many milliseconds after starting simctl boot")
    args = parser.parse_args()
    if sys.platform != "darwin" or os.geteuid() == 0:
        parser.error("Run as the local simulator owner on macOS")
    try:
        result = boot(str(args.udid).upper(), args.early_widgets, overlap_ms=args.widgets_at_ms)
    except (ValueError, subprocess.SubprocessError, OSError) as exc:
        parser.error(str(exc))
    if result["early_request"] and result["chronod_pid"] is None:
        print("Early request unavailable, using normal widget startup", file=sys.stderr)
    print(json.dumps(result))


if __name__ == "__main__":
    main()
