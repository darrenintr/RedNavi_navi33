// Writes the LLVM IR text of every function of a .metallib into the cache of texts, so that a process that may not run llvm-dis can still translate them: the window server may not
// run any tool (its sandbox allows process-exec only for loginwindow and LockScreen), but the specialisation of a function and its lowering to SPIR-V are done in that process
// itself, so only the text of the function has to come from elsewhere.
//   tools/air_ll_cache FILE.metallib DIR [CACHE_DIR]
// DIR holds llvm-dis. The translator opens ll64/<entry>.ll in the cache.
// Each entry is a hard link to the text object for its bitcode hash.
#include "../RedNaviMTL/metallib.h"
#include "../RedNaviMTL/rn_air_cache.h"
#include <errno.h>
#include <spawn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/stat.h>
#include <sys/wait.h>

extern char **environ;

void rn_log(const char *fmt, ...) { (void)fmt; }

static int directory_ready(const char *path) {
    struct stat st;
    if (mkdir(path, 0755) != 0 && errno != EEXIST) return 0;
    return lstat(path, &st) == 0 && S_ISDIR(st.st_mode) && !(st.st_mode & 022);
}

static int disassemble(char *tool, const uint8_t *bc, size_t bytes, const char *objects, const char *out) {
    char tmp_bc[1300], tmp_ll[1300];
    snprintf(tmp_bc, sizeof(tmp_bc), "%s/.bc.XXXXXX", objects);
    snprintf(tmp_ll, sizeof(tmp_ll), "%s/.ll.XXXXXX", objects);
    int fd = mkstemp(tmp_bc);
    if (fd < 0) return 0;
    FILE *f = fdopen(fd, "wb");
    if (!f) close(fd);
    int ok = f && fwrite(bc, 1, bytes, f) == bytes;
    if (f && fclose(f) != 0) ok = 0;

    fd = ok ? mkstemp(tmp_ll) : -1;
    ok = fd >= 0;
    if (ok) {
        close(fd);
        char *args[] = {tool, tmp_bc, "-o", tmp_ll, NULL};
        pid_t pid;
        int status;
        pid_t done = -1;
        if (posix_spawn(&pid, tool, NULL, NULL, args, environ) == 0) {
            do { done = waitpid(pid, &status, 0); } while (done < 0 && errno == EINTR);
        }
        ok = done > 0 && WIFEXITED(status) && WEXITSTATUS(status) == 0 &&
             chmod(tmp_ll, 0644) == 0 && (link(tmp_ll, out) == 0 || errno == EEXIST);
        unlink(tmp_ll);
    }
    unlink(tmp_bc);
    return ok;
}

int main(int argc, char **argv) {
    if (argc < 3) { puts("usage: air_ll_cache FILE.metallib DIR [CACHE_DIR]"); return 2; }
    const char *dir = argv[2];
    const char *cache = argc > 3 ? argv[3] : RN_AIR_SHARED_CACHE;
    char ll_dir[1024], objects[1100];
    if (snprintf(ll_dir, sizeof(ll_dir), "%s/" RN_AIR_LL_SUBDIR, cache) >= (int)sizeof(ll_dir) ||
        !directory_ready(cache) || !directory_ready(ll_dir)) {
        fprintf(stderr, "cannot prepare the AIR text cache under %s\n", cache);
        return 1;
    }
    snprintf(objects, sizeof(objects), "%s/" RN_AIR_LL_OBJECTS, ll_dir);
    if (!directory_ready(objects)) { fprintf(stderr, "cannot prepare %s\n", objects); return 1; }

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
        const uint64_t hash = rn_air_hash(RN_AIR_HASH_SEED, bc, fn[i].bitcode_size);
        char out[1200], named[1600];
        snprintf(out, sizeof(out), "%s/%016llx.ll", objects, (unsigned long long)hash);
        if (!rn_air_cache_entry_name_ok(fn[i].name) ||
            snprintf(named, sizeof(named), "%s/%s.ll", ll_dir, fn[i].name) >= (int)sizeof(named)) {
            fprintf(stderr, "invalid AIR cache entry name %s\n", fn[i].name);
            failed++;
            continue;
        }
        if (access(out, R_OK) != 0 && !disassemble(tool, bc, fn[i].bitcode_size, objects, out)) {
            fprintf(stderr, "  %s: llvm-dis failed\n", fn[i].name);
            failed++;
            continue;
        }
        struct stat object, entry;
        if (lstat(out, &object) != 0 || !S_ISREG(object.st_mode) || !object.st_size) {
            fprintf(stderr, "invalid AIR text object %s\n", out);
            failed++;
        } else if (link(out, named) == 0) {
            made++;
        } else if (errno != EEXIST || lstat(named, &entry) != 0 ||
                   entry.st_dev != object.st_dev || entry.st_ino != object.st_ino) {
            fprintf(stderr, "  %s: AIR cache name already belongs to different bitcode or cannot be linked\n", fn[i].name);
            failed++;
        }
    }
    printf("the cache of texts holds %u new entries, %u failed\n", made, failed);
    if (failed) return 1;

    char path[1200];
    snprintf(path, sizeof(path), "%s/ready", cache);
    FILE *m = fopen(path, "a");
    if (!m) { perror(path); return 1; }
    int marked = fprintf(m, "%s " RN_AIR_LL_MARKER " %u\n", argv[1], total);
    if (fclose(m) != 0 || marked < 0) { perror(path); return 1; }
    return 0;
}
