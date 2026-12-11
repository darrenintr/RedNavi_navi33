#!/usr/bin/env bash
# SPDX-License-Identifier: BSD-3-Clause
# Copyright (c) 2026 Helemen7 and RedNavi contributors
#
# Launch macOS Vulkan games and translation layers directly on RedNavi RADV
# (bypassing MoltenVK and RedNaviMTL via VK_EXT_metal_surface / VK_MVK_macos_surface).
#
# Examples:
#   # Run a native Vulkan app (Godot, SDL2/3, GLFW, vkcube, etc.):
#   scripts/rn_vulkan_launch.sh /path/to/game --rendering-driver vulkan
#
#   # Print JVM + env settings for Minecraft VulkanMod (Prism / MultiMC / Modrinth):
#   scripts/rn_vulkan_launch.sh --print-mc-jvm
#
#   # Run Wine / DXVK / vkd3d-proton directly on RADV:
#   scripts/rn_vulkan_launch.sh wine64 Game.exe
#
#   # Override loader or RADV ICD paths:
#   scripts/rn_vulkan_launch.sh --icd /path/to/libvulkan_radeon.dylib --loader /path/to/libvulkan.1.dylib -- cmd

set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "$SCRIPT_DIR/.." && pwd)"

LOADER="${RN_VK_LOADER:-}"
ICD="${RN_VK_ICD:-}"
MODE="exec"

usage() {
    cat <<'EOF'
Usage: rn_vulkan_launch.sh [options] [--] <command> [args...]
       rn_vulkan_launch.sh [options] --print-mc-jvm
       rn_vulkan_launch.sh [options] --print-env

Options:
  --loader <path>    Path to RedNavi libvulkan.1.dylib loader shim
  --icd <path>       Path to WSI-enabled libvulkan_radeon.dylib
  --no-fifo-pace     Set RN_WSI_NO_FIFO_PACE=1 (disable monotonic FIFO pacing)
  --print-mc-jvm     Print LWJGL3 JVM arguments & env vars for Minecraft VulkanMod
  --print-env        Print shell export lines for direct Vulkan passthrough
  -h, --help         Show this help
EOF
}

NO_FIFO_PACE=0
while [ $# -gt 0 ]; do
    case "$1" in
        --loader)
            LOADER="${2:?missing path for --loader}"
            shift 2
            ;;
        --icd)
            ICD="${2:?missing path for --icd}"
            shift 2
            ;;
        --no-fifo-pace)
            NO_FIFO_PACE=1
            shift
            ;;
        --print-mc-jvm)
            MODE="mc-jvm"
            shift
            ;;
        --print-env)
            MODE="env"
            shift
            ;;
        -h|--help)
            usage
            exit 0
            ;;
        --)
            shift
            break
            ;;
        -*)
            echo "rn_vulkan_launch: unknown option: $1" >&2
            usage >&2
            exit 2
            ;;
        *)
            break
            ;;
    esac
done

resolve_loader() {
    local cand
    for cand in \
        "$LOADER" \
        "/usr/local/lib/libvulkan.1.dylib" \
        "$HOME/lib/libvulkan.1.dylib" \
        "$REPO_ROOT/build/Release/libvulkan.1.dylib" \
        "$REPO_ROOT/build/game/libvulkan.1.dylib" \
        "/Library/Application Support/RedNavi/vk/libvulkan.1.dylib" \
        "/Library/GPUBundles/RedNaviMTLDriver.bundle/Contents/Resources/vk/libvulkan.1.dylib"
    do
        if [ -n "$cand" ] && [ -f "$cand" ]; then
            echo "$(cd "$(dirname "$cand")" && pwd)/$(basename "$cand")"
            return 0
        fi
    done
    return 1
}

resolve_icd() {
    local cand
    for cand in \
        "$ICD" \
        "/Library/Application Support/RedNavi/vk/libvulkan_radeon.dylib" \
        "$HOME/Library/Application Support/RedNavi/vk/libvulkan_radeon.dylib" \
        "$REPO_ROOT/build/Release/vk/libvulkan_radeon.dylib" \
        "/Library/GPUBundles/RedNaviMTLDriver.bundle/Contents/Resources/vk/libvulkan_radeon.dylib" \
        "${MESA_RADV_BUILD:-}/out-wsi/src/amd/vulkan/libvulkan_radeon.dylib" \
        "$HOME/mesa-radv-build/out-wsi/src/amd/vulkan/libvulkan_radeon.dylib" \
        "$REPO_ROOT/build/game/libvulkan_radeon.dylib"
    do
        if [ -n "$cand" ] && [ -f "$cand" ]; then
            echo "$(cd "$(dirname "$cand")" && pwd)/$(basename "$cand")"
            return 0
        fi
    done
    return 1
}

if ! LOADER_ABS="$(resolve_loader)"; then
    echo "rn_vulkan_launch: libvulkan.1.dylib not found. Build mesa-bridge/tools/rn_vk_loader_shim.c into build/game/libvulkan.1.dylib or pass --loader." >&2
    exit 1
fi

if ! ICD_ABS="$(resolve_icd)"; then
    echo "rn_vulkan_launch: libvulkan_radeon.dylib not found. Pass --icd or set RN_VK_ICD." >&2
    exit 1
fi

LOADER_DIR="$(dirname "$LOADER_ABS")"

case "$MODE" in
    mc-jvm)
        cat <<EOF
# Minecraft VulkanMod (LWJGL3 / GLFW) direct RedNavi RADV passthrough
# Add to launcher JVM arguments (Prism Launcher / MultiMC / Modrinth App):
-Dorg.lwjgl.vulkan.libname=${LOADER_ABS}

# Add to launcher Environment Variables:
RN_VK_ICD=${ICD_ABS}
DYLD_FALLBACK_LIBRARY_PATH=${LOADER_DIR}:/usr/local/lib:/usr/lib
EOF
        if [ "$NO_FIFO_PACE" -eq 1 ]; then
            echo "RN_WSI_NO_FIFO_PACE=1"
        fi
        exit 0
        ;;
    env)
        printf 'export RN_VK_ICD=%q\n' "$ICD_ABS"
        printf 'export RN_VK_LOADER=%q\n' "$LOADER_ABS"
        printf 'export DYLD_FALLBACK_LIBRARY_PATH=%q\n' "${LOADER_DIR}${DYLD_FALLBACK_LIBRARY_PATH:+:$DYLD_FALLBACK_LIBRARY_PATH}"
        printf 'export SDL_VULKAN_LIBRARY=%q\n' "$LOADER_ABS"
        if [ "$NO_FIFO_PACE" -eq 1 ]; then
            echo "export RN_WSI_NO_FIFO_PACE=1"
        fi
        exit 0
        ;;
esac

if [ $# -eq 0 ]; then
    usage >&2
    exit 2
fi

export RN_VK_ICD="$ICD_ABS"
export RN_VK_LOADER="$LOADER_ABS"
export SDL_VULKAN_LIBRARY="$LOADER_ABS"
export DYLD_FALLBACK_LIBRARY_PATH="${LOADER_DIR}${DYLD_FALLBACK_LIBRARY_PATH:+:$DYLD_FALLBACK_LIBRARY_PATH}"
if [ "$NO_FIFO_PACE" -eq 1 ]; then
    export RN_WSI_NO_FIFO_PACE=1
fi

exec "$@"
