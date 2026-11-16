// Writes the LLVM IR text of every function of a .metallib into the cache of texts, so that a process that may not run llvm-dis can still translate them: the window server may not
// run any tool (its sandbox allows process-exec only for loginwindow and LockScreen), but the specialisation of a function and its lowering to SPIR-V are done in that process
// itself, so only the text of the function has to come from elsewhere.
//   tools/air_ll_cache FILE.metallib DIR LL_DIR
// DIR is where llvm-dis is. LL_DIR is the cache of texts (the default is the shared one). The name of a file is the hash of the bitcode of the function, the same hash as the
// plug-in uses for the cache of translations (RedNaviMTL/rn_air.c).
#include "../RedNaviMTL/metallib.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/stat.h>

void rn_log(const char *fmt, ...) { (void)fmt; }

#define SHARED_CACHE "/Users/Shared/rednavi-air-cache"

static uint64_t fnv(const void *p, size_t n) {
    const uint8_t *b = p;
    uint64_t h = 14695981039346656037ull;
    for (size_t i = 0; i < n; i++) h = (h ^ b[i]) * 1099511628211ull;
    return h;
}

int main(int argc, char **argv) {
    if (argc < 3) { puts("usage: air_ll_cache FILE.metallib DIR [LL_DIR]"); return 2; }
    const char *dir = argv[2];
    const char *cache = argc > 3 ? argv[3] : SHARED_CACHE;
    char ll_dir[1024];
    snprintf(ll_dir, sizeof(ll_dir), "%s/ll", cache);
    mkdir(cache, 0755);
    mkdir(ll_dir, 0755);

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
            if (i == want) { d = (unsigned char *)base + off; n = sz; }
        }
    }
    rn_mtl_func *fn = malloc(sizeof(*fn) * 200000);
    unsigned total = 0;
    if (rn_metallib_parse(d, n, fn, 200000, &total)) { puts("not a metallib"); return 1; }
    printf("%s: %u functions\n", argv[1], total);

    char tool[1100];
    snprintf(tool, sizeof(tool), "%s/llvm-dis", dir);
    if (access(tool, X_OK) != 0) { fprintf(stderr, "no llvm-dis at %s\n", tool); return 1; }

    unsigned made = 0, failed = 0;
    for (unsigned i = 0; i < total; i++) {
        const uint8_t *bc = d + fn[i].bitcode_off;
        const uint64_t hash = fnv(bc, fn[i].bitcode_size);
        char out[1200];
        snprintf(out, sizeof(out), "%s/%016llx.ll", ll_dir, (unsigned long long)hash);
        if (access(out, R_OK) == 0) continue;                       // the text is already there
        char tmp_bc[1100], tmp_ll[1100];
        snprintf(tmp_bc, sizeof(tmp_bc), "/tmp/rn-air-%d-%u.bc", getpid(), i);
        snprintf(tmp_ll, sizeof(tmp_ll), "/tmp/rn-air-%d-%u.ll", getpid(), i);
        FILE *b = fopen(tmp_bc, "wb");
        if (!b) { failed++; continue; }
        fwrite(bc, 1, fn[i].bitcode_size, b);
        fclose(b);
        char cmd[4096];
        snprintf(cmd, sizeof(cmd), "%s %s -o %s", tool, tmp_bc, tmp_ll);
        if (system(cmd) != 0 || access(tmp_ll, R_OK) != 0) { failed++; printf("  %s: llvm-dis failed\n", fn[i].name); }
        else {
            rename(tmp_ll, out);
            chmod(out, 0644);
            made++;
        }
        unlink(tmp_bc);
        unlink(tmp_ll);
    }
    printf("the cache of texts holds %u new files, %u failed\n", made, failed);
    if (!failed) {
        char path[1200];
        snprintf(path, sizeof(path), "%s/ready", cache);
        FILE *m = fopen(path, "a");       // the marker holds a line per library and per kind of cache, and the plug-in reads them
        if (m) { fprintf(m, "%s texts %u\n", argv[1], total); fclose(m); }
        else printf("cannot write the marker %s: the window server will not use the cache\n", path);
    }
    return failed ? 1 : 0;
}
