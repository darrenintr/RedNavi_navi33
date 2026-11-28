// SPDX-License-Identifier: BSD-3-Clause
// Guard for the host tests that run Vulkan work: they may only run on the CPU (SwiftShader) ICD, never on a real card. Include after rn_vk.h.
//
// The plug-in loader opens $RN_VK_DIR/libvulkan_radeon.dylib with no fallback, so a CPU run puts a symlink to libvk_swiftshader.dylib under that name in a fresh
// directory that is outside every bundle. The guard refuses before anything opens a device unless: RN_VK_DIR is set and equals `dir`, the real path of
// dir/libvulkan_radeon.dylib has the base name exactly libvk_swiftshader.dylib, and a physical-device probe names the device SwiftShader.
#pragma once
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int rn_test_swiftshader_dir(const char *dir) {
    const char *env = getenv("RN_VK_DIR");
    if (!dir || !*dir || !env || !*env || strcmp(env, dir)) {
        fprintf(stderr, "refused: RN_VK_DIR must be set and equal to the directory given\n");
        return 0;
    }
    char link[PATH_MAX], real[PATH_MAX];
    if (snprintf(link, sizeof(link), "%s/libvulkan_radeon.dylib", dir) >= (int)sizeof(link) || !realpath(link, real)) {
        fprintf(stderr, "refused: %s does not resolve\n", link);
        return 0;
    }
    const char *base = strrchr(real, '/');
    base = base ? base + 1 : real;
    if (strcmp(base, "libvk_swiftshader.dylib")) {
        fprintf(stderr, "refused: %s resolves to %s, not libvk_swiftshader.dylib\n", link, real);
        return 0;
    }
    rn_vk_probe_info info;
    char err[256] = "";
    if (rn_vk_probe(dir, &info, err, sizeof(err))) {
        fprintf(stderr, "refused: the probe failed: %s\n", err);
        return 0;
    }
    if (!strstr(info.device_name, "SwiftShader")) {
        fprintf(stderr, "refused: the device is '%s', not SwiftShader\n", info.device_name);
        return 0;
    }
    return 1;
}
