#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-3-Clause
"""Compile Mesa's MAILBOX worker, submit path and Darwin pacing code with host fakes."""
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

pacing = {
    "STRUCTS": span(metal, "struct rn_wsi_metal_image {", "static inline bool rn_rect_eq("),
    "CONFIG": span(metal, "static void rn_wsi_configure_pacing(", "static void rn_wsi_layer_set_edr("),
    "CALLBACK": span(metal, "static int32_t rn_wsi_vblank_callback(", "static void rn_wsi_stop_display_link("),
    "PACING": span(metal, "static void rn_wsi_note_present(", "bool rn_wsi_metal_swapchain_shared_vram_supported("),
}
build = root / "build"
build.mkdir(exist_ok=True)
for name, snippets in (("wsi_mailbox", parts), ("wsi_pacing", pacing)):
    source = Path(__file__).with_name(name + "_test.c").read_text()
    for label, snippet in snippets.items():
        anchor = "/* " + label + " */"
        assert source.count(anchor) == 1, label
        source = source.replace(anchor, snippet)
    with tempfile.TemporaryDirectory(dir=build) as tmp:
        exe = Path(tmp) / name
        subprocess.run([*shlex.split(os.getenv("CC", "cc")), "-std=c11", "-Wall", "-Wextra",
                        "-Werror", "-pthread", "-Imesa-bridge/src", "-x", "c", "-", "-o", exe],
                       input=source, text=True, check=True, cwd=root, timeout=30)
        subprocess.run([exe], check=True, timeout=10, cwd=root)
