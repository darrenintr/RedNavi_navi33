#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-3-Clause
# Copyright (c) 2026 Helemen7 and RedNavi contributors
"""Build a fixed set of FSR 3.1.4 pipelines from AMD's external SDK 1.1.4 checkout."""

import argparse
from pathlib import Path
import re
import shutil
import struct
import subprocess
import tempfile


REVISION = "c6efa6bf7f2027b3ec94f28578bb5965eabb9e55"
PASSES = ("prepare_inputs", "luma_pyramid", "shading_change_pyramid", "shading_change",
          "prepare_reactivity", "luma_instability", "accumulate")
FORMATS = {"r8": "R8Unorm", "r16f": "R16Float", "rg16f": "RG16Float", "rgba16f": "RGBA16Float",
           "r32ui": "R32Uint", "rgba32f": "RGBA32Float", "r8ui": "R8Uint",
           "rg16i": "RG16Sint", "r32f": "R32Float"}
FLOW = {"PREPARE_LUMA": "prepare_luma_pass",
        "GENERATE_OPTICAL_FLOW_INPUT_PYRAMID": "compute_luminance_pyramid_pass",
        "GENERATE_SCD_HISTOGRAM": "generate_scd_histogram_pass",
        "COMPUTE_SCD_DIVERGENCE": "compute_scd_divergence_pass",
        "COMPUTE_OPTICAL_FLOW_ADVANCED_V5": "compute_optical_flow_advanced_pass_v5",
        "FILTER_OPTICAL_FLOW_V5": "filter_optical_flow_pass_v5",
        "SCALE_OPTICAL_FLOW_ADVANCED_V5": "scale_optical_flow_advanced_pass_v5"}
INTERPOLATE = {"RECONSTRUCT_AND_DILATE": "_reconstruct_and_dilate", "SETUP": "_setup",
               "RECONSTRUCT_PREV_DEPTH": "_reconstruct_previous_depth",
               "GAME_MOTION_VECTOR_FIELD": "_game_motion_vector_field",
               "OPTICAL_FLOW_VECTOR_FIELD": "_optical_flow_vector_field",
               "DISOCCLUSION_MASK": "_disocclusion_mask", "INTERPOLATION": "",
               "INPAINTING_PYRAMID": "_compute_inpainting_pyramid", "INPAINTING": "_inpainting",
               "GAME_VECTOR_FIELD_INPAINTING_PYRAMID": "_compute_game_vector_field_inpainting_pyramid"}
CLEAR = Path(__file__).resolve().parents[1] / "RedNaviFX/clear.comp"


def reflect(data):
    """Read SPIR-V OpName, LocalSize and set-zero binding decorations from glslang."""
    words = struct.unpack("<%dI" % (len(data) // 4), data)
    if words[0] != 0x07230203:
        raise ValueError("Invalid SPIR-V")
    names, slots, groups = {}, {}, None
    at = 5
    while at < len(words):
        size, op = divmod(words[at], 65536)
        if not size or at + size > len(words):
            raise ValueError("Bad SPIR-V instruction length")
        args = words[at+1:at+size]
        if op == 5:
            names[args[0]] = data[(at+2)*4:(at+size)*4].split(b"\0", 1)[0].decode()
        if op == 16 and args[1] == 17:
            groups = args[2:]
        if op == 71 and args[1] == 34 and args[2] != 0:
            raise ValueError("Expected descriptor set zero")
        if op == 71 and args[1] == 33:
            if args[2] in slots:
                raise ValueError("Duplicate binding")
            slots[args[2]] = args[0]
        at += size
    if not groups or len(groups) != 3 or not 0 < len(slots) <= 32:
        raise ValueError("Missing workgroup or invalid resource count")
    bindings = []
    for slot, identifier in sorted(slots.items()):
        name = names[identifier]
        kind = next((k for prefix, k in (("r_", "Read"), ("rw_", "Write"), ("cb", "Uniform"),
                                         ("s_", "Sampler")) if name.startswith(prefix)), None)
        if not kind or not re.fullmatch(r"\w{1,62}", name, re.ASCII):
            raise ValueError(f"Unrecognized FSR descriptor {name}")
        if name in ("r_counters", "rw_counters"):
            kind = "Buffer" + kind
        if kind == "Sampler" and (slot, name) not in [(1000, "s_PointClamp"), (1001, "s_LinearClamp"),
                                                       (1000, "s_LinearClamp")]:
            raise ValueError(f"Unexpected FSR sampler {name}")
        bindings.append('{%d, RNFX%s, L"%s"}' % (slot, kind, name))
    return words, ", ".join(map(str, groups)), ", ".join(bindings), len(bindings)


def build(sdk, tool, output, tmp):
    gpu = sdk / "include/FidelityFX/gpu"
    shaders = sdk / "src/backends/vk/shaders/fsr3upscaler"
    # Keep the SDK intact. Match the actual RGBA16F history (upstream #161),
    # and declare our fixed RGBA16F output to avoid write-without-format.
    path = Path("fsr3upscaler/ffx_fsr3upscaler_callbacks_glsl.h")
    source = (gpu / path).read_text()
    for before, after in [("BIND_UAV_LUMA_HISTORY, rgba8)", "BIND_UAV_LUMA_HISTORY, rgba16f)"),
                          ("BIND_UAV_UPSCALED_OUTPUT /* app controlled format */)",
                           "BIND_UAV_UPSCALED_OUTPUT, rgba16f)")]:
        if source.count(before) != 1:
            raise ValueError("Expected FidelityFX SDK 1.1.4 GLSL declarations")
        source = source.replace(before, after)
    (tmp / path).parent.mkdir()
    (tmp / path).write_text(source)
    path = Path("frameinterpolation/ffx_frameinterpolation_callbacks_glsl.h")
    (tmp / path).parent.mkdir()
    source = (gpu / path).read_text().replace(
        "BIND_UAV_OUTPUT /* app controlled format */)", "BIND_UAV_OUTPUT, rgba16f)")
    # Optical Flow 1.1.2 supplies no confidence surface. Match the null SRV
    # read expected by FI instead of leaving an unbound Vulkan descriptor.
    source = re.sub(r"^.*uniform utexture2D +r_optical_flow_confidence;.*$", "", source, flags=re.M)
    (tmp / path).write_text(source.replace("texelFetch(r_optical_flow_confidence, iPxPos, 0).y", "0.0"))
    # The SDK reduces over 64 lanes in one or two subgroups. Preserve that
    # scope on smaller subgroups as well, including SwiftShader's four lanes.
    path = Path("opticalflow/ffx_opticalflow_compute_optical_flow_v5.h")
    (tmp / path).parent.mkdir()
    source = (gpu / path).read_text()
    for value, op, initial, shared in [("blockSadSum", "atomicAdd", "0u", "sWaveSad"),
                                       ("min0123", "atomicMin", "0xffffffffu", "sWaveMin")]:
        start = source.index(f"    {value} = ffxWave")
        end = source.index(f"    return {value};", start)
        source = source[:start] + f"""
    if (iLocalIndex == 0) {shared}[0] = {initial};
    barrier();
    {op}({shared}[0], {value});
    barrier();
    {value} = {shared}[0];
    barrier();
""" + source[end:]
    (tmp / path).write_text(source)
    args = [tool, "-V", "--target-env", "vulkan1.1", "-S", "comp", "-I" + str(tmp),
            "-I" + str(gpu), "-I" + str(gpu / "fsr3upscaler"),
            "-I" + str(gpu / "frameinterpolation"), "-I" + str(gpu / "opticalflow"),
            "-DFFX_GPU=1", "-DFFX_GLSL=1", "-DFFX_HALF=0", "-DFFX_SPD_NO_WAVE_OPERATIONS=1"]
    options = {"LOW_RESOLUTION_MOTION_VECTORS": 1, "JITTERED_MOTION_VECTORS": 0,
               "APPLY_SHARPENING": 0, "UPSAMPLE_USE_LANCZOS_TYPE": 2, "REPROJECT_USE_LANCZOS_TYPE": 0,
               "UPSAMPLE_SAMPLERS_USE_DATA_HALF": 0, "ACCUMULATE_SAMPLERS_USE_DATA_HALF": 0,
               "REPROJECT_SAMPLERS_USE_DATA_HALF": 0, "POSTPROCESSLOCKSTATUS_SAMPLERS_USE_DATA_HALF": 0}
    programs, entries = {}, []
    with output.open("w") as header:
        print("// Local build only. AMD shader license in FidelityFX-LICENSE.txt.", file=header)

        def compile_one(file, flags, key):
            spv = tmp / "pass.spv"
            result = subprocess.run([*args, *flags, "-o", spv, file], stdout=subprocess.PIPE,
                                    stderr=subprocess.STDOUT, text=True)
            if result.returncode:
                raise SystemExit(result.stdout or f"Failed to compile {file}")
            data = spv.read_bytes()
            words, groups, bindings, count = reflect(data)
            if data not in programs:
                programs[data] = name = "rn_spv_%d" % len(programs)
                print(f"static const uint32_t {name}[] = {{", file=header)
                for start in range(0, len(words), 12):
                    print(",".join(hex(w) for w in words[start:start+12]) + ",", file=header)
                print("};", file=header)
            name = programs[data]
            entries.append(f"{{{key}, {name}, sizeof({name}), {{{groups}}}, {count}, {{{bindings}}}}}")

        for variant in range(4):
            options.update(HDR_COLOR_INPUT=variant & 1, INVERTED_DEPTH=variant >> 1)
            flags = [f"-DFFX_FSR3UPSCALER_OPTION_{key}={value}" for key, value in options.items()]
            for name in PASSES:
                compile_one(shaders / f"ffx_fsr3upscaler_{name}_pass.glsl", flags,
                            f"FFX_FSR3UPSCALER_PASS_{name.upper()}, {variant}, MTLPixelFormatInvalid")
        for key, stem in FLOW.items():
            compile_one(shaders.parent / "opticalflow" / f"ffx_opticalflow_{stem}.glsl",
                        ["-DFFX_OPTICALFLOW_OPTION_HDR_COLOR_INPUT=1"],
                        f"RNFlowBase + FFX_OPTICALFLOW_PASS_{key}, 0, MTLPixelFormatInvalid")
        for depth in (0, 1):
            for key, stem in INTERPOLATE.items():
                compile_one(shaders.parent / "frameinterpolation" / f"ffx_frameinterpolation{stem}_pass.glsl",
                            ["-DFFX_FRAMEINTERPOLATION_OPTION_LOW_RES_MOTION_VECTORS=1",
                             "-DFFX_FRAMEINTERPOLATION_OPTION_JITTERED_MOTION_VECTORS=0",
                             f"-DFFX_FRAMEINTERPOLATION_OPTION_INVERTED_DEPTH={depth}"],
                            f"RNInterpBase + FFX_FRAMEINTERPOLATION_PASS_{key}, {depth*2}, MTLPixelFormatInvalid")
        for fmt, metal in FORMATS.items():
            flags = ["-DRN_FORMAT=" + fmt]
            if fmt.endswith("ui"):
                flags += ["-DRN_IMAGE=uimage2D", "-DRN_UINT=1"]
            elif fmt.endswith("i"):
                flags += ["-DRN_IMAGE=iimage2D", "-DRN_INT=1"]
            else:
                flags += ["-DRN_IMAGE=image2D"]
            compile_one(CLEAR, flags, f"FFX_FSR3UPSCALER_PASS_COUNT, 0, MTLPixelFormat{metal}")
        print("static const RNFXProgram rn_programs[] = {\n" + ",\n".join(entries) + "\n};", file=header)
    print(f"FSR 3.1.4 compiled {len(PASSES)} upscaler passes x 4 variants, {len(FLOW)} optical flow, "
          f"{len(INTERPOLATE)} interpolation x 2 variants and {len(FORMATS)} typed clears")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("sdk", type=Path, help="SDK 1.1.4 repository root")
    parser.add_argument("glslang")
    parser.add_argument("out", type=Path)
    args = parser.parse_args()
    root = args.sdk.resolve()
    if not shutil.which(args.glslang):
        parser.error("Set FSR314_GLSLANG to a glslangValidator executable")
    if subprocess.check_output(["git", "-C", root, "rev-parse", "HEAD"], text=True).strip() != REVISION:
        parser.error("Expected AMD FidelityFX-SDK v1.1.4 at " + REVISION)
    args.out.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=args.out.resolve()) as directory:
        tmp = Path(directory)
        header = tmp / "RNFSR314Programs.h"
        build(root / "sdk", args.glslang, header, tmp)
        shutil.copyfile(root / "LICENSE.txt", args.out / "FidelityFX-LICENSE.txt")
        header.replace(args.out / header.name)


if __name__ == "__main__":
    main()
