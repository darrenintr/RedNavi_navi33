// Translates every function of a .metallib into the cache of the translations, so that a process which cannot translate can use them: the window server may not run
// llvm-dis (its sandbox allows process-exec only for loginwindow and LockScreen), so the translations of the library of the compositor are made here, by another process, and read
// from the shared cache.
//   tools/air_prewarm FILE.metallib DIR [CACHE_DIR [FUNCTION INDEX=HEX[,INDEX=HEX...]]]
// DIR is where the translator and its tools are. CACHE_DIR is the cache the plug-in uses (RN_AIR_CACHE_DIR); the default is the shared one. The marker "ready" is written into the
// cache when the library is done: a process that cannot translate gets a device only when that marker is there.
#include "../RedNaviMTL/metallib.h"
#include "../RedNaviMTL/rn_air.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <errno.h>
#include <ctype.h>

void rn_log(const char *fmt, ...) { (void)fmt; }

#define SHARED_CACHE "/Users/Shared/rednavi-air-cache"
#define MAX_CONSTANTS 64
#define MAX_CONSTANT_BYTES 16

static int hex_digit(unsigned char c) {
    if (c >= '0' && c <= '9') return c - '0';
    c = (unsigned char)tolower(c);
    return c >= 'a' && c <= 'f' ? c - 'a' + 10 : -1;
}

static int parse_constants(char *cursor, rn_air_const *constants, uint8_t values[][MAX_CONSTANT_BYTES]) {
    int count = 0;
    char *item;
    while ((item = strsep(&cursor, ",")) != NULL) {
        if (count == MAX_CONSTANTS || !isdigit((unsigned char)*item)) return -1;
        char *end;
        errno = 0;
        const unsigned long index = strtoul(item, &end, 10);
        if (errno || index > INT32_MAX || *end != '=') return -1;
        const char *hex = end + 1;
        const size_t length = strlen(hex);
        if (!length || length % 2 || length / 2 > MAX_CONSTANT_BYTES) return -1;
        for (size_t i = 0; i < length / 2; ++i) {
            const int high = hex_digit((unsigned char)hex[2 * i]);
            const int low = hex_digit((unsigned char)hex[2 * i + 1]);
            if (high < 0 || low < 0) return -1;
            values[count][i] = (uint8_t)(high * 16 + low);
        }
        constants[count] = (rn_air_const){(int32_t)index, NULL, (uint32_t)(length / 2), values[count]};
        count++;
    }
    return count;
}

int main(int argc, char **argv) {
    if (argc != 3 && argc != 4 && argc != 6) {
        puts("usage: air_prewarm FILE.metallib DIR [CACHE_DIR [FUNCTION INDEX=HEX[,INDEX=HEX...]]]");
        return 2;
    }
    const char *cache = argc > 3 ? argv[3] : SHARED_CACHE;
    const char *function = argc == 6 ? argv[4] : NULL;
    rn_air_const constants[MAX_CONSTANTS];
    uint8_t values[MAX_CONSTANTS][MAX_CONSTANT_BYTES];
    int count = 0;
    if (function) {
        count = parse_constants(argv[5], constants, values);
        if (count <= 0) { fputs("Invalid function constants. Use INDEX=HEX entries.\n", stderr); return 2; }
    }
    setenv("RN_AIR_CACHE_DIR", cache, 1);
    FILE *f = fopen(argv[1], "rb");
    if (!f) { perror(argv[1]); return 1; }
    fseek(f, 0, SEEK_END); long n = ftell(f); fseek(f, 0, SEEK_SET);
    unsigned char *d = malloc(n); if (fread(d, 1, n, f) != (size_t)n) return 1; fclose(f);
    // Some system libraries (QuartzCore's) are a fat file with one metallib per target: the slice is chosen by AIR_SLICE (default 0, the x86_64 one with the AIR)
    if (n > 8 && d[0] == 0xca && d[1] == 0xfe && d[2] == 0xba && d[3] == 0xbe) {
        const unsigned nslices = (d[4] << 24) | (d[5] << 16) | (d[6] << 8) | d[7];
        const unsigned want = getenv("AIR_SLICE") ? (unsigned)atoi(getenv("AIR_SLICE")) : 0;
        const unsigned char *base = d;
        for (unsigned i = 0; i < nslices && i < 32; i++) {
            const unsigned char *e = base + 8 + 20 * i;
            const unsigned off = (e[8] << 24) | (e[9] << 16) | (e[10] << 8) | e[11], sz = (e[12] << 24) | (e[13] << 16) | (e[14] << 8) | e[15];
            if (i == want) { d = (unsigned char *)base + off; n = sz; printf("slice %u of %u, %u bytes\n", i, nslices, sz); }
        }
    }
    rn_mtl_func *fn = malloc(sizeof(*fn) * 200000);
    unsigned total = 0;
    if (rn_metallib_parse(d, n, fn, 200000, &total)) { puts("not a metallib"); return 1; }
    printf("%s: %u functions\n", argv[1], total);
    unsigned ok = 0, failed = 0;
    for (unsigned i = 0; i < total; i++) {
        if (function && strcmp(fn[i].name, function)) continue;
        const unsigned t = fn[i].type < 3 ? fn[i].type : 2;
        rn_air_kernel_info info; memset(&info, 0, sizeof(info));
        uint32_t *spv = NULL; size_t bytes = 0; char err[400] = "";
        const int stage = t == 0 ? RN_AIR_VERTEX : t == 1 ? RN_AIR_FRAGMENT : RN_AIR_KERNEL;
        const int rc = rn_air_translate_stage_fc(argv[2], stage, d + fn[i].bitcode_off, fn[i].bitcode_size, fn[i].name,
            constants, (unsigned)count, &info, &spv, &bytes, err, sizeof(err));
        if (!rc) { ok++; rn_air_free(spv, bytes); }
        else { failed++; printf("  %s: %s\n", fn[i].name, err); }
    }
    printf("translated %u, failed %u, cache %s\n", ok, failed, cache);
    if (!function && ok && !failed) {
        char path[1200];
        snprintf(path, sizeof(path), "%s/ready", cache);
        FILE *m = fopen(path, "a");       // the marker holds a line per library and per kind of cache, and the plug-in reads them
        if (m) { fprintf(m, "%s translations %u\n", argv[1], ok); fclose(m); }
        else printf("cannot write the marker %s: the window server will not use the cache\n", path);
    }
    return failed || !ok ? 1 : 0;
}
