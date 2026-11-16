#include "rn_air.h"
#include "rn_vk.h"
#include <dlfcn.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>
#include <fcntl.h>
#include <string.h>
#include <pthread.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <errno.h>

typedef void (*free_fn)(void *, size_t);

static void *g_lib;
typedef int (*translate_stage_fn)(unsigned, const void *, size_t, const char *, rn_air_kernel_info *, uint32_t **, size_t *, char *, size_t);
static translate_stage_fn g_translate;
typedef int (*translate_fc_fn)(unsigned, const void *, size_t, const char *, const rn_air_const *, unsigned, rn_air_kernel_info *, uint32_t **, size_t *, char *, size_t);
static translate_fc_fn g_translate_fc;
static free_fn g_free;

static int load(const char *dir, char *err, size_t errlen) {
    if (g_translate) return 0;
    if (!dir) dir = rn_vk_dir();
    char path[1024];
    snprintf(path, sizeof(path), "%s/librn_air2spirv.dylib", dir);
    // The translator runs llvm-dis and spirv-val from DIR; they find their libraries (libLLVM, libSPIRV-Tools) there only through the library path, which a child process takes from the
    // environment (inside a process that did not start with it, such as WindowServer, it is only for the children).
    {
        const char *old = getenv("DYLD_LIBRARY_PATH");
        char lp[2048];
        snprintf(lp, sizeof(lp), "%s%s%s", dir, old && *old ? ":" : "", old && *old ? old : "");
        setenv("DYLD_LIBRARY_PATH", lp, 1);
    }
    g_lib = dlopen(path, RTLD_NOW | RTLD_LOCAL);
    if (!g_lib) { snprintf(err, errlen, "no AIR translator: %s", dlerror()); return 1; }
    // tools next to the library, if any
    static const char *const tools[][2] = {{"METAL2VULKAN_LLVM_DIS", "llvm-dis"}, {"METAL2VULKAN_SPIRV_VAL", "spirv-val"}};
    for (unsigned i = 0; i < 2; i++) {
        char tp[1024];
        snprintf(tp, sizeof(tp), "%s/%s", dir, tools[i][1]);
        // The tool is named by its path, so that it is found whatever the PATH of the process is. The check is stat and not access(X_OK): the sandbox of the window server
        // refuses the execute permission of any file but the few it lets run, so access() says no even for a file that is there.
        struct stat tst;
        if (!getenv(tools[i][0]) && stat(tp, &tst) == 0) setenv(tools[i][0], tp, 0);
    }
    g_translate = (translate_stage_fn)dlsym(g_lib, "rn_air_translate_stage");
    g_translate_fc = (translate_fc_fn)dlsym(g_lib, "rn_air_translate_stage_fc");
    g_free = (free_fn)dlsym(g_lib, "rn_air_free");
    if (!g_translate || !g_free) { snprintf(err, errlen, "%s does not export rn_air_translate_stage and rn_air_free", path); g_translate = NULL; return 1; }
    return 0;
}

// ---------------------------------------------------------------------------------------------------------------------------------- translation cache
// Translating one function takes seconds (QuartzCore asks for a hundred specializations when WindowServer starts), so the result is kept on disk, keyed by a hash of everything that
// goes into it: the translator library (size and time), the stage, the entry, the bitcode and the function constants. Only successes are kept. The directory is the one
// RN_AIR_CACHE_DIR names, or the shared one, or the user's own cache directory (confstr), mode 0700. It is used only if nobody else can write it: SPIR-V from there goes to the GPU.
// RN_AIR_NO_CACHE=1 turns it off.
#define RN_CACHE_MAGIC 0x31434e52u            // "RNC1"
typedef struct { uint32_t magic; uint32_t info_size; uint64_t spirv_bytes; uint64_t key; } rn_cache_head;

// The shared cache of the translations. The window server is the process that needs it the most, and it runs as _windowserver: its home is /var/empty, which it cannot write, and its
// sandbox lets it exec only loginwindow and LockScreen, so it can never run llvm-dis. The translations are therefore made by another process and read from here.
#define RN_AIR_SHARED_CACHE "/Users/Shared/rednavi-air-cache"
#define RN_AIR_CACHE_READY "/Users/Shared/rednavi-air-cache/ready"

static uint64_t fnv(uint64_t h, const void *p, size_t n) { const uint8_t *b = p; for (size_t i = 0; i < n; i++) h = (h ^ b[i]) * 1099511628211ull; return h; }

static const char *cache_dir(void) {
    static char dir[1024];
    static int state;                              // 0 not tried, 1 usable, -1 not
    static pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER;
    pthread_mutex_lock(&mu);
    if (!state) {
        state = -1;
        if (!getenv("RN_AIR_NO_CACHE")) {
            const char *named = getenv("RN_AIR_CACHE_DIR");
            struct stat st;
            if (named && *named) {                  // the directory the caller names
                snprintf(dir, sizeof(dir), "%s", named);
                mkdir(dir, 0755);
                if (stat(dir, &st) == 0 && S_ISDIR(st.st_mode) && !(st.st_mode & 022)) state = 1;
            } else {
                snprintf(dir, sizeof(dir), "%s", RN_AIR_SHARED_CACHE);
                if (stat(dir, &st) == 0 && S_ISDIR(st.st_mode) && !(st.st_mode & 022)) state = 1;
                else {                              // the user's own cache directory
                    char base[900];
                    if (confstr(_CS_DARWIN_USER_CACHE_DIR, base, sizeof(base))) {
                        snprintf(dir, sizeof(dir), "%sorg.rednavi.metal", base);
                        mkdir(dir, 0700);
                        if (stat(dir, &st) == 0 && S_ISDIR(st.st_mode) && st.st_uid == geteuid() && !(st.st_mode & 022)) state = 1;
                    }
                }
            }
        }
    }
    const int ok = state > 0;
    pthread_mutex_unlock(&mu);
    return ok ? dir : NULL;
}

// Whether the shared cache holds the translations of a whole library: the marker is written by the tool that made them (tools/air_prewarm.c), when it is done. A process that cannot
// translate anything itself (the window server cannot run llvm-dis) may use the cache, but only when it is complete.
static int cache_ready(void) {
    const char *cdir = cache_dir();
    if (!cdir) return 0;
    char path[1200];
    snprintf(path, sizeof(path), "%s/ready", cdir);
    struct stat st;
    return stat(path, &st) == 0;
}

static uint64_t lib_stamp;
static uint64_t cache_key(const char *dir, int stage, const void *bitcode, size_t bytes, const char *entry, const rn_air_const *consts, unsigned nconsts) {
    if (!lib_stamp) {
        struct stat st; char path[1100];
        snprintf(path, sizeof(path), "%s/librn_air2spirv.dylib", dir ? dir : rn_vk_dir());
        lib_stamp = stat(path, &st) == 0 ? ((uint64_t)st.st_size << 20) ^ (uint64_t)st.st_mtimespec.tv_sec : 1;
    }
    uint64_t h = 14695981039346656037ull;
    h = fnv(h, &lib_stamp, sizeof(lib_stamp));
    h = fnv(h, &stage, sizeof(stage));
    h = fnv(h, entry, strlen(entry) + 1);
    h = fnv(h, bitcode, bytes);
    for (unsigned i = 0; i < nconsts; i++) {
        h = fnv(h, &consts[i].index, sizeof(int32_t));
        if (consts[i].name) h = fnv(h, consts[i].name, strlen(consts[i].name) + 1);
        h = fnv(h, &consts[i].size, sizeof(uint32_t));
        h = fnv(h, consts[i].data, consts[i].size);
    }
    return h;
}

// Buffers handed out from the cache are malloc'd here, not by the translator: rn_air_free tells them apart.
static void **g_cached; static size_t g_ncached, g_capcached;
static pthread_mutex_t g_cmu = PTHREAD_MUTEX_INITIALIZER;
static void remember(void *p) {
    pthread_mutex_lock(&g_cmu);
    if (g_ncached == g_capcached) { g_capcached = g_capcached ? g_capcached * 2 : 64; g_cached = realloc(g_cached, g_capcached * sizeof(void *)); }
    g_cached[g_ncached++] = p;
    pthread_mutex_unlock(&g_cmu);
}
static int forget(void *p) {
    int found = 0;
    pthread_mutex_lock(&g_cmu);
    for (size_t i = 0; i < g_ncached; i++) if (g_cached[i] == p) { g_cached[i] = g_cached[--g_ncached]; found = 1; break; }
    pthread_mutex_unlock(&g_cmu);
    return found;
}

static int cache_load(const char *cdir, uint64_t key, rn_air_kernel_info *info, uint32_t **spirv, size_t *spirv_bytes) {
    char path[1200];
    snprintf(path, sizeof(path), "%s/%016llx.spv", cdir, (unsigned long long)key);
    int fd = open(path, O_RDONLY | O_NOFOLLOW);
    if (fd < 0) return 0;
    rn_cache_head h;
    int ok = 0;
    uint32_t *buf = NULL;
    if (read(fd, &h, sizeof(h)) == (ssize_t)sizeof(h) && h.magic == RN_CACHE_MAGIC && h.key == key && h.info_size == sizeof(*info) && h.spirv_bytes && h.spirv_bytes < (64u << 20) && !(h.spirv_bytes & 3)) {
        buf = malloc(h.spirv_bytes);
        if (buf && read(fd, info, sizeof(*info)) == (ssize_t)sizeof(*info) && read(fd, buf, h.spirv_bytes) == (ssize_t)h.spirv_bytes && buf[0] == 0x07230203u) ok = 1;
    }
    close(fd);
    if (!ok) { free(buf); return 0; }
    remember(buf);
    *spirv = buf; *spirv_bytes = h.spirv_bytes;
    return 1;
}

static void cache_store(const char *cdir, uint64_t key, const rn_air_kernel_info *info, const uint32_t *spirv, size_t spirv_bytes) {
    char path[1200], tmp[1260];
    snprintf(path, sizeof(path), "%s/%016llx.spv", cdir, (unsigned long long)key);
    snprintf(tmp, sizeof(tmp), "%s.%d.%p", path, (int)getpid(), (void *)&path);
    int fd = open(tmp, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW, 0644);   // the window server reads the cache of another user
    if (fd < 0) return;
    rn_cache_head h = {RN_CACHE_MAGIC, (uint32_t)sizeof(*info), spirv_bytes, key};
    int ok = write(fd, &h, sizeof(h)) == (ssize_t)sizeof(h) && write(fd, info, sizeof(*info)) == (ssize_t)sizeof(*info) && write(fd, spirv, spirv_bytes) == (ssize_t)spirv_bytes;
    close(fd);
    if (ok) rename(tmp, path); else unlink(tmp);
}

// Whether the translator can work in this process. The translator runs llvm-dis and spirv-val as child processes, and the sandbox of the window server forbids
// that: its profile (System/Library/Sandbox/Profiles/com.apple.WindowServer.sb) allows process-fork but process-exec only for loginwindow and LockScreen. A process that
// cannot translate anything must not get a device: a device whose every pipeline fails draws nothing, which is a black screen instead of the software path. The tools are
// tried once here, in a child, and the answer is kept. A process that cannot run them may still use the translations of the shared cache, when the cache says it is complete.
static int tools_ok(const char *dir) {
    char path[1024];
    snprintf(path, sizeof(path), "%s/llvm-dis", dir);
    if (access(path, X_OK) != 0) return 0;
    pid_t pid = fork();
    if (pid < 0) return 0;
    if (pid == 0) {
        char *argv[3] = {path, "--version", NULL};
        execv(path, argv);
        _exit(127);
    }
    int status = 0;
    while (waitpid(pid, &status, 0) < 0) { if (errno != EINTR) return 0; }
    return WIFEXITED(status) && WEXITSTATUS(status) == 0;
}

// Whether the translator is there. The library is loaded once and kept: a device that cannot turn a shader into SPIR-V is of no use to a client that draws, and such a client
// gets a black screen instead of the software path, so the plug-in asks this before it hands out a device.
int rn_air_available(const char *dir) {
    static int state;                              // 0 not tried, 1 usable, -1 not
    static pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER;
    pthread_mutex_lock(&mu);
    if (!state) {
        state = -1;
        if (!dir) dir = rn_vk_dir();
        char err[200] = "";
        if (load(dir, err, sizeof(err)) == 0 && (tools_ok(dir) || cache_ready())) state = 1;
    }
    pthread_mutex_unlock(&mu);
    return state == 1;
}

int rn_air_translate_stage(const char *dir, int stage, const void *bitcode, size_t bytes, const char *entry, rn_air_kernel_info *info, uint32_t **spirv, size_t *spirv_bytes, char *err, size_t errlen) {
    return rn_air_translate_stage_fc(dir, stage, bitcode, bytes, entry, NULL, 0, info, spirv, spirv_bytes, err, errlen);
}

int rn_air_translate_stage_fc(const char *dir, int stage, const void *bitcode, size_t bytes, const char *entry, const rn_air_const *consts, unsigned nconsts, rn_air_kernel_info *info, uint32_t **spirv, size_t *spirv_bytes, char *err, size_t errlen) {
    if (load(dir, err, errlen)) return 1;
    if (nconsts && !g_translate_fc) { snprintf(err, errlen, "the AIR translator library has no rn_air_translate_stage_fc (function constants)"); return 1; }
    const char *cdir = cache_dir();
    uint64_t key = 0;
    if (cdir) {
        key = cache_key(dir, stage, bitcode, bytes, entry, consts, nconsts);
        if (cache_load(cdir, key, info, spirv, spirv_bytes)) return 0;
    }
    const int rc = nconsts ? g_translate_fc((unsigned)stage, bitcode, bytes, entry, consts, nconsts, info, spirv, spirv_bytes, err, errlen)
                           : g_translate((unsigned)stage, bitcode, bytes, entry, info, spirv, spirv_bytes, err, errlen);
    if (!rc && cdir) cache_store(cdir, key, info, *spirv, *spirv_bytes);
    return rc;
}

int rn_air_translate(const char *dir, const void *bitcode, size_t bytes, const char *entry, rn_air_kernel_info *info, uint32_t **spirv, size_t *spirv_bytes, char *err, size_t errlen) {
    return rn_air_translate_stage(dir, RN_AIR_KERNEL, bitcode, bytes, entry, info, spirv, spirv_bytes, err, errlen);
}

void rn_air_free(uint32_t *spirv, size_t bytes) {
    if (forget(spirv)) { free(spirv); return; }
    if (g_free) g_free(spirv, bytes);
}
