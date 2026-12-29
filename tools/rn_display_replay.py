#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-3-Clause
"""Compare two RedNavi IORegistry plists or JSON snapshots. Replay is offline."""

import argparse
import json
from pathlib import Path
import plistlib
import subprocess
import sys
import time
from xml.parsers.expat import ExpatError

TARGETS = "navi33-render-targets"
PACING = "navi33-present-pacing"
SCAN = "navi33-scan-takeover"
DETAIL = ("native_evicted", "native_displaced", "native_other_seed", "native_absent",
          "native_held", "native_cpu_busy", "native_writing_busy", "native_overlap",
          "native_followers", "native_follower_latched", "native_out_of_order")
FIELDS = {
    TARGETS: ("native_planes", "native_requests", "pin_misses", "acquired", "native_acquired",
              "native_unobserved", "native_pin_misses", "native_va_mismatches", "native_blocked",
              "aborted", "refused", "native_ready", "native_presented", "native_latched"),
    PACING: ("cpu_flips", "cpu_written_bytes", "cpu_skipped_bytes", "cpu_repeats",
             "cpu_slot_waits", "new_frames", "repeat_2", "repeat_3_plus", "idle_gaps"),
    SCAN: ("requests", "latched", "superseded", "present_misses", "lease_misses", "async_fallbacks"),
}
IDENTITY = ("boot_session", "IORegistryEntryID", "fb-width", "fb-height", "fb-pitch",
            "fb-refresh", "fb-depth-index", "fb-current-mode")
ACCEL_BYTES = ("rednavi-accel2-framebuffer-bytes", "rednavi-accel2-rejected-bytes")
ACCEL = ("rednavi-accel2-dcn-flips", "rednavi-accel2-cpu-flips") + ACCEL_BYTES
TARGET_STATE = {"revoked": 1, "exclusive_enabled": 1, "awaiting_producer": 1, "unknown_hosts": 32,
                "direct_quarantined": 3}


def one_entry(value):
    if isinstance(value, list) and len(value) == 1:
        value = value[0]
    if not isinstance(value, dict):
        raise ValueError("expected one IORegistry entry")
    return value


def read_snapshot(path):
    raw = path.read_bytes()
    value = json.loads(raw) if raw.lstrip().startswith((b"{", b"[")) else plistlib.loads(raw)
    value = one_entry(value)
    if not any(key in value for key in FIELDS):
        raise ValueError(f"no RedNavi display counters in {path}")
    return value


def capture():
    """Explicit Mac-only option. Retain the counter subset, never the registry dump."""
    if sys.platform != "darwin":
        raise ValueError("--capture requires macOS")

    def registry(option, name):
        data = subprocess.check_output(["/usr/sbin/ioreg", "-a", "-r", "-l", "-d", "1", option, name],
                                       timeout=10)
        return one_entry(plistlib.loads(data))

    p4 = registry("-n", "RedNaviProbe")
    if SCAN not in p4:
        raise ValueError("missing scanout service")
    result = {key: p4[key] for key in IDENTITY if key in p4}
    # The macOS system Python 3.9 uses a per-process origin for monotonic_ns.
    # Before and after are usually captured by separate CLI invocations.
    result["host_ns"] = time.clock_gettime_ns(time.CLOCK_MONOTONIC)
    result["host_clock"] = "CLOCK_MONOTONIC"
    result["boot_session"] = subprocess.check_output(
        ["/usr/sbin/sysctl", "-n", "kern.bootsessionuuid"], text=True, timeout=10).strip()
    for group, fields in FIELDS.items():
        if group in p4:
            if not isinstance(p4[group], dict):
                raise ValueError(f"invalid registry group {group}")
            names = fields + (("epoch", *TARGET_STATE, *DETAIL) if group == TARGETS else ())
            result[group] = {k: p4[group][k] for k in names if k in p4[group]}
    try:
        accel = registry("-c", "RedNaviAccel2")
    except (OSError, ValueError, subprocess.SubprocessError, plistlib.InvalidFileException, ExpatError) as exc:
        print(f"Accel2 counters unavailable ({exc})", file=sys.stderr)
    else:
        result.update({key: accel[key] for key in ACCEL if key in accel})
        if "IORegistryEntryID" in accel:
            result["accel2_entry_id"] = accel["IORegistryEntryID"]
    return result


def unsigned(value, bits=64):
    return type(value) is int and 0 <= value < (1 << bits)


def compare(before, after):
    """Never subtract across an observed reset, mode switch or counter wrap."""
    missing, invalid, resets = [], [], []
    changes = {}
    states = {}
    for key in IDENTITY:
        if key not in before and key not in after:
            continue
        a, b = before.get(key), after.get(key)
        if key == "boot_session":
            valid = isinstance(a, str) and bool(a.strip()) and isinstance(b, str) and bool(b.strip())
        else:
            valid = unsigned(a) and unsigned(b)
        if not valid or a != b:
            resets.append(key)
    elapsed = None
    if before.get("host_clock") != after.get("host_clock"):
        resets.append("host_clock")
    if "host_ns" in before or "host_ns" in after:
        a, b = before.get("host_ns"), after.get("host_ns")
        if not unsigned(a) or not unsigned(b) or b <= a:
            resets.append("host_ns")
        elif "host_clock" not in resets:
            elapsed = b - a

    def delta(a, b, key, bits, reset_list):
        changes[key] = None
        if key not in a or key not in b:
            missing.append(key)
        elif not unsigned(a[key], bits) or not unsigned(b[key], bits):
            invalid.append(key)
        elif b[key] < a[key]:
            reset_list.append(key)
        else:
            changes[key] = b[key] - a[key]

    for group, fields in FIELDS.items():
        a, b = before.get(group, {}), after.get(group, {})
        if not isinstance(a, dict) or not isinstance(b, dict):
            invalid.append(group)
            a = b = {}
        if group == TARGETS:
            for name, limit in TARGET_STATE.items():
                # These can decrease during normal recovery. Keep each end
                # of the observation window even if the epoch changed.
                states[name] = {}
                for side, sample in (("before", a), ("after", b)):
                    value = sample.get(name)
                    if name not in sample:
                        missing.append(f"{side}.{name}")
                    elif not unsigned(value, 32) or value > limit:
                        invalid.append(f"{side}.{name}")
                        value = None
                    states[name][side] = value
            for key in DETAIL:
                if key in a or key in b:
                    delta(a, b, key, 32, resets)
            if "epoch" in a or "epoch" in b:
                if (not unsigned(a.get("epoch"), 32) or not unsigned(b.get("epoch"), 32)
                        or not a["epoch"] or a["epoch"] != b["epoch"]):
                    resets.append("epoch")
        for key in fields:
            delta(a, b, key, 64 if group == PACING else 32, resets)
    if resets:
        # Even an increasing value could be from a restarted instance.
        changes = dict.fromkeys(changes)
    accel_resets = []
    if "accel2_entry_id" in before or "accel2_entry_id" in after:
        a, b = before.get("accel2_entry_id"), after.get("accel2_entry_id")
        if not unsigned(a) or not unsigned(b) or a != b:
            accel_resets.append("accel2_entry_id")
    for key in ACCEL:
        delta(before, after, key, 64 if key in ACCEL_BYTES else 32, accel_resets)
    if resets or accel_resets:
        changes.update(dict.fromkeys(ACCEL))

    latched = changes["native_latched"]
    # Retain numeric deltas in stripped legacy files, but a bare counter
    # pair without even a boot or service identity cannot prove residency.
    identified = not resets and bool(before.get("boot_session") or before.get("IORegistryEntryID"))
    native = "unknown" if latched is None or not identified else "confirmed" if latched > 0 else "none"
    check = None
    written, skipped, flips = (changes[k] for k in ("cpu_written_bytes", "cpu_skipped_bytes", "cpu_flips"))
    if (before.get("fb-width"), before.get("fb-height"), before.get("fb-pitch")) == (1920, 1080, 7680):
        if None not in (written, skipped, flips):
            check = written + skipped == flips * 8294400
    return {
        "native_latch": native,
        "identified_window": identified,
        "delta": changes,
        "target_state": states,
        "interval_ns": elapsed if not resets else None,
        "cpu_1080p_accounting_ok": check,
        # Do not add independently sampled Accel2 stores to P4's bytes.
        "accel2_sampled_fields": [key for key in ACCEL if changes[key] is not None],
        "missing": missing,
        "invalid": invalid,
        "reset_or_change": resets + accel_resets,
    }


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("snapshots", type=Path, nargs="*", metavar="SNAPSHOT")
    parser.add_argument("--capture", action="store_true", help="read one counter snapshot on macOS")
    parser.add_argument("--require-native", action="store_true",
                        help="exit 1 unless native_latched increased in a comparable window")
    args = parser.parse_args(argv)
    if args.capture:
        if args.snapshots or args.require_native:
            parser.error("--capture takes no replay options")
    elif len(args.snapshots) != 2:
        parser.error("supply BEFORE and AFTER, or --capture")
    try:
        report = capture() if args.capture else compare(*(read_snapshot(p) for p in args.snapshots))
    except (OSError, ValueError, subprocess.SubprocessError, plistlib.InvalidFileException, ExpatError) as exc:
        print(f"cannot read display evidence: {exc}", file=sys.stderr)
        return 2
    print(json.dumps(report, sort_keys=True, indent=2))
    return int(args.require_native and report["native_latch"] != "confirmed")


if __name__ == "__main__":
    sys.exit(main())
