// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026 RedNavi contributors
// A portable process/exit-code test with this executable as a mock spirv-val.
// A real Vulkan module still needs the actual Khronos spirv-val binary.
#define _POSIX_C_SOURCE 200809L
#include "air_spirv_validate.h"
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

int main(int argc, char **argv) {
    const char *ubs = getenv("RN_SPIRV_UNIFORM_BUFFER_STANDARD_LAYOUT");
    const int want_ubs = ubs && !strcmp(ubs, "1");
    const int plain = argc == 5 && !strcmp(argv[3], "--scalar-block-layout");
    const int with_ubs = argc == 6 && !strcmp(argv[3], "--scalar-block-layout") && !strcmp(argv[4], "--uniform-buffer-standard-layout");
    if ((plain || with_ubs) && !strcmp(argv[1], "--target-env")) {
        if (strcmp(argv[2], "vulkan1.3")) return 20;
        if (plain == want_ubs) return 23;
        FILE *f = fopen(argv[argc - 1], "rb");
        if (!f) return 21;
        uint32_t magic = 0;
        const int ok = fread(&magic, sizeof(magic), 1, f) == 1;
        fclose(f);
        if (magic != 0x07230203u || !ok) {
            fputs("invalid SPIR-V fixture\n", stderr);
            return 22;
        }
        return 0;
    }
    if (argc != 1) return 2;
    if (setenv("METAL2VULKAN_SPIRV_VAL", argv[0], 1)) return 3;
    uint32_t good[] = {0x07230203u, 0x00010500u, 0, 5, 0};
    uint32_t bad[] = {0, 0x00010500u, 0, 5, 0};
    char err[400] = "";
    for (int mode = 0; mode < 2; mode++) {
        if (setenv("RN_SPIRV_UNIFORM_BUFFER_STANDARD_LAYOUT", mode ? "1" : "0", 1)) return 8;
        if (rn_air_validate_spirv(NULL, good, sizeof(good), err, sizeof(err))) {
            fprintf(stderr, "expected success (layout flag %d): %s\n", mode, err);
            return 4;
        }
        if (!rn_air_validate_spirv(NULL, bad, sizeof(bad), err, sizeof(err)) ||
            !strstr(err, "invalid SPIR-V fixture")) {
            fprintf(stderr, "expected validation failure (layout flag %d): %s\n", mode, err);
            return 5;
        }
    }
    if (setenv("METAL2VULKAN_SPIRV_VAL", "/no/such/spirv-val", 1)) return 6;
    if (!rn_air_validate_spirv(NULL, good, sizeof(good), err, sizeof(err)) ||
        !strstr(err, "cannot launch")) {
        fprintf(stderr, "expected tool failure: %s\n", err);
        return 7;
    }
    puts("AIR external validator self-test: success, rejection and missing tool verified");
    return 0;
}
