#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-3-Clause
"""Compile the actual Mesa patch's MAILBOX worker and submit path with host fakes."""
from pathlib import Path
import os
import shlex
import subprocess
import tempfile

root = Path(__file__).resolve().parents[2]
patch = root / "mesa-bridge/patches/0002-radv-darwin-metal-wsi.patch"
metal = (root / "mesa-bridge/src/wsi_common_darwin_metal.m").read_text()
added = "\n".join(line[1:] for line in patch.read_text().splitlines()
                  if line.startswith("+") and not line.startswith("+++"))


def span(body, first, end):
    start = body.index(first)
    return body[start:body.index(end, start + len(first))]


parts = {
    "ITEM": span(added, "#define WSI_METAL_ASYNC_QUEUE_CAP", "   VkIcdSurfaceBase *surface;"),
    "FIELDS": span(added, "   VkPresentModeKHR rn_present_mode;", "   if (wsi_chain->wsi->sw && chain->rn_swapchain)"),
    "ACQUIRE": span(metal, "static uint32_t find_available_image(", "int rn_wsi_metal_swapchain_acquire("),
    "RELEASE": span(metal, "int rn_wsi_metal_swapchain_release_image(", "int rn_wsi_metal_swapchain_set_present_mode("),
    "WORKER": span(added, "static void\nwsi_metal_mailbox_fail(", "   if (wsi_chain->wsi->sw && chain->rn_swapchain)"),
    "SUBMIT": span(added, "      const bool use_shared_vram = image->rn_pending_shared_vram;",
                   "\n      int st;\n      if (use_shared_vram)"),
    "INIT": span(added, '            const char *defer_env = getenv(', '            if (thrd_create('),
}
source = Path(__file__).with_suffix(".c").read_text()
for label, snippet in parts.items():
    anchor = "/* " + label + " */"
    assert source.count(anchor) == 1, label
    source = source.replace(anchor, snippet)
build = root / "build"
build.mkdir(exist_ok=True)
with tempfile.TemporaryDirectory(dir=build) as tmp:
    exe = Path(tmp) / "wsi_mailbox"
    subprocess.run([*shlex.split(os.getenv("CC", "cc")), "-std=c11", "-Wall", "-Wextra",
                    "-Werror", "-pthread", "-Imesa-bridge/src", "-x", "c", "-", "-o", exe],
                   input=source, text=True, check=True, cwd=root, timeout=30)
    subprocess.run([exe], check=True, timeout=10, cwd=root)
