#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-3-Clause
# Copyright (c) 2026 Helemen7 and RedNavi contributors
"""Executable pre-staging verifier for librn_air2spirv.dylib builds.

Replaces the manual pre-staging checklist previously maintained in prose:
1. Install name is @rpath/librn_air2spirv.dylib with no build-tree or personal paths.
2. Required ABI v2/v3 C symbols are exported (nm -gU).
3. Optional codesign --verify --strict check.
4. SHA-256 matches a pinned hash in Makefile when --check-makefile is given.

Usage:
  python3 tools/rn_air_verify.py /path/to/librn_air2spirv.dylib [--makefile Makefile] [--require-signed]
"""

import argparse
import hashlib
import os
import re
import subprocess
import sys

REQUIRED_EXPORTS = (
    "rn_air_abi_version",
    "rn_air_abi_layout_v1",
    "rn_air_cache_only_supported",
    "rn_air_free",
    "rn_air_set_vk_device",
    "rn_air_translate_stage",
    "rn_air_translate_stage_fc",
    "rn_air_translate_stage_tg",
    "rn_air_translate_stage_rp",
)

ABI_V4_EXPORTS = (
    "rn_air_identity_constants_v1",
    "rn_air_semantics_version_v1",
    "rn_air_supported_vk_features_v1",
    "rn_air_ycbcr_texture_word_v1",
    "rn_air_texture_handle_flags_v1",
    "rn_air_sampler_word_v1",
    "rn_air_translate_graphics_stage_v1",
    "rn_air_translate_render_resources_v1",
    "rn_air_translate_tessellation_pipeline_v1",
    "rn_air_translate_mesh_pipeline_v1",
    "rn_air_translate_tile_pipeline_v1",
)

BAD_PATH_RE = re.compile(r"(/Users/(?!Shared\b)|/private/tmp/|target/release/|target/debug/)")
HASH_LINE_RE = re.compile(r"^\s*RN_AIR_[A-Z0-9_]*HASH\s*(?:\?=|:=|=)\s*([0-9a-f]{64})\b", re.MULTILINE)


def verify_otool_output(otool_text):
    errors = []
    lines = [l.strip() for l in otool_text.splitlines() if l.strip()]
    if not lines:
        return ["otool -L produced no output"]
    # First dependency line after "<path>:" is the library's own install name (otool -D / -L).
    body = lines[1:] if lines[0].endswith(":") else lines
    if not body or not body[0].startswith("@rpath/librn_air2spirv.dylib"):
        errors.append("install name must be @rpath/librn_air2spirv.dylib (got %r)" % (body[0] if body else ""))
    for line in body:
        m = BAD_PATH_RE.search(line)
        if m:
            errors.append("otool -L contains build-machine or personal path: %s" % line)
    return errors


def verify_nm_output(nm_text, required=REQUIRED_EXPORTS):
    exported = set()
    for line in nm_text.splitlines():
        parts = line.strip().split()
        if not parts:
            continue
        sym = parts[-1]
        if sym.startswith("_"):
            sym = sym[1:]
        exported.add(sym)
    missing = [s for s in required if s not in exported]
    if missing:
        return ["missing required exported symbols: %s" % ", ".join(missing)]
    return []


def extract_makefile_hashes(makefile_text):
    return set(HASH_LINE_RE.findall(makefile_text))


def verify_dylib(path, makefile_path=None, require_signed=False, require_abi_v4=False):
    errors = []
    if not os.path.isfile(path):
        return ["file not found: %s" % path]

    otool = subprocess.run(["otool", "-L", path], capture_output=True, text=True, check=False)
    if otool.returncode != 0:
        errors.append("otool -L failed: %s" % otool.stderr.strip())
    else:
        errors.extend(verify_otool_output(otool.stdout))

    nm = subprocess.run(["nm", "-gU", path], capture_output=True, text=True, check=False)
    if nm.returncode != 0:
        errors.append("nm -gU failed: %s" % nm.stderr.strip())
    else:
        req = REQUIRED_EXPORTS + (ABI_V4_EXPORTS if require_abi_v4 else ())
        errors.extend(verify_nm_output(nm.stdout, required=req))

    if require_signed:
        cs = subprocess.run(["codesign", "--verify", "--strict", path], capture_output=True, text=True, check=False)
        if cs.returncode != 0:
            errors.append("codesign --verify --strict failed: %s" % cs.stderr.strip())

    with open(path, "rb") as fp:
        digest = hashlib.sha256(fp.read()).hexdigest()
    if makefile_path:
        with open(makefile_path, encoding="utf-8", errors="replace") as fp:
            mk_text = fp.read()
        pins = extract_makefile_hashes(mk_text)
        if digest not in pins:
            errors.append("sha256 %s is not pinned in %s" % (digest, makefile_path))

    return errors


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("dylib", help="Path to librn_air2spirv.dylib")
    parser.add_argument("--makefile", help="Verify dylib SHA-256 is pinned in Makefile")
    parser.add_argument("--require-signed", action="store_true", help="Require valid codesign signature")
    parser.add_argument("--abi-v4", action="store_true", help="Require Identity-Domain ABI v4 exports")
    args = parser.parse_args(argv)

    errors = verify_dylib(args.dylib, makefile_path=args.makefile, require_signed=args.require_signed, require_abi_v4=args.abi_v4)
    if errors:
        for err in errors:
            print("rn-air-verify: %s" % err, file=sys.stderr)
        return 1
    print("rn-air-verify: OK (%s)" % args.dylib)
    return 0


if __name__ == "__main__":
    sys.exit(main())
