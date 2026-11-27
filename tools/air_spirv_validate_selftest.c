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
    if (argc == 5 && !strcmp(argv[1], "--target-env") && !strcmp(argv[3], "--scalar-block-layout")) {
        if (strcmp(argv[2], "vulkan1.3")) return 20;
        FILE *f = fopen(argv[4], "rb");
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
    if (rn_air_validate_spirv(NULL, good, sizeof(good), err, sizeof(err))) {
        fprintf(stderr, "expected success: %s\n", err);
        return 4;
    }
    if (!rn_air_validate_spirv(NULL, bad, sizeof(bad), err, sizeof(err)) ||
        !strstr(err, "invalid SPIR-V fixture")) {
        fprintf(stderr, "expected validation failure: %s\n", err);
        return 5;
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
