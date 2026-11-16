// Translates every function of a .metallib into the cache of the translations, so that a process which cannot translate can use them: the window server may not run
// llvm-dis (its sandbox allows process-exec only for loginwindow and LockScreen), so the translations of the library of the compositor are made here, by another process, and read
// from the shared cache.
//   tools/air_prewarm FILE.metallib DIR [CACHE_DIR]
// DIR is where the translator and its tools are. CACHE_DIR is the cache the plug-in uses (RN_AIR_CACHE_DIR); the default is the shared one. The marker "ready" is written into the
// cache when the library is done: a process that cannot translate gets a device only when that marker is there.
#include "../RedNaviMTL/metallib.h"
#include "../RedNaviMTL/rn_air.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

void rn_log(const char *fmt, ...) { (void)fmt; }

#define SHARED_CACHE "/Users/Shared/rednavi-air-cache"

int main(int argc, char **argv) {
    if (argc < 3) { puts("usage: air_prewarm FILE.metallib DIR [CACHE_DIR]"); return 2; }
    const char *cache = argc > 3 ? argv[3] : SHARED_CACHE;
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
        const unsigned t = fn[i].type < 3 ? fn[i].type : 2;
        rn_air_kernel_info info; memset(&info, 0, sizeof(info));
        uint32_t *spv = NULL; size_t bytes = 0; char err[400] = "";
        const int stage = t == 0 ? RN_AIR_VERTEX : t == 1 ? RN_AIR_FRAGMENT : RN_AIR_KERNEL;
        const int rc = rn_air_translate_stage(argv[2], stage, d + fn[i].bitcode_off, fn[i].bitcode_size, fn[i].name, &info, &spv, &bytes, err, sizeof(err));
        if (!rc) { ok++; rn_air_free(spv, bytes); }
        else { failed++; printf("  %s: %s\n", fn[i].name, err); }
    }
    printf("translated %u, failed %u, cache %s\n", ok, failed, cache);
    if (ok && !failed) {
        char path[1200];
        snprintf(path, sizeof(path), "%s/ready", cache);
        FILE *m = fopen(path, "a");       // the marker holds a line per library and per kind of cache, and the plug-in reads them
        if (m) { fprintf(m, "%s translations %u\n", argv[1], ok); fclose(m); }
        else printf("cannot write the marker %s: the window server will not use the cache\n", path);
    }
    return failed ? 1 : 0;
}
