#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-3-Clause
# Copyright (c) 2026 Helemen7 and RedNavi contributors
"""Staged macOS desktop UI Metal admission audit and rollout verifier.

Verifies lockstep parity across:
  1. RedNaviMTL/allowlist.txt (packaged bundle allowlist)
  2. RedNaviMTL/compute.m (compiled sandbox fallback allowed[])
  3. tests/policy/process_identity.json (PI-014 review registry)

Optionally audits macOS desktop UI system .metallib files offline through
build/air_batch and prints the safe staged RX 7600 rollout/rollback checklist.
"""

import argparse
import collections
import json
import os
import re
import struct
import subprocess
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
DEFAULT_ALLOWLIST = os.path.join(ROOT, "RedNaviMTL", "allowlist.txt")
DEFAULT_COMPUTE = os.path.join(ROOT, "RedNaviMTL", "compute.m")
DEFAULT_REGISTRY = os.path.join(ROOT, "tests", "policy", "process_identity.json")

# Processes that must stay out of the default allowlist until dedicated safety
# and rendering gates pass (root/auth login surfaces and CoreImage-heavy agents).
SAFETY_EXCLUDED_PROCESSES = (
    "loginwindow",
    "SecurityAgent",
    "efilogin-helper",
    "Installer Progress",
    "WallpaperAgent",
)

# Tier-1 core macOS desktop UI processes verified against macOS 15.8.2.
TIER1_DESKTOP_UI_PROCESSES = (
    "Finder",
    "Dock",
    "com.apple.dock.extra",
    "DockHelper",
    "ControlCenter",
    "NotificationCenter",
    "Spotlight",
    "System Settings",
    "Terminal",
    "WindowManager",
)

# System .metallib files exercised by macOS core desktop UI frameworks.
DESKTOP_UI_METALLIBS = (
    "/System/Library/Frameworks/QuartzCore.framework/Versions/A/Resources/default.metallib",
    "/System/Library/PrivateFrameworks/SkyLight.framework/Versions/A/Resources/SkyLightShaders.air64.metallib",
    "/System/Library/PrivateFrameworks/RenderBox.framework/Versions/A/Resources/default.metallib",
    "/System/Library/PrivateFrameworks/CoreUI.framework/Versions/A/Resources/default.metallib",
    "/System/Library/Frameworks/SwiftUI.framework/Versions/A/Resources/default.metallib",
    "/System/Library/Frameworks/SwiftUICore.framework/Versions/A/Resources/default.metallib",
    "/System/Library/Frameworks/CoreImage.framework/Versions/A/CoreImage.metallib",
    "/System/Library/Frameworks/CoreImage.framework/Versions/A/Resources/default.metallib",
    "/System/Library/Frameworks/CoreImage.framework/Versions/A/Resources/coreui_archive.metallib",
    "/System/Library/Frameworks/CoreImage.framework/Versions/A/Resources/ci_stdlib.metallib",
    "/System/Library/Frameworks/CoreImage.framework/Versions/A/Resources/ci_filters.metallib",
    "/System/Library/Frameworks/Metal.framework/Versions/A/Resources/default.metallib",
    "/System/Library/Frameworks/CoreDisplay.framework/Versions/A/Resources/default.metallib",
    "/System/Library/Frameworks/ImageIO.framework/Versions/A/Resources/default.metallib",
    "/System/Library/Frameworks/VideoToolbox.framework/Versions/A/Resources/default.metallib",
)

METALLIB_TYPE_NAMES = {
    0: "vertex",
    1: "fragment",
    2: "kernel",
    3: "extern",
    4: "visible",
    5: "stitchable",
    6: "intersection",
    7: "mesh",
    8: "object",
}

MAX_ADMISSION_BYTES = 32 * 1024
MAX_ADMISSION_LINE = 127


def parse_allowlist_file(path):
    """Parse allowlist.txt using the same bounded rules as rn_admission.c."""
    with open(path, "rb") as f:
        raw = f.read()
    errors = []
    if len(raw) > MAX_ADMISSION_BYTES:
        errors.append("allowlist exceeds %d-byte admission cap" % MAX_ADMISSION_BYTES)
    if b"\x00" in raw:
        errors.append("allowlist contains NUL byte")
    entries = []
    negations = []
    seen = set()
    for lineno, bline in enumerate(raw.split(b"\n"), 1):
        if bline.endswith(b"\r"):
            bline = bline[:-1]
        if b"\r" in bline:
            errors.append("line %d contains stray CR" % lineno)
            continue
        if len(bline) >= MAX_ADMISSION_LINE:
            errors.append("line %d exceeds %d-byte rn_admission line cap" % (lineno, MAX_ADMISSION_LINE - 1))
            continue
        line = bline.decode("utf-8", errors="strict")
        if not line or line.startswith("#"):
            continue
        if line.startswith("!"):
            if len(line) == 1:
                errors.append("line %d has bare '!' negation" % lineno)
                continue
            negations.append(line[1:])
            continue
        if line in seen:
            errors.append("line %d duplicates process %r" % (lineno, line))
        seen.add(line)
        entries.append(line)
    return entries, negations, errors


def parse_compute_fallback(path):
    """Extract static const char *const allowed[] from RedNaviMTL/compute.m."""
    with open(path, encoding="utf-8") as f:
        text = f.read()
    match = re.search(r"static\s+const\s+char\s*\*const\s+allowed\[\]\s*=\s*\{(.*?)\};", text, re.S)
    if not match:
        return [], ["could not find static const char *const allowed[] in %s" % path]
    body = re.sub(r"//.*", "", match.group(1))
    entries = re.findall(r'"([^"]+)"', body)
    errors = []
    seen = set()
    for name in entries:
        if name in seen:
            errors.append("compiled fallback duplicates process %r" % name)
        seen.add(name)
    return entries, errors


def parse_registry_pi014(path):
    """Extract PI-014 process list from tests/policy/process_identity.json."""
    with open(path, encoding="utf-8") as f:
        data = json.load(f)
    for entry in data.get("exceptions", []):
        if entry.get("id") == "PI-014":
            procs = entry.get("processes", [])
            errors = []
            seen = set()
            for name in procs:
                if name in seen:
                    errors.append("PI-014 duplicates process %r" % name)
                seen.add(name)
            return list(procs), errors
    return [], ["PI-014 not found in %s" % path]


def check_parity(allowlist_path=DEFAULT_ALLOWLIST, compute_path=DEFAULT_COMPUTE, registry_path=DEFAULT_REGISTRY):
    """Verify allowlist.txt, compute.m fallback, and PI-014 match exactly."""
    problems = []
    allow_entries, allow_negs, allow_errs = parse_allowlist_file(allowlist_path)
    comp_entries, comp_errs = parse_compute_fallback(compute_path)
    reg_entries, reg_errs = parse_registry_pi014(registry_path)
    problems.extend(allow_errs)
    problems.extend(comp_errs)
    problems.extend(reg_errs)

    allow_set = set(allow_entries)
    comp_set = set(comp_entries)
    reg_set = set(reg_entries)

    if allow_set != comp_set:
        only_allow = sorted(allow_set - comp_set)
        only_comp = sorted(comp_set - allow_set)
        if only_allow:
            problems.append("in allowlist.txt only: %s" % ", ".join(only_allow))
        if only_comp:
            problems.append("in compute.m fallback only: %s" % ", ".join(only_comp))

    if comp_set != reg_set:
        only_comp = sorted(comp_set - reg_set)
        only_reg = sorted(reg_set - comp_set)
        if only_comp:
            problems.append("in compute.m fallback but missing from PI-014: %s" % ", ".join(only_comp))
        if only_reg:
            problems.append("in PI-014 but missing from compute.m fallback: %s" % ", ".join(only_reg))

    for forbidden in SAFETY_EXCLUDED_PROCESSES:
        if forbidden in allow_set or forbidden in comp_set:
            problems.append("safety-excluded process %r must not be in default allowlist" % forbidden)

    return {
        "ok": not problems,
        "problems": problems,
        "allowlist_count": len(allow_entries),
        "fallback_count": len(comp_entries),
        "registry_count": len(reg_entries),
        "negations": allow_negs,
        "tier1_present": [p for p in TIER1_DESKTOP_UI_PROCESSES if p in allow_set],
        "tier1_missing": [p for p in TIER1_DESKTOP_UI_PROCESSES if p not in allow_set],
    }


def inspect_metallib_types(path):
    """Count function types in a thin or fat .metallib container (read-only)."""
    with open(path, "rb") as f:
        raw = f.read()
    data = raw
    if len(raw) >= 8 and raw[:4] == b"\xca\xfe\xba\xbe":
        nslices = struct.unpack_from(">I", raw, 4)[0]
        chosen = None
        for i in range(min(nslices, 32)):
            o = 8 + i * 20
            if o + 20 > len(raw):
                break
            _, _, off, size, _ = struct.unpack_from(">iiIII", raw, o)
            if off + size <= len(raw) and raw[off:off + 4] == b"MTLB":
                chosen = raw[off:off + size]
                break
        if chosen is None:
            return None
        data = chosen
    if len(data) < 0x58 or data[:4] != b"MTLB":
        return None
    fl_off, fl_size = struct.unpack_from("<QQ", data, 0x18)
    if fl_off + 4 > len(data) or fl_size > len(data) - fl_off - 4:
        return None
    cnt = struct.unpack_from("<I", data, fl_off)[0]
    p = fl_off + 4
    counts = collections.Counter()
    for _ in range(cnt):
        if p + 4 > len(data):
            break
        sz = struct.unpack_from("<I", data, p)[0]
        if sz < 8 or p + sz > len(data):
            break
        q, end = p + 4, p + sz
        ftype = None
        while end - q >= 4:
            tag = data[q:q + 4]
            if tag == b"ENDT":
                break
            if end - q < 6:
                break
            ln = struct.unpack_from("<H", data, q + 4)[0]
            q += 6
            if tag == b"TYPE" and ln >= 1 and q < end:
                ftype = data[q]
            q += ln
        counts[METALLIB_TYPE_NAMES.get(ftype, "type_%s" % ftype)] += 1
        p += sz
    return {"total": cnt, "types": dict(sorted(counts.items()))}


def parse_air_batch_output(text):
    """Parse summary counts and refusal buckets emitted by tools/air_batch.c."""
    summary = {
        "tried": 0,
        "validated_vertex": 0,
        "validated_fragment": 0,
        "validated_kernel": 0,
        "validated_total": 0,
        "invalid_spirv": 0,
        "buckets": [],
    }
    m = re.search(
        r"tried\s+(\d+):\s+validated\s+(\d+)\s+vertex,\s+(\d+)\s+fragment,\s+(\d+)\s+kernel;\s+(\d+)\s+failed external SPIR-V validation",
        text,
    )
    if m:
        summary["tried"] = int(m.group(1))
        summary["validated_vertex"] = int(m.group(2))
        summary["validated_fragment"] = int(m.group(3))
        summary["validated_kernel"] = int(m.group(4))
        summary["validated_total"] = (
            summary["validated_vertex"] + summary["validated_fragment"] + summary["validated_kernel"]
        )
        summary["invalid_spirv"] = int(m.group(5))
    for bm in re.finditer(r"^\s+(\d+)\s+x\s+(.+)$", text, re.M):
        summary["buckets"].append({"count": int(bm.group(1)), "reason": bm.group(2).strip()})
    return summary


def audit_metallibs(air_batch, vk_dir, spirv_val=None, paths=DESKTOP_UI_METALLIBS):
    """Run air_batch read-only against available desktop UI system metallibs."""
    env = os.environ.copy()
    env["RN_SPIRV_UNIFORM_BUFFER_STANDARD_LAYOUT"] = "1"
    if spirv_val:
        env["METAL2VULKAN_SPIRV_VAL"] = spirv_val
    results = []
    any_invalid = False
    for path in paths:
        if not os.path.isfile(path):
            results.append({"path": path, "present": False})
            continue
        meta = inspect_metallib_types(path)
        proc = subprocess.run(
            [air_batch, path, vk_dir],
            env=env,
            text=True,
            stdout=subprocess.PIPE,
            stderr=subprocess.STDOUT,
            timeout=120,
        )
        parsed = parse_air_batch_output(proc.stdout)
        if proc.returncode != 0 or parsed["invalid_spirv"] != 0:
            any_invalid = True
        results.append({
            "path": path,
            "present": True,
            "returncode": proc.returncode,
            "container": meta,
            "translation": parsed,
        })
    return {"ok": not any_invalid, "vk_dir": vk_dir, "libraries": results}


def format_rollout_checklist():
    return """Staged macOS Desktop UI Metal Admission Rollout Checklist (RX 7600)
====================================================================

Safety prerequisites (before touching any live desktop process):
  1. Keep SSH active and verify a recovery OpenCore EFI is available.
  2. Never overwrite /Library/GPUBundles/RedNaviMTLDriver.bundle directly; use
     scripts/rn_stage_mtl_bundle.sh so a timestamped backup is saved first.
  3. Confirm allowlist parity and host/metal-host conformance pass:
       python3 tools/rn_desktop_admission_audit.py --check-parity
       python3 tools/rn_identity_review.py --all
       python3 tools/rn_catalogue.py validate
       python3 tools/rn_catalogue.py run --lane metal-host

Stage 1 — Single-process opt-in smoke test (under rednavi_mtl_gate=1):
  Test processes one at a time via /Users/Shared/rednavi-on before deploying
  the expanded bundle allowlist, in ascending risk order:
    1) Terminal            (pure AppKit + QuartzCore)
    2) Finder              (AppKit + QuartzCore + CoreUI)
    3) Dock + DockHelper + com.apple.dock.extra + WindowManager
                           (SkyLight + QuartzCore Space-swipe & tiling)
    4) ControlCenter + NotificationCenter + Spotlight + System Settings
                           (AppKit + QuartzCore + SwiftUI/RenderBox)
  After launching/relaunching each process:
    - Inspect `log stream --level debug --predicate 'subsystem == "org.rednavi.metal"'` for:
        * zero "rn_stub ... audited=0" hits
        * zero unexpected "failed" / "refused" / "quarantine" messages
    - Inspect ioreg -rn RedNaviProbe for healthy VMID/GART headroom:
        * vm_active, vmid_evictions, vmid_tainted == 0, fail == 0

Stage 2 — Deploy Tier-1 allowlist bundle (rednavi_mtl_gate=1):
  - Stage the signed bundle containing the expanded RedNaviMTL/allowlist.txt.
  - Exercise Space swipe, Mission Control, Dock magnification, Spotlight search,
    ControlCenter sliders, NotificationCenter, Finder QuickLook/scrolling,
    System Settings navigation, and Terminal scrolling at 100 Hz.

Instant per-process rollback (no reboot, keeps WindowServer + browsers on GPU):
  Option A (dedicated bounded deny file, overrides allowlist AND gate=2):
    printf '%s\\n' '<ProcessName>' >> /Users/Shared/rednavi-deny
  Option B (inline negation in /Users/Shared/rednavi-on):
    printf '!%s\\n' '<ProcessName>' >> /Users/Shared/rednavi-on
  Then relaunch only the affected process (e.g., killall <ProcessName>).

Full emergency rollback (disables Metal for all processes on next launch):
  touch /Users/Shared/rednavi-off

Stage 3 — Gate criteria before flipping rednavi_mtl_gate=2 (global Metal):
  Do NOT flip rednavi_mtl_gate=2 by default until all of the following hold:
    1) AIR stitched libraries (newLibraryWithStitchedDescriptor:) implemented
       or verified safe for CoreImage-heavy daemons (WallpaperAgent, simctl,
       sips, iconservicesagent, screencaptureui).
    2) Built-in default exclusions or verified software fallback for auth/boot
       daemons (loginwindow, SecurityAgent, efilogin-helper, Installer Progress)
       and ImageIO HDR/XDR ArgumentBufferTextures kernels.
    3) RenderBox custom/resolve fragment shader gaps (LinkedFunction /
       fragment push constants in uber_resolve_fragment) verified harmless or
       implemented for SwiftUI apps with custom Metal effects.
    4) Multi-client VMID/GART soak verified under >20 concurrent persistent
       desktop daemons without GART host-import exhaustion or VMID taint.
"""


def library_display_name(path):
    parts = path.split(os.sep)
    for part in parts:
        if part.endswith(".framework") or part.endswith(".app"):
            return "%s/%s" % (part, os.path.basename(path))
    return os.path.basename(path)


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--check-parity", action="store_true", help="verify allowlist.txt, compute.m fallback, and PI-014 parity")
    parser.add_argument("--audit-metallibs", action="store_true", help="run read-only offline AIR translation audit on system UI metallibs")
    parser.add_argument("--checklist", action="store_true", help="print staged RX 7600 rollout and instant rollback checklist")
    parser.add_argument("--air-batch", default=os.path.join(ROOT, "build", "air_batch"), help="path to built air_batch binary")
    parser.add_argument("--vk-dir", default=os.environ.get("RN_VK_DIR", "/Library/GPUBundles/RedNaviMTLDriver.bundle/Contents/Resources/vk"), help="directory containing librn_air2spirv.dylib")
    parser.add_argument("--spirv-val", default=os.environ.get("METAL2VULKAN_SPIRV_VAL", ""), help="optional path to spirv-val executable")
    parser.add_argument("--json-out", help="optional path to write JSON report")
    args = parser.parse_args(argv)

    if not (args.check_parity or args.audit_metallibs or args.checklist):
        args.check_parity = True

    report = {}
    rc = 0

    if args.check_parity:
        parity = check_parity()
        report["parity"] = parity
        if parity["ok"]:
            print(
                "admission parity: OK (%d entries across allowlist.txt, compute.m, PI-014; %d/%d Tier-1 desktop UI present)"
                % (parity["allowlist_count"], len(parity["tier1_present"]), len(TIER1_DESKTOP_UI_PROCESSES))
            )
        else:
            rc = 1
            for p in parity["problems"]:
                print("admission parity: FAIL: %s" % p, file=sys.stderr)

    if args.audit_metallibs:
        if not os.path.isfile(args.air_batch):
            print("metallib audit: missing air_batch binary at %s (build with: make OUT=build build/air_batch)" % args.air_batch, file=sys.stderr)
            return 2
        if not os.path.isfile(os.path.join(args.vk_dir, "librn_air2spirv.dylib")):
            print("metallib audit: missing librn_air2spirv.dylib in %s" % args.vk_dir, file=sys.stderr)
            return 2
        audit = audit_metallibs(args.air_batch, args.vk_dir, args.spirv_val or None)
        report["metallib_audit"] = audit
        for item in audit["libraries"]:
            if not item["present"]:
                print("  [missing] %s" % item["path"])
                continue
            tr = item["translation"]
            types = item["container"]["types"] if item["container"] else {}
            print(
                "  %-52s tried=%3d ok=%3d invalid=%d types=%s"
                % (library_display_name(item["path"]),
                   tr["tried"], tr["validated_total"], tr["invalid_spirv"], types)
            )
            for b in tr["buckets"]:
                print("      %3dx %s" % (b["count"], b["reason"]))
        if not audit["ok"]:
            rc = 1

    if args.checklist:
        print(format_rollout_checklist())

    if args.json_out:
        with open(args.json_out, "w", encoding="utf-8") as f:
            json.dump(report, f, indent=2)

    return rc


if __name__ == "__main__":
    sys.exit(main())
