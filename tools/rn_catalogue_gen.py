#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-3-Clause
# Copyright (c) 2026 Helemen7 and RedNavi contributors
"""Generate tests/catalogue/catalogue.json, the machine-readable conformance catalogue.

The host cases come from the root Makefile host and display test recipes.
The other lanes use curated cases with the same invocations as their scripts.

Classification of kind (positive/negative/boundary/randomized/concurrency) for host
binaries is a documented heuristic: the generator scans the test source for the
patterns in KIND_PATTERNS.  Human-curated cases carry their kinds verbatim.  The
heuristic is a coverage description, not a claim about what a test proves; the
oracle field says how a result is checked.

Run: python3 tools/rn_catalogue_gen.py [--check]
  --check   regenerate in memory and fail if the committed catalogue differs
"""

import json
import os
import re
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
OUT = os.path.join(ROOT, "tests", "catalogue", "catalogue.json")

AREAS = {
    "metal-api": "Metal frontend selectors, descriptors, encoders, pipeline state and reflection",
    "air": "AIR bitcode translation, compiler ABI and cache identity",
    "spirv": "SPIR-V structural validity of compiler output",
    "memory": "Allocation, VM/GART, VRAM pools, suballocation and cache budgets",
    "rendering": "Attachments, formats, blending, depth/stencil, MSAA, copies and reads",
    "compute": "Dispatch geometry, threadgroup memory, indirect dispatch and push constants",
    "sync": "Events, fences, encoder/queue ordering, cancellation and completion",
    "resource-lifetime": "Root/view/alias lifetime, IOSurface identity and generation, purge and reuse",
    "display": "Modes, scanout, vblank, compositor pixels and display handoff",
    "video": "Codec bitstreams, decode session lifecycle and plane layout",
    "abi": "UAPI layout/versioning, bridge wire contract and translator ABI",
    "kernel-bringup": "Host-modeled probe, firmware, ASIC/IP and boot-ladder contracts",
    "services": "SMU mailbox/telemetry/governor, interrupts and power services",
    "admission": "Client admission, authorization and policy surface",
}

LANES = {
    "host": {
        "evidence": "E1",
        "description": "Pure host contract tests; no GPU, no Metal, macOS or Linux.",
        "ci": True,
        "command": "make test",
    },
    "metal-host": {
        "evidence": "E1",
        "description": "rn_vk/plug-in logic exercised on a macOS host with the mock or null backend; no GPU required.",
        "ci": True,
    },
    "software-vulkan": {
        "evidence": "E2",
        "description": "Real Vulkan execution on a CPU ICD (SwiftShader) including synthetic AIR translation; never touches a card.",
        "ci": False,
        "requires_env": ["RN_SWIFTSHADER_ICD", "RN_AIR_TRANSLATOR_DIR", "RN_AIR_PINNED_TRANSLATOR_DIR"],
        "script": "scripts/test_metal_software_vulkan.sh",
    },
    "hardware-offscreen": {
        "evidence": "E3",
        "description": "RX 7600 executing offscreen Metal/Vulkan through the plug-in; no scanout, no WindowServer interaction.",
        "ci": False,
        "gate": "machine with org.rednavi.Navi33P4 loaded; never on CI runners",
    },
    "hardware-integration": {
        "evidence": "E4",
        "description": "Display compositing, mixed clients, repeated boots. Manual bench execution with rollback EFI present.",
        "ci": False,
        "gate": "manual",
    },
}

ORACLES = {
    "invariant": "Host-modeled contract invariants asserted inside the test",
    "cpu-reference": "Exact comparison against a CPU-computed expectation",
    "pixel-exact": "Exact pixel/color comparison of rendered output",
    "spirv-val": "SPIR-V validator (tools/air_spirv_validate.c or external spirv-val)",
    "self-check": "Internal consistency assertions; no independent oracle",
    "vulkan-differential": "Same workload compared across software and hardware Vulkan",
    "none-negative": "The case is itself a negative test; correct refusal is the expectation",
}

# Name-pattern classification of the host binaries.  First match wins for the area;
# kinds accumulate from every matching rule plus the source scan below.
AREA_RULES = [
    (r"^rn_vm_region_cache|^rn_host_import_share|^rn_host_budget", "memory"),
    (r"^rn_sync_order|^rn_gfx_prio|^rn_client_wait|^rn_submission_lookup|^wsi_mailbox_test$", "sync"),
    (r"^scanout_rows|^rn_surface_rows|^rn_target_transport|^rn_display_replay|^rn_frame_stats", "display"),
    (r"^navi33_(render_target|bound_targets|target_binding|present_pacing)", "display"),
    (r"^rn_accel2_metal_gate|^rn_verify_navi33_deploy", "admission"),
    (r"^rn_surface_writers", "resource-lifetime"),
    (r"^rn_video_shared_surface|^rn_video_client", "video"),
    (r"^rn_uapi_contract_test$|^refresh_patch$|^rn_build_inputs|^rn_ffmpeg_manifest", "abi"),
    (r"^navi33_vm|^rn_va_ranges|^dma_pages|^navi33_gart|^navi33_vram|^navi33_visible_pool|^navi33_allocator|^rn_image_cache", "memory"),
    (r"^navi33_smu|^navi33_gov_activity|^navi33_gfxoff|^navi33_pm_suspend", "services"),
    (r"^navi33_irq", "services"),
    (r"^navi33_dcn|^navi33_modeset|^navi33_fb|^rn_fb_interrupts|^mode_regs|^edid|^navi33_vbios_display|^rn_dcn_lab", "display"),
    (r"^navi33_shared_surface|^rn_share", "resource-lifetime"),
    (r"^navi33_probe_admission|^navi33_xnu_access|^rn_identity_review|^rn_desktop_admission|^rn_pr_evidence|^rn_upstream_intake|^rn_test_admission|^rn_gpu_client_policy|^rn_admission", "admission"),
    (r"^rn_queue_hang_policy|^navi33_hang_recovery", "sync"),
    (r"^rn_vk_video|^rn_gva_bitstream", "video"),
    (r"^compat", "kernel-bringup"),
    (r"^asic|^navi33_m4_asic|^navi33_mmhub302|^navi33_facts|^navi33_dev_info|^navi33_address_spaces", "kernel-bringup"),
    (r"^navi33_p|^navi33_bootstrap|^navi33_runtime|^navi33_linux_boot_parity|^navi33_rlc|^navi33_mp1|^mes_", "kernel-bringup"),
    (r"^navi33_late_provider_open_audit|^navi33_fw_pri_dma_owner|^navi33_gc_queue_bringup", "kernel-bringup"),
]

# Source patterns describe coverage. Each test's own assertions determine success.
KIND_PATTERNS = [
    ("negative", re.compile(r"reject|malformed|invalid|refuse|denied|deny|EINVAL|must not|must fail|negative", re.I)),
    ("boundary", re.compile(r"boundary|overflow|underflow|align|clamp|edge|max_|_max|min_|_min|zero|empty", re.I)),
    ("randomized", re.compile(r"\brand\b|random|srand|fuzz|seed", re.I)),
    ("concurrency", re.compile(r"pthread|concurrent|thread", re.I)),
]

# Explicit kind/oracle overrides where the heuristic is known to mislead.
OVERRIDES = {
    "rn_uapi_contract_test": {"kinds": ["positive", "boundary"], "oracle": "invariant"},
    "navi33_probe_admission_test": {"kinds": ["positive", "negative", "boundary"], "oracle": "invariant"},
    "mes_runtime_reject_test": {"kinds": ["negative"], "oracle": "invariant"},
    "rn_vk_video_test": {"kinds": ["positive", "negative", "boundary"], "oracle": "cpu-reference"},
}


def extract_host_cases():
    """Read both portable host recipes without executing Make or requiring an SDK."""
    binaries = {}
    entries = []
    active = False
    with open(os.path.join(ROOT, "Makefile")) as makefile:
        for line in makefile:
            if not line.startswith("\t"):
                if line.strip() and not line.startswith(("#", "ifeq ", "ifneq ", "ifdef ", "ifndef ", "else", "endif")):
                    active = line.startswith(("test:", "test-display-host:"))
                continue
            if not active:
                continue
            command = line.strip()
            binary = re.match(r"(?:\./build/|\$\(DISPLAY_OUT\)/|\$\(call host_cpp,)([\w-]+)", command)
            if binary:
                binaries[binary[1]] = None
            elif command.startswith("python3 "):
                name = re.search(r"(?:-p '?|(?:tests/host|mesa-bridge|tools)/)(\w+)\.py", command)
                if not name:
                    raise ValueError("unrecognized Python host test: " + command)
                # The original catalogue used a positional ID for the lint command.
                stem = "invocation44" if name[1] == "rn_repo_lint" else name[1]
                entries.append((stem, command))
    return list(binaries), entries


def area_for(name):
    for pat, area in AREA_RULES:
        if re.match(pat, name):
            return area
    return "kernel-bringup"


def source_for(name):
    for ext in (".cpp", ".c", ".m"):
        p = os.path.join(ROOT, "tests", "host", name + ext)
        if os.path.exists(p):
            return p
    return None


def kinds_for(name, src):
    if name in OVERRIDES:
        return list(OVERRIDES[name]["kinds"])
    kinds = {"positive"}
    text = ""
    if src:
        with open(src, errors="replace") as source:
            text = source.read()
        # Some executables share their assertion suite in a local test header.
        for header in re.findall(r'^#include "(\w+_test\.h)"', text, re.M):
            with open(os.path.join(os.path.dirname(src), header), errors="replace") as shared:
                text += "\n" + shared.read()
    for kind, pat in KIND_PATTERNS:
        if pat.search(text):
            kinds.add(kind)
    order = ["positive", "negative", "boundary", "randomized", "concurrency"]
    return [k for k in order if k in kinds]


def oracle_for(name):
    if name in OVERRIDES:
        return OVERRIDES[name].get("oracle", "invariant")
    return "invariant"


def host_cases():
    binaries, entries = extract_host_cases()
    cases = []
    for b in binaries:
        src = source_for(b)
        # Foundation-only tests are built conditionally on Darwin. Keep the
        # portable host lane runnable on Linux and the catalogue deterministic.
        objc = src and src.endswith(".m")
        stem = b[:-5] if b.endswith("_test") else b
        cases.append({
            "id": ("metalhost." + stem.replace("_", "-")) if objc else "host." + stem,
            "area": area_for(b),
            "kinds": kinds_for(b, src),
            "oracle": oracle_for(b),
            "lane": "metal-host" if objc else "host",
            "run": {"shell": f"make build/{b} && ./build/{b}"} if objc else {"binary": "build/" + b},
            "timeout_seconds": 60,
            "expected": "pass",
            "classification_basis": "name-pattern and source scan" if b not in OVERRIDES else "curated override",
        })
    emitted = set()
    for i, (stem, line) in enumerate(entries):
        cid = "host.py." + stem
        if cid in emitted:
            cid = "host.py.invocation%d" % i
        emitted.add(cid)
        cases.append({
            "id": cid,
            "area": area_for(stem or ""),
            "kinds": ["positive", "negative"],
            "oracle": "invariant",
            "lane": "host",
            "run": {"shell": line},
            "timeout_seconds": 120,
            "expected": "pass",
            "classification_basis": "python invocation of the make test recipe, verbatim",
        })
    return binaries, cases


# ---- curated lanes -------------------------------------------------------

def preflight_cases():
    """Parse the `run <name>` invocations of scripts/rn_metal_preflight.sh."""
    path = os.path.join(ROOT, "scripts", "rn_metal_preflight.sh")
    cases = []
    if not os.path.exists(path):
        return cases
    area_map = [
        (r"^vulkan", "memory"), (r"^compute", "compute"), (r"^blit", "rendering"),
        (r"^(events|gpu-fences|hazard-graph|shared-buffer-handoff|texture-dependency)", "sync"), (r"^function-constants", "metal-api"),
        (r"^external-buffer", "memory"), (r"^texture|^cube", "rendering"),
        (r"^resource-heaps", "memory"), (r"^asset-reuse", "resource-lifetime"),
        (r"^client-texture", "resource-lifetime"), (r"^iosurface", "resource-lifetime"),
        (r"^frames-in-flight", "sync"), (r"^depth|^metal-attachments", "rendering"),
        (r"^compositor", "display"),
    ]
    def emit(name, basis):
        area = "metal-api"
        for pat, a in area_map:
            if re.match(pat, name):
                area = a
                break
        kinds = ["positive"]
        oracle = "pixel-exact" if area in ("display", "rendering") else "self-check"
        if name == "hazard-graph":
            kinds.extend(("randomized", "concurrency"))
            oracle = "cpu-reference"
        if name == "shared-buffer-handoff":
            kinds.extend(("negative", "concurrency"))
            oracle = "cpu-reference"
        if name == "texture-dependency":
            kinds.append("concurrency")
            oracle = "pixel-exact"
        if "concurrent" in name:
            kinds.append("concurrency")
        if "damage" in name or "noreuse" in name or "audit" in name:
            kinds.append("negative")
        cases.append({
            "id": "hw.offscreen." + name,
            "area": area,
            "kinds": kinds,
            "oracle": oracle,
            "lane": "hardware-offscreen",
            "run": {"preflight": name},
            "timeout_seconds": 120,
            "expected": "pass",
            "classification_basis": basis,
        })
    seen = set()
    for line in open(path):
        m = re.match(r"\s*run ([A-Za-z0-9_-]+) ", line)
        if m and m.group(1) not in seen:
            seen.add(m.group(1))
            emit(m.group(1), "curated; invocation parsed from scripts/rn_metal_preflight.sh")
    # The shell loop expands these at runtime; the names are fixed by the script's profile list.
    for name in ("texture-pressure-mixed", "texture-pressure-active", "texture-pressure-resize",
                 "texture-pressure-concurrent"):
        if name not in seen:
            emit(name, "curated; runtime expansion of the texture-pressure loop and the concurrent pair in scripts/rn_metal_preflight.sh")
    return cases


def software_vulkan_cases():
    """Parse the `echo "== <name>` sections of scripts/test_metal_software_vulkan.sh."""
    path = os.path.join(ROOT, "scripts", "test_metal_software_vulkan.sh")
    cases = []
    if not os.path.exists(path):
        return cases
    area_map = [
        (r"^(composite|display-pipe|caret-field|caret-damage)$", "display"),
        (r"^metal-(?:archive|native-dynamic|icb|io)$", "metal-api"),
        (r"visibility|heap-requirements", "memory"), (r"hazard-graph|buffer-blits|texture-dependency", "sync"),
        (r"surface-cache-owner|shared-publish-failure|atlas-updates|surface-writeback", "resource-lifetime"),
        (r"inline-execute", "air"), (r"^fetch", "rendering"),
        (r"air-fetch", "air"), (r"metal-fetch", "air"), (r"metal-msaa", "air"),
        (r"compute-grid|linked-compute", "air"), (r"depth-compare", "air"), (r"kernel-facts", "air"),
        (r"msaa", "rendering"), (r"depth", "rendering"), (r"ordered-fetch", "rendering"),
    ]
    seen = set()
    for line in open(path):
        m = re.match(r'echo "== ([A-Za-z0-9_-]+)', line)
        if not m:
            continue
        name = m.group(1)
        if name in seen:
            continue
        seen.add(name)
        area = "rendering"
        for pat, a in area_map:
            if re.match(pat, name):
                area = a
                break
        kinds = ["positive"]
        if name == "hazard-graph":
            kinds.extend(("randomized", "concurrency"))
        if name in ("atlas-updates", "surface-writeback"):
            kinds.append("boundary")
        if name == "buffer-blits":
            kinds.extend(("boundary", "negative"))
        if name in ("texture-dependency", "metal-io", "metal-icb"):
            kinds.extend(("negative", "concurrency"))
        if name == "shared-publish-failure" or "unavailable" in name or "unreported" in line:
            kinds = ["negative"]
        if name in ("storage-image", "metal-archive", "metal-native-dynamic"):
            kinds = ["positive", "negative"]
        cases.append({
            "id": "swvk." + name,
            "area": area,
            "kinds": kinds,
            "oracle": "cpu-reference",
            "lane": "software-vulkan",
            "run": {"software_vulkan": name},
            "timeout_seconds": 180,
            "expected": "pass",
            "classification_basis": "curated; section parsed from scripts/test_metal_software_vulkan.sh",
        })
    return cases


def metal_host_cases():
    entries = [
        ("metalhost.pipeline-trace", "metal-api", ["positive", "negative", "concurrency"], "self-check",
         "mock frame ring, fence ordering, quarantine, recovery and IOSurface damage; python trace audit",
         "make test-metal-pipeline"),
        ("metalhost.descriptor-pool", "metal-api", ["positive", "negative", "boundary"], "self-check",
         "descriptor pool reuse and cache on/off", "make test-metal-descriptor-pool"),
        ("metalhost.descriptor-array", "metal-api", ["positive", "boundary"], "self-check",
         "descriptor array writes", "make test-metal-descriptor-array"),
        ("metalhost.command-lifecycle", "sync", ["positive", "negative", "concurrency"], "self-check",
         "command buffer state machine with RN_MTL_ASYNC_FRAMES", "make test-metal-command-lifecycle"),
        ("metalhost.hang", "sync", ["negative"], "self-check",
         "hang policy state machine", "make test-metal-hang"),
        ("metalhost.bridge-mock", "abi", ["positive", "negative"], "invariant",
         "IOKit bridge against mock replies", "make -C mesa-bridge check-host"),
        ("metalhost.air-spirv-validator", "spirv", ["positive", "negative", "boundary"], "spirv-val",
         "the validator accepts valid and rejects malformed SPIR-V", "make test-air-spirv-validator"),
        ("metalhost.air-cache", "air", ["positive", "negative"], "invariant",
         "loaded compiler UUID, compute sidecars and prewarmed cache isolation", "make test-air-cache"),
        ("metalhost.air-sim-resource-cache", "air", ["positive", "negative", "concurrency"], "invariant",
         "CoreSimulator opt-in process-local AIR compute-resource memory cache", "make test-air-sim-resource-cache"),
        ("metalhost.wsi-darwin-metal", "display", ["positive", "negative", "boundary"], "invariant",
         "Windowed CAMetalLayer/IOSurface WSI swapchain lifecycle and FIFO/MAILBOX/IMMEDIATE presentation",
         "make test-wsi-darwin-metal"),
    ]
    cases = []
    for cid, area, kinds, oracle, desc, cmd in entries:
        cases.append({
            "id": cid,
            "area": area,
            "kinds": kinds,
            "oracle": oracle,
            "lane": "metal-host",
            "run": {"shell": cmd},
            "timeout_seconds": 600,
            "expected": "pass",
            "classification_basis": "curated",
            "notes": desc,
        })
    return cases


def integration_cases():
    entries = [
        ("hw.integration.desktop-preflight", "display", ["positive"], "pixel-exact",
         "34-check offscreen preflight on the live desktop driver, includes compositor pixel checks",
         "make test-metal-desktop", "manual on the RX 7600 bench; never in CI"),
        ("hw.integration.window-compositor", "display", ["positive"], "pixel-exact",
         "a real window composited by the running WindowServer",
         "make test-window-compositor", "GUI session of the bench machine"),
        ("hw.integration.indirect-dispatch", "compute", ["positive"], "cpu-reference",
         "GPU-validated indirect dispatch: dispatchThreadgroupsWithIndirectBuffer is checked inside the RN_COMPUTE_TEST case",
         "covered by hw.offscreen.compute (mtl_init_harness.m indirect block); no separate invocation exists",
         "documentation entry; do not execute"),
    ]
    cases = []
    for cid, area, kinds, oracle, desc, cmd, gate in entries:
        cases.append({
            "id": cid,
            "area": area,
            "kinds": kinds,
            "oracle": oracle,
            "lane": "hardware-integration",
            "run": {"shell": cmd},
            "timeout_seconds": 900,
            "expected": "pass",
            "classification_basis": "curated",
            "gate": gate,
            "notes": desc,
        })
    return cases


def main():
    binaries, hosts = host_cases()
    cases = hosts + metal_host_cases() + software_vulkan_cases() + preflight_cases() + integration_cases()
    catalogue = {
        "schema": "rednavi-conformance/1",
        "generated_by": "tools/rn_catalogue_gen.py",
        "areas": AREAS,
        "lanes": LANES,
        "oracles": ORACLES,
        "cases": cases,
    }
    text = json.dumps(catalogue, indent=2, sort_keys=False) + "\n"
    if "--check" in sys.argv:
        existing = open(OUT).read() if os.path.exists(OUT) else ""
        if existing != text:
            print("catalogue.json is stale; run python3 tools/rn_catalogue_gen.py", file=sys.stderr)
            return 1
        print("catalogue.json is up to date (%d cases)" % len(cases))
        return 0
    os.makedirs(os.path.dirname(OUT), exist_ok=True)
    with open(OUT, "w") as f:
        f.write(text)
    print("wrote %s: %d cases (%d host binaries)" % (OUT, len(cases), len(binaries)))
    return 0


if __name__ == "__main__":
    sys.exit(main())
