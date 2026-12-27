#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-3-Clause
# Copyright (c) 2026 Helemen7 and RedNavi contributors
"""Stage the CPU-only ICD outside the bundles. Each binary also verifies the device."""
import argparse
import os
from pathlib import Path
import subprocess
import tempfile

parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument("icd", type=Path)
parser.add_argument("test", choices=["rn_fsr314_test", "rn_fsr314_vulkan_test"])
args = parser.parse_args()
icd = args.icd.resolve()
if icd.name != "libvk_swiftshader.dylib" or not icd.is_file():
    parser.error("Set RN_SWIFTSHADER_ICD to libvk_swiftshader.dylib")
root = Path(__file__).resolve().parents[1] / "build/fsr314"
with tempfile.TemporaryDirectory(dir=root, prefix="cpu.") as directory:
    (Path(directory) / "libvulkan_radeon.dylib").symlink_to(icd)
    result = subprocess.run([root / args.test], env=dict(os.environ, RN_VK_DIR=directory,
                                                         RN_AIR_TRANSLATOR_DIR=directory))
    raise SystemExit(result.returncode)
