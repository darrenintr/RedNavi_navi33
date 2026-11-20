// Translates every function of a .metallib into the cache of the translations, so that a process which cannot translate can use them: the window server may not run
// llvm-dis (its sandbox allows process-exec only for loginwindow and LockScreen), so the translations of the library of the compositor are made here, by another process, and read
// from the shared cache.
//   tools/air_prewarm FILE.metallib DIR [CACHE_DIR [FUNCTION CONSTANT=HEX[,CONSTANT=HEX...]]]
// DIR is where the translator and its tools are. CACHE_DIR is the cache the plug-in uses (RN_AIR_CACHE_DIR); the default is the shared one. The marker "ready" is written into the
// cache when the library is done: a process that cannot translate gets a device only when that marker is there.
#include "../RedNaviMTL/metallib.h"
#include "../RedNaviMTL/rn_air.h"
#include "../RedNaviMTL/rn_air_cache.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <errno.h>
#include <ctype.h>
#include <dirent.h>
#include <unistd.h>
#include "air_spirv_validate.h"

void rn_log(const char *fmt, ...) { (void)fmt; }

#define SHARED_CACHE "/Users/Shared/rednavi-air-cache"
#define MAX_CONSTANTS 64
#define MAX_CONSTANT_BYTES 16

// The wrapper caches on translation success, before an external validator can
// run. Translate into a private staging directory and publish to the shared
// cache only after ALL outputs have passed spirv-val.
static int cache_root_ready(const char *root) {
    struct stat st;
    if (mkdir(root, 0755) && errno != EEXIST) return 0;
    return lstat(root, &st) == 0 && S_ISDIR(st.st_mode) && !(st.st_mode & 022);
}
static int staged_name(const char *s) {
    if (strlen(s) != 20 || strcmp(s + 16, ".spv")) return 0;
    for (int i = 0; i < 16; i++) if (!isxdigit((unsigned char)s[i])) return 0;
    return 1;
}
static void discard_stage(const char *stage) {
    DIR *dir = opendir(stage);
    if (!dir) return;
    struct dirent *e;
    while ((e = readdir(dir))) {
        if (!staged_name(e->d_name)) continue;
        char path[1400];
        if (snprintf(path, sizeof(path), "%s/%s", stage, e->d_name) < (int)sizeof(path)) unlink(path);
    }
    closedir(dir);
    rmdir(stage);
}
static int publish_stage(const char *stage, const char *root, unsigned *published) {
    DIR *dir = opendir(stage);
    if (!dir) return 0;
    int ok = 1;
    struct dirent *e;
    *published = 0;
    while ((e = readdir(dir))) {
        if (!staged_name(e->d_name)) continue;
        char src[1400], dst[1400];
        struct stat st;
        if (snprintf(src, sizeof(src), "%s/%s", stage, e->d_name) >= (int)sizeof(src) ||
            snprintf(dst, sizeof(dst), "%s/%s", root, e->d_name) >= (int)sizeof(dst) ||
            lstat(src, &st) || !S_ISREG(st.st_mode) || rename(src, dst)) { ok = 0; break; }
        ++*published;
    }
    closedir(dir);
    return ok && *published > 0;
}

static int hex_digit(unsigned char c) {
    if (c >= '0' && c <= '9') return c - '0';
    c = (unsigned char)tolower(c);
    return c >= 'a' && c <= 'f' ? c - 'a' + 10 : -1;
}

static int parse_constants(char *cursor, rn_air_const *constants, uint8_t values[][MAX_CONSTANT_BYTES]) {
    int count = 0;
    char *item;
    while ((item = strsep(&cursor, ",")) != NULL) {
        if (count == MAX_CONSTANTS) return -1;
        const char *identifier = strsep(&item, "=");
        const char *hex = item;
        if (!hex || !*identifier) return -1;
        int32_t index = -1;
        const char *name = NULL;
        if (isdigit((unsigned char)*identifier)) {
            char *end;
            errno = 0;
            const unsigned long value = strtoul(identifier, &end, 10);
            if (errno || value > INT32_MAX || *end) return -1;
            index = (int32_t)value;
        } else {
            if (!rn_air_fc_name_ok(identifier)) return -1;
            name = identifier;
        }
        const size_t length = strlen(hex);
        if (!length || length % 2 || length / 2 > MAX_CONSTANT_BYTES) return -1;
        for (size_t i = 0; i < length / 2; ++i) {
            const int high = hex_digit((unsigned char)hex[2 * i]);
            const int low = hex_digit((unsigned char)hex[2 * i + 1]);
            if (high < 0 || low < 0) return -1;
            values[count][i] = (uint8_t)(high * 16 + low);
        }
        constants[count] = (rn_air_const){index, name, (uint32_t)(length / 2), values[count]};
        count++;
    }
    return count;
}

int main(int argc, char **argv) {
    if (argc != 3 && argc != 4 && argc != 6) {
        puts("usage: air_prewarm FILE.metallib DIR [CACHE_DIR [FUNCTION CONSTANT=HEX[,CONSTANT=HEX...]]]");
        return 2;
    }
    const char *cache = argc > 3 ? argv[3] : SHARED_CACHE;
    const char *function = argc == 6 ? argv[4] : NULL;
    rn_air_const constants[MAX_CONSTANTS];
    uint8_t values[MAX_CONSTANTS][MAX_CONSTANT_BYTES];
    int count = 0;
    if (function) {
        count = parse_constants(argv[5], constants, values);
        if (count <= 0) { fputs("Invalid function constants. Use INDEX=HEX or NAME=HEX entries.\n", stderr); return 2; }
    }
    if (getenv("RN_AIR_NO_CACHE")) {
        fputs("air_prewarm requires a writable cache\n", stderr);
        return 2;
    }
    const char *ll_dir = getenv("RN_AIR_LL_DIR");
    if (getenv("RN_AIR_CACHE_ONLY") && (!ll_dir || !*ll_dir)) {
        fputs("Set RN_AIR_LL_DIR to the prepared AIR text directory in cache-only mode\n", stderr);
        return 2;
    }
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
    if (!cache_root_ready(cache)) { fprintf(stderr, "unsafe or unavailable cache %s\n", cache); return 1; }
    char stageDir[1400];
    if (snprintf(stageDir, sizeof(stageDir), "%s/.air-prewarm.XXXXXX", cache) >= (int)sizeof(stageDir) ||
        !mkdtemp(stageDir)) { perror("cannot create private AIR cache stage"); return 1; }
    if (setenv("RN_AIR_CACHE_DIR", stageDir, 1)) { discard_stage(stageDir); return 1; }
    unsigned ok = 0, failed = 0;
    for (unsigned i = 0; i < total; i++) {
        if (function && strcmp(fn[i].name, function)) continue;
        const unsigned t = fn[i].type < 3 ? fn[i].type : 2;
        rn_air_kernel_info info; memset(&info, 0, sizeof(info));
        uint32_t *spv = NULL; size_t bytes = 0; char err[400] = "";
        const int stage = t == 0 ? RN_AIR_VERTEX : t == 1 ? RN_AIR_FRAGMENT : RN_AIR_KERNEL;
        const int rc = rn_air_stage_for_prewarm(argv[2], stage, d + fn[i].bitcode_off, fn[i].bitcode_size, fn[i].name,
            constants, (unsigned)count, &info, &spv, &bytes, err, sizeof(err));
        if (!rc) {
            if (rn_air_validate_spirv(argv[2], spv, bytes, err, sizeof(err))) {
                failed++;
                printf("  %s: SPIR-V validation failed: %s\n", fn[i].name, err);
            } else ok++;
            rn_air_free(spv, bytes);
        } else { failed++; printf("  %s: %s\n", fn[i].name, err); }
    }
    unsigned published = 0;
    int ready = ok && !failed && publish_stage(stageDir, cache, &published);
    discard_stage(stageDir);
    printf("externally validated %u, failed %u, published %u cache entries into %s\n", ok, failed, published, cache);
    if (ok && !ready) fprintf(stderr, "the validated cache was NOT published (failed translation/validation or cache write)\n");
    if (!function && ready) {
        char path[1400];
        snprintf(path, sizeof(path), "%s/ready", cache);
        FILE *m = fopen(path, "a"); // Advisory; only fully verified libraries get this marker.
        if (!m || fprintf(m, "%s translations %u\n", argv[1], ok) < 0 || fclose(m) != 0) {
            fprintf(stderr, "cannot write the marker %s\n", path);
            return 1;
        }
    }
    return ready ? 0 : 1;
}
