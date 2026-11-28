// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026 Helemen7 and RedNavi contributors

// Takes one function of a .metallib through the plug-in's translator interface (RedNaviMTL/rn_air.c, metallib.c) and the librn_air2spirv.dylib in DIR, and writes the SPIR-V:
//   tools/air_translate_test FILE.metallib FUNCTION DIR OUT.spv [vertex|fragment|kernel] [CONSTANT ...]
// CONSTANT is a function constant of the function: its name, a colon, and the value in hex (the bytes in Metal's layout: a bool is one byte, an int or a float four).
// The file may be a fat file with one metallib per target: the slice that parses is used, as the plug-in does.
//
// The point of the tool is the state of the machine it runs on: with METAL2VULKAN_LLVM_DIS and METAL2VULKAN_SPIRV_VAL pointing at files that cannot be run, the translation
// must still work when the cache of texts (RN_AIR_LL_DIR) holds the text of the function. That is the state of the window server, whose sandbox allows it to run no tool at all.
#include "../RedNaviMTL/metallib.h"
#include "../RedNaviMTL/rn_air.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "air_spirv_validate.h"

#define MAX_CONSTS 64

// Whether the module declares a descriptor at set 0 binding `binding` with `count` elements.
static int declares(const rn_air_descriptor *dsc, unsigned nd, uint32_t binding, uint32_t count) {
    for (unsigned d = 0; d < nd; d++)
        if (dsc[d].set == 0 && dsc[d].binding == binding && dsc[d].count == count) return 1;
    return 0;
}

void rn_log(const char *fmt, ...) { (void)fmt; }

static int hex_value(int c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

// The slices of a fat file: the first one that parses is the one the plug-in uses.
static const unsigned char *pick_slice(const unsigned char *d, size_t n, size_t *out_len) {
    if (n < 8 || d[0] != 0xca || d[1] != 0xfe || d[2] != 0xba || d[3] != 0xbe) { *out_len = n; return d; }
    const unsigned nslices = (d[4] << 24) | (d[5] << 16) | (d[6] << 8) | d[7];
    for (unsigned i = 0; i < nslices && i < 32; i++) {
        const unsigned char *e = d + 8 + 20 * i;
        const unsigned off = (e[8] << 24) | (e[9] << 16) | (e[10] << 8) | e[11];
        const unsigned sz = (e[12] << 24) | (e[13] << 16) | (e[14] << 8) | e[15];
        if ((size_t)off + sz > n) continue;
        rn_mtl_func probe;
        unsigned count = 0;
        if (rn_metallib_parse(d + off, sz, &probe, 1, &count) == 0 && count) { *out_len = sz; return d + off; }
    }
    *out_len = n;
    return d;
}

int main(int argc, char **argv) {
    if (argc < 5) { puts("usage: air_translate_test FILE.metallib FUNCTION DIR OUT.spv [vertex|fragment|kernel] [CONSTANT ...]"); return 2; }
    // A test must not write an unvalidated output into the driver's cache.
    setenv("RN_AIR_NO_CACHE", "1", 1);
    FILE *f = fopen(argv[1], "rb");
    if (!f) { perror(argv[1]); return 1; }
    fseek(f, 0, SEEK_END); long n = ftell(f); fseek(f, 0, SEEK_SET);
    unsigned char *d = malloc(n); if (fread(d, 1, n, f) != (size_t)n) return 1; fclose(f);
    size_t slice_len = 0;
    const unsigned char *slice = pick_slice(d, n, &slice_len);
    rn_mtl_func *fn = malloc(sizeof(*fn) * 4096);
    unsigned cnt = 0;
    if (rn_metallib_parse(slice, slice_len, fn, 4096, &cnt)) { puts("not a metallib"); return 1; }
    printf("%s: %u functions\n", argv[1], cnt);

    // the function constants, given by name: the value is the hex bytes after the colon
    if (argc > 6 + MAX_CONSTS) {
        fprintf(stderr, "At most %d function constants can be supplied\n", MAX_CONSTS);
        return 2;
    }
    rn_air_const consts[MAX_CONSTS];
    unsigned char values[MAX_CONSTS][64];
    unsigned nconsts = 0;
    for (int a = 6; a < argc; a++) {
        char *spec = argv[a];
        char *colon = strchr(spec, ':');
        if (!colon) { printf("bad constant %s\n", spec); return 2; }
        *colon = 0;
        const char *hex = colon + 1;
        const size_t len = strlen(hex);
        if (!len || len % 2 || len / 2 > sizeof(values[0])) { printf("bad value of %s\n", spec); return 2; }
        for (size_t i = 0; i < len / 2; i++) {
            const int hi = hex_value(hex[2 * i]), lo = hex_value(hex[2 * i + 1]);
            if (hi < 0 || lo < 0) { printf("bad value of %s\n", spec); return 2; }
            values[nconsts][i] = (unsigned char)(hi * 16 + lo);
        }
        consts[nconsts].index = -1;
        consts[nconsts].name = spec;
        consts[nconsts].size = (uint32_t)(len / 2);
        consts[nconsts].data = values[nconsts];
        nconsts++;
    }
    if (nconsts) printf("%u constant(s) given\n", nconsts);

    for (unsigned i = 0; i < cnt; i++) {
        if (strcmp(fn[i].name, argv[2])) continue;
        rn_air_kernel_info info; memset(&info, 0, sizeof(info));
        uint32_t *spv = NULL; size_t bytes = 0; char err[4096] = "";
        int stage = argc > 5 ? (!strcmp(argv[5], "vertex") ? RN_AIR_VERTEX : !strcmp(argv[5], "fragment") ? RN_AIR_FRAGMENT : RN_AIR_KERNEL) : RN_AIR_KERNEL;
        rn_air_compute_resources res;
        memset(&res, 0, sizeof(res));
        int rc = stage == RN_AIR_KERNEL
            ? rn_air_translate_compute_resources(argv[3], slice + fn[i].bitcode_off, fn[i].bitcode_size, fn[i].name, consts, nconsts, NULL, 0, &info, &spv, &bytes, &res, err, sizeof(err))
            : rn_air_translate_stage_fc(argv[3], stage, slice + fn[i].bitcode_off, fn[i].bitcode_size, fn[i].name, consts, nconsts, &info, &spv, &bytes, err, sizeof(err));
        printf("rn_air_translate -> %d %s\n", rc, err);
        if (rc) return 1;
        if (rn_air_validate_spirv(argv[3], spv, bytes, err, sizeof(err))) {
            fprintf(stderr, "SPIR-V rejected: %s\n", err);
            rn_air_free(spv, bytes);
            free(res.data);
            return 1;
        }
        const char *ubs = getenv("RN_SPIRV_UNIFORM_BUFFER_STANDARD_LAYOUT");
        printf("spirv-val --target-env vulkan1.3 --scalar-block-layout%s: PASS\n",
               ubs && !strcmp(ubs, "1") ? " --uniform-buffer-standard-layout" : "");
        rn_air_descriptor dsc[RN_AIR_MAX_BINDINGS];
        const unsigned nd = rn_air_spirv_descriptors(spv, bytes, dsc, RN_AIR_MAX_BINDINGS);
        int declared = nd != (unsigned)-1;
        if (res.data) declared = declared && declares(dsc, nd, res.binding, 1);
        for (uint32_t m = 0; m < res.mip_count; m++)
            declared = declared && declares(dsc, nd, res.mips[m].binding, res.mips[m].count);
        if (!declared) {
            fprintf(stderr, "a resource of the translator is not a descriptor of the module\n");
            rn_air_free(spv, bytes);
            free(res.data);
            return 1;
        }
        if (res.data) printf("constant buffer: binding %u, %zu bytes\n", res.binding, res.size);
        for (uint32_t m = 0; m < res.mip_count; m++)
            printf("mip chain: binding %u, %u storage images (one per level), level count at push offset %u\n",
                   res.mips[m].binding, res.mips[m].count, res.mips[m].push_offset);
        free(res.data);
        printf("stage %d, set %u, %u render targets (first location %u), vertex/instance index %u/%u\n", stage, info.set, info.render_target_count, info.render_target_locations[0], info.uses_vertex_index, info.uses_instance_index);
        printf("SPIR-V %zu bytes, %u bindings, local size %u %u %u (spec ids %u %u %u)\n", bytes, info.binding_count, info.local_size[0], info.local_size[1], info.local_size[2],
               info.local_size_spec_ids[0], info.local_size_spec_ids[1], info.local_size_spec_ids[2]);
        static const char *const binding_kinds[] = {
            [RN_AIR_BUFFER] = "buffer", [RN_AIR_TEXTURE] = "texture", [RN_AIR_STORAGE_IMAGE] = "storage image",
            [RN_AIR_SAMPLER] = "sampler", [RN_AIR_STATIC_SAMPLER] = "static sampler",
            [RN_AIR_NULL_TEXTURE] = "null texture", [RN_AIR_COLOR_INPUT] = "colour input",
            [RN_AIR_THREADGROUP_BUFFER] = "threadgroup buffer", [RN_AIR_UNIFORM_BUFFER] = "uniform buffer",
        };
        for (unsigned b = 0; b < info.binding_count; b++) {
            const rn_air_binding *binding = &info.bindings[b];
            const unsigned kind = binding->kind & 0xff;
            const char *name = kind < sizeof(binding_kinds) / sizeof(binding_kinds[0]) ? binding_kinds[kind] : "unknown";
            printf("  Metal %s(%u) -> binding %u, %s, dim %u\n", name, binding->metal_index, binding->binding,
                binding->writable ? "writable" : "read-only", binding->dim);
        }
        FILE *o = fopen(argv[4], "wb");
        if (!o) { perror(argv[4]); rn_air_free(spv, bytes); return 1; }
        const int wrote = fwrite(spv, 1, bytes, o) == bytes;
        const int closed = fclose(o) == 0;
        rn_air_free(spv, bytes);
        if (!wrote || !closed) { perror(argv[4]); unlink(argv[4]); return 1; }
        return 0;
    }
    puts("function not found");
    return 1;
}
