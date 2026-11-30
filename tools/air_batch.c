// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026 Helemen7 and RedNavi contributors

// Runs every function of a .metallib through the plug-in's translator interface (RedNaviMTL/rn_air.c, metallib.c) and the librn_air2spirv.dylib in DIR, and counts what works and why
// the rest does not. Read-only: it writes nothing but a summary. A way to measure how much of a real shader library (the ones that ship in macOS, for instance) the translator covers.
// Optional compute inputs: --link SYMBOL FUNCTION FILE.bc and --uint-constant INDEX VALUE.
#include "../RedNaviMTL/metallib.h"
#include "../RedNaviMTL/rn_air.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include <errno.h>
#include "air_spirv_validate.h"

void rn_log(const char *fmt, ...) { (void)fmt; }

typedef struct { char key[160]; unsigned n; char example[128]; } bucket;
static bucket buckets[200];
static unsigned nbuckets;

static unsigned char *read_file(const char *path, size_t *size) {
    FILE *f = fopen(path, "rb");
    if (!f) { perror(path); return NULL; }
    unsigned char *data = NULL;
    if (fseek(f, 0, SEEK_END) == 0) {
        long end = ftell(f);
        if (end > 0 && fseek(f, 0, SEEK_SET) == 0) {
            data = malloc((size_t)end);
            if (data && fread(data, 1, (size_t)end, f) == (size_t)end) *size = (size_t)end;
            else { free(data); data = NULL; }
        }
    }
    fclose(f);
    if (!data) fprintf(stderr, "cannot read %s\n", path);
    return data;
}

static int parse_u32(const char *text, uint32_t *out) {
    if (!isdigit((unsigned char)text[0])) return 0;
    char *end;
    errno = 0;
    unsigned long value = strtoul(text, &end, 0);
    if (errno || *end || value > UINT32_MAX) return 0;
    *out = (uint32_t)value;
    return 1;
}

// the message with names, numbers and addresses cut out, so that the same reason groups together
static void normalise(const char *err, char *out, size_t n) {
    size_t o = 0;
    for (const char *p = err; *p && o + 1 < n && o < 120; p++) {
        if (isdigit((unsigned char)*p)) { if (o && out[o - 1] != '#') out[o++] = '#'; continue; }
        out[o++] = *p;
    }
    out[o] = 0;
}

int main(int argc, char **argv) {
    if (argc < 3) {
        puts("usage: air_batch FILE.metallib DIR [stride [max]] [--link SYMBOL FUNCTION FILE.bc]... [--uint-constant INDEX VALUE]...");
        return 2;
    }
    uint32_t stride = 1, max = UINT32_MAX;
    unsigned nlinks = 0, nconsts = 0;
    const size_t nargs = (size_t)argc;
    rn_air_linked_function *links = calloc(nargs, sizeof(*links));
    rn_air_const *consts = calloc(nargs, sizeof(*consts));
    uint32_t *values = calloc(nargs, sizeof(*values));
    if (!links || !consts || !values) return 1;
    int arg = 3;
    if (arg < argc && strncmp(argv[arg], "--", 2) && (!parse_u32(argv[arg++], &stride) || !stride)) return 2;
    if (arg < argc && strncmp(argv[arg], "--", 2) && !parse_u32(argv[arg++], &max)) return 2;
    while (arg < argc) {
        const char *option = argv[arg++];
        if (!strcmp(option, "--link") && argc - arg >= 3) {
            rn_air_linked_function *link = &links[nlinks++];
            link->link_name = argv[arg++];
            link->name = argv[arg++];
            link->bitcode = read_file(argv[arg++], &link->bytes);
            if (!link->bitcode) return 1;
        } else if (!strcmp(option, "--uint-constant") && argc - arg >= 2) {
            uint32_t index;
            if (!parse_u32(argv[arg++], &index) || index > INT32_MAX || !parse_u32(argv[arg++], &values[nconsts])) return 2;
            consts[nconsts] = (rn_air_const){(int32_t)index, NULL, sizeof(values[nconsts]), &values[nconsts]};
            nconsts++;
        } else { fprintf(stderr, "invalid option: %s\n", option); return 2; }
    }
    // This is a coverage test, not a cache warmer. Never publish unvalidated modules.
    setenv("RN_AIR_NO_CACHE", "1", 1);
    size_t n;
    unsigned char *d = read_file(argv[1], &n);
    if (!d) return 1;
    // Some system libraries (QuartzCore's) are a fat file with one metallib per target: the slice is chosen by AIR_SLICE (default 0)
    if (n > 8 && d[0] == 0xca && d[1] == 0xfe && d[2] == 0xba && d[3] == 0xbe) {
        const unsigned nslices = (d[4] << 24) | (d[5] << 16) | (d[6] << 8) | d[7];
        const unsigned want = getenv("AIR_SLICE") ? (unsigned)atoi(getenv("AIR_SLICE")) : 0;
        const unsigned char *base = d;
        for (unsigned i = 0; i < nslices && i < 32; i++) {
            const unsigned char *e = base + 8 + 20 * i;
            const unsigned off = (e[8] << 24) | (e[9] << 16) | (e[10] << 8) | e[11], sz = (e[12] << 24) | (e[13] << 16) | (e[14] << 8) | e[15];
            printf("slice %u: cpu type %02x%02x%02x%02x subtype %02x%02x%02x%02x, offset %u, size %u%s\n", i, e[0], e[1], e[2], e[3], e[4], e[5], e[6], e[7], off, sz, i == want ? "  <- used" : "");
            if (i == want) { d = (unsigned char *)base + off; n = sz; }
        }
    }
    unsigned total = 0;
    rn_mtl_func *fn = malloc(sizeof(*fn) * 200000);
    if (rn_metallib_parse(d, n, fn, 200000, &total)) { puts("not a metallib"); return 1; }
    unsigned bytype[3] = {0, 0, 0}, ok[3] = {0, 0, 0}, tried = 0, invalid = 0;
    for (unsigned i = 0; i < total; i++) if (fn[i].type < 3) bytype[fn[i].type]++;
    printf("%s: %u functions (%u vertex, %u fragment, %u kernel)\n", argv[1], total, bytype[0], bytype[1], bytype[2]);
    if (getenv("AIR_DUMP")) {                       // AIR_DUMP=<function name>: write that function's bitcode to AIR_DUMP_OUT (default /tmp/air_dump.bc) and stop
        for (unsigned i = 0; i < total; i++) if (!strcmp(fn[i].name, getenv("AIR_DUMP"))) {
            FILE *o = fopen(getenv("AIR_DUMP_OUT") ? getenv("AIR_DUMP_OUT") : "/tmp/air_dump.bc", "wb");
            fwrite(d + fn[i].bitcode_off, 1, fn[i].bitcode_size, o); fclose(o);
            printf("wrote %s (%llu bytes)\n", fn[i].name, (unsigned long long)fn[i].bitcode_size);
            return 0;
        }
        puts("no such function"); return 1;
    }
    for (unsigned i = 0; i < total && tried < max; i += stride) {
        const unsigned t = fn[i].type;
        if (t >= 3) continue;
        rn_air_kernel_info info; memset(&info, 0, sizeof(info));
        uint32_t *spv = NULL; size_t bytes = 0; char err[400] = "";
        const int stage = t == 0 ? RN_AIR_VERTEX : t == 1 ? RN_AIR_FRAGMENT : RN_AIR_KERNEL;
        rn_air_compute_resources resources = {0};
        int rc = stage == RN_AIR_KERNEL
            ? rn_air_translate_compute_linked(argv[2], d + fn[i].bitcode_off, fn[i].bitcode_size, fn[i].name,
                consts, nconsts, NULL, 0, links, nlinks, &info, &spv, &bytes, &resources, err, sizeof(err))
            : rn_air_translate_stage(argv[2], stage, d + fn[i].bitcode_off, fn[i].bitcode_size, fn[i].name, &info, &spv, &bytes, err, sizeof(err));
        free(resources.data);
        tried++;
        if (!rc) {
            rc = rn_air_validate_spirv(argv[2], spv, bytes, err, sizeof(err));
            if (rc) invalid++;
            rn_air_free(spv, bytes);
        }
        if (!rc) { ok[t]++; continue; }
        char key[160]; normalise(err, key, sizeof(key));
        unsigned b = 0;
        while (b < nbuckets && strcmp(buckets[b].key, key)) b++;
        if (b == nbuckets && nbuckets < 200) { snprintf(buckets[b].key, sizeof(buckets[b].key), "%s", key); snprintf(buckets[b].example, sizeof(buckets[b].example), "%s: %.90s", fn[i].name, err); nbuckets++; }
        if (b < nbuckets) buckets[b].n++;
    }
    printf("tried %u: validated %u vertex, %u fragment, %u kernel; %u failed external SPIR-V validation\n",
           tried, ok[0], ok[1], ok[2], invalid);
    for (unsigned b = 0; b < nbuckets; b++) printf("  %5u x %s\n         e.g. %s\n", buckets[b].n, buckets[b].key, buckets[b].example);
    // Refusals are coverage results. Failure to validate any emitted module fails the run.
    return invalid != 0;
}
