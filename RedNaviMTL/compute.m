// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026 Helemen7 and RedNavi contributors

// The compute path of the Metal plug-in on RADV (docs/M6_METAL_ON_RADV.md, step 1): a command queue, command buffers, a compute command encoder, buffers and compute pipeline
// states that run on rn_vk. These are classes of their own that declare the Metal protocols (not subclasses of the vendor classes of the Apple drivers, which are tied to the
// kernel's command path); Metal.framework only needs them to answer the protocols' methods. Only what the compute path uses is implemented; anything else sent to them is a
// bug to find (unrecognized selector), and the render and blit encoders are nil on purpose: WindowServer and Core Animation must stay on their software fallback.
//
// Gate: the device methods below hand out these objects only in a process that has RN_METAL_COMPUTE set in its environment. Without it newCommandQueue* answer nil, as before,
// and newBuffer* go to the superclass. A real command queue given to every process would make Core Animation ask for render pipelines at once.
//
// Private entry for the shader bypass (until the AIR to SPIR-V translator exists): -[RedNaviMTLDevice rn_newComputePipelineWithSPIRV:bufferCount:pushBytes:] returns an
// id<MTLComputePipelineState> built from raw SPIR-V (entry point "main"). Buffers are bound at indices 0..bufferCount-1 with -setBuffer:offset:atIndex: (offset must be 0),
// -setBytes:length:atIndex: with an index >= bufferCount fills the push constants.
#include <mach/mach.h>
#include <mach/mach_time.h>
#include <mach/mach_vm.h>
#include <mach/vm_region.h>
#include <os/lock.h>
#include <os/log.h>
#include <CommonCrypto/CommonDigest.h>
#include <crt_externs.h>
#include <dlfcn.h>
#import <Foundation/Foundation.h>
#pragma clang diagnostic ignored "-Wunguarded-availability-new"   // protocol methods newer than the deployment target are answered when Metal asks
#import <Metal/Metal.h>
#import <objc/runtime.h>
#import <objc/message.h>
#include <IOSurface/IOSurfaceRef.h>
#include <IOKit/IOKitLib.h>
#include <ImageIO/ImageIO.h>                    // RN_DUMP_PASSES
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/sysctl.h>
#include <fcntl.h>
#include <stdatomic.h>
#include <unistd.h>
#include <pthread.h>
#include <stdlib.h>
#include <time.h>
#include "rn_vk.h"
#include "rn_caps.h"
#include "rn_admission.h"
#include "rn_vt_bridge.h"
#include "rn_hang.h"
#include "rn_surface_rows.h"
#include "rn_vm_region_cache.h"
#include "rn_surface_seed.h"
#include "rn_host_import_share.h"
#include "rn_air.h"
#include "rn_ms_patch.h"
#include "metallib.h"
#include "../RedNavi/rn_uapi.h"

extern void rn_log(const char *fmt, ...);
extern int rn_diag;                      // diagnostics on (plugin.m): /Users/Shared/rednavi-log, or a test process

// Which processes get the plug-in's queues, textures and the rest. Until now only the ones started with RN_METAL_COMPUTE in their environment, so WindowServer kept its software
// compositor. The environment variable still works (except when rednavi_mtl_gate=0 or rednavi-off forces off); the files /Users/Shared/rednavi-on and
// /Users/Shared/rednavi-off, the bundle allowlist, and rednavi_mtl_gate (via sysctl kern.bootargs or RedNaviAccel2's RedNaviMetalGate IORegistry property) decide once per process.
static const char *rn_bundle_allowlist_path(void) {
    static char path[1024];
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        Dl_info info;
        if (dladdr((void *)rn_bundle_allowlist_path, &info) && info.dli_fname) {
            char probe[1024];
            strlcpy(probe, info.dli_fname, sizeof(probe));
            char *slash = strstr(probe, "/Contents/MacOS/");
            if (slash) {
                *slash = 0;
                snprintf(path, sizeof(path), "%s/Contents/Resources/allowlist.txt", probe);
                return;
            }
            path[0] = '\0';
            return;
        }
        strlcpy(path, "/Library/GPUBundles/RedNaviMTLDriver.bundle/Contents/Resources/allowlist.txt", sizeof(path));
    });
    return path;
}

static BOOL rn_gate_allowlist_lookup(const char *name, const char *bundlePath) {
    if (!name || !name[0]) return NO;
    const rn_shared_on_state file = rn_read_shared_on_state(bundlePath, name);
    if (file != RN_SHARED_ON_MISSING && file != RN_SHARED_ON_DENIED) return file == RN_SHARED_ON_LISTED;
    static const char *const allowed[] = {
        "WindowServer",
        "Xcode",
        "Simulator",
        "simctl",
        "com.apple.CoreSimulator.CoreSimulatorService",
        "SimRenderServer",
        "SimMetalHost",
        "Google Chrome",
        "Google Chrome Helper (GPU)",
        "Google Chrome Helper (Aperitif)",
        "Google Chrome Helper (Aperitif GPU)",
        "Chromium",
        "Chromium Helper (GPU)",
        "Brave Browser",
        "Brave Browser Helper (GPU)",
        "Microsoft Edge",
        "Microsoft Edge Helper (GPU)",
        "Arc",
        "Arc Helper (GPU)",
        "firefox",
        "plugin-container",
        "Orion",
        "Maps",
        "com.apple.WebKit.GPU",
        "Antigravity",
        "Antigravity Helper",
        "Antigravity Helper (GPU)",
        "Finder",
        "Dock",
        "com.apple.dock.extra",
        "DockHelper",
        "ControlCenter",
        "NotificationCenter",
        "Spotlight",
        "System Settings",
        "Terminal",
        "WindowManager",
        "iconservicesagent",
        "WallpaperAgent",
        "WallpaperAerialsExtension",
        "WallpaperVideoExtension",
        "WallpaperDynamicExtension",
        "WallpaperImageExtension",
        "WallpaperGradientExtension",
        "NeptuneOneWallpaper",
        "VTDecoderXPCService",
    };
    for (size_t i = 0; i < sizeof(allowed) / sizeof(allowed[0]); i++) {
        if (!strcmp(name, allowed[i])) return YES;
    }
    return NO;
}

static BOOL rn_gate_default_allowlist(const char *name) {
    return rn_gate_allowlist_lookup(name, rn_bundle_allowlist_path());
}

// Chromium and the applications built on it (Electron, CEF) run their GPU process under a helper name of the application ("Devin Helper", "MiniMax Code Helper"), so a list of names
// never has them all, and a GPU process that is refused does its work on the CPU (the one of Devin kept a whole core busy, 2026-12-05). The process type argument says what the
// process is whatever it is called (rn_argv_is_chromium_gpu_process). A match counts as a hit of the bundle allowlist and follows that file: a "!Name" line there keeps one helper
// out, and a malformed file lists nobody.
static BOOL rn_gate_chromium_gpu_lookup(const char *name, const char *bundlePath, int argc, const char *const *argv) {
    if (!rn_argv_is_chromium_gpu_process(argc, argv)) return NO;
    const rn_shared_on_state file = rn_read_shared_on_state(bundlePath, name);
    return file != RN_SHARED_ON_EXCLUDED && file != RN_SHARED_ON_INVALID;
}

// _NSGetArgv() is the argument vector of this process: a read of its own memory, which a sandbox profile cannot refuse the way it refuses a sysctl or a file.
static BOOL rn_gate_default_chromium_gpu(const char *name) {
    return rn_gate_chromium_gpu_lookup(name, rn_bundle_allowlist_path(), *_NSGetArgc(), (const char *const *)*_NSGetArgv());
}

static int rn_ioreg_metal_gate(void) {
    CFMutableDictionaryRef match = IOServiceMatching("RedNaviAccel2");
    if (!match) return -1;
    io_service_t svc = IOServiceGetMatchingService(0, match);
    if (!svc) return -1;
    int gate = -1;
    CFTypeRef prop = IORegistryEntryCreateCFProperty(svc, CFSTR("RedNaviMetalGate"), kCFAllocatorDefault, 0);
    if (prop) {
        if (CFGetTypeID(prop) == CFNumberGetTypeID()) {
            int32_t v = -1;
            if (CFNumberGetValue((CFNumberRef)prop, kCFNumberSInt32Type, &v) && v >= 0 && v <= 2) gate = v;
        }
        CFRelease(prop);
    }
    IOObjectRelease(svc);
    return gate;
}

static BOOL rn_gate(void) {
    static BOOL on;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
#ifdef RN_MTL_OFFSCREEN_TEST
        const char *process = getprogname();
        if (getenv("RN_METAL_COMPUTE") &&
            (!strcmp(process, "mtl_init_harness") || !strcmp(process, "ca_renderer_test"))) { on = YES; return; }
#endif
        struct stat st;
        const BOOL offFilePresent = (stat("/Users/Shared/rednavi-off", &st) == 0);
        if (offFilePresent) { on = NO; return; }
        const BOOL envCompute = (getenv("RN_METAL_COMPUTE") != NULL);
        char name[128];
        rn_normalize_process_name(getprogname(), name, sizeof(name));
        // simctl renders its screenshots with Core Image, which builds its filter graph from stitched Metal libraries. The plug-in cannot stitch AIR functions, and the picture
        // Core Image then made was transparent black (2026-11-28). Without a device of this plug-in Core Image takes its CPU path and the PNG is the screen of the device.
        if (!envCompute && !strcmp(name, "simctl")) { on = NO; return; }
        int bootGate = -1;
        // kern.bootargs is a sysctl; when sandbox profiles deny it, fall back to
        // RedNaviAccel2's published RedNaviMetalGate IORegistry property.
        {
            static char args[8192];
            size_t argslen = sizeof(args);
            if (sysctlbyname("kern.bootargs", args, &argslen, NULL, 0) == 0) {
                if (argslen < sizeof(args)) args[argslen] = '\0';
                else args[sizeof(args) - 1] = '\0';
                bootGate = rn_parse_boot_arg_gate(args);
            }
        }
        if (bootGate < 0) bootGate = rn_ioreg_metal_gate();
        const BOOL needsAllowlist = bootGate == 1;
        const BOOL listed = needsAllowlist && rn_gate_default_allowlist(name);
        const BOOL chromiumGpu = needsAllowlist && !listed && rn_gate_default_chromium_gpu(name);
        const BOOL inAllowlist = listed || chromiumGpu;
        const BOOL bootCritical = rn_is_boot_critical_daemon(name);
        const rn_shared_on_state sharedOn = rn_read_shared_on_state("/Users/Shared/rednavi-on", name);
        const rn_shared_on_state denyFile = rn_read_shared_on_state("/Users/Shared/rednavi-deny", name);
        if (rn_process_denied(sharedOn, denyFile))
            rn_log("admission: process %s excluded by per-process denylist", name);
        else if (bootCritical && !envCompute && sharedOn != RN_SHARED_ON_LISTED)
            rn_log("admission: boot/auth daemon %s excluded by default safety policy", name);
        const char *request = getenv("RN_METAL_REQUEST");
        if (bootGate == 1 && !inAllowlist && !bootCritical && !request) {
            // Only the app doing the rendering, not its launcher or a parent bundle.
            NSDictionary *info = NSBundle.mainBundle.infoDictionary;
            id category = info[@"LSApplicationCategoryType"];
            if ([info[@"CFBundlePackageType"] isEqual:@"APPL"] && [category isKindOfClass:NSString.class] &&
                rn_is_game_category([category UTF8String])) {
                rn_shared_on_state file = rn_read_shared_on_state(rn_bundle_allowlist_path(), name);
                if (file == RN_SHARED_ON_UNLISTED || file == RN_SHARED_ON_EMPTY)
                    request = "1"; // Same exclusion and readability checks as an explicit app request.
            }
        }
        on = rn_gate_eval_request(offFilePresent, envCompute, request, bootGate, inAllowlist, bootCritical, sharedOn, denyFile);
        if (on && chromiumGpu && !rn_gate_eval_request(offFilePresent, envCompute, request, bootGate, NO, bootCritical, sharedOn, denyFile))
            rn_log("admission: process %s admitted as a Chromium GPU process (--type=gpu-process)", name);
    });
    return on;
}

static _Atomic long g_cap_queries;   // the capability questions of the compositor: hundreds a second, and the answer is the same
static _Atomic long g_tex_live, g_tex_made; static _Atomic unsigned long g_tex_bytes;      // live textures and their bytes (the host copy and the image each take that much), for the log
static _Atomic unsigned long g_buf_bytes, g_heap_bytes;                                    // live non-heap buffers and heaps for currentAllocatedSize
static _Atomic long g_nocopy_copied, g_nocopy_gone, g_nocopy_ro, g_clientgone;   // the copies of the caller's memory that were made, the ones that were not (the memory was gone), and the ones that could not be written back
static _Atomic long g_client_sampled, g_client_sample_changed;   // sampled checks of big client-memory textures and the ones that found a difference
static _Atomic long g_late_candidates, g_late_rewrapped; static _Atomic unsigned long g_late_candidate_bytes;   // surfaces whose writeback could leave the critical path

// The seed of the surfaces. The comparison of every surface against its host copy is the largest cost of the plug-in, and the seed says
// whether the content of a surface moved. One comparison in RN_SEED_SAMPLE is done even when the fast path would skip it: the audit of the
// seed keeps running, and a writer that changes the pixels without moving the seed is caught.
#define RN_SEED_SAMPLE 128
static _Atomic unsigned long g_seed_sample;
#define RN_SEED_WARMUP 8                              // the comparisons of a surface that prove its seed: the fast path waits for them, per surface
#define RN_DMA_HASH_ALWAYS_BYTES (256u << 10)         // small host-DMA surfaces are cheap to content-hash on every same-seed read
#define RN_MTL_MAX_BUFFERS 32
#ifndef RN_MTL_MAX_TEXTURES
#define RN_MTL_MAX_TEXTURES 128
#endif
typedef unsigned __int128 rn_tex_mask;
#define RN_TM_BIT(i) ((rn_tex_mask)1 << (unsigned)(i))
static inline unsigned rn_tm_pop(rn_tex_mask *m) {
    uint64_t lo = (uint64_t)*m;
    if (lo) {
        unsigned idx = (unsigned)__builtin_ctzll(lo);
        *m &= ~RN_TM_BIT(idx);
        return idx;
    }
    uint64_t hi = (uint64_t)(*m >> 64);
    unsigned idx = 64u + (unsigned)__builtin_ctzll(hi);
    *m &= ~RN_TM_BIT(idx);
    return idx;
}
#define RN_MTL_MAX_SAMPLERS 16
#define RN_MTL_MAX_THREADGROUP 32
#define RN_MTL_MAX_FC 128

static rn_hang *g_hang;                            // the recorder of a hang, one per process

// Is the memory of the caller still there? A buffer or a texture made over the caller's memory keeps a pointer to it, and the caller may free it before the object is gone: the
// window server's compositor does that with the client storage of an image, and the copy of that memory took the window server down on the RX 7800 XT (a SIGSEGV and a SIGBUS in
// the copy, docs/M6_DISPLAY_ACCEL.md). The copy is made only into memory that is still mapped, and the range is walked region by region: a range that is only half there is
// not there.
// mach_vm_region walks the task's VM map entries on every commit; cache verified single-region mappings for 200 ms (opt-out via /Users/Shared/rednavi-safecopy or
// RN_MTL_NO_VM_REGION_CACHE=1).
static rn_vm_region_cache g_vm_region_cache;
static os_unfair_lock g_vm_region_cache_lock = OS_UNFAIR_LOCK_INIT;

static bool rn_vm_region_cache_enabled(void) {
    static int enabled = -1;
    if (enabled < 0) {
        const char *off = getenv("RN_MTL_NO_VM_REGION_CACHE");
        if ((off && strcmp(off, "0") != 0) || access("/Users/Shared/rednavi-safecopy", F_OK) == 0) {
            enabled = 0;
        } else {
            enabled = 1;
        }
    }
    return enabled != 0;
}

static void rn_range_cache_invalidate(const void *addr, size_t len) {
    if (!addr || !len || !rn_vm_region_cache_enabled()) return;
    os_unfair_lock_lock(&g_vm_region_cache_lock);
    rn_vm_region_cache_invalidate(&g_vm_region_cache, (uintptr_t)addr, len);
    os_unfair_lock_unlock(&g_vm_region_cache_lock);
}

static bool rn_range_live(const void *addr, size_t len, bool needWrite) {
    if (!addr || !len) return false;
    const uintptr_t baseAddr = (uintptr_t)addr;
    if (len > UINTPTR_MAX - baseAddr) return false;
    const bool useCache = rn_vm_region_cache_enabled();
    uint64_t nowNs = 0;
    if (useCache) {
        nowNs = rn_profile_now();
        os_unfair_lock_lock(&g_vm_region_cache_lock);
        const int hit = rn_vm_region_cache_lookup(&g_vm_region_cache, baseAddr, len, needWrite ? 1 : 0, nowNs, RN_VM_REGION_CACHE_TTL_NS);
        os_unfair_lock_unlock(&g_vm_region_cache_lock);
        if (hit) return true;
    }
    mach_vm_address_t a = (mach_vm_address_t)addr;
    mach_vm_size_t left = len;
    while (left) {
        mach_vm_address_t start = a;
        mach_vm_size_t size = 0;
        vm_region_basic_info_data_64_t info;
        mach_msg_type_number_t count = VM_REGION_BASIC_INFO_COUNT_64;
        mach_port_t name = MACH_PORT_NULL;
        if (mach_vm_region(mach_task_self(), &start, &size, (vm_region_flavor_t)VM_REGION_BASIC_INFO_64, (vm_region_info_t)&info, &count, &name) != KERN_SUCCESS) {
            if (useCache) rn_range_cache_invalidate(addr, len);
            return false;
        }
        // The kernel answers with the region that holds the address, and with the next one when the address is in a hole between two regions: the address must lie inside
        // the region it answered with, or there is nothing there.
        if (start > a || !size || !(info.protection & VM_PROT_READ) || (needWrite && !(info.protection & VM_PROT_WRITE))) {
            if (useCache) rn_range_cache_invalidate(addr, len);
            return false;
        }
        if (useCache && size <= (mach_vm_size_t)(UINTPTR_MAX - (uintptr_t)start)) {
            uint32_t prot = RN_VM_PROT_READ_BIT | ((info.protection & VM_PROT_WRITE) ? RN_VM_PROT_WRITE_BIT : 0u);
            os_unfair_lock_lock(&g_vm_region_cache_lock);
            rn_vm_region_cache_insert(&g_vm_region_cache, (uintptr_t)start, (uintptr_t)(start + size), prot, nowNs);
            os_unfair_lock_unlock(&g_vm_region_cache_lock);
        }
        mach_vm_size_t covered = size - (a - start);
        if (covered > left) covered = left;
        a += covered;
        left -= covered;
    }
    return true;
}

// Diagnosis of leaks (2026-11-07: `leaks WindowServer` found thousands of buffers and textures nobody references): every buffer and texture notes where it was created (a short call stack,
// hashed), the log of the commit statistics lists the creation sites with the most objects still alive. Costs one backtrace per object; opt-in via RN_SITES=1 in the environment.
#include <execinfo.h>
#define RN_NSITES 128
#define RN_MTL_SLOTS 31                 // binding slots per stage an encoder keeps (rn_slot_ok)
static struct rn_site { uint64_t h; long live; long made; char kind; char where[360]; } g_sites[RN_NSITES];
static os_unfair_lock g_sites_lock = OS_UNFAIR_LOCK_INIT;
static uint64_t rn_site_enter(char kind) {
    static BOOL enabled;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        const char *e = getenv("RN_SITES");
        enabled = e && strcmp(e, "1") == 0;
    });
    if (!enabled) return 0;
    static int off = -1;
    if (off < 0) { const char *e = getenv("RN_SITES"); off = !rn_diag || (e && e[0] == '0'); }
    if (off) return 0;
    void *bt[12];
    int n = backtrace(bt, 12);
    uint64_t h = 1469598103934665603ull ^ (uint64_t)kind;
    for (int i = 1; i < n; i++) { h ^= (uint64_t)(uintptr_t)bt[i]; h *= 1099511628211ull; }
    os_unfair_lock_lock(&g_sites_lock);
    struct rn_site *e = NULL;
    for (int i = 0; i < RN_NSITES; i++) { if (g_sites[i].h == h) { e = &g_sites[i]; break; } if (!g_sites[i].h && !e) e = &g_sites[i]; }
    if (e && e->h != h) {                              // a new site: keep the names of the first frames (the plug-in's own are skipped to show the caller)
        e->h = h; e->kind = kind; e->where[0] = 0;
        char **sym = backtrace_symbols(bt, n);
        if (sym) { for (int i = 1; i < n && i < 8; i++) { char *sp = strstr(sym[i], "0x"); const char *nm = sp ? strchr(sp, ' ') : NULL; strlcat(e->where, nm ? nm + 1 : sym[i], sizeof(e->where)); strlcat(e->where, " < ", sizeof(e->where)); } free(sym); }
    }
    if (e) { e->live++; e->made++; }
    os_unfair_lock_unlock(&g_sites_lock);
    return h;
}
static void rn_site_leave(uint64_t h) {
    if (!h) return;
    os_unfair_lock_lock(&g_sites_lock);
    for (int i = 0; i < RN_NSITES; i++) if (g_sites[i].h == h) { g_sites[i].live--; break; }
    os_unfair_lock_unlock(&g_sites_lock);
}
static void rn_sites_report(void) {                    // the four sites with the most live objects
    os_unfair_lock_lock(&g_sites_lock);
    for (int k = 0; k < 4; k++) {
        int best = -1;
        for (int i = 0; i < RN_NSITES; i++) if (g_sites[i].h && g_sites[i].live > 0 && (best < 0 || g_sites[i].live > g_sites[best].live)) best = i;
        if (best < 0) break;
        rn_log("  alive %ld of %ld made [%c]: %s", g_sites[best].live, g_sites[best].made, g_sites[best].kind, g_sites[best].where);
        g_sites[best].live = -g_sites[best].live;       // mark as reported (restored below)
    }
    for (int i = 0; i < RN_NSITES; i++) if (g_sites[i].live < 0) g_sites[i].live = -g_sites[i].live;
    os_unfair_lock_unlock(&g_sites_lock);
}

typedef struct {
    BOOL logDraws;
    BOOL logBuffers;
    BOOL logRewrite;
    BOOL logArrays;
    BOOL disableAssetReuse;
    BOOL surfaceDamage;
    BOOL gpuWriteback;
    BOOL surfaceLockCache;
    BOOL gpuBlits;
    BOOL gpuSync;
    BOOL gpuSubmitWait;
    BOOL sameQueueOverlap;
    BOOL privateVram;
    BOOL iosurfaceWideFormats;
    BOOL iosurfaceRwImport;
    BOOL noCopyHostImport;
    BOOL framebufferFetch;
    BOOL disableRenderBatch;
    BOOL serialSurfaceCopy;
    BOOL eagerSurfaceAlloc;
    BOOL eagerTextureReadback;
    BOOL profileCompositor;
    BOOL expNullF0;
    BOOL skipScanoutReadback;
    BOOL skipScanoutSourceReadback;
    BOOL skipScanoutSourceAggressive;
    BOOL asyncScanout;
    BOOL gpuSharedSurface;
    BOOL gpuSharedSurfaceEager;
    BOOL sharedDirectSample;
    BOOL clientTextureSample;
    BOOL spvOverrideDir;
    size_t iosurfaceImportMaxBytes;
    size_t gpuWritebackMinBytes;
    NSUInteger maxDraws;
    const char *dumpPasses;
} RNEnvFlags;

static const RNEnvFlags *rn_env_flags(void) {
    static RNEnvFlags flags;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        const char *v;
        flags.logDraws = getenv("RN_LOG_DRAWS") != NULL;
        flags.logBuffers = getenv("RN_LOG_BUFFERS") != NULL;
        flags.logRewrite = getenv("RN_LOG_REWRITE") != NULL;
        flags.logArrays = getenv("RN_LOG_ARRAYS") != NULL;
        flags.disableAssetReuse = getenv("RN_DISABLE_ASSET_REUSE") != NULL;
        v = getenv("RN_MTL_SURFACE_DAMAGE");
        flags.surfaceDamage = !v || strcmp(v, "0") != 0;
        v = getenv("RN_MTL_GPU_WRITEBACK");
        flags.gpuWriteback = !v || strcmp(v, "0") != 0;
        v = getenv("RN_MTL_GPU_WRITEBACK_MIN_BYTES");
        // Small transient tiles (<= 256 KiB) are faster via cached staging memcpy than
        // pinning host pages + GPU VM map/unmap + MES TLB invalidation under boLock.
        flags.gpuWritebackMinBytes = (v && *v) ? (size_t)strtoul(v, NULL, 10) : (256u << 10);
        v = getenv("RN_MTL_SURFACE_LOCK_CACHE");
        flags.surfaceLockCache = !v || strcmp(v, "0") != 0;
        v = getenv("RN_MTL_GPU_BLITS");
        flags.gpuBlits = !v || strcmp(v, "0") != 0;
        v = getenv("RN_MTL_GPU_SYNC");
        flags.gpuSync = !v || strcmp(v, "0") != 0;
        v = getenv("RN_MTL_GPU_SUBMIT_WAIT");
        flags.gpuSubmitWait = flags.gpuSync && (!v || strcmp(v, "0") != 0);
        v = getenv("RN_MTL_SAME_QUEUE_OVERLAP");
        flags.sameQueueOverlap = !v || strcmp(v, "0") != 0;
        v = getenv("RN_MTL_PRIVATE_VRAM");
        flags.privateVram = !v || strcmp(v, "0") != 0;
        v = getenv("RN_MTL_IOSURFACE_WIDE_FORMATS");
        flags.iosurfaceWideFormats = !v || strcmp(v, "0") != 0;
        v = getenv("RN_MTL_IOSURFACE_RW_IMPORT");
        flags.iosurfaceRwImport = !v || strcmp(v, "0") != 0;
        v = getenv("RN_MTL_NOCOPY_HOST_IMPORT");
        flags.noCopyHostImport = !v || strcmp(v, "0") != 0;
        v = getenv("RN_MTL_FRAMEBUFFER_FETCH");
        flags.framebufferFetch = !v || strcmp(v, "0") != 0;
        v = getenv("RN_MTL_IOSURFACE_IMPORT_MAX_MB");
        unsigned long maxMb = (v && *v) ? strtoul(v, NULL, 10) : 256ul;
        if (maxMb < 1ul) maxMb = 1ul;
        if (maxMb > 1024ul) maxMb = 1024ul;
        flags.iosurfaceImportMaxBytes = (size_t)maxMb * 1024u * 1024u;
        flags.disableRenderBatch = getenv("RN_VK_DISABLE_RENDER_BATCH") != NULL;
        flags.serialSurfaceCopy = getenv("RN_VK_SERIAL_SURFACE_COPY") != NULL;
        flags.eagerSurfaceAlloc = getenv("RN_VK_EAGER_SURFACE_ALLOCATION") != NULL;
        flags.eagerTextureReadback = getenv("RN_VK_EAGER_TEXTURE_READBACK") != NULL;
        flags.profileCompositor = getenv("RN_PROFILE_COMPOSITOR") != NULL;
        flags.expNullF0 = getenv("RN_EXP_NULL_F0") != NULL;
        v = getenv("RN_MTL_SKIP_SCANOUT_READBACK");
        // Skip redundant GPU->host readback and CPU writeback when direct scanout
        // succeeds on a known swapchain IOSurface (RN_MTL_SKIP_SCANOUT_READBACK=0 disables).
        flags.skipScanoutReadback = !v || strcmp(v, "0") != 0;
        v = getenv("RN_MTL_SKIP_SCANOUT_SOURCE_READBACK");
        flags.skipScanoutSourceReadback = flags.skipScanoutReadback && (!v || strcmp(v, "0") != 0);
        v = getenv("RN_MTL_SKIP_SCANOUT_AGGRESSIVE");
        flags.skipScanoutSourceAggressive = flags.skipScanoutSourceReadback && v && strcmp(v, "1") == 0;
        v = getenv("RN_MTL_ASYNC_SCANOUT");
        // Hand off direct-scanout frames to DCN with a pending GPU fence instead
        // of blocking WindowServer in waitUntilCompleted (RN_MTL_ASYNC_SCANOUT=0
        // or /Users/Shared/rednavi-no-async-scanout disables).
        flags.asyncScanout = flags.skipScanoutReadback && (!v || strcmp(v, "0") != 0) &&
            access("/Users/Shared/rednavi-no-async-scanout", F_OK) != 0;
        v = getenv("RN_MTL_GPU_SURFACE_SHARE");
#ifdef RN_MTL_OFFSCREEN_TEST
        flags.gpuSharedSurface = v && strcmp(v, "0") != 0;
#else
        // Automatically enable hardened v2 cross-process VRAM sharing when the
        // kernel advertises RN_CAP_SHARED_SURFACE (RN_MTL_GPU_SURFACE_SHARE=0 disables).
        flags.gpuSharedSurface = !v || strcmp(v, "0") != 0;
#endif
        flags.gpuSharedSurfaceEager = flags.gpuSharedSurface && v && (strcmp(v, "2") == 0 || strcmp(v, "eager") == 0);
        v = getenv("RN_MTL_SHARED_DIRECT");
        // Sample linear cross-process shared VRAM BOs directly via VkImage without
        // a consumer-side VRAM-to-VRAM copy (RN_MTL_SHARED_DIRECT=0 disables).
        flags.sharedDirectSample = flags.gpuSharedSurface && (!v || strcmp(v, "0") != 0);
        v = getenv("RN_MTL_CLIENT_TEXTURE_SAMPLE");
        flags.clientTextureSample = !v || strcmp(v, "0") != 0;
        v = getenv("RN_MAX_DRAWS");
        flags.maxDraws = v ? (NSUInteger)atoi(v) : NSUIntegerMax;
        flags.dumpPasses = getenv("RN_DUMP_PASSES");
        flags.spvOverrideDir = getenv("RN_SPV_OVERRIDE_DIR") != NULL;
    });
    return &flags;
}

static BOOL rn_trace_file_present(void) {
    static atomic_ullong lastCheck;
    static atomic_bool present;
    const unsigned long long now = rn_profile_now();
    unsigned long long prev = atomic_load_explicit(&lastCheck, memory_order_relaxed);
    if (prev && now - prev < 1000000000ull)
        return atomic_load_explicit(&present, memory_order_relaxed);
    if (atomic_compare_exchange_strong(&lastCheck, &prev, now)) {
        struct stat tst;
        atomic_store_explicit(&present, stat("/Users/Shared/rednavi-trace", &tst) == 0, memory_order_relaxed);
    }
    return atomic_load_explicit(&present, memory_order_relaxed);
}

static int rn_vk_format_of(MTLPixelFormat pf);
static rn_vk_image *rn_display_vram_peek(void *tex);
static void rn_srcdump(IOSurfaceRef surf, const uint8_t *src, size_t pitch, size_t w, size_t h);
static void rn_cmpdump(IOSurfaceRef surf, size_t w, size_t h, const uint8_t *gpu, unsigned seq);
static void rn_display_host_write_note(void *tex, const char *how);
static atomic_bool g_surface_alive_disabled;
static atomic_uint g_surface_alive_verify_budget;

static int rn_iosurface_alive(uint32_t surface_id) {
    if (!surface_id) return 0;
    if (atomic_load_explicit(&g_surface_alive_disabled, memory_order_acquire)) return 1;
    IOSurfaceRef surface = IOSurfaceLookup((IOSurfaceID)surface_id);
    if (!surface) return 0;
    CFRelease(surface);
    return 1;
}

static BOOL rn_iosurface_lookup_probe(void) {
    NSDictionary *props = @{
        (__bridge NSString *)kIOSurfaceWidth: @1,
        (__bridge NSString *)kIOSurfaceHeight: @1,
        (__bridge NSString *)kIOSurfaceBytesPerElement: @4,
    };
    IOSurfaceRef probe = IOSurfaceCreate((__bridge CFDictionaryRef)props);
    if (!probe) return NO;
    const uint32_t sid = (uint32_t)IOSurfaceGetID(probe);
    const BOOL alive = sid != 0 && rn_iosurface_alive(sid) == 1;
    CFRelease(probe);
    const BOOL gone = sid != 0 && rn_iosurface_alive(sid) == 0;
    return alive && gone;
}

static _Atomic(rn_vk *) g_vk_shared_opened;
static rn_vk *rn_vk_shared_if_open(void) {
    return atomic_load_explicit(&g_vk_shared_opened, memory_order_acquire);
}
static rn_vk *rn_vk_shared(void) {
    static rn_vk *vk;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        char err[200] = "";
        vk = rn_vk_open(NULL, err, sizeof(err));
        if (vk) {
            atomic_store_explicit(&g_vk_shared_opened, vk, memory_order_release);
            void *inst = NULL, *pd = NULL, *gipa = NULL;
            rn_vk_vulkan_handles(vk, &inst, &pd, &gipa);
            uint32_t airFlags = 0;
            if (rn_vk_supports_ordered_fetch(vk)) airFlags |= RN_AIR_VK_ORDERED_COLOR;
            if (rn_vk_supports_descriptor_indexing(vk)) airFlags |= RN_AIR_VK_DESCRIPTOR_INDEXING;
            if (rn_vk_supports_pixel_interlock(vk) && rn_vk_supports_ordered_fetch(vk))
                airFlags |= RN_AIR_VK_PIXEL_INTERLOCK;
            if (rn_vk_supports_barycentric(vk)) airFlags |= RN_AIR_VK_BARYCENTRIC;
            if (rn_vk_supports_tessellation(vk)) airFlags |= RN_AIR_VK_TESSELLATION;
            if (rn_vk_supports_mesh_shader(vk)) airFlags |= RN_AIR_VK_MESH_SHADER;
            if (rn_vk_supports_ray_tracing(vk)) airFlags |= RN_AIR_VK_RAY_TRACING;
            if (rn_vk_supports_sparse_residency(vk)) airFlags |= RN_AIR_VK_SPARSE_RESIDENCY;
            if (rn_vk_supports_shading_rate(vk)) airFlags |= RN_AIR_VK_SHADING_RATE;
            if (rn_vk_supports_stencil_export(vk)) airFlags |= RN_AIR_VK_STENCIL_EXPORT;
            if (rn_vk_supports_atomic_float(vk)) airFlags |= RN_AIR_VK_ATOMIC_FLOAT;
            if (rn_vk_supports_depth_clip_enable(vk)) airFlags |= RN_AIR_VK_DEPTH_CLIP_ENABLE;
            if (rn_vk_supports_custom_border_color(vk)) airFlags |= RN_AIR_VK_CUSTOM_BORDER_COLOR;
            if (rn_vk_supports_subgroup_ext(vk)) airFlags |= RN_AIR_VK_SUBGROUP_EXT;
            rn_air_bind_vk_device(inst, pd, gipa, airFlags);
            rn_vk_video_device_info vinfo;
            if (rn_vk_get_video_device_info(vk, &vinfo) && vinfo.video_codec_ops != 0)
                rn_vt_bridge_install_lazy(vinfo.video_codec_ops, rn_vk_device_name(vk), rn_vk_shared);
            if (rn_iosurface_lookup_probe()) {
                atomic_store_explicit(&g_surface_alive_disabled, false, memory_order_release);
                atomic_store_explicit(&g_surface_alive_verify_budget, 4u, memory_order_release);
                rn_vk_set_surface_alive(rn_iosurface_alive);
                rn_log("IOSurface recycling enabled");
            } else {
                rn_log("IOSurface recycling disabled: IOSurfaceLookup probe failed");
            }
            rn_log("RADV opened: %s", rn_vk_device_name(vk));
        } else rn_log("RADV not available: %s", err);
    });
    return vk;
}


// The probe facts are owned by the capability registry (rn_caps): one immutable
// snapshot per process, one instance-only probe, zero VkDevices. This delegate
// keeps the pre-registry call sites bit-identical while they migrate.
static const rn_vk_probe_info *rn_vk_probe_shared(void) {
    return rn_caps_probe();
}

// YES when this process is let in and RADV probes cleanly. Full VkDevice creation
// (rn_vk_shared()) happens lazily on newCommandQueue* or first GPU resource creation,
// so enumeration-only Metal processes hold zero VMIDs, zero GART pages, and zero PT pages.
BOOL rn_compute_usable(void) {
    if (!rn_gate()) return NO;
    const rn_vk_probe_info *probe = rn_vk_probe_shared();
    if (!probe) return NO;
    // The translator is what turns the shader of a Metal library into SPIR-V, and every pipeline of a library goes through it. Without it a client that draws (the compositor of the
    // window server) gets a device whose every pipeline fails: no device at all is the better answer, because then the client falls back to the software path. The test path
    // (RN_METAL_COMPUTE) hands the SPIR-V in itself and does not need the translator.
    if (getenv("RN_METAL_COMPUTE") == NULL && !rn_air_available(NULL)) {
        rn_log("there is no AIR translator: no device for a client that draws");
        return NO;
    }
    if (probe->video_codec_ops != 0) {
        rn_vt_bridge_install_lazy(probe->video_codec_ops, probe->device_name, rn_vk_shared);
    }
    return YES;
}

// Registers the VCN decoders with VideoToolbox in the calling process right away. A Metal client gets the same
// registration on its own (asynchronously, see rn_vt_schedule_decoder_registration); this entry is for a host that
// loads the driver itself and wants the decoders before its first session. Returns the RN_VDEC_MASK_* bits.
__attribute__((visibility("default"))) uint32_t RedNaviVTRegisterDecoders(void) {
    if (!rn_gate()) return 0;
    const rn_vk_probe_info *probe = rn_vk_probe_shared();
    if (!probe || !probe->video_codec_ops) return 0;
    return rn_vt_register_decoders(probe->video_codec_ops, rn_vk_shared);
}

#pragma clang diagnostic ignored "-Wprotocol"
#pragma clang diagnostic ignored "-Wincomplete-implementation"

@class RedNaviMTLComputePipelineState, RedNaviMTLFunction, RedNaviMTLBinding, RNFrameResources;

static void rn_heap_mark_aliased(id<MTLHeap> heap);
static BOOL rn_heap_is_aliased(id<MTLHeap> heap);
static atomic_uint g_nocopy_active;
static atomic_uint g_managed_dirty;

#if __has_include(<Metal/MTL4CommandQueue.h>)
@class RedNaviMTLBuffer;
static uint64_t rn_mtl4_publish_address(RedNaviMTLBuffer *buffer, uint64_t address);
static void rn_mtl4_remove_address(RedNaviMTLBuffer *buffer);
static MTLResourceID rn_mtl4_publish_resource(id<MTLDevice> device, id resource, uint64_t *identifier);
static MTLResourceID rn_mtl4_publish_resource_id(id<MTLDevice> device, id resource, uint64_t *identifier, uint64_t fixedId);
static void rn_mtl4_remove_resource(id<MTLDevice> device, uint64_t identifier);

static BOOL rn_mtl4_requested(void) {
    if (@available(macOS 26.0, *)) {
        const char *optIn = getenv("RN_MTL_EXPERIMENTAL_METAL4");
        return optIn && !strcmp(optIn, "1");
    }
    return NO;
}
#endif

@interface RedNaviMTLBuffer : NSObject {
@public
    rn_vk_buffer *b;
    rn_vk_buffer *cpuShadow;                        // MTLStorageModeManaged host-visible shadow paired with device-local VRAM `b`
    id<MTLDevice> dev;
    NSUInteger len;
    NSUInteger options;
    NSString *label_;
    void *userPtr;                                   // newBufferWithBytesNoCopy: the caller's memory, copied in before and out after each command buffer
    BOOL userGone;                                   // the caller's memory is not there any more: nothing is copied into or out of it
    BOOL userZeroCopy;                               // YES when userPtr was imported directly via VK_EXT_external_memory_host
    BOOL trackedNoCopy;                              // YES while registered in [RedNaviMTLBuffer noCopyBuffers]
    uint64_t site_;
    void (^userDealloc)(void *, NSUInteger);
    id<MTLHeap> heapOwner;
    BOOL aliasable;
    BOOL implicitZeroDone;                          // no hidden whole-buffer zero fill remains
    MTLPurgeableState purgeableState_;              // real purgeable state (NonVolatile / Volatile / Empty)
    NSUInteger dirtyLo_, dirtyHi_;                  // MTLStorageModeManaged dirty range from didModifyRange:
    BOOL hasDirtyRange_;
    BOOL countedBuf_;
    NSMutableArray *debugMarkers_;                  // addDebugMarker:range: bookkeeping
#if __has_include(<Metal/MTL4CommandQueue.h>)
    uint64_t publishedAddress;
#endif
}
- (instancetype)initWithDevice:(id<MTLDevice>)d length:(NSUInteger)l options:(NSUInteger)o;
- (instancetype)initWithDevice:(id<MTLDevice>)d length:(NSUInteger)l options:(NSUInteger)o heap:(id<MTLHeap>)owner
                       backing:(rn_vk_heap *)backing offset:(uint64_t)offset;
- (instancetype)initWithDevice:(id<MTLDevice>)d length:(NSUInteger)l options:(NSUInteger)o imported:(rn_vk_buffer *)imported
                       userPtr:(void *)ptr deallocator:(void (^)(void *, NSUInteger))dealloc;
- (void)markCallerMemoryGone;
+ (void)flushDirtyManagedInBatch:(rn_vk_render_batch *)batch;
+ (void)flushDirtyManagedSync:(rn_vk *)vk;
@end

@implementation RedNaviMTLBuffer
- (uint64_t)gpuAddress {
    if (aliasable || userGone) return 0;
    const uint64_t addr = rn_vk_buffer_address(b);
#if __has_include(<Metal/MTL4CommandQueue.h>)
    if (rn_mtl4_requested() && rn_vk_is_navi33(rn_vk_shared()))
        return rn_mtl4_publish_address(self, addr);
#endif
    return addr;
}
- (void)addDebugMarker:(NSString *)marker range:(NSRange)range {
    if (!marker || range.location > len || range.length > len - range.location) return;
    @synchronized (self) {
        if (!debugMarkers_) debugMarkers_ = [NSMutableArray new];
        [debugMarkers_ addObject:@{@"marker": [marker copy], @"location": @(range.location), @"length": @(range.length)}];
    }
}
- (void)removeAllDebugMarkers {
    @synchronized (self) { [debugMarkers_ removeAllObjects]; }
}
- (MTLResourceID)gpuResourceID { MTLResourceID r = {0}; return r; }
- (kern_return_t)setOwnerWithIdentity:(task_id_token_t)token { return 0; }
+ (void)load { class_addProtocol(self, @protocol(MTLBuffer)); class_addProtocol(self, @protocol(MTLResource)); }
- (instancetype)initWithDevice:(id<MTLDevice>)d length:(NSUInteger)l options:(NSUInteger)o {
    return [self initWithDevice:d length:l options:o heap:nil backing:NULL offset:0];
}
- (instancetype)initWithDevice:(id<MTLDevice>)d length:(NSUInteger)l options:(NSUInteger)o heap:(id<MTLHeap>)owner
                       backing:(rn_vk_heap *)backing offset:(uint64_t)offset {
    if ((self = [super init])) {
        rn_vk *vk = rn_vk_shared();
        const NSUInteger mode = o & MTLResourceStorageModeMask;
        const BOOL wantPrivate = !backing && rn_env_flags()->privateVram && mode == MTLResourceStorageModePrivate;
        static int managedVramOn = -1;
        if (managedVramOn < 0) {
            const char *mv = getenv("RN_MTL_MANAGED_VRAM");
            managedVramOn = (!mv || strcmp(mv, "0") != 0) ? 1 : 0;
        }
        const BOOL wantManagedVram = !backing && rn_env_flags()->privateVram && managedVramOn &&
            mode == MTLResourceStorageModeManaged && l >= (64u << 10);
        if (vk) {
            if (backing) b = rn_vk_heap_buffer_create(vk, backing, l ? l : 1, offset);
            else if (wantPrivate) b = rn_vk_buffer_create_private(vk, l ? l : 1);
            else if (wantManagedVram) {
                b = rn_vk_buffer_create_private(vk, l);
                if (b && rn_vk_buffer_is_private(b)) {
                    cpuShadow = rn_vk_buffer_create(vk, l);
                    if (!cpuShadow) {
                        rn_vk_buffer_destroy(vk, b);
                        b = rn_vk_buffer_create(vk, l);
                    }
                } else {
                    if (b) rn_vk_buffer_destroy(vk, b);
                    b = rn_vk_buffer_create(vk, l);
                }
            }
            else b = rn_vk_buffer_create(vk, l ? l : 1);
        }
        if (!b) { rn_log("buffer of %lu bytes: allocation failed", (unsigned long)l); return nil; }
        dev = d; len = l; options = o; site_ = rn_site_enter('B'); heapOwner = owner;
        purgeableState_ = MTLPurgeableStateNonVolatile;
        if (!owner && l) { countedBuf_ = YES; atomic_fetch_add(&g_buf_bytes, (unsigned long)l); }
        void *ptr = cpuShadow ? rn_vk_buffer_contents(cpuShadow) : rn_vk_buffer_contents(b);
        if (ptr) { memset(ptr, 0, l ? l : 1); implicitZeroDone = !wantPrivate && !cpuShadow; }
        if (rn_env_flags()->logBuffers) rn_log("new buffer %p: %lu bytes, options 0x%lx, contents %p", self, (unsigned long)l, (unsigned long)o, ptr);
    }
    return self;
}
- (instancetype)initWithDevice:(id<MTLDevice>)d length:(NSUInteger)l options:(NSUInteger)o imported:(rn_vk_buffer *)imported
                       userPtr:(void *)ptr deallocator:(void (^)(void *, NSUInteger))dealloc {
    if ((self = [super init])) {
        if (!imported) return nil;
        b = imported;
        dev = d; len = l; options = o; site_ = rn_site_enter('B');
        userPtr = ptr;
        userZeroCopy = YES;
        implicitZeroDone = YES;
        purgeableState_ = MTLPurgeableStateNonVolatile;
        userDealloc = [dealloc copy];
    }
    return self;
}
typedef struct {
    void *ptr;
    NSUInteger len;
    void *block;
} RNNoCopyDeallocCtx;

static void rn_nocopy_dealloc_release(const void *raw) {
    RNNoCopyDeallocCtx *ctx = (RNNoCopyDeallocCtx *)raw;
    if (!ctx) return;
    if (ctx->block) {
        void (^dealloc)(void *, NSUInteger) = (__bridge_transfer void (^)(void *, NSUInteger))ctx->block;
        dealloc(ctx->ptr, ctx->len);
    }
    free(ctx);
}

- (void)dealloc {
#if __has_include(<Metal/MTL4CommandQueue.h>)
    if (publishedAddress) rn_mtl4_remove_address(self);
#endif
    rn_site_leave(site_);
    if (countedBuf_) { countedBuf_ = NO; atomic_fetch_sub(&g_buf_bytes, (unsigned long)len); }
    // Release the GPU/userptr mapping before calling the caller's deallocator so the pages stay mapped until unpinned.
    if (cpuShadow) {
        if (hasDirtyRange_) {
            hasDirtyRange_ = NO;
            atomic_fetch_sub_explicit(&g_managed_dirty, 1, memory_order_release);
        }
        rn_vk_buffer_destroy(rn_vk_shared(), cpuShadow);
        cpuShadow = NULL;
    }
    if (b) {
        if (userZeroCopy && userPtr && userDealloc) {
            RNNoCopyDeallocCtx *ctx = (RNNoCopyDeallocCtx *)calloc(1, sizeof(*ctx));
            if (ctx) {
                ctx->ptr = userPtr;
                ctx->len = len;
                ctx->block = (__bridge_retained void *)[userDealloc copy];
                rn_vk_buffer_set_host_owner(b, ctx, rn_nocopy_dealloc_release);
                userDealloc = nil;
            }
        }
        rn_vk_buffer_destroy(rn_vk_shared(), b);
        b = NULL;
    }
    if (trackedNoCopy) {
        @synchronized([RedNaviMTLBuffer class]) {
            [[RedNaviMTLBuffer noCopyBuffers] removeObject:self];
            if (trackedNoCopy) {
                trackedNoCopy = NO;
                atomic_fetch_sub_explicit(&g_nocopy_active, 1, memory_order_release);
            }
        }
    }
    if (userPtr) rn_range_cache_invalidate(userPtr, len);
    if (userPtr && userDealloc) userDealloc(userPtr, len);
}
+ (NSHashTable *)noCopyBuffers { static NSHashTable *t; static dispatch_once_t o; dispatch_once(&o, ^{ t = [NSHashTable weakObjectsHashTable]; }); return t; }
+ (NSHashTable *)dirtyManagedBuffers { static NSHashTable *t; static dispatch_once_t o; dispatch_once(&o, ^{ t = [NSHashTable weakObjectsHashTable]; }); return t; }
+ (void)flushDirtyManagedInBatch:(rn_vk_render_batch *)batch {
    if (!batch || atomic_load_explicit(&g_managed_dirty, memory_order_acquire) == 0) return;
    NSArray<RedNaviMTLBuffer *> *dirty = nil;
    @synchronized([RedNaviMTLBuffer class]) {
        NSHashTable *tbl = [RedNaviMTLBuffer dirtyManagedBuffers];
        if (tbl.count) {
            dirty = [tbl allObjects];
            [tbl removeAllObjects];
        }
    }
    if (!dirty.count) return;
    BOOL copiedAny = NO;
    for (RedNaviMTLBuffer *buf in dirty) {
        NSUInteger lo = 0, hi = 0;
        BOOL wasDirty = NO;
        @synchronized (buf) {
            if (buf->hasDirtyRange_ && buf->cpuShadow && buf->b) {
                lo = buf->dirtyLo_;
                hi = buf->dirtyHi_;
                buf->hasDirtyRange_ = NO;
                buf->dirtyLo_ = 0;
                buf->dirtyHi_ = 0;
                wasDirty = YES;
            }
        }
        if (wasDirty) {
            atomic_fetch_sub_explicit(&g_managed_dirty, 1, memory_order_release);
            if (hi > lo && hi <= buf->len) {
                if (rn_vk_render_batch_copy_buffer(batch, buf->cpuShadow, lo, buf->b, lo, hi - lo) == 1)
                    copiedAny = YES;
            }
        }
    }
    if (copiedAny) rn_vk_render_batch_resource_barrier_gpu(batch);
}
+ (void)flushDirtyManagedSync:(rn_vk *)vk {
    if (!vk || atomic_load_explicit(&g_managed_dirty, memory_order_acquire) == 0) return;
    NSArray<RedNaviMTLBuffer *> *dirty = nil;
    @synchronized([RedNaviMTLBuffer class]) {
        NSHashTable *tbl = [RedNaviMTLBuffer dirtyManagedBuffers];
        if (tbl.count) {
            dirty = [tbl allObjects];
            [tbl removeAllObjects];
        }
    }
    if (!dirty.count) return;
    typedef struct {
        rn_vk_buffer *src;
        rn_vk_buffer *dst;
        size_t off;
        size_t len;
    } RNManagedCopy;
    RNManagedCopy inlineCopies[32];
    RNManagedCopy *copies = inlineCopies;
    NSUInteger copyCount = 0;
    if (dirty.count > 32) {
        copies = malloc(dirty.count * sizeof(*copies));
        if (!copies) copies = inlineCopies;
    }
    const NSUInteger copyCap = (copies == inlineCopies) ? 32 : dirty.count;
    for (RedNaviMTLBuffer *buf in dirty) {
        NSUInteger lo = 0, hi = 0;
        BOOL wasDirty = NO;
        @synchronized (buf) {
            if (buf->hasDirtyRange_ && buf->cpuShadow && buf->b) {
                lo = buf->dirtyLo_;
                hi = buf->dirtyHi_;
                buf->hasDirtyRange_ = NO;
                buf->dirtyLo_ = 0;
                buf->dirtyHi_ = 0;
                wasDirty = YES;
            }
        }
        if (wasDirty) {
            atomic_fetch_sub_explicit(&g_managed_dirty, 1, memory_order_release);
            if (hi > lo && hi <= buf->len) {
                if (copyCount < copyCap) {
                    copies[copyCount++] = (RNManagedCopy){buf->cpuShadow, buf->b, lo, hi - lo};
                } else {
                    (void)rn_vk_buffer_copy(vk, buf->cpuShadow, lo, buf->b, lo, hi - lo);
                }
            }
        }
    }
    if (copyCount == 1) {
        (void)rn_vk_buffer_copy(vk, copies[0].src, copies[0].off, copies[0].dst, copies[0].off, copies[0].len);
    } else if (copyCount > 1) {
        rn_vk_render_batch *batch = rn_vk_render_batch_begin(vk);
        if (batch) {
            BOOL any = NO;
            for (NSUInteger i = 0; i < copyCount; i++) {
                if (rn_vk_render_batch_copy_buffer(batch, copies[i].src, copies[i].off, copies[i].dst, copies[i].off, copies[i].len) == 1)
                    any = YES;
            }
            if (any) rn_vk_render_batch_resource_barrier_gpu(batch);
            (void)rn_vk_render_batch_finish(batch);
        } else {
            for (NSUInteger i = 0; i < copyCount; i++)
                (void)rn_vk_buffer_copy(vk, copies[i].src, copies[i].off, copies[i].dst, copies[i].off, copies[i].len);
        }
    }
    if (copies != inlineCopies) free(copies);
}
// The caller's memory of this buffer is gone: it is not copied into or out of any more, and the deallocator does not run on it (the memory may have been freed already, and a
// second free would take the process down with it).
- (void)markCallerMemoryGone {
#if __has_include(<Metal/MTL4CommandQueue.h>)
    @synchronized (dev) {
        if (userGone) return;
        userGone = YES;
        rn_mtl4_remove_address(self);
    }
#else
    if (userGone) return;
    userGone = YES;
#endif
    atomic_fetch_add(&g_nocopy_gone, 1);
    rn_log("buffer over the caller's memory at %p (%lu bytes): the memory is not there any more, the copy is skipped", userPtr, (unsigned long)len);
    @synchronized([RedNaviMTLBuffer class]) {
        [[RedNaviMTLBuffer noCopyBuffers] removeObject:self];
        if (trackedNoCopy) {
            trackedNoCopy = NO;
            atomic_fetch_sub_explicit(&g_nocopy_active, 1, memory_order_release);
        }
    }
    if (userPtr) rn_range_cache_invalidate(userPtr, len);
    userPtr = NULL;
    userDealloc = nil;
}
// The buffers made over the caller's memory: what the caller wrote goes into the RADV buffer before a command buffer runs, what the GPU wrote comes back after it.
// Copies to and from memory the caller owns. The caller can unmap or truncate it while the command buffer is being committed (it was the crash of 2026-11-07: SIGSEGV and SIGBUS in
// memmove under -commitBody), so the copy goes through the kernel, which answers an error where memmove would fault.
static BOOL rn_copy_from_caller(void *dst, const void *src, size_t n) {
    vm_size_t got = 0;
    return vm_read_overwrite(mach_task_self(), (vm_address_t)src, n, (vm_address_t)dst, &got) == KERN_SUCCESS && got == n;
}
static BOOL rn_copy_to_caller(void *dst, const void *src, size_t n) {
    return vm_write(mach_task_self(), (vm_address_t)dst, (vm_offset_t)src, (mach_msg_type_number_t)n) == KERN_SUCCESS;
}
// Only the buffers this command buffer uses are copied: in before its work, out after it, and out only if it succeeded.
+ (void)syncNoCopy:(NSSet *)used in:(BOOL)in {
    for (RedNaviMTLBuffer *x in used) {
        if (!x->userPtr || x->userZeroCopy || !x->b) continue;
        static unsigned said;
        void *contents = rn_vk_buffer_contents(x->b);
        if (!contents) continue;
        BOOL ok = in ? rn_copy_from_caller(contents, x->userPtr, x->len) : rn_copy_to_caller(x->userPtr, contents, x->len);
        if (!ok && said++ < 20) rn_log("buffer over caller memory %p (%lu bytes): the memory cannot be %s, skipped", x->userPtr, (unsigned long)x->len, in ? "read" : "written");
    }
}
// The buffers made over the caller's memory: what the caller wrote goes into the RADV buffer before a command buffer runs, what the GPU wrote comes back after it. Only the
// buffers the command buffer itself uses are copied: a buffer of another command buffer may be gone already, and the copy of it would take the process down.
+ (void)syncNoCopyIn:(BOOL)in forBuffers:(NSSet *)bufs {
    if (!bufs.count) return;
    for (RedNaviMTLBuffer *x in bufs) {
        if (!x->userPtr || x->userZeroCopy || !x->b || x->userGone) continue;
        void *contents = rn_vk_buffer_contents(x->b);
        if (!contents) continue;
        if (!rn_range_live(x->userPtr, x->len, !in)) {
            // The memory is not there any more, or it cannot be written: the first is the end of the buffer, the second only costs the result of the GPU, which stays in our copy.
            if (in || !rn_range_live(x->userPtr, x->len, false)) { [x markCallerMemoryGone]; continue; }
            atomic_fetch_add(&g_nocopy_ro, 1);
            continue;
        }
        if (in) memcpy(contents, x->userPtr, x->len); else memcpy(x->userPtr, contents, x->len);
        atomic_fetch_add(&g_nocopy_copied, 1);
    }
}
- (void *)contents {
    if (aliasable || (heapOwner && heapOwner.storageMode == MTLStorageModePrivate)) return NULL;
    if (userPtr) return userPtr;
    if (cpuShadow) return rn_vk_buffer_contents(cpuShadow);
    return rn_vk_buffer_is_private(b) ? NULL : rn_vk_buffer_contents(b);
}
- (NSUInteger)length { return len; }
- (id<MTLDevice>)device { return dev; }
- (MTLResourceOptions)resourceOptions { return options; }
- (MTLStorageMode)storageMode {
    if (heapOwner) return heapOwner.storageMode;
    switch (options & MTLResourceStorageModeMask) {
    case MTLResourceStorageModePrivate: return MTLStorageModePrivate;
    case MTLResourceStorageModeManaged: return MTLStorageModeManaged;
    default: return MTLStorageModeShared;
    }
}
- (MTLCPUCacheMode)cpuCacheMode { return heapOwner ? heapOwner.cpuCacheMode : MTLCPUCacheModeDefaultCache; }
- (MTLHazardTrackingMode)hazardTrackingMode { return heapOwner ? heapOwner.hazardTrackingMode : MTLHazardTrackingModeUntracked; }
- (NSUInteger)allocatedSize { return len; }
- (void)didModifyRange:(NSRange)range {
    if (!range.length || range.location >= len) return;
    const NSUInteger end = (range.length > len - range.location) ? len : (range.location + range.length);
    BOOL becameDirty = NO;
    @synchronized (self) {
        if (!hasDirtyRange_) {
            dirtyLo_ = range.location;
            dirtyHi_ = end;
            hasDirtyRange_ = YES;
            becameDirty = (cpuShadow != NULL);
        } else {
            if (range.location < dirtyLo_) dirtyLo_ = range.location;
            if (end > dirtyHi_) dirtyHi_ = end;
        }
    }
    if (becameDirty) {
        @synchronized([RedNaviMTLBuffer class]) {
            [[RedNaviMTLBuffer dirtyManagedBuffers] addObject:self];
        }
        atomic_fetch_add_explicit(&g_managed_dirty, 1, memory_order_release);
    }
}
- (NSString *)label { return label_; }
- (void)setLabel:(NSString *)l { label_ = [l copy]; }
- (id<MTLHeap>)heap { return heapOwner; }
- (NSUInteger)heapOffset { return heapOwner ? rn_vk_buffer_heap_offset(b) : 0; }
- (BOOL)isAliasable { return aliasable; }
- (void)makeAliasable {
    if (!heapOwner) return;
    rn_heap_mark_aliased(heapOwner);
#if __has_include(<Metal/MTL4CommandQueue.h>)
    @synchronized (dev) {
        if (rn_vk_buffer_make_aliasable(b)) {
            aliasable = YES;
            rn_mtl4_remove_address(self);
        }
    }
#else
    if (rn_vk_buffer_make_aliasable(b)) aliasable = YES;
#endif
}
- (MTLPurgeableState)setPurgeableState:(MTLPurgeableState)state {
    @synchronized (self) {
        if (!purgeableState_) purgeableState_ = MTLPurgeableStateNonVolatile;
        const MTLPurgeableState prev = purgeableState_;
        if (state == MTLPurgeableStateKeepCurrent) return prev;
        if (prev == MTLPurgeableStateEmpty) return MTLPurgeableStateEmpty;
        if (state == MTLPurgeableStateEmpty) {
            purgeableState_ = MTLPurgeableStateEmpty;
            if (b && !heapOwner && !userPtr) {
                rn_vk_buffer_destroy(rn_vk_shared(), b);
                b = NULL;
                if (countedBuf_) { countedBuf_ = NO; atomic_fetch_sub(&g_buf_bytes, (unsigned long)len); }
            }
            return prev;
        }
        if (state == MTLPurgeableStateVolatile || state == MTLPurgeableStateNonVolatile)
            purgeableState_ = state;
        return prev;
    }
}
- (uint64_t)globalTraceObjectID { return (uint64_t)(uintptr_t)self; }
#if __has_include(<Metal/MTL4CommandQueue.h>)
- (MTLBufferSparseTier)sparseBufferTier API_AVAILABLE(macos(26.0)) { return MTLBufferSparseTierNone; }
#endif
@end

// Textures reside in RADV memory. CPU-accessible subresources use staging,
// including the IOSurface interop path.
static int rn_vk_format_of(MTLPixelFormat pf) {
    switch (pf) {
    case MTLPixelFormatRGBA8Unorm: return RN_VK_RGBA8;
    case MTLPixelFormatBGRA8Unorm: return RN_VK_BGRA8;
    case MTLPixelFormatRGBA8Unorm_sRGB: return RN_VK_RGBA8_SRGB;
    case MTLPixelFormatRGB10A2Unorm: return RN_VK_RGB10A2;
    case MTLPixelFormatBGR10A2Unorm: return RN_VK_BGR10A2;
    case MTLPixelFormatRG16Float: return RN_VK_RG16F;
    case MTLPixelFormatR16Unorm: return RN_VK_R16;
    case MTLPixelFormatRG16Unorm: return RN_VK_RG16;
    case MTLPixelFormatRGBA16Unorm: return RN_VK_RGBA16;
    case MTLPixelFormatBGRA8Unorm_sRGB: return RN_VK_BGRA8_SRGB;
    case MTLPixelFormatR8Unorm: return RN_VK_R8;
    case MTLPixelFormatA8Unorm: return RN_VK_A8;
    case MTLPixelFormatRG8Unorm: return RN_VK_RG8;
    case MTLPixelFormatR16Float: return RN_VK_R16F;
    case MTLPixelFormatRGBA16Float: return RN_VK_RGBA16F;
    case MTLPixelFormatR32Float: return RN_VK_R32F;
    case MTLPixelFormatRG32Float: return RN_VK_RG32F;
    case MTLPixelFormatRGBA32Float: return RN_VK_RGBA32F;
    case MTLPixelFormatR32Uint: return RN_VK_R32U;
    case MTLPixelFormatR32Sint: return RN_VK_R32I;
    case MTLPixelFormatRGBA8Uint: return RN_VK_RGBA8U;
    case MTLPixelFormatDepth16Unorm: return RN_VK_DEPTH16;
    case MTLPixelFormatDepth32Float: return RN_VK_DEPTH32;
    case MTLPixelFormatStencil8: return RN_VK_STENCIL8;
    case MTLPixelFormatDepth32Float_Stencil8: return RN_VK_DEPTH32_STENCIL8;
    case MTLPixelFormatX32_Stencil8: return RN_VK_X32_STENCIL8;
    case MTLPixelFormatDepth24Unorm_Stencil8: return RN_VK_DEPTH24_STENCIL8;
    case MTLPixelFormatX24_Stencil8: return RN_VK_X24_STENCIL8;
    case MTLPixelFormatR8Snorm: return RN_VK_R8_SNORM;
    case MTLPixelFormatRG8Snorm: return RN_VK_RG8_SNORM;
    case MTLPixelFormatRGBA8Snorm: return RN_VK_RGBA8_SNORM;
    case MTLPixelFormatR16Snorm: return RN_VK_R16_SNORM;
    case MTLPixelFormatRG16Snorm: return RN_VK_RG16_SNORM;
    case MTLPixelFormatRGBA16Snorm: return RN_VK_RGBA16_SNORM;
    case MTLPixelFormatR8Unorm_sRGB: return RN_VK_R8_SRGB;
    case MTLPixelFormatRG8Unorm_sRGB: return RN_VK_RG8_SRGB;
    case MTLPixelFormatR8Uint: return RN_VK_R8U;
    case MTLPixelFormatR8Sint: return RN_VK_R8I;
    case MTLPixelFormatRG8Uint: return RN_VK_RG8U;
    case MTLPixelFormatRG8Sint: return RN_VK_RG8I;
    case MTLPixelFormatRGBA8Sint: return RN_VK_RGBA8I;
    case MTLPixelFormatR16Uint: return RN_VK_R16U;
    case MTLPixelFormatR16Sint: return RN_VK_R16I;
    case MTLPixelFormatRG16Uint: return RN_VK_RG16U;
    case MTLPixelFormatRG16Sint: return RN_VK_RG16I;
    case MTLPixelFormatRGBA16Uint: return RN_VK_RGBA16U;
    case MTLPixelFormatRGBA16Sint: return RN_VK_RGBA16I;
    case MTLPixelFormatRG32Uint: return RN_VK_RG32U;
    case MTLPixelFormatRG32Sint: return RN_VK_RG32I;
    case MTLPixelFormatRGBA32Uint: return RN_VK_RGBA32U;
    case MTLPixelFormatRGBA32Sint: return RN_VK_RGBA32I;
    case MTLPixelFormatRGB10A2Uint: return RN_VK_RGB10A2U;
    case MTLPixelFormatB5G6R5Unorm: return RN_VK_B5G6R5;
    case MTLPixelFormatA1BGR5Unorm: return RN_VK_A1BGR5;
    case MTLPixelFormatABGR4Unorm: return RN_VK_ABGR4;
    case MTLPixelFormatBGR5A1Unorm: return RN_VK_BGR5A1;
    case MTLPixelFormatRG11B10Float: return RN_VK_RG11B10F;
    case MTLPixelFormatRGB9E5Float: return RN_VK_RGB9E5F;
    case MTLPixelFormatBC1_RGBA: return RN_VK_BC1_RGBA;
    case MTLPixelFormatBC1_RGBA_sRGB: return RN_VK_BC1_RGBA_SRGB;
    case MTLPixelFormatBC2_RGBA: return RN_VK_BC2_RGBA;
    case MTLPixelFormatBC2_RGBA_sRGB: return RN_VK_BC2_RGBA_SRGB;
    case MTLPixelFormatBC3_RGBA: return RN_VK_BC3_RGBA;
    case MTLPixelFormatBC3_RGBA_sRGB: return RN_VK_BC3_RGBA_SRGB;
    case MTLPixelFormatBC4_RUnorm: return RN_VK_BC4_R;
    case MTLPixelFormatBC4_RSnorm: return RN_VK_BC4_R_SNORM;
    case MTLPixelFormatBC5_RGUnorm: return RN_VK_BC5_RG;
    case MTLPixelFormatBC5_RGSnorm: return RN_VK_BC5_RG_SNORM;
    case MTLPixelFormatBC6H_RGBFloat: return RN_VK_BC6H_RGBF;
    case MTLPixelFormatBC6H_RGBUfloat: return RN_VK_BC6H_RGBUF;
    case MTLPixelFormatBC7_RGBAUnorm: return RN_VK_BC7_RGBA;
    case MTLPixelFormatBC7_RGBAUnorm_sRGB: return RN_VK_BC7_RGBA_SRGB;
    default: return 0;
    }
}

// Depth and stencil formats are images of the card only (rn_vk_depth). Depth24Unorm_Stencil8 uses native D24S8 when RADV supports it and falls back to D32S8 transparently.
static int rn_depth_format_of(MTLPixelFormat pf) {
    switch (pf) {
    case MTLPixelFormatDepth16Unorm: return RN_VK_D16;
    case MTLPixelFormatDepth32Float: return RN_VK_D32;
    case MTLPixelFormatDepth24Unorm_Stencil8: return RN_VK_DEPTH24_STENCIL8;
    case MTLPixelFormatX24_Stencil8: return RN_VK_X24_STENCIL8;
    case MTLPixelFormatDepth32Float_Stencil8: case MTLPixelFormatStencil8: return RN_VK_D32S8;
    case MTLPixelFormatX32_Stencil8: return RN_VK_X32_STENCIL8;
    default: return 0;
    }
}

static int rn_pipeline_depth_format(MTLPixelFormat depth, MTLPixelFormat stencil) {
    // Separate depth and stencil attachments share a combined scratch image.
    if (depth != MTLPixelFormatInvalid && stencil != MTLPixelFormatInvalid && depth != stencil)
        return RN_VK_DEPTH32_STENCIL8;
    return rn_vk_format_of(depth != MTLPixelFormatInvalid ? depth : stencil);
}

@class RedNaviMTLBuffer;
@interface RedNaviMTLTexture : NSObject {
@public
#if __has_include(<Metal/MTL4CommandQueue.h>)
    uint64_t publishedResourceID;
#endif
    RedNaviMTLBuffer *srcBuf;                        // a texture made inside a buffer (client storage or texture buffer)
    BOOL isTexBuffer;                                // YES when backed directly by a VkBufferView (MTLTextureTypeTextureBuffer)
    NSUInteger srcOff, srcBpr;
    uint8_t *srcRaw;                                 // or client memory (newTiledTextureWithBytesNoCopy:...): the first texel's address, read the same way
    void *srcBase; NSUInteger srcLen; void (^srcDealloc)(void *, NSUInteger);
    BOOL srcSynced;                                  // the host copy has been filled from the client memory at least once
    unsigned srcPhase;                               // residue class of the rows the sampled check covers next
    rn_vk_image *img;
    id<MTLDevice> dev;
    MTLPixelFormat pf;
    NSUInteger w, h, d;                              // d: depth of a 3D texture, else 1
    MTLTextureType ttype;
    NSUInteger alen;                                 // Number of elements. A cube contributes six faces.
    NSUInteger samples;
    NSUInteger levels;
    NSUInteger relativeLevel, relativeSlice;
    id<MTLHeap> heapOwner;
    BOOL aliasable;
    unsigned texel;
    unsigned blockDim;
    MTLTextureUsage usage_;
    MTLStorageMode storageMode_;
    NSString *label_;
    IOSurfaceRef surf;
    BOOL counted_;
    uint64_t site_;
    uint32_t surfSeed;                            // the surface's seed when the image and the surface last agreed: an unchanged surface is not copied again
    BOOL surfSeedValid;
    uint32_t surfId;
    BOOL surfPlanar;
    size_t surfPitch;
    size_t surfAllocSize;
    BOOL seedUntrusted;                          // the content of this surface moved without the seed: it is compared again from now on
    unsigned seedClean;                           // the comparisons of this surface that found no violation: the seed of the surface is trusted after enough of them
    BOOL shareable_;
    BOOL displayScan;                             // one of CoreDisplay's scanout surfaces (IOSurfaceName "CoreDisplay Scanout"): its render passes go straight into the display's own memory
    BOOL zeroCopy;                                // the image is the IOSurface's own memory (rn_vk_image_from_host): no copy in either direction
    BOOL isDrawable_;                             // MTLTextureDescriptor/MTLTextureSPI isDrawable flag (CAMetalLayer drawables)
    NSUInteger surfPlane;                         // the plane of a multi-planar surface this texture shows (0 for the others)                               // set for a texture made from an IOSurface: copied in and out at the borders of a command buffer
    RedNaviMTLTexture *parent;                       // a texture view: the texture it is a view of (it shares its image, memory and host copy)
    MTLTextureSwizzleChannels swz;
    BOOL isSparse_;
    NSUInteger firstMipInTail_, tailSizeBytes_;
    MTLPurgeableState purgeableState_;
    atomic_int queued_;                           // command buffers that use this texture (a root, not a view), were committed and have not run yet
    uint32_t scanoutSkipRemaining;
    uint32_t scanoutMissStreak;
    rn_vk_buffer *sharedReserveBuf;
    uint32_t sharedReserveFlags;
    uint8_t sharedReserveState;                   // 0: unprobed, 1: reserved for this segment, 2: declined/backed-off
}
- (instancetype)initWithDevice:(id<MTLDevice>)d descriptor:(MTLTextureDescriptor *)desc;
- (instancetype)initWithDevice:(id<MTLDevice>)d descriptor:(MTLTextureDescriptor *)desc heap:(id<MTLHeap>)owner
                       backing:(rn_vk_heap *)backing offset:(uint64_t)offset;
- (instancetype)initWithDevice:(id<MTLDevice>)d descriptor:(MTLTextureDescriptor *)desc heap:(id<MTLHeap>)owner
                       backing:(rn_vk_heap *)backing offset:(uint64_t)offset surface:(BOOL)surface surfaceID:(uint32_t)surfaceID plane:(uint32_t)plane pitch:(size_t)pitch;
- (instancetype)initWithDevice:(id<MTLDevice>)d descriptor:(MTLTextureDescriptor *)desc iosurface:(IOSurfaceRef)io plane:(NSUInteger)plane;
- (instancetype)initTextureBufferWithDevice:(id<MTLDevice>)d buffer:(RedNaviMTLBuffer *)buf descriptor:(MTLTextureDescriptor *)desc offset:(NSUInteger)offset;
- (BOOL)syncFromSurface;
- (BOOL)syncFromLockedSurfaceWithSeed:(uint32_t)seed start:(uint64_t)start forceAudit:(BOOL)forceAudit;
- (BOOL)prepareHostImport:(rn_vk *)vk writable:(BOOL)writable buffer:(rn_vk_buffer **)outBuf pitch:(size_t *)outPitch offset:(size_t *)outOffset bytes:(size_t *)outBytes;
- (void)syncFromBuffer;
- (BOOL)syncToSurface;
- (BOOL)writeSurfaceRegion:(MTLRegion)region partial:(BOOL)partial;
- (BOOL)advanceSurfaceSeedOnly;
- (RedNaviMTLTexture *)viewWithPixelFormat:(MTLPixelFormat)pf swizzle:(const MTLTextureSwizzleChannels *)sw;
- (RedNaviMTLTexture *)viewWithPixelFormat:(MTLPixelFormat)pf type:(MTLTextureType)type levels:(NSRange)mips slices:(NSRange)slices swizzle:(const MTLTextureSwizzleChannels *)sw;
- (void *)subresource:(NSUInteger)level slice:(NSUInteger)slice extent:(MTLSize *)extent;
@end

static void rn_wait_for_texture_idle(RedNaviMTLTexture *texture);
static MTLSharedTextureHandle *rn_mtl3_shared_texture_handle(RedNaviMTLTexture *texture);
static BOOL rn_shared_surface_available(void);
static BOOL rn_texture_supports_shared_surface(const RedNaviMTLTexture *t);
static BOOL rn_texture_supports_shared_surface_query(const RedNaviMTLTexture *t);
static BOOL rn_call_shared_surface(BOOL available, uint32_t op, const RedNaviMTLTexture *t, uint32_t seed,
                                   BOOL alreadyLocked, uint32_t *outBoBytes, uint64_t *outGen,
                                   uint64_t *outToken, uint32_t *outFlags);

static BOOL rn_texture_array_type(MTLTextureType type) {
    return type == MTLTextureType1DArray || type == MTLTextureType2DArray || type == MTLTextureType2DMultisampleArray;
}

static BOOL rn_texture_1d_type(MTLTextureType type) {
    return type == MTLTextureType1D || type == MTLTextureType1DArray;
}

static BOOL rn_texture_cube_type(MTLTextureType type) {
    return type == MTLTextureTypeCube || type == MTLTextureTypeCubeArray;
}

static NSUInteger rn_texture_slice_count(id<MTLTexture> texture) {
    return texture.arrayLength * (rn_texture_cube_type(texture.textureType) ? 6 : 1);
}

static rn_vk_image_type rn_image_type(MTLTextureType type) {
    switch (type) {
    case MTLTextureType1D: return RN_IMAGE_1D;
    case MTLTextureType1DArray: return RN_IMAGE_1D_ARRAY;
    case MTLTextureType2DArray: case MTLTextureType2DMultisampleArray: return RN_IMAGE_2D_ARRAY;
    case MTLTextureType3D: return RN_IMAGE_3D;
    case MTLTextureTypeCube: return RN_IMAGE_CUBE;
    case MTLTextureTypeCubeArray: return RN_IMAGE_CUBE_ARRAY;
    case MTLTextureTypeTextureBuffer: return RN_IMAGE_BUFFER;
    default: return RN_IMAGE_2D;
    }
}

typedef struct {
    uint32_t w, h, d, layers, samples, levels;
    rn_vk_image_type type;
} RNTextureLayout;

static BOOL rn_texture_layout(MTLTextureDescriptor *desc, RNTextureLayout *layout) {
    const MTLTextureType type = desc.textureType;
    if (type == MTLTextureTypeTextureBuffer) {
        if (!desc.width || desc.width > UINT32_MAX || desc.height > 1 || desc.depth > 1 ||
            desc.arrayLength != 1 || desc.sampleCount != 1 || desc.mipmapLevelCount != 1) return NO;
        *layout = (RNTextureLayout){(uint32_t)desc.width, 1, 1, 1, 1, 1, RN_IMAGE_BUFFER};
        return YES;
    }
    const BOOL is3d = type == MTLTextureType3D;
    const BOOL oneDimensional = rn_texture_1d_type(type);
    const BOOL array = rn_texture_array_type(type) || type == MTLTextureTypeCubeArray;
    const BOOL cube = rn_texture_cube_type(type);
    const BOOL multisample = type == MTLTextureType2DMultisample || type == MTLTextureType2DMultisampleArray;
    const NSUInteger elements = desc.arrayLength;
    if ((!array && !cube && !is3d && !oneDimensional && !multisample && type != MTLTextureType2D) ||
        !elements || elements > (cube ? UINT32_MAX / 6 : UINT32_MAX) || (!array && elements != 1) ||
        (multisample != (desc.sampleCount > 1)) || !desc.sampleCount || desc.sampleCount > UINT32_MAX ||
        desc.width > UINT32_MAX || desc.height > UINT32_MAX || desc.depth > UINT32_MAX ||
        (!is3d && desc.depth != 1) || !desc.mipmapLevelCount || desc.mipmapLevelCount > 32) return NO;
    *layout = (RNTextureLayout){(uint32_t)desc.width,
        (uint32_t)(oneDimensional ? 1 : desc.height),
        (uint32_t)desc.depth, (uint32_t)(cube ? elements * 6 : array ? elements : 1),
        (uint32_t)desc.sampleCount, (uint32_t)desc.mipmapLevelCount, rn_image_type(type)};
    return YES;
}

static BOOL rn_texture_region_fits(MTLOrigin o, MTLSize n, MTLSize extent) {
    return o.x <= extent.width && n.width <= extent.width - o.x &&
        o.y <= extent.height && n.height <= extent.height - o.y &&
        o.z <= extent.depth && n.depth <= extent.depth - o.z;
}

// Compare pixels rather than addresses. Client-storage arenas can reuse the
// same address for newer content, and row padding is outside the image.
static BOOL rn_surface_damage_enabled(void) {
    return rn_env_flags()->surfaceDamage;
}

static size_t rn_copy_surface_pixels(uint8_t *dst, size_t dstPitch, const uint8_t *src, size_t srcPitch,
                                     size_t row, size_t rows, BOOL compare, const char *path, BOOL writeback, rn_row_damage *damage) {
    const uint64_t start = rn_profile_start();
    size_t stripes = 1;
    // The comparison and the copy of a frame are memory bound and are split over four threads when the frame is big enough to pay for the
    // dispatch. A 1080p frame is 8.3 MB: it was below the threshold of 16 MB and was copied on one thread, which was a third of the time of
    // a frame of the compositor.
    if (row * rows >= (4u << 20) && rows >= 4 && !rn_env_flags()->serialSurfaceCopy) stripes = 4;
    if (!start && stripes == 1) return rn_copy_texture_rows(dst, dstPitch, src, srcPitch, row, rows, compare, NULL, damage);
    // Disjoint stripe results, read only after dispatch_apply joins.
    struct { size_t copied; rn_row_times times; rn_row_damage damage; } parts[4] = {0}, *part = parts;
    void (^copy)(size_t) = ^(size_t i) {
        size_t first = rows * i / stripes;
        size_t count = rows * (i + 1) / stripes - first;
        part[i].copied = rn_copy_texture_rows(dst + first * dstPitch, dstPitch, src + first * srcPitch,
            srcPitch, row, count, compare, start ? &part[i].times : NULL, damage ? &part[i].damage : NULL);
        if (part[i].damage.end) {
            part[i].damage.first += first;
            part[i].damage.end += first;
        }
    };
    if (stripes == 1) copy(0);
    else dispatch_apply(stripes, dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), copy);
    size_t copied = 0;
    rn_row_times total = {0};
    if (damage) *damage = (rn_row_damage){rows, 0};
    for (size_t i = 0; i < stripes; i++) {
        copied += parts[i].copied;
        if (damage && parts[i].damage.end) {
            if (!damage->end) damage->first = parts[i].damage.first;
            damage->end = parts[i].damage.end;
        }
        total.compare_ns += parts[i].times.compare_ns;
        total.copy_ns += parts[i].times.copy_ns;
    }
    if (start) {
        uint64_t elapsed = rn_profile_now() - start;
        if (compare) rn_profile_emit("compare", path, total.compare_ns, row * rows, 0, -1);
        rn_profile_emit(writeback ? "writeback" : "mirror_copy", path, total.copy_ns, copied, 0, -1);
        rn_profile_emit("surface_wall", path, elapsed, row * rows, 0, -1);
    }
    return copied;
}

// Capture the same BGRA corners that the compositor harness validates.
static void rn_trace_surface_export(IOSurfaceRef surface, NSUInteger plane, const uint8_t *stage,
                                    const uint8_t *pixels, size_t row, size_t pitch, size_t rows) {
    static dispatch_once_t once;
    static BOOL enabled;
    dispatch_once(&once, ^{
        const char *setting = getenv("RN_MTL_TRACE_SURFACE");
        enabled = setting && strcmp(setting, "1") == 0;
    });
    if (!enabled) return;
    const size_t srcOff[] = {0, row - 4, (rows - 1) * row, rows * row - 4};
    const size_t dstOff[] = {0, row - 4, (rows - 1) * pitch, (rows - 1) * pitch + row - 4};
    uint32_t before[4], after[4];
    for (unsigned i = 0; i < 4; i++) {
        memcpy(&before[i], stage + srcOff[i], 4);
        memcpy(&after[i], pixels + dstOff[i], 4);
    }
    fprintf(stderr, "rn_surface stage=export pid=%d mono_ns=%llu surface=%u plane=%lu "
            "staging=%08x,%08x,%08x,%08x iosurface=%08x,%08x,%08x,%08x\n", getpid(),
            (unsigned long long)rn_profile_now(), IOSurfaceGetID(surface), (unsigned long)plane,
            before[0], before[1], before[2], before[3], after[0], after[1], after[2], after[3]);
}

static BOOL rn_swizzle_is_default(MTLTextureSwizzleChannels sw) {
    return sw.red == MTLTextureSwizzleRed && sw.green == MTLTextureSwizzleGreen &&
        sw.blue == MTLTextureSwizzleBlue && sw.alpha == MTLTextureSwizzleAlpha;
}

static MTLTextureSwizzle rn_swizzle_lookup(MTLTextureSwizzleChannels base, MTLTextureSwizzle channel) {
    switch (channel) {
    case MTLTextureSwizzleZero: return MTLTextureSwizzleZero;
    case MTLTextureSwizzleOne: return MTLTextureSwizzleOne;
    case MTLTextureSwizzleRed: return base.red;
    case MTLTextureSwizzleGreen: return base.green;
    case MTLTextureSwizzleBlue: return base.blue;
    case MTLTextureSwizzleAlpha: return base.alpha;
    default: return channel;
    }
}

static MTLTextureSwizzleChannels rn_compose_swizzle(MTLTextureSwizzleChannels parent, MTLTextureSwizzleChannels child) {
    return (MTLTextureSwizzleChannels){
        rn_swizzle_lookup(parent, child.red),
        rn_swizzle_lookup(parent, child.green),
        rn_swizzle_lookup(parent, child.blue),
        rn_swizzle_lookup(parent, child.alpha),
    };
}

static unsigned *rn_vk_swizzle_of(MTLTextureSwizzleChannels sw, unsigned out[4]) {
    if (rn_swizzle_is_default(sw)) return NULL;
    const MTLTextureSwizzle in[4] = {sw.red, sw.green, sw.blue, sw.alpha};
    static const unsigned map[6] = {1, 2, 3, 4, 5, 6}; // VkComponentSwizzle: ZERO ONE R G B A
    for (int i = 0; i < 4; i++) out[i] = in[i] < 6 ? map[in[i]] : 0;
    return out;
}

// A commit returns before its command buffer has run (the bodies run on one serial queue). Metal's rule is that a committed command buffer sees the textures as they were when it was
// committed, so a host access to a texture (replaceRegion, getBytes) waits until the command buffers that use it have run. Without the wait a client that draws with a texture, commits
// and writes the next picture into the same texture got the new pixels in the old frame. The wait ends when the card's work is done, before the completion handlers, and gives up after
// two seconds: a handler that needs a lock the waiting thread holds must not stop both for good.
static pthread_mutex_t g_texq_mu = PTHREAD_MUTEX_INITIALIZER; static pthread_cond_t g_texq_cv = PTHREAD_COND_INITIALIZER;
static void *g_commit_key = &g_commit_key;      // set on the commit queue
static void rn_tex_wait_idle(RedNaviMTLTexture *t) {
    RedNaviMTLTexture *r = t->parent ? t->parent : t;
    if (atomic_load(&r->queued_) <= 0 || dispatch_get_specific(g_commit_key) == g_commit_key) return;
    struct timespec until; clock_gettime(CLOCK_REALTIME, &until); until.tv_sec += 2;
    int rc = 0;
    pthread_mutex_lock(&g_texq_mu);
    while (atomic_load(&r->queued_) > 0 && rc == 0) rc = pthread_cond_timedwait(&g_texq_cv, &g_texq_mu, &until);
    pthread_mutex_unlock(&g_texq_mu);
    static atomic_uint waits, late;
    const unsigned n = atomic_fetch_add(&waits, 1);
    if (rc) { if (atomic_fetch_add(&late, 1) < 20) rn_log("texture %lux%lu: a host access did not wait for the command buffers that use it (2 s passed)", (unsigned long)r->w, (unsigned long)r->h); }
    else if (n < 8 || n % 1000 == 0) rn_log("texture %lux%lu: host access waited for a committed command buffer (%u such waits so far)", (unsigned long)r->w, (unsigned long)r->h, n + 1);
}
// The rows of a texture's host copy: a 2D array keeps its slices one after the other, so a blit to slice s is one to rows s * h and on.
// A cube texture is kept as a 2D array of six faces, so that it can be made, filled face by face and read back (Maps' ground textures are cubes). Sampling it as a cube in a shader is not done yet.
#define RN_LAYERED(tt) ((tt) == MTLTextureType2DArray || (tt) == MTLTextureTypeCube)
static NSUInteger rn_tex_rows(RedNaviMTLTexture *t) { return RN_LAYERED(t->ttype) ? t->h * t->d : t->h; }
static BOOL rn_slice_rows(RedNaviMTLTexture *t, NSUInteger slice, MTLOrigin *o) {
    if (!t) return NO;
    if (RN_LAYERED(t->ttype) && slice < t->d) { o->y += slice * t->h; return YES; }
    if (t->alen > 1 && slice < t->alen) { o->y += slice; return YES; }
    return NO;
}
@implementation RedNaviMTLTexture
+ (void)load { class_addProtocol(self, @protocol(MTLTexture)); class_addProtocol(self, @protocol(MTLResource)); }
- (instancetype)initWithDevice:(id<MTLDevice>)d descriptor:(MTLTextureDescriptor *)desc {
    return [self initWithDevice:d descriptor:desc heap:nil backing:NULL offset:0];
}
- (instancetype)initWithDevice:(id<MTLDevice>)d descriptor:(MTLTextureDescriptor *)desc heap:(id<MTLHeap>)owner
                       backing:(rn_vk_heap *)backing offset:(uint64_t)offset {
    return [self initWithDevice:d descriptor:desc heap:owner backing:backing offset:offset surface:NO surfaceID:0 plane:0 pitch:0];
}
- (instancetype)initSparseWithDevice:(id<MTLDevice>)d descriptor:(MTLTextureDescriptor *)desc heap:(id<MTLHeap>)owner
                             backing:(rn_vk_heap *)backing {
    if (!(self = [super init])) return nil;
    RNTextureLayout a;
    if (!rn_texture_layout(desc, &a)) return nil;
    const int f = rn_vk_format_of(desc.pixelFormat);
    const unsigned bdim = rn_vk_format_block_dim(f);
    rn_vk *vk = f ? rn_vk_shared() : NULL;
    uint32_t firstTail = a.levels;
    uint64_t tailSz = 0;
    if (vk) {
        img = rn_vk_image_create_sparse(vk, backing, f, a.type, a.w, a.h, a.d, a.levels, a.layers, a.samples, &firstTail, &tailSz);
        if (!img) return nil;
    }
    dev = d; pf = desc.pixelFormat; w = a.w; h = a.h; self->d = a.d;
    usage_ = desc.usage; storageMode_ = MTLStorageModePrivate;
    texel = rn_vk_format_texel_bytes(f); blockDim = bdim ? bdim : 1;
    ttype = desc.textureType; alen = desc.arrayLength; levels = a.levels; samples = a.samples;
    swz = desc.swizzle;
    heapOwner = owner;
    isSparse_ = YES;
    firstMipInTail_ = firstTail;
    tailSizeBytes_ = (NSUInteger)tailSz;
    purgeableState_ = MTLPurgeableStateNonVolatile;
    site_ = rn_site_enter('T');
    return self;
}
- (instancetype)initWithDevice:(id<MTLDevice>)d descriptor:(MTLTextureDescriptor *)desc heap:(id<MTLHeap>)owner
                       backing:(rn_vk_heap *)backing offset:(uint64_t)offset surface:(BOOL)surface surfaceID:(uint32_t)surfaceID plane:(uint32_t)plane pitch:(size_t)pitch {
    if (!(self = [super init])) return nil;
    RNTextureLayout a;
    if (!rn_texture_layout(desc, &a)) {
        rn_log("texture: unsupported type %ld, array %lu or sample count %lu", (long)desc.textureType, (unsigned long)desc.arrayLength, (unsigned long)desc.sampleCount);
        return nil;
    }
    const int f = rn_vk_format_of(desc.pixelFormat);
    const unsigned bdim = rn_vk_format_block_dim(f);
    if (a.type == RN_IMAGE_BUFFER) {
        if (surface || backing || bdim != 1) return nil;
        const unsigned tb = rn_vk_format_texel_bytes(f);
        if (!tb) return nil;
        const NSUInteger byteLen = (NSUInteger)a.w * tb;
        MTLResourceOptions bufOpts = desc.storageMode == MTLStorageModePrivate ? MTLResourceStorageModePrivate : MTLResourceStorageModeShared;
        RedNaviMTLBuffer *ownedBuf = [[RedNaviMTLBuffer alloc] initWithDevice:d length:byteLen options:bufOpts];
        if (!ownedBuf) return nil;
        return [self initTextureBufferWithDevice:d buffer:ownedBuf descriptor:desc offset:0];
    }
    if (surface && (a.type != RN_IMAGE_2D || a.d != 1 || a.levels != 1 || a.samples != 1 || f == RN_VK_DEPTH32_STENCIL8 || f == RN_VK_DEPTH24_STENCIL8 || bdim != 1))
        return nil;
    const MTLTextureSwizzleChannels descSwz = desc.swizzle;
    unsigned comp[4], *cp = rn_vk_swizzle_of(descSwz, comp);
    uint32_t vkUsage = RN_VK_IMG_USAGE_UNKNOWN;
    if (desc.usage != MTLTextureUsageUnknown) {
        if (desc.usage & MTLTextureUsageShaderRead) vkUsage |= RN_VK_IMG_USAGE_SHADER_READ;
        if (desc.usage & MTLTextureUsageShaderWrite) vkUsage |= RN_VK_IMG_USAGE_SHADER_WRITE;
        if (desc.usage & MTLTextureUsageRenderTarget) vkUsage |= RN_VK_IMG_USAGE_RENDER_TARGET;
        if (desc.usage & MTLTextureUsagePixelFormatView) vkUsage |= RN_VK_IMG_USAGE_PIXEL_FORMAT_VIEW;
    }
    rn_vk *vk = f ? rn_vk_shared() : NULL;
    if (vk) {
        if (backing) img = rn_vk_heap_image_create_swizzle(vk, backing, offset, f, a.w, a.h, a.d, a.samples, a.levels, a.layers, a.type, cp);
        else if (surface && !rn_env_flags()->eagerSurfaceAlloc) img = rn_vk_image_create_surface_plane_usage(vk, f, a.w, a.h, surfaceID, plane, pitch, cp, vkUsage);
        else if (!surface && !rn_env_flags()->eagerTextureReadback)
            img = rn_vk_image_create_private_usage(vk, f, a.w, a.h, a.d, a.samples, a.levels, a.layers, a.type, cp, vkUsage);
        else img = rn_vk_image_create_layout_usage(vk, f, a.w, a.h, a.d, a.samples, a.levels, a.layers, a.type, cp, vkUsage);
    }
    if (!img) { rn_log("texture %lux%lu pixel format %lu: not supported (%s)", (unsigned long)desc.width, (unsigned long)desc.height, (unsigned long)desc.pixelFormat, f ? (vk ? rn_vk_image_last_error() : "RADV is not available") : "no Vulkan format for it"); return nil; }
    rn_vk_image_defer_readback(img, !surface && !rn_env_flags()->eagerTextureReadback);
    dev = d; pf = desc.pixelFormat; w = a.w; h = a.h; self->d = a.d; usage_ = desc.usage; storageMode_ = desc.storageMode;
    texel = rn_vk_format_texel_bytes(f); blockDim = bdim ? bdim : 1;
    ttype = desc.textureType; alen = desc.arrayLength; levels = a.levels; samples = a.samples;
    swz = descSwz;
    SEL drawableSel = @selector(isDrawable);
    if ([desc respondsToSelector:drawableSel])
        isDrawable_ = ((BOOL (*)(id, SEL))objc_msgSend)(desc, drawableSel);
    heapOwner = owner;
    purgeableState_ = MTLPurgeableStateNonVolatile;
    site_ = rn_site_enter('T');
    const unsigned long byteEst = ((unsigned long)(w + blockDim - 1) / blockDim) * ((unsigned long)(h + blockDim - 1) / blockDim) * self->d * texel;
    counted_ = YES; atomic_fetch_add(&g_tex_live, 1); atomic_fetch_add(&g_tex_made, 1); atomic_fetch_add(&g_tex_bytes, byteEst);
    return self;
}
- (void)dealloc {
#if __has_include(<Metal/MTL4CommandQueue.h>)
    if (publishedResourceID) rn_mtl4_remove_resource(dev, publishedResourceID);
#endif
    rn_site_leave(site_); if (srcBase) rn_range_cache_invalidate(srcBase, srcLen); if (srcDealloc) srcDealloc(srcBase, srcLen); if (counted_) { const unsigned bd = blockDim ? blockDim : 1; const unsigned long byteEst = ((unsigned long)(w + bd - 1) / bd) * ((unsigned long)(h + bd - 1) / bd) * self->d * texel; atomic_fetch_sub(&g_tex_live, 1); atomic_fetch_sub(&g_tex_bytes, byteEst); } if (img) rn_vk_image_destroy(rn_vk_shared(), img); if (surf) CFRelease(surf);
}
// IOSurface textures use a packed staging copy by default. The optional host
// import below reads aligned, read-only surfaces directly through a GPU copy.
// GPU-written surfaces use the staging copy to publish their pixels.
- (instancetype)initWithDevice:(id<MTLDevice>)d descriptor:(MTLTextureDescriptor *)desc iosurface:(IOSurfaceRef)io plane:(NSUInteger)plane {
    if (!io) { rn_log("texture from an IOSurface: no surface"); return nil; }
    const size_t planes = IOSurfaceGetPlaneCount(io);
    if (plane >= (planes ? planes : 1)) { rn_log("texture from an IOSurface: plane %lu of a surface with %zu", (unsigned long)plane, planes); return nil; }
    const size_t pitch = planes ? IOSurfaceGetBytesPerRowOfPlane(io, plane) : IOSurfaceGetBytesPerRow(io);
    const uint32_t sid = (uint32_t)IOSurfaceGetID(io);
    if ((self = [self initWithDevice:d descriptor:desc heap:nil backing:NULL offset:0 surface:YES
        surfaceID:sid plane:(uint32_t)plane pitch:pitch])) {
        const size_t sw = planes ? IOSurfaceGetWidthOfPlane(io, plane) : IOSurfaceGetWidth(io), sh = planes ? IOSurfaceGetHeightOfPlane(io, plane) : IOSurfaceGetHeight(io);
        const size_t sb = planes ? IOSurfaceGetBytesPerElementOfPlane(io, plane) : IOSurfaceGetBytesPerElement(io);
        if (w > sw || h > sh || texel != sb) {
            rn_log("texture from an IOSurface: plane %lu is %zux%zu with %zu bytes per element, the texture %lux%lu with %u", (unsigned long)plane, sw, sh, sb, (unsigned long)w, (unsigned long)h, texel);
            return nil;
        }
        surfPlane = planes ? plane : 0;
        surfId = sid;
        surfPlanar = planes > 0;
        surfPitch = pitch;
        surfAllocSize = IOSurfaceGetAllocSize(io);
        surf = (IOSurfaceRef)CFRetain(io);
        rn_vk_image_bind_surface_owner(img, io, surfAllocSize, CFRetain, CFRelease);
        if (sid != 0 && !atomic_load_explicit(&g_surface_alive_disabled, memory_order_acquire)) {
            unsigned budget = atomic_load_explicit(&g_surface_alive_verify_budget, memory_order_relaxed);
            while (budget > 0 && !atomic_compare_exchange_weak_explicit(
                    &g_surface_alive_verify_budget, &budget, budget - 1u,
                    memory_order_acq_rel, memory_order_relaxed)) {}
            if (budget > 0 && !rn_iosurface_alive(sid)) {
                if (!atomic_exchange_explicit(&g_surface_alive_disabled, true, memory_order_acq_rel))
                    rn_log("IOSurface recycling disabled: IOSurfaceLookup failed on live surface %u", (unsigned)sid);
                rn_vk_set_surface_alive(NULL);
            }
        }
        const uint32_t curSeed = IOSurfaceGetSeed(io);
        uint32_t prevSeed = 0;
        const int hadSeed = rn_vk_image_surface_seed(img, &prevSeed, NULL, NULL);
        if (curSeed == 0 || (hadSeed && curSeed < prevSeed)) {
            rn_vk *vk = rn_vk_shared();
            rn_vk_image_invalidate_host_bindings(vk, img);
            rn_vk_image_clear_gpu_seed(img);
            rn_vk_image_set_shared_vram_gen(img, 0);
            rn_vk_image_set_surface_seed(img, 0, 0, 0, 0);
            rn_vk_invalidate_cached_surface(vk, sid, (uint32_t)surfPlane);
        }
        if (rn_vk_image_scanout_source(img)) atomic_fetch_add(&g_late_rewrapped, 1);
    }
    return self;
}
- (instancetype)initTextureBufferWithDevice:(id<MTLDevice>)d buffer:(RedNaviMTLBuffer *)buf descriptor:(MTLTextureDescriptor *)desc offset:(NSUInteger)offset {
    if (!(self = [super init])) return nil;
    if (!buf || !buf->b || desc.textureType != MTLTextureTypeTextureBuffer || !desc.width || desc.width > UINT32_MAX) return nil;
    const int f = rn_vk_format_of(desc.pixelFormat);
    const unsigned tb = rn_vk_format_texel_bytes(f);
    if (!f || !tb || rn_vk_format_block_dim(f) != 1) return nil;
    const uint64_t bytes = (uint64_t)desc.width * tb;
    if (offset > buf->len || bytes > buf->len - offset) return nil;
    rn_vk *vk = rn_vk_shared();
    if (!vk) return nil;
    img = rn_vk_image_create_buffer_view(vk, buf->b, f, offset, bytes, (uint32_t)desc.width);
    if (!img) { rn_log("texture buffer %lu fmt %lu: VkBufferView failed (%s)", (unsigned long)desc.width, (unsigned long)desc.pixelFormat, rn_vk_image_last_error()); return nil; }
    dev = d; pf = desc.pixelFormat; w = desc.width; h = 1; self->d = 1;
    ttype = MTLTextureTypeTextureBuffer; alen = 1; levels = 1; samples = 1;
    texel = tb; blockDim = 1; usage_ = desc.usage; storageMode_ = buf.storageMode;
    swz = desc.swizzle;
    srcBuf = buf; srcOff = offset; srcBpr = (NSUInteger)bytes; isTexBuffer = YES;
    site_ = rn_site_enter('T');
    counted_ = YES; atomic_fetch_add(&g_tex_live, 1); atomic_fetch_add(&g_tex_made, 1); atomic_fetch_add(&g_tex_bytes, (unsigned long)bytes);
    return self;
}
static BOOL rn_pixel_format_supports_host_import(MTLPixelFormat pf) {
    if (pf == MTLPixelFormatBGRA8Unorm || pf == MTLPixelFormatBGRA8Unorm_sRGB ||
        pf == MTLPixelFormatRGBA8Unorm || pf == MTLPixelFormatRGBA8Unorm_sRGB ||
        pf == MTLPixelFormatR8Unorm || pf == MTLPixelFormatRG8Unorm)
        return YES;
    if (!rn_env_flags()->iosurfaceWideFormats) return NO;
    const int f = rn_vk_format_of(pf);
    if (!f || rn_vk_format_block_dim(f) != 1) return NO;
    if (f == RN_VK_DEPTH16 || f == RN_VK_DEPTH32 || f == RN_VK_STENCIL8 ||
        f == RN_VK_DEPTH32_STENCIL8 || f == RN_VK_X32_STENCIL8 ||
        f == RN_VK_DEPTH24_STENCIL8 || f == RN_VK_X24_STENCIL8) return NO;
    const unsigned texel = rn_vk_format_texel_bytes(f);
    return texel == 1 || texel == 2 || texel == 4 || texel == 8 || texel == 16;
}
static BOOL rn_surface_uses_gpu_writeback(const RedNaviMTLTexture *t, const RNEnvFlags *env) {
    return env && env->gpuWriteback && !env->dumpPasses && t && t->surf && !t->displayScan &&
        t->surfAllocSize >= env->gpuWritebackMinBytes &&
        rn_pixel_format_supports_host_import(t->pf) &&
        !rn_surface_requires_pixel_check((uint32_t)t->w, (uint32_t)t->h) &&
        !rn_vk_image_host_writeback_refused(t->img);
}
- (BOOL)prepareHostImport:(rn_vk *)vk writable:(BOOL)writable buffer:(rn_vk_buffer **)outBuf pitch:(size_t *)outPitch offset:(size_t *)outOffset bytes:(size_t *)outBytes {
    if (!vk || !surf || !img || (writable ? rn_vk_image_host_writeback_refused(img) : rn_vk_image_host_import_refused(img)) ||
        !rn_pixel_format_supports_host_import(pf)) return NO;
    const size_t pitch = surfPitch;
    const size_t allocation = surfAllocSize;
    void *baseAddress = IOSurfaceGetBaseAddress(surf);
    void *planeAddress = surfPlanar ? IOSurfaceGetBaseAddressOfPlane(surf, surfPlane) : baseAddress;
    if (!baseAddress || ((uintptr_t)baseAddress & 4095) || !planeAddress ||
        (uintptr_t)planeAddress < (uintptr_t)baseAddress) return NO;
    const size_t planeOffset = (size_t)((const uint8_t *)planeAddress - (const uint8_t *)baseAddress);
    const size_t row = (size_t)w * texel;
    if (!h || !row || pitch < row || (pitch % texel) != 0 || (planeOffset & 3) != 0 ||
        (planeOffset % texel) != 0 || planeOffset > allocation) return NO;
    size_t tail = 0;
    if (__builtin_mul_overflow((size_t)(h - 1), pitch, &tail) || tail > allocation - planeOffset ||
        row > allocation - planeOffset - tail) return NO;
    if (allocation > SIZE_MAX - 4095) return NO;
    const size_t mappedAllocation = (allocation + 4095) & ~(size_t)4095;
    const size_t bytes = (planeOffset + tail + row + 4095) & ~(size_t)4095;
    const size_t importBytes = writable
        ? ((bytes && bytes <= mappedAllocation && bytes <= rn_env_flags()->iosurfaceImportMaxBytes) ? bytes : 0)
        : rn_host_import_choose_bytes(surfPlanar ? 1 : 0, bytes, mappedAllocation, rn_env_flags()->iosurfaceImportMaxBytes);
    if (!importBytes) return NO;
    rn_vk_buffer *hostImport = writable
        ? rn_vk_image_host_writeback(vk, img, baseAddress, importBytes)
        : rn_vk_image_host_import(vk, img, baseAddress, importBytes);
    if (!hostImport) return NO;
    *outBuf = hostImport;
    *outPitch = pitch;
    *outOffset = planeOffset;
    *outBytes = importBytes;
    return YES;
}
- (BOOL)syncFromLockedSurfaceWithSeed:(uint32_t)seed start:(uint64_t)start forceAudit:(BOOL)forceAudit {
    uint64_t directGen = 0;
    rn_vk_buffer *directBuf = rn_vk_image_shared_direct_buf(img, &directGen);
    rn_vk_image_clear_shared_direct(img);
    const BOOL reuse = !rn_env_flags()->disableAssetReuse;
    uint32_t lastSeed = 0;
    int untrusted = 0;
    unsigned clean = 0;
    const int seedValid = rn_vk_image_surface_seed(img, &lastSeed, &untrusted, &clean);
    const BOOL needPixelCheck = rn_surface_requires_pixel_check((uint32_t)w, (uint32_t)h);
    // If our GPU image holds the authoritative pixels for this exact IOSurface seed (e.g. after direct-scanout or GPU writeback),
    // do not overwrite the GPU image with stale CPU IOSurface memory.
    if (!needPixelCheck && rn_vk_image_gpu_seed_matches(img, seed)) {
        surfSeed = seed;
        const BOOL unlocked = IOSurfaceUnlock(surf, kIOSurfaceLockReadOnly, NULL) == kIOReturnSuccess;
        surfSeedValid = unlocked;
        rn_vk_image_set_surface_seed(img, seed, unlocked, untrusted, clean);
        rn_profile_end("import", "gpu_authoritative", start, 0, unlocked ? 0 : -1);
        return unlocked;
    }
    // If this texture was previously direct-sampled from a live shared VRAM BO at this
    // exact seed, materialize it into `img` in VRAM so a kernel eviction cannot fall back
    // to stale host CPU RAM.
    if (!needPixelCheck && directBuf && directGen && seedValid && seed == lastSeed) {
        const BOOL unlocked = IOSurfaceUnlock(surf, kIOSurfaceLockReadOnly, NULL) == kIOReturnSuccess;
        if (!unlocked) {
            rn_profile_end("import", "shared_vram_demote_unlock_failed", start, 0, -1);
            return NO;
        }
        if (!rn_vk_image_is_initialized(img) || rn_vk_image_has_host_upload(img) ||
            rn_vk_image_shared_vram_gen(img) != directGen) {
            rn_vk *vk = rn_vk_shared();
            const rn_vk_host_copy copy = {img, directBuf, (size_t)w * texel, 0};
            if (rn_vk_surfaces_copy_from_host(vk, &copy, 1) != 1) {
                rn_profile_end("import", "shared_vram_demote_failed", start, 0, -1);
                return NO;
            }
            rn_vk_image_set_shared_vram_gen(img, directGen);
        }
        rn_vk_image_clear_gpu_seed(img);
        rn_vk_image_set_host_imported(img, 0);
        rn_vk_image_set_mirror_valid(img, 0);
        surfSeed = seed;
        surfSeedValid = YES;
        rn_vk_image_set_surface_seed(img, seed, 1, untrusted, clean);
        rn_profile_end("import", "shared_vram_demote", start, (size_t)w * h * texel, 0);
        return YES;
    }
    if (rn_shared_surface_available() && rn_texture_supports_shared_surface_query(self) &&
        rn_vk_image_shared_query_try_probe(img, seed,
            rn_env_flags()->gpuSharedSurfaceEager || rn_vk_shared_surface_is_known(rn_vk_shared(), surfId))) {
        uint32_t boBytes = 0;
        uint64_t gen = 0;
        uint64_t tok = 0;
        const BOOL hit = rn_call_shared_surface(YES, RN_SHARED_SURF_QUERY, self, seed, YES, &boBytes, &gen, &tok, NULL);
        rn_vk_image_shared_query_note_result(img, hit ? 1 : 0, seed);
        if (hit) {
            const BOOL unlocked = IOSurfaceUnlock(surf, kIOSurfaceLockReadOnly, NULL) == kIOReturnSuccess;
            if (!unlocked || !boBytes || !gen || !tok) {
                rn_profile_end("import", "shared_vram_sync_failed", start, 0, -1);
                return NO;
            }
            if (!rn_vk_image_is_initialized(img) || rn_vk_image_has_host_upload(img) ||
                rn_vk_image_shared_vram_gen(img) != gen) {
                rn_vk *vk = rn_vk_shared();
                rn_vk_buffer *vramBuf = rn_vk_image_shared_vram(vk, img, tok, boBytes);
                if (!vramBuf) {
                    rn_profile_end("import", "shared_vram_import_failed", start, 0, -1);
                    return NO;
                }
                const rn_vk_host_copy copy = {img, vramBuf, (size_t)w * texel, 0};
                if (rn_vk_surfaces_copy_from_host(vk, &copy, 1) != 1) {
                    rn_profile_end("import", "shared_vram_copy_failed", start, 0, -1);
                    return NO;
                }
                rn_vk_image_set_shared_vram_gen(img, gen);
            }
            rn_vk_image_clear_gpu_seed(img);
            rn_vk_image_set_host_imported(img, 0);
            rn_vk_image_set_mirror_valid(img, 0);
            surfSeed = seed;
            surfSeedValid = YES;
            rn_vk_image_set_surface_seed(img, seed, 1, untrusted, clean);
            rn_profile_end("import", "shared_vram_sync", start, (size_t)w * h * texel, 0);
            return YES;
        }
    }
    rn_vk_image_set_host_imported(img, 0);
    rn_vk_image_set_shared_vram_gen(img, 0);
    rn_vk_image_clear_gpu_seed(img);
    const BOOL compare = reuse && rn_vk_image_mirror_valid(img);
    const BOOL coldOverwrite = !compare && !parent && levels == 1 && alen == 1 && d == 1;
    if (!rn_vk_image_ensure_staging_ex(rn_vk_shared(), img, coldOverwrite ? 0 : 1)) {
        IOSurfaceUnlock(surf, kIOSurfaceLockReadOnly, NULL);
        rn_profile_end("import", "no_staging", start, 0, -1);
        return NO;
    }
    const uint8_t *src = surfPlanar ? IOSurfaceGetBaseAddressOfPlane(surf, surfPlane) : IOSurfaceGetBaseAddress(surf);
    const size_t pitch = surfPitch;
    uint8_t *dst = coldOverwrite ? rn_vk_image_staging_unzeroed(img) : rn_vk_image_staging(img);
    const size_t row = w * texel;
    const BOOL readable = dst && src && pitch >= row;
    if (coldOverwrite && !readable) rn_vk_image_ensure_staging(rn_vk_shared(), img);
    const char *path = !reuse ? "reuse_disabled" : compare ? "valid_mirror" : "cold_mirror";
    rn_row_damage damage;
    const BOOL track = compare && rn_surface_damage_enabled();
    const BOOL seedStayed = rn_surface_seed_wrapper_unchanged(surfSeedValid, surfSeed, seedValid, lastSeed, seed);
    const BOOL alwaysCheckSmall = (size_t)w * h * texel <= RN_DMA_HASH_ALWAYS_BYTES;
    const BOOL fast = compare && seedStayed && !untrusted && !alwaysCheckSmall && clean >= RN_SEED_WARMUP &&
        !needPixelCheck && rn_surface_seed_fast_path_enabled();
    const BOOL sampled = forceAudit || (fast && (atomic_fetch_add(&g_seed_sample, 1) % RN_SEED_SAMPLE) == 0);
    if (fast && !sampled) {
        const BOOL unlocked = IOSurfaceUnlock(surf, kIOSurfaceLockReadOnly, NULL) == kIOReturnSuccess;
        surfSeed = seed;
        surfSeedValid = unlocked;
        rn_profile_end("import", "seed_unchanged", start, 0, unlocked ? 0 : -1);
        return unlocked;
    }
    const BOOL seedMoved = surfSeedValid && seedValid && seed != lastSeed;
    const BOOL compareRows = compare && (!seedMoved || track || !readable ||
        rn_surface_writeback_compare(dst, row, src, pitch, row, h));
    const size_t copied = readable ? rn_copy_surface_pixels(dst, row, src, pitch, row, h, compareRows, path, NO, track ? &damage : NULL) : 0;
    if (coldOverwrite && readable) rn_vk_image_clear_stage_needs_zero(img);
    if (readable && copied) {
        if (track) rn_vk_surface_host_wrote_rows(img, (uint32_t)damage.first, (uint32_t)damage.end);
        else rn_vk_image_host_wrote(img);
    }
    if (compare && surfSeedValid && seedValid) {
        const int moved = seed != lastSeed || seed != surfSeed;
        const int changed = copied != 0;
        rn_seed_audit_count(moved, changed);
        if (!moved && changed) {
            if (!untrusted) {
                untrusted = 1;
                rn_log("seed audit: the content of surface %u (%lux%lu) moved without the seed: this surface is compared again",
                       (unsigned)surfId, (unsigned long)w, (unsigned long)h);
            }
            clean = 0;
        } else if (!untrusted) {
            clean++;
        }
    } else if (!surfSeedValid && copied != 0) {
        clean = 0;
    }
    surfSeed = seed;
    const BOOL unlocked = IOSurfaceUnlock(surf, kIOSurfaceLockReadOnly, NULL) == kIOReturnSuccess;
    surfSeedValid = readable && unlocked;
    seedUntrusted = untrusted != 0;
    seedClean = clean;
    rn_vk_image_set_surface_seed(img, seed, surfSeedValid, untrusted, clean);
    rn_vk_image_set_mirror_valid(img, surfSeedValid);
    rn_profile_end("import", !readable ? "invalid_layout" : !unlocked ? "unlock_failed" : path, start, 0, surfSeedValid ? 0 : -1);
    return surfSeedValid;
}
- (BOOL)syncFromSurface {
    if (parent) return [parent syncFromSurface];
    if (!surf) return YES;
    uint64_t start = rn_profile_start();
    BOOL forceAudit = NO;
    if (rn_env_flags()->surfaceLockCache && !rn_surface_requires_pixel_check((uint32_t)w, (uint32_t)h)) {
        const uint32_t quickSeed = IOSurfaceGetSeed(surf);
        uint32_t lastSeed = 0;
        int untrusted = 0;
        unsigned clean = 0;
        const int seedValid = rn_vk_image_surface_seed(img, &lastSeed, &untrusted, &clean);
        if (rn_vk_image_gpu_seed_matches(img, quickSeed)) {
            surfSeed = quickSeed;
            surfSeedValid = YES;
            rn_vk_image_set_surface_seed(img, quickSeed, 1, untrusted, clean);
            rn_profile_end("import", "gpu_authoritative", start, 0, 0);
            return YES;
        }
        const BOOL alwaysCheckSmall = (size_t)w * h * texel <= RN_DMA_HASH_ALWAYS_BYTES;
        const BOOL reuse = !rn_env_flags()->disableAssetReuse &&
            !(rn_shared_surface_available() && rn_texture_supports_shared_surface_query(self));
        if (reuse && !alwaysCheckSmall && rn_vk_image_mirror_valid(img) && !untrusted && clean >= RN_SEED_WARMUP &&
            rn_surface_seed_fast_path_enabled() &&
            rn_surface_seed_wrapper_unchanged(surfSeedValid, surfSeed, seedValid, lastSeed, quickSeed)) {
            if ((atomic_fetch_add(&g_seed_sample, 1) % RN_SEED_SAMPLE) != 0) {
                surfSeed = quickSeed;
                surfSeedValid = YES;
                rn_profile_end("import", "seed_unchanged", start, 0, 0);
                return YES;
            }
            forceAudit = YES;
        }
    }
    uint32_t seed = 0;
    if (IOSurfaceLock(surf, kIOSurfaceLockReadOnly, &seed) != kIOReturnSuccess) {
        rn_profile_end("import", "lock_failed", start, 0, -1);
        return NO;
    }
    return [self syncFromLockedSurfaceWithSeed:seed start:start forceAudit:forceAudit];
}
- (BOOL)syncToSurface {
    if (parent) return [parent syncToSurface];
    return [self writeSurfaceRegion:MTLRegionMake2D(0, 0, w, h) partial:NO];
}
- (BOOL)writeSurfaceRegion:(MTLRegion)region partial:(BOOL)partial {
    if (!surf) return NO;
    rn_vk_image_set_host_imported(img, 0);
    rn_vk_image_set_mirror_valid(img, 0);
    rn_vk_image_clear_gpu_seed(img);
    int untrusted = 0;
    unsigned clean = 0;
    (void)rn_vk_image_surface_seed(img, NULL, &untrusted, &clean);
    uint64_t start = rn_profile_start();
    if (!rn_vk_image_sync_to_host(rn_vk_shared(), img)) {
        surfSeedValid = NO;
        rn_vk_image_set_surface_seed(img, 0, 0, untrusted, clean);
        rn_profile_end("export", "host_sync_failed", start, 0, -1);
        return NO;
    }
    const uint32_t importedSeed = surfSeed;
    if (IOSurfaceLock(surf, 0, NULL) != kIOReturnSuccess) {
        rn_profile_end("export", "lock_failed", start, 0, -1);
        return NO;
    }
    uint8_t *dst = surfPlanar ? IOSurfaceGetBaseAddressOfPlane(surf, surfPlane) : IOSurfaceGetBaseAddress(surf);
    const size_t pitch = surfPitch;
    const uint8_t *src = rn_vk_image_staging(img);
    const size_t row = w * texel;
    if (!src || !dst || pitch < row) {
        IOSurfaceUnlock(surf, 0, NULL);
        surfSeedValid = NO;
        rn_vk_image_set_surface_seed(img, 0, 0, untrusted, clean);
        rn_vk_image_set_mirror_valid(img, 0);
        rn_profile_end("export", "invalid_layout", start, 0, -1);
        return NO;
    }
    if (partial) {
        const size_t x = region.origin.x * texel, y = region.origin.y;
        rn_copy_surface_pixels(dst + y * pitch + x, pitch, src + y * row + x, row,
            region.size.width * texel, region.size.height, NO, "iosurface_region", YES, NULL);
    } else {
        rn_row_damage damage;
        const BOOL damageEnabled = rn_surface_damage_enabled() && !rn_env_flags()->disableAssetReuse;
        const BOOL compare = damageEnabled && rn_surface_writeback_compare(dst, pitch, src, row, row, h);
        rn_copy_surface_pixels(dst, pitch, src, row, row, h, compare,
            compare || !damageEnabled ? "iosurface" : "dense_output", YES, compare ? &damage : NULL);
    }
    if (texel == 4 && w && h) rn_trace_surface_export(surf, surfPlane, src, dst, row, pitch, h);
    if (rn_diag && !partial) {   // Sample full GPU writebacks only when diagnostics are enabled.
        static atomic_uint n;
        const unsigned k = atomic_fetch_add(&n, 1);
        if (texel == 4 && w >= 256 && (k < 24 || k % 400 == 0)) {
            unsigned nz = 0; uint32_t v0 = 0;
            for (unsigned i = 0; i < 4096; i++) { size_t yy = ((size_t)i * 2654435761u) % h, xx = ((size_t)i * 40503u) % w; uint32_t px = *(const uint32_t *)(src + (yy * w + xx) * 4); if (px & 0x00ffffff) nz++; if (i == 0) v0 = px; }
            rn_log("syncToSurface #%u: surface %u %lux%lu, %u of 4096 sampled texels not black (first %08x)", k, (unsigned)surfId, (unsigned long)w, (unsigned long)h, nz, v0);
        }
    }
    const BOOL unlocked = IOSurfaceUnlock(surf, 0, &surfSeed) == kIOReturnSuccess;
    // The write bracket itself advances the seed (some runtimes do so on
    // lock). Any additional change leaves the untouched pixels unverified.
    surfSeedValid = unlocked && (!partial || (uint32_t)(surfSeed - importedSeed) == 1);
    if (!surfSeedValid) clean = 0;
    rn_vk_image_set_surface_seed(img, surfSeed, surfSeedValid, untrusted, clean);
    rn_vk_image_set_mirror_valid(img, surfSeedValid);
    rn_vk_invalidate_cached_surface(rn_vk_shared(), surfId, (uint32_t)surfPlane);
    rn_profile_end("export", unlocked ? (partial ? "iosurface_region" : "iosurface") : "unlock_failed", start, 0, unlocked ? 0 : -1);
    return unlocked;
}
- (BOOL)advanceSurfaceSeedOnly {
    if (parent) return [parent advanceSurfaceSeedOnly];
    if (!surf) return NO;
    rn_vk_image_set_host_imported(img, 0);
    rn_vk_image_set_mirror_valid(img, 0);
    int untrusted = 0;
    unsigned clean = 0;
    (void)rn_vk_image_surface_seed(img, NULL, &untrusted, &clean);
    uint64_t start = rn_profile_start();
    if (IOSurfaceLock(surf, 0, NULL) != kIOReturnSuccess) {
        surfSeedValid = NO;
        rn_vk_image_set_surface_seed(img, 0, 0, untrusted, clean);
        rn_vk_image_clear_gpu_seed(img);
        rn_profile_end("export", "seed_lock_failed", start, 0, -1);
        return NO;
    }
    surfSeedValid = IOSurfaceUnlock(surf, 0, &surfSeed) == kIOReturnSuccess;
    rn_vk_image_set_surface_seed(img, surfSeed, surfSeedValid, untrusted, clean);
    if (surfSeedValid) rn_vk_image_set_gpu_seed(img, surfSeed);
    else rn_vk_image_clear_gpu_seed(img);
    rn_vk_invalidate_cached_surface(rn_vk_shared(), surfId, (uint32_t)surfPlane);
    rn_profile_end("export", surfSeedValid ? "scanout_seed" : "seed_unlock_failed", start, 0, surfSeedValid ? 0 : -1);
    return surfSeedValid;
}
- (void)syncFromBuffer {
    if (parent) { [parent syncFromBuffer]; return; }
    if (isTexBuffer || (!srcBuf && !srcRaw)) return;
    const uint8_t *src = srcBuf ? [(id<MTLBuffer>)srcBuf contents] : srcRaw;
    if (!src) return;
    if (srcBuf) src += srcOff;
    const size_t need = (h ? (h - 1) * srcBpr : 0) + w * texel;
    if ((!srcBuf || srcBuf->userPtr) && !rn_range_live(src, need, false)) {
        // The memory of the caller is not there any more: the image keeps what it had. A texture over the caller's own memory is of no use any more.
        if (srcRaw) {
            atomic_fetch_add(&g_clientgone, 1);
            rn_log("texture over the caller's memory at %p (%lux%lu): the memory is not there any more, the copy is skipped", srcBase, (unsigned long)w, (unsigned long)h);
            srcRaw = NULL;
            srcDealloc = nil;       // the deallocator does not run on memory that may have been freed already
        }
        return;
    }
    if (!rn_vk_image_ensure_staging(rn_vk_shared(), img)) return;
    uint8_t *dst = rn_vk_image_staging(img);
    if (!dst) return;
    // Client memory may be a window backing store that changes in place, so its rows are copied into the
    // host copy before every command buffer that uses the texture. When the GPU never writes the image the
    // host copy can stand in for it: rows that still match are neither copied nor uploaded again.
    const BOOL reuse = srcBuf
        ? srcSynced && (usage_ & MTLTextureUsageShaderRead) && !(usage_ & (MTLTextureUsageRenderTarget | MTLTextureUsageShaderWrite)) &&
            rn_vk_image_host_copy_current(img) && !rn_env_flags()->disableAssetReuse
        : srcSynced && levels == 1 && !(usage_ & (MTLTextureUsageRenderTarget | MTLTextureUsageShaderWrite)) &&
            rn_vk_image_host_copy_current(img) && !rn_env_flags()->disableAssetReuse;
    // A big client-memory texture is usually a window backing store that does not change: every step-th row is
    // compared first and the full pass runs only when the sample finds a difference. srcPhase rotates the residue
    // class, so every row is sampled once in RN_CLIENT_SAMPLE_STEP command buffers.
    if (srcRaw && w * texel * h >= (4u << 20) && reuse && rn_env_flags()->clientTextureSample) {
        const uint64_t sampleStart = rn_profile_start();
        const unsigned phase = srcPhase++;
        const size_t rowBytes = w * texel;
        int same;
        if (!rn_env_flags()->serialSurfaceCopy && h >= 16) {
            const unsigned p = phase % RN_CLIENT_SAMPLE_STEP;
            __block atomic_int diff = 0;
            dispatch_apply(4, dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^(size_t i) {
                const size_t first = h * i / 4;
                const size_t end = h * (i + 1) / 4;
                const size_t rem = first % RN_CLIENT_SAMPLE_STEP;
                size_t y = first + (p >= rem ? p - rem : RN_CLIENT_SAMPLE_STEP - (rem - p));
                for (; y < end; y += RN_CLIENT_SAMPLE_STEP) {
                    if (atomic_load_explicit(&diff, memory_order_relaxed)) return;
                    if (rn_surface_bytes_differ(dst + y * rowBytes, src + y * srcBpr, rowBytes)) {
                        atomic_store_explicit(&diff, 1, memory_order_relaxed);
                        return;
                    }
                }
            });
            same = !atomic_load_explicit(&diff, memory_order_relaxed);
        } else {
            same = rn_rows_sample_equal(dst, rowBytes, src, srcBpr, rowBytes, h, RN_CLIENT_SAMPLE_STEP, phase);
        }
        atomic_fetch_add(&g_client_sampled, 1);
        if (sampleStart) {
            const unsigned p = phase % RN_CLIENT_SAMPLE_STEP;
            const size_t cmpRows = p < h ? (h - 1 - p) / RN_CLIENT_SAMPLE_STEP + 1 : 0;
            rn_profile_emit("compare", "client_sample", rn_profile_now() - sampleStart, cmpRows * rowBytes, 0, -1);
        }
        if (same) return;
        atomic_fetch_add(&g_client_sample_changed, 1);
    }
    const size_t copied = srcRaw && w * texel * h >= (4u << 20)
        ? rn_copy_surface_pixels(dst, w * texel, src, srcBpr, w * texel, h, reuse, "client_texture", NO, NULL)
        : rn_copy_texture_rows(dst, w * texel, src, srcBpr, w * texel, h, reuse, NULL, NULL);
    if (copied) {
        rn_vk_image_host_wrote(img);
        srcSynced = YES;
    }
#if 0 /* upstream host-lock variant, kept for the zero-copy host-image port */
    rn_vk_host_lock();
    const uint8_t *src = srcBuf ? (const uint8_t *)[(id<MTLBuffer>)srcBuf contents] + srcOff : srcRaw;
    uint8_t *dst = rn_vk_image_staging(img);
    // Only what differs is written, and an image that did not change is not uploaded to the card again. The caller's memory is read through the kernel copy (it can vanish under us), a row at a time.
    BOOL changed = NO;
    // One kernel call for the whole image when it fits the scratch (the row loop below cost one mach message per row: Launchpad's folder animation spent most of a frame in vm_read_overwrite, 2026-11-21).
    // The scratch is shared and only used under the host lock taken above.
    static uint8_t *scratch; static size_t scratchCap;
    const size_t span = srcBpr * (h - 1) + w * texel;
    if (h > 1 && span <= (8u << 20)) {
        if (span > scratchCap) { free(scratch); scratchCap = span; scratch = malloc(scratchCap); }
        if (scratch && rn_copy_from_caller(scratch, src, span)) {
            for (NSUInteger y = 0; y < h; y++) {
                const uint8_t *s = scratch + y * srcBpr;
                uint8_t *d = dst + y * w * texel;
                if (memcmp(d, s, w * texel)) { memcpy(d, s, w * texel); changed = YES; }
            }
            if (changed) rn_vk_image_host_wrote(img);
            rn_vk_host_unlock();
            return;
        }
        // not readable as a whole (the last row may end the mapping, or it vanished): the row loop below skips what cannot be read
    }
    uint8_t rowbuf[16384];
    const BOOL small = w * texel <= sizeof(rowbuf);
    for (NSUInteger y = 0; y < h; y++) {
        uint8_t *d = dst + y * w * texel;
        BOOL ok;
        if (small && !changed) {
            ok = rn_copy_from_caller(rowbuf, src + y * srcBpr, w * texel);
            if (ok && memcmp(d, rowbuf, w * texel)) { memcpy(d, rowbuf, w * texel); changed = YES; }
        } else {
            ok = rn_copy_from_caller(d, src + y * srcBpr, w * texel);
            if (ok) changed = YES;
        }
        if (!ok) { static unsigned said; if (said++ < 20) rn_log("texture over caller memory %p: row %lu cannot be read, skipped", (const void *)src, (unsigned long)y); break; }
    }
    if (changed) rn_vk_image_host_wrote(img);
    rn_vk_host_unlock();
}
#endif
}

- (id<MTLDevice>)device { return dev; }
- (NSString *)label { return label_; }
- (void)setLabel:(NSString *)l { label_ = [l copy]; }
- (MTLResourceOptions)resourceOptions { return heapOwner.resourceOptions; }
- (MTLStorageMode)storageMode { return heapOwner ? heapOwner.storageMode : storageMode_; }
- (MTLCPUCacheMode)cpuCacheMode { return heapOwner ? heapOwner.cpuCacheMode : MTLCPUCacheModeDefaultCache; }
- (MTLHazardTrackingMode)hazardTrackingMode { return heapOwner ? heapOwner.hazardTrackingMode : MTLHazardTrackingModeUntracked; }
- (NSUInteger)allocatedSize { const NSUInteger bd = blockDim ? blockDim : 1; return ((w + bd - 1) / bd) * ((h + bd - 1) / bd) * d * texel; }
- (id<MTLHeap>)heap { return heapOwner; }
- (NSUInteger)heapOffset { return heapOwner ? rn_vk_image_heap_offset(img) : 0; }
- (BOOL)isAliasable { return parent ? [parent isAliasable] : aliasable; }
- (void)makeAliasable {
    if (!heapOwner) return;
    rn_heap_mark_aliased(heapOwner);
    if (rn_vk_image_make_aliasable(img)) aliasable = YES;
}
- (MTLPurgeableState)setPurgeableState:(MTLPurgeableState)state {
    @synchronized (self) {
        if (!purgeableState_) purgeableState_ = MTLPurgeableStateNonVolatile;
        const MTLPurgeableState prev = purgeableState_;
        if (state == MTLPurgeableStateKeepCurrent) return prev;
        if (prev == MTLPurgeableStateEmpty) return MTLPurgeableStateEmpty;
        if (state == MTLPurgeableStateEmpty) {
            purgeableState_ = MTLPurgeableStateEmpty;
            if (img && !heapOwner && !parent && !surf) {
                rn_vk_image_destroy(rn_vk_shared(), img);
                img = NULL;
                if (counted_) {
                    const unsigned bd = blockDim ? blockDim : 1;
                    const unsigned long byteEst = ((unsigned long)(w + bd - 1) / bd) * ((unsigned long)(h + bd - 1) / bd) * self->d * texel;
                    counted_ = NO;
                    atomic_fetch_sub(&g_tex_live, 1);
                    atomic_fetch_sub(&g_tex_bytes, byteEst);
                }
            }
            return prev;
        }
        if (state == MTLPurgeableStateVolatile || state == MTLPurgeableStateNonVolatile)
            purgeableState_ = state;
        return prev;
    }
}
- (id<MTLResource>)rootResource { return nil; }
- (id<MTLTexture>)parentTexture { return (id)parent; }
- (NSUInteger)parentRelativeLevel { return relativeLevel; }
- (NSUInteger)parentRelativeSlice { return relativeSlice; }
- (id<MTLBuffer>)buffer { return (id)srcBuf; }
- (NSUInteger)bufferOffset { return srcOff; }
- (NSUInteger)bufferBytesPerRow { return srcBpr; }
- (IOSurfaceRef)iosurface { return surf; }
- (NSUInteger)iosurfacePlane { return surfPlane; }
// Texture views share the backing allocation. Levels and slices are relative
// to the source view, including for a view of a view.
- (RedNaviMTLTexture *)viewWithPixelFormat:(MTLPixelFormat)newPf swizzle:(const MTLTextureSwizzleChannels *)sw {
    const NSUInteger slices = rn_texture_cube_type(ttype) ? 6 * alen : rn_texture_array_type(ttype) ? alen : 1;
    return [self viewWithPixelFormat:newPf type:ttype levels:NSMakeRange(0, levels) slices:NSMakeRange(0, slices) swizzle:sw];
}
- (RedNaviMTLTexture *)viewWithPixelFormat:(MTLPixelFormat)newPf type:(MTLTextureType)type levels:(NSRange)mips slices:(NSRange)slices swizzle:(const MTLTextureSwizzleChannels *)sw {
    if (isTexBuffer || type == MTLTextureTypeTextureBuffer) return nil;
    const BOOL is3DSliceView = (ttype == MTLTextureType3D) && (type == MTLTextureType2D || type == MTLTextureType2DArray);
    if ((type != ttype && type != MTLTextureType1D && type != MTLTextureType2D && type != MTLTextureType2DMultisample && !rn_texture_array_type(type) && !rn_texture_cube_type(type)) ||
        rn_texture_1d_type(type) != rn_texture_1d_type(ttype) ||
        (!is3DSliceView && ((type == MTLTextureType3D) != (ttype == MTLTextureType3D))) ||
        ((type == MTLTextureType2DMultisample || type == MTLTextureType2DMultisampleArray) != (samples > 1)) ||
        mips.location >= levels || mips.length > levels - mips.location || !mips.length || !slices.length) return nil;
    const NSUInteger mipDepth = is3DSliceView ? MAX(1, d >> mips.location) : 1;
    const NSUInteger slicesAvailable = is3DSliceView ? mipDepth : (rn_texture_cube_type(ttype) ? 6 * alen : rn_texture_array_type(ttype) ? alen : 1);
    if (slices.location >= slicesAvailable || slices.length > slicesAvailable - slices.location) return nil;
    if (rn_texture_cube_type(type) && (w != h || samples > 1 || (type == MTLTextureTypeCube && slices.length != 6) || (type == MTLTextureTypeCubeArray && (slices.length % 6) != 0))) return nil;
    const int f = rn_vk_format_of(newPf);
    rn_vk *vk = f ? rn_vk_shared() : NULL;
    if (!vk) { rn_log("texture view: pixel format %lu is not supported", (unsigned long)newPf); return nil; }
    const MTLTextureSwizzleChannels childSwz = sw ? *sw : (MTLTextureSwizzleChannels){MTLTextureSwizzleRed, MTLTextureSwizzleGreen, MTLTextureSwizzleBlue, MTLTextureSwizzleAlpha};
    const MTLTextureSwizzleChannels effectiveSwz = rn_compose_swizzle(swz, childSwz);
    unsigned comp[4], *cp = rn_vk_swizzle_of(effectiveSwz, comp);
    rn_vk_image *v = is3DSliceView
        ? rn_vk_image_view_3d_slice(vk, img, f, cp, (uint32_t)mips.location, (uint32_t)slices.location, (uint32_t)slices.length)
        : rn_vk_image_view_range(vk, img, f, cp, (uint32_t)mips.location, (uint32_t)mips.length,
            (uint32_t)slices.location, (uint32_t)slices.length, rn_image_type(type));
    if (!v) { rn_log("texture view: pixel format %lu does not fit the texture (texel size) or cannot be sampled", (unsigned long)newPf); return nil; }
    RedNaviMTLTexture *t = [[RedNaviMTLTexture alloc] init];
    t->img = v; t->dev = dev; t->pf = newPf;
    t->w = MAX(1, w >> mips.location); t->h = MAX(1, h >> mips.location); t->d = is3DSliceView ? 1 : MAX(1, d >> mips.location);
    t->ttype = type; t->alen = rn_texture_cube_type(type) ? slices.length / 6 : slices.length; t->levels = is3DSliceView ? 1 : mips.length;
    t->samples = samples; t->texel = texel; t->blockDim = blockDim ? blockDim : 1; t->usage_ = usage_; t->storageMode_ = storageMode_;
    t->parent = self;
    t->relativeLevel = mips.location;
    t->relativeSlice = slices.location;
    t->heapOwner = heapOwner;
    t->surf = surf ? (IOSurfaceRef)CFRetain(surf) : NULL;
    t->surfPlane = surfPlane;
    t->swz = effectiveSwz;
    t->zeroCopy = zeroCopy;
    t->displayScan = displayScan;
    t->isDrawable_ = isDrawable_;
    return t;
}
- (id<MTLTexture>)newTextureViewWithPixelFormat:(MTLPixelFormat)newPf { return (id)[self viewWithPixelFormat:newPf swizzle:NULL]; }
// A view must cover the whole texture: all its slices, one level, the same type (a 2D array of one slice may also be viewed as 2D).
static BOOL rn_whole_view(RedNaviMTLTexture *t, MTLTextureType type, NSRange levels, NSRange slices) {
    const MTLTextureType own = t.textureType;
    const NSUInteger n = own == MTLTextureType2DArray ? t.arrayLength : own == MTLTextureTypeCube ? 6 : 1;
    if ((type == own || (type == MTLTextureType2D && own == MTLTextureType2DArray && n == 1)) && levels.location == 0 && levels.length == 1 && slices.location == 0 && slices.length == n) return YES;
    rn_log("texture view: only the whole of a texture of one level can be viewed (type %ld of %ld, slices %lu+%lu)", (long)type, (long)own, (unsigned long)slices.location, (unsigned long)slices.length);
    return NO;
}
- (id<MTLTexture>)newTextureViewWithPixelFormat:(MTLPixelFormat)newPf textureType:(MTLTextureType)type levels:(NSRange)levels slices:(NSRange)slices {
    return (id)[self viewWithPixelFormat:newPf type:type levels:levels slices:slices swizzle:NULL];
}
- (id<MTLTexture>)newTextureViewWithPixelFormat:(MTLPixelFormat)newPf textureType:(MTLTextureType)type levels:(NSRange)levels slices:(NSRange)slices swizzle:(MTLTextureSwizzleChannels)swizzle {
    return (id)[self viewWithPixelFormat:newPf type:type levels:levels slices:slices swizzle:&swizzle];
}
#if __has_include(<Metal/MTL4CommandQueue.h>)
- (nullable id<MTLTexture>)newTextureViewWithDescriptor:(MTLTextureViewDescriptor *)descriptor API_AVAILABLE(macos(26.0)) {
    if (!descriptor) return nil;
    const MTLTextureSwizzleChannels swizzle = descriptor.swizzle;
    return (id)[self viewWithPixelFormat:descriptor.pixelFormat type:descriptor.textureType
                                  levels:descriptor.levelRange slices:descriptor.sliceRange swizzle:&swizzle];
}
- (MTLTextureSparseTier)sparseTextureTier API_AVAILABLE(macos(26.0)) { return isSparse_ ? MTLTextureSparseTier1 : MTLTextureSparseTierNone; }
#endif
- (MTLTextureSwizzleChannels)swizzle { return swz; }
- (MTLTextureCompressionType)compressionType { return MTLTextureCompressionTypeLossless; }
- (MTLResourceID)gpuResourceID {
    RedNaviMTLTexture *syncRoot = self;
    while (syncRoot->parent) syncRoot = syncRoot->parent;
    if (!syncRoot->isTexBuffer && (syncRoot->srcBuf || syncRoot->srcRaw) && !syncRoot->srcSynced) [syncRoot syncFromBuffer];
    rn_vk *vk = rn_vk_shared();
    if (vk && img && rn_vk_supports_descriptor_indexing(vk)) {
        const uint32_t swzPacked =
            (swz.red == MTLTextureSwizzleRed && swz.green == MTLTextureSwizzleGreen &&
             swz.blue == MTLTextureSwizzleBlue && swz.alpha == MTLTextureSwizzleAlpha) ? 0u :
            (((uint32_t)swz.red & 0xffu) | (((uint32_t)swz.green & 0xffu) << 8) |
             (((uint32_t)swz.blue & 0xffu) << 16) | (((uint32_t)swz.alpha & 0xffu) << 24));
        const uint32_t flags = rn_air_texture_handle_flags(NULL, (uint32_t)pf, (uint32_t)ttype, swzPacked);
        const uint64_t rid = rn_vk_heap_register_image(vk, img, flags);
        if (rid) {
#if __has_include(<Metal/MTL4CommandQueue.h>)
            if (rn_mtl4_requested() && rn_vk_is_navi33(vk))
                rn_mtl4_publish_resource_id(dev, self, &publishedResourceID, rid);
#endif
            return (MTLResourceID){rid};
        }
    }
#if __has_include(<Metal/MTL4CommandQueue.h>)
    if (rn_mtl4_requested() && rn_vk_is_navi33(vk))
        return rn_mtl4_publish_resource(dev, self, &publishedResourceID);
#endif
    return (MTLResourceID){0};
}
- (kern_return_t)setOwnerWithIdentity:(task_id_token_t)token { return 0; }
- (id<MTLTexture>)newRemoteTextureViewForDevice:(id<MTLDevice>)device { rn_log("newRemoteTextureViewForDevice: not supported"); return nil; }
- (MTLSharedTextureHandle *)newSharedTextureHandle { return rn_mtl3_shared_texture_handle(self); }
- (id<MTLTexture>)remoteStorageTexture { return nil; }
- (MTLTextureType)textureType { return ttype; }
- (MTLPixelFormat)pixelFormat { return pf; }
- (NSUInteger)width { return w; }
- (NSUInteger)height { return h; }
- (NSUInteger)depth { return d; }
- (NSUInteger)mipmapLevelCount { return levels; }
- (NSUInteger)sampleCount { return samples; }
- (NSUInteger)arrayLength { return alen ? alen : 1; }
- (MTLTextureUsage)usage { return usage_; }
- (BOOL)isShareable { return shareable_; }
- (BOOL)isDrawable { return isDrawable_; }
- (BOOL)isFramebufferOnly { return NO; }
- (BOOL)allowGPUOptimizedContents { return NO; }
- (BOOL)isSparse { return isSparse_; }
- (NSUInteger)firstMipmapInTail { return firstMipInTail_; }
- (NSUInteger)tailSizeInBytes { return tailSizeBytes_; }
- (uint64_t)globalTraceObjectID { return (uint64_t)(uintptr_t)self; }
- (void)didModifyData {
    if (parent) { [parent didModifyData]; return; }
    surfSeedValid = NO;
    seedClean = 0;
    if (!img) return;
    rn_vk_image_clear_gpu_seed(img);
    if (surf) {
        rn_vk *vk = rn_vk_shared();
        rn_vk_image_set_surface_seed(img, 0, 0, seedUntrusted ? 1 : 0, 0);
        if (vk) {
            rn_vk_image_invalidate_host_bindings(vk, img);
            rn_vk_invalidate_cached_surface(vk, surfId, (uint32_t)surfPlane);
        }
    } else if (!srcBuf && !srcBase) {
        rn_vk_image_host_wrote(img);
        rn_vk_heap_image_mark_dirty(rn_vk_shared(), img);
    }
}
- (void *)subresource:(NSUInteger)level slice:(NSUInteger)slice extent:(MTLSize *)extent {
    if ([self isAliasable] || level >= levels || slice >= (rn_texture_cube_type(ttype) ? 6 * alen : alen)) return NULL;
    if (!rn_vk_image_sync_to_host(rn_vk_shared(), img)) return NULL;
    uint32_t dims[3];
    void *storage = rn_vk_image_subresource(img, (uint32_t)level, (uint32_t)slice, dims);
    if (!storage) return NULL;
    *extent = MTLSizeMake(dims[0], dims[1], dims[2]);
    return storage;
}
- (void)replaceRegion:(MTLRegion)region mipmapLevel:(NSUInteger)level slice:(NSUInteger)slice withBytes:(const void *)bytes bytesPerRow:(NSUInteger)bpr bytesPerImage:(NSUInteger)bpi {
    rn_wait_for_texture_idle(self);
    if (!surf && !srcBuf && !srcRaw && !isTexBuffer && img && rn_vk_image_is_host_transfer(img)) {
        rn_vk *vk = rn_vk_shared();
        if (rn_vk_image_host_copy_to_image(vk, img, (uint32_t)level, (uint32_t)slice,
                (uint32_t)region.origin.x, (uint32_t)region.origin.y, (uint32_t)region.origin.z,
                (uint32_t)region.size.width, (uint32_t)region.size.height, (uint32_t)region.size.depth,
                bytes, bpr, bpi)) {
            rn_vk_heap_image_mark_dirty(vk, img);
            return;
        }
    }
    if (![self syncFromSurface]) return;
    // A buffer-backed linear texture defers its initial copy from srcBuf until first use:
    // if replaceRegion only overwrites part of it, pull the surrounding texels from srcBuf first.
    if (!isTexBuffer && (srcBuf || srcRaw) && !srcSynced &&
        (region.origin.x || region.origin.y || region.origin.z ||
         region.size.width < w || region.size.height < h || region.size.depth < d)) {
        [self syncFromBuffer];
    }
    MTLSize extent;
    uint8_t *dst = [self subresource:level slice:slice extent:&extent];
    if (!dst || !rn_texture_region_fits(region.origin, region.size, extent)) return;
    const NSUInteger bd = blockDim ? blockDim : 1;
    if ((region.origin.x % bd) || (region.origin.y % bd)) return;
    const NSUInteger bw = (region.size.width + bd - 1) / bd, bh = (region.size.height + bd - 1) / bd;
    const NSUInteger ew = (extent.width + bd - 1) / bd, eh = (extent.height + bd - 1) / bd;
    const NSUInteger ox = region.origin.x / bd, oy = region.origin.y / bd;
    if (!bpr) bpr = bw * texel;
    if (!bpi) bpi = bpr * bh;
    for (NSUInteger z = 0; z < region.size.depth; z++)
        for (NSUInteger y = 0; y < bh; y++)
            memcpy(dst + (((region.origin.z + z) * eh + oy + y) * ew + ox) * texel,
                (const uint8_t *)bytes + z * bpi + y * bpr, bw * texel);
    if (!isTexBuffer && srcBuf && !parent && !level && !slice && blockDim == 1 && region.size.depth == 1) {
        uint8_t *bufBase = (uint8_t *)[(id<MTLBuffer>)srcBuf contents];
        if (bufBase) {
            uint8_t *bufDst = bufBase + srcOff;
            const size_t span = (bh ? (oy + bh - 1) * srcBpr : 0) + (ox + bw) * texel;
            if (!srcBuf->userPtr || rn_range_live(bufDst, span, true)) {
                for (NSUInteger y = 0; y < bh; y++)
                    memcpy(bufDst + (oy + y) * srcBpr + ox * texel,
                        (const uint8_t *)bytes + y * bpr, bw * texel);
                if (srcBuf->cpuShadow && bh && bw) {
                    const NSUInteger lo = srcOff + oy * srcBpr + ox * texel;
                    const NSUInteger hi = srcOff + (oy + bh - 1) * srcBpr + (ox + bw) * texel;
                    [(id<MTLBuffer>)srcBuf didModifyRange:NSMakeRange(lo, hi - lo)];
                }
            }
        }
        srcSynced = YES;
    }
    // A GPU-only publication can leave the CPU plane stale outside this
    // rectangle. Only patch a root whose packed mirror came from that plane.
    const BOOL partial = surf && !parent && !level && !slice && blockDim == 1 && surfSeedValid &&
        region.size.width && region.size.height && region.size.depth == 1 &&
        (region.size.width < w || region.size.height < h) && rn_vk_image_mirror_valid(img) &&
        !rn_vk_image_gpu_seed_matches(img, surfSeed);
    if (partial && rn_surface_damage_enabled()) rn_vk_surface_host_wrote_rows(img, (uint32_t)region.origin.y, (uint32_t)(region.origin.y + region.size.height));
    else rn_vk_image_host_wrote(img);
    rn_vk_heap_image_mark_dirty(rn_vk_shared(), img);
    if (partial) [self writeSurfaceRegion:region partial:YES];
    else if (surf) [self syncToSurface];
}
- (void)replaceRegion:(MTLRegion)region mipmapLevel:(NSUInteger)level withBytes:(const void *)bytes bytesPerRow:(NSUInteger)bpr {
    [self replaceRegion:region mipmapLevel:level slice:0 withBytes:bytes bytesPerRow:bpr bytesPerImage:0];
}
- (void)getBytes:(void *)out bytesPerRow:(NSUInteger)bpr bytesPerImage:(NSUInteger)bpi fromRegion:(MTLRegion)region mipmapLevel:(NSUInteger)level slice:(NSUInteger)slice {
    rn_wait_for_texture_idle(self);
    if (!surf && !srcBuf && !srcRaw && !isTexBuffer && img && rn_vk_image_is_host_transfer(img)) {
        rn_vk *vk = rn_vk_shared();
        if (rn_vk_image_host_copy_from_image(vk, img, (uint32_t)level, (uint32_t)slice,
                (uint32_t)region.origin.x, (uint32_t)region.origin.y, (uint32_t)region.origin.z,
                (uint32_t)region.size.width, (uint32_t)region.size.height, (uint32_t)region.size.depth,
                out, bpr, bpi)) {
            return;
        }
    }
    if (![self syncFromSurface]) return;
    [self syncFromBuffer];
    MTLSize extent;
    const uint8_t *src = [self subresource:level slice:slice extent:&extent];
    if (!src || !rn_texture_region_fits(region.origin, region.size, extent)) return;
    const NSUInteger bd = blockDim ? blockDim : 1;
    if ((region.origin.x % bd) || (region.origin.y % bd)) return;
    const NSUInteger bw = (region.size.width + bd - 1) / bd, bh = (region.size.height + bd - 1) / bd;
    const NSUInteger ew = (extent.width + bd - 1) / bd, eh = (extent.height + bd - 1) / bd;
    const NSUInteger ox = region.origin.x / bd, oy = region.origin.y / bd;
    if (!bpr) bpr = bw * texel;
    if (!bpi) bpi = bpr * bh;
    for (NSUInteger z = 0; z < region.size.depth; z++)
        for (NSUInteger y = 0; y < bh; y++)
            memcpy((uint8_t *)out + z * bpi + y * bpr,
                src + (((region.origin.z + z) * eh + oy + y) * ew + ox) * texel, bw * texel);
}
- (void)getBytes:(void *)out bytesPerRow:(NSUInteger)bpr fromRegion:(MTLRegion)region mipmapLevel:(NSUInteger)level {
    [self getBytes:out bytesPerRow:bpr bytesPerImage:0 fromRegion:region mipmapLevel:level slice:0];
}
@end

@interface RedNaviMTLHeap : NSObject <MTLHeap> {
@public
    atomic_bool mayAlias;
}
@property (atomic, copy) NSString *label;
- (instancetype)initWithDevice:(id<MTLDevice>)device descriptor:(MTLHeapDescriptor *)desc;
@end

static void rn_heap_mark_aliased(id<MTLHeap> heap) {
    atomic_store(&((RedNaviMTLHeap *)heap)->mayAlias, true);
}

static BOOL rn_heap_is_aliased(id<MTLHeap> heap) {
    return atomic_load(&((RedNaviMTLHeap *)heap)->mayAlias);
}

@implementation RedNaviMTLHeap {
    id<MTLDevice> owningDevice;
    MTLHeapDescriptor *configuration;
    rn_vk_heap *backingMemory;
    MTLPurgeableState purgeableState_;
    BOOL countedHeap_;
    NSUInteger countedHeapSize_;
}
- (instancetype)initWithDevice:(id<MTLDevice>)device descriptor:(MTLHeapDescriptor *)desc {
    if (!(self = [super init])) return nil;
    if (!desc.size || (desc.cpuCacheMode != MTLCPUCacheModeDefaultCache && desc.cpuCacheMode != MTLCPUCacheModeWriteCombined) ||
        (desc.storageMode != MTLStorageModeShared && desc.storageMode != MTLStorageModePrivate)) return nil;
    if (desc.type == MTLHeapTypeSparse && desc.storageMode != MTLStorageModePrivate) return nil;
    SEL protection = @selector(protectionOptions);
    if ([desc respondsToSelector:protection] && ((NSUInteger (*)(id, SEL))objc_msgSend)(desc, protection)) return nil;
    rn_vk *vk = rn_vk_shared();
    if (desc.type == MTLHeapTypeSparse) {
        uint32_t pageSz = 65536u;
        if (@available(macOS 13.0, *)) {
            if ([desc respondsToSelector:@selector(sparsePageSize)]) {
                NSInteger sp = desc.sparsePageSize;
                // RADV / GFX11 sparse tiles require 64 KiB physical alignment; promote 16 KiB requests.
                if (sp == 103) pageSz = 262144u;
            }
        }
        if (vk) {
            if (!rn_vk_supports_sparse_residency(vk)) return nil;
            backingMemory = rn_vk_sparse_heap_create(vk, desc.size, pageSz);
            if (!backingMemory) return nil;
        }
    } else {
        backingMemory = rn_vk_heap_create_ex(vk, desc.size, desc.storageMode == MTLStorageModePrivate, rn_vk_supports_buffer_address(vk));
        if (!backingMemory) return nil;
    }
    owningDevice = device;
    configuration = [desc copy];
    if (configuration.hazardTrackingMode == MTLHazardTrackingModeDefault) configuration.hazardTrackingMode = MTLHazardTrackingModeUntracked;
    purgeableState_ = MTLPurgeableStateNonVolatile;
    countedHeapSize_ = backingMemory ? rn_vk_heap_size(backingMemory) : configuration.size;
    if (countedHeapSize_) { countedHeap_ = YES; atomic_fetch_add(&g_heap_bytes, (unsigned long)countedHeapSize_); }
    return self;
}
- (void)dealloc {
    if (countedHeap_) { countedHeap_ = NO; atomic_fetch_sub(&g_heap_bytes, (unsigned long)countedHeapSize_); }
    if (backingMemory) rn_vk_heap_destroy(rn_vk_shared(), backingMemory);
}
- (id<MTLDevice>)device { return owningDevice; }
- (MTLHeapType)type { return configuration.type; }
- (MTLStorageMode)storageMode { return configuration.storageMode; }
- (MTLCPUCacheMode)cpuCacheMode { return configuration.cpuCacheMode; }
- (MTLHazardTrackingMode)hazardTrackingMode { return configuration.hazardTrackingMode; }
- (MTLResourceOptions)resourceOptions { return configuration.resourceOptions; }
// WindowServer queries this Metal heap SPI before sharing resources.
- (NSUInteger)protectionOptions { return 0; }
- (NSUInteger)size { return backingMemory ? rn_vk_heap_size(backingMemory) : configuration.size; }
- (NSUInteger)allocatedSize { return self.size; }
- (NSUInteger)currentAllocatedSize { return self.size; }
- (NSUInteger)usedSize { return backingMemory ? rn_vk_heap_used(backingMemory) : 0; }
- (NSUInteger)maxAvailableSizeWithAlignment:(NSUInteger)alignment { return backingMemory ? rn_vk_heap_available(backingMemory, alignment) : configuration.size; }
- (MTLPurgeableState)setPurgeableState:(MTLPurgeableState)state {
    @synchronized (self) {
        if (!purgeableState_) purgeableState_ = MTLPurgeableStateNonVolatile;
        const MTLPurgeableState prev = purgeableState_;
        if (state == MTLPurgeableStateKeepCurrent) return prev;
        if (prev == MTLPurgeableStateEmpty) return MTLPurgeableStateEmpty;
        if (state == MTLPurgeableStateEmpty) {
            purgeableState_ = MTLPurgeableStateEmpty;
            if (backingMemory) {
                rn_vk_heap_destroy(rn_vk_shared(), backingMemory);
                backingMemory = NULL;
            }
            if (countedHeap_) { countedHeap_ = NO; atomic_fetch_sub(&g_heap_bytes, (unsigned long)countedHeapSize_); }
            return prev;
        }
        if (state == MTLPurgeableStateVolatile || state == MTLPurgeableStateNonVolatile)
            purgeableState_ = state;
        return prev;
    }
}
- (uint64_t)globalTraceObjectID { return (uint64_t)(uintptr_t)self; }
- (id<MTLBuffer>)bufferWithLength:(NSUInteger)length options:(MTLResourceOptions)options placement:(uint64_t)offset {
    if ((options & (MTLResourceStorageModeMask | MTLResourceCPUCacheModeMask)) !=
        (self.resourceOptions & (MTLResourceStorageModeMask | MTLResourceCPUCacheModeMask))) return nil;
    return (id)[[RedNaviMTLBuffer alloc] initWithDevice:owningDevice length:length options:options heap:self backing:backingMemory offset:offset];
}
- (id<MTLTexture>)textureWithDescriptor:(MTLTextureDescriptor *)desc placement:(uint64_t)offset {
    if (desc.storageMode != self.storageMode || desc.cpuCacheMode != self.cpuCacheMode) return nil;
    return (id)[[RedNaviMTLTexture alloc] initWithDevice:owningDevice descriptor:desc heap:self backing:backingMemory offset:offset];
}
- (id<MTLBuffer>)newBufferWithLength:(NSUInteger)length options:(MTLResourceOptions)options {
    return self.type == MTLHeapTypeAutomatic ? [self bufferWithLength:length options:options placement:UINT64_MAX] : nil;
}
- (id<MTLBuffer>)newBufferWithLength:(NSUInteger)length options:(MTLResourceOptions)options offset:(NSUInteger)offset {
    return self.type == MTLHeapTypePlacement && offset != UINT64_MAX ? [self bufferWithLength:length options:options placement:offset] : nil;
}
- (id<MTLTexture>)newTextureWithDescriptor:(MTLTextureDescriptor *)desc {
    if (self.type == MTLHeapTypeSparse) {
        if (!desc || desc.storageMode != MTLStorageModePrivate) return nil;
        return (id)[[RedNaviMTLTexture alloc] initSparseWithDevice:owningDevice descriptor:desc heap:self backing:backingMemory];
    }
    return self.type == MTLHeapTypeAutomatic ? [self textureWithDescriptor:desc placement:UINT64_MAX] : nil;
}
- (id<MTLTexture>)newTextureWithDescriptor:(MTLTextureDescriptor *)desc offset:(NSUInteger)offset {
    return self.type == MTLHeapTypePlacement && offset != UINT64_MAX ? [self textureWithDescriptor:desc placement:offset] : nil;
}
@end

#include "rn_mtl3_residency.inc"

typedef struct { float lo, hi; uint32_t compare; rn_vk_sampler *s; } RNSamplerLodVariant;

// How a shader uses a sampler binding (the upper bits of the binding's kind, rn_mark_sampler_use): Metal keeps depth comparison out of the sampler descriptor's meaning (the compare
// function only takes part in sample_compare and gather_compare), Vulkan wants compareEnable on exactly the samplers of Dref instructions.
enum { RN_SAMPLER_USE_UNKNOWN = 0, RN_SAMPLER_USE_PLAIN = 1, RN_SAMPLER_USE_COMPARE = 2 };

@interface RedNaviMTLSamplerState : NSObject {
@public
#if __has_include(<Metal/MTL4CommandQueue.h>)
    uint64_t publishedResourceID;
#endif
    rn_vk_sampler *s;                                // as the descriptor alone says: comparison on when its compare function is not Never
    rn_vk_sampler_desc desc;                         // compare_op is always the descriptor's function, Never included
    os_unfair_lock lodLock;
    rn_vk_sampler *flipped;                          // `s` with the comparison the other way (made on first use, kept: the fallback when the table below is full)
    RNSamplerLodVariant lodVariants[16];
    unsigned nLodVariants;
    id<MTLDevice> dev;
    NSString *label_;
}
- (rn_vk_sampler *)samplerForUse:(unsigned)use hasLod:(BOOL)hasLod lodMin:(float)lo lodMax:(float)hi;
@end
@implementation RedNaviMTLSamplerState
- (MTLResourceID)gpuResourceID {
    rn_vk *vk = rn_vk_shared();
    if (vk && s && rn_vk_supports_descriptor_indexing(vk)) {
        const uint32_t word = rn_air_sampler_word(NULL,
            desc.min_filter, desc.mag_filter, desc.mip_filter,
            desc.address[0], desc.address[1], desc.address[2],
            desc.pixel_coords, desc.border, desc.lod_min, desc.lod_max,
            desc.compare_op, (uint32_t)(desc.max_anisotropy > 1.0f ? desc.max_anisotropy : 1.0f),
            desc.reduction_mode);
        const uint64_t rid = rn_vk_heap_register_sampler(vk, s, word);
        if (rid) {
#if __has_include(<Metal/MTL4CommandQueue.h>)
            if (rn_mtl4_requested() && rn_vk_is_navi33(vk))
                rn_mtl4_publish_resource_id(dev, self, &publishedResourceID, rid);
#endif
            return (MTLResourceID){rid};
        }
    }
#if __has_include(<Metal/MTL4CommandQueue.h>)
    if (rn_mtl4_requested() && rn_vk_is_navi33(vk))
        return rn_mtl4_publish_resource(dev, self, &publishedResourceID);
#endif
    return (MTLResourceID){0};
}
+ (void)load { class_addProtocol(self, @protocol(MTLSamplerState)); }
- (void)dealloc {
#if __has_include(<Metal/MTL4CommandQueue.h>)
    if (publishedResourceID) rn_mtl4_remove_resource(dev, publishedResourceID);
#endif
    if (!s && !flipped && !nLodVariants) return;
    rn_vk *vk = rn_vk_shared();
    if (s) rn_vk_sampler_destroy(vk, s);
    if (flipped) rn_vk_sampler_destroy(vk, flipped);
    for (unsigned i = 0; i < nLodVariants; i++) if (lodVariants[i].s) rn_vk_sampler_destroy(vk, lodVariants[i].s);
}
// The Vulkan sampler for one use of this state: with or without depth comparison as the shader uses the binding (RN_SAMPLER_USE_*; unknown: as the descriptor says), and with the
// encoder's LOD clamps when it set any. A compare use of a descriptor whose function is Never compares with VK_COMPARE_OP_NEVER; a plain use of a comparison descriptor does not compare.
- (rn_vk_sampler *)samplerForUse:(unsigned)use hasLod:(BOOL)hasLod lodMin:(float)lo lodMax:(float)hi {
    const uint32_t compare = use == RN_SAMPLER_USE_COMPARE ? 1u : use == RN_SAMPLER_USE_PLAIN ? 0u : desc.compare_enable;
    if (!hasLod) { lo = desc.lod_min; hi = desc.lod_max; }
    const BOOL ownLod = lo == desc.lod_min && hi == desc.lod_max;
    if (ownLod && compare == desc.compare_enable) return s;
    rn_vk *vk = rn_vk_shared();
    rn_vk_sampler *found = NULL;
    os_unfair_lock_lock(&lodLock);
    if (compare != desc.compare_enable && !flipped && vk) {
        rn_vk_sampler_desc d2 = desc;
        d2.compare_enable = compare;
        flipped = rn_vk_sampler_create(vk, &d2);
    }
    if (ownLod) found = flipped;
    for (unsigned i = 0; !found && i < nLodVariants; i++)
        if (lodVariants[i].lo == lo && lodVariants[i].hi == hi && lodVariants[i].compare == compare) found = lodVariants[i].s;
    if (!found && vk && nLodVariants < 16) {
        rn_vk_sampler_desc d2 = desc;
        d2.lod_min = lo; d2.lod_max = hi; d2.compare_enable = compare;
        found = rn_vk_sampler_create(vk, &d2);
        if (found) lodVariants[nLodVariants++] = (RNSamplerLodVariant){lo, hi, compare, found};
    }
    // The table holds 16 LOD pairs and none is dropped while a draw may use it: past that the descriptor's own clamps are used, still with the right comparison.
    if (!found) found = compare == desc.compare_enable ? s : flipped;
    os_unfair_lock_unlock(&lodLock);
    return found ? found : s;
}
- (id<MTLDevice>)device { return dev; }
- (NSString *)label { return label_; }
- (void)setLabel:(NSString *)l { label_ = [l copy]; }
@end

static uint32_t rn_address_of(MTLSamplerAddressMode m) {
    switch (m) {
    case MTLSamplerAddressModeClampToEdge: return 1;
    case MTLSamplerAddressModeMirrorClampToEdge: return 5;
    case MTLSamplerAddressModeRepeat: return 2;
    case MTLSamplerAddressModeMirrorRepeat: return 3;
    case MTLSamplerAddressModeClampToZero: return 0;
    default: return 4;
    }
}
static id rn_new_sampler_state(id<MTLDevice> dev, MTLSamplerDescriptor *d) {
    rn_vk *vk = rn_vk_shared();
    if (!vk) return nil;
    rn_vk_sampler_desc sd;
    memset(&sd, 0, sizeof(sd));
    sd.min_filter = d.minFilter == MTLSamplerMinMagFilterLinear;
    sd.mag_filter = d.magFilter == MTLSamplerMinMagFilterLinear;
    sd.mip_filter = d.mipFilter == MTLSamplerMipFilterLinear ? 2 : d.mipFilter == MTLSamplerMipFilterNearest ? 1 : 0;
    sd.address[0] = rn_address_of(d.sAddressMode); sd.address[1] = rn_address_of(d.tAddressMode); sd.address[2] = rn_address_of(d.rAddressMode);
    sd.pixel_coords = !d.normalizedCoordinates;
    sd.border = d.borderColor == MTLSamplerBorderColorOpaqueBlack ? 1 : d.borderColor == MTLSamplerBorderColorOpaqueWhite ? 2 : 0;
    sd.lod_min = d.lodMinClamp; sd.lod_max = d.lodMaxClamp;
    sd.max_anisotropy = (float)d.maxAnisotropy;
    // The function is kept even when it is Never (a sample_compare with it compares and fails, it does not skip the comparison); whether a binding compares at all is the
    // shader's use of it (samplerForUse:). MTLCompareFunction and VkCompareOp have the same values.
    sd.compare_op = d.compareFunction <= MTLCompareFunctionAlways ? (uint32_t)d.compareFunction : 0u;
    sd.compare_enable = d.compareFunction != MTLCompareFunctionNever;
    {   // Vulkan has one border colour per sampler: an axis that clamps to zero next to one that clamps to an opaque border colour cannot both be honoured
        BOOL zero = NO, border = NO;
        for (int axis = 0; axis < 3; axis++) { zero |= sd.address[axis] == 0; border |= sd.address[axis] == 4; }
        static _Atomic int said;
        if (zero && border && sd.border && !atomic_exchange(&said, 1))
            rn_log("sampler state: ClampToZero on one axis and ClampToBorderColor with an opaque colour on another; Vulkan has one border colour per sampler, the opaque colour is used on both");
    }
    if ([d respondsToSelector:@selector(reductionMode)]) {
        const NSUInteger rm = (NSUInteger)((NSUInteger (*)(id, SEL))objc_msgSend)(d, @selector(reductionMode));
        sd.reduction_mode = rm == 1 ? 1u : rm == 2 ? 2u : 0u;
    }
    if ([d respondsToSelector:@selector(lodBias)]) {
        sd.lod_bias = ((float (*)(id, SEL))objc_msgSend)(d, @selector(lodBias));
    }
    RedNaviMTLSamplerState *st = [RedNaviMTLSamplerState new];
    st->s = rn_vk_sampler_create(vk, &sd);
    st->desc = sd;
    st->dev = dev;
    if (!st->s) { rn_log("sampler state: RADV refused it"); return nil; }
    return st;
}

typedef struct {
    rn_air_tg tgs[RN_MTL_MAX_THREADGROUP];
    unsigned ntgs;
    rn_vk_compute *c;
    unsigned nbind;
    unsigned metalIndex[RN_VK_MAX_BINDINGS];
    unsigned kind[RN_VK_MAX_BINDINGS];
    unsigned count[RN_VK_MAX_BINDINGS];         // descriptors of each binding (array length; the elements take consecutive Metal indices)
} RNComputeTGVariant;

#include "rn_mtl3_functable.inc"

@interface RedNaviMTLComputePipelineState : NSObject {
@public
    rn_vk_compute *c;
    unsigned nbind;                  // resources of the pipeline, in the order of its rn_vk bindings
    unsigned metalIndex[RN_VK_MAX_BINDINGS];   // the Metal index each of them takes (buffer, texture or sampler index, by kind)
    unsigned kind[RN_VK_MAX_BINDINGS];         // RN_VK_BUFFER, RN_VK_SAMPLED_IMAGE, RN_VK_STORAGE_IMAGE, RN_VK_SAMPLER or RN_VK_STATIC_SAMPLER
    unsigned count[RN_VK_MAX_BINDINGS];        // descriptors of each binding (a Metal resource array is one binding of array-length descriptors)
    unsigned push;                   // bytes of push constants (the hand-made SPIR-V path; 0 for translated kernels)
    unsigned pushIndex;              // the Metal index that setBytes fills into the push constants (0xffffffff: none: setBytes data becomes a small buffer)
    BOOL spec;                       // the threadgroup size is specialized at dispatch (translated kernels)
    BOOL dyn;                        // translated kernel with the grid in push constants: run with rn_vk_dispatch_threads
    unsigned localSize[3];
    RedNaviMTLFunction *fn;          // retained when tgMask != 0 or supportAddingBinaryFunctions to specialize/rebuild
    NSArray<RedNaviMTLFunction *> *linkedFunctions;
    NSArray<NSNumber *> *linkedFunctionFlags;
    NSArray<RedNaviMTLFunctionHandle *> *functionHandles;
    MTLLinkedFunctions *sourceLinks;
    NSArray<id<MTLDynamicLibrary>> *dynamicLibraries;
    NSArray<NSData *> *nativeDynamicModules;
    NSString *kernelName;            // the name of the kernel, for the log of a refused dispatch
    uint32_t tgMask;                 // bit i set when the kernel uses [[threadgroup(i)]]
    os_unfair_lock tgLock;
    RNComputeTGVariant **tgVariants;
    unsigned ntgVariants, capTgVariants;
    id<MTLDevice> dev;
    NSString *label_;
    NSUInteger maxTotalThreads_;
    NSUInteger origMaxThreads_;
    NSUInteger staticTgBytes_;
    MTLSize requiredThreads_;
    MTLComputePipelineReflection *embeddedReflection_;
    NSArray<RedNaviMTLBinding *> *reflBindings;
    BOOL hasReflBindings;
    BOOL origEmbeddedRefl_;
    BOOL supportAddingBinaryFunctions_;
    uint64_t psoCacheTick;
    BOOL indirectCommands;
}
@end
@implementation RedNaviMTLComputePipelineState
- (MTLResourceID)gpuResourceID { MTLResourceID r = {0}; return r; }
+ (void)load { class_addProtocol(self, @protocol(MTLComputePipelineState)); }
- (void)dealloc {
    if (c) rn_vk_compute_destroy(rn_vk_shared(), c);
    for (unsigned i = 0; i < ntgVariants; i++) {
        if (tgVariants[i]->c) rn_vk_compute_destroy(rn_vk_shared(), tgVariants[i]->c);
        free(tgVariants[i]);
    }
    free(tgVariants);
}
- (id<MTLDevice>)device { return dev; }
- (NSString *)label { return label_; }
- (void)setLabel:(NSString *)l { label_ = [l copy]; }
- (NSUInteger)maxTotalThreadsPerThreadgroup { return maxTotalThreads_ ? maxTotalThreads_ : 1024; }
- (NSUInteger)threadExecutionWidth { return 32; }
- (NSUInteger)staticThreadgroupMemoryLength { return staticTgBytes_; }
- (MTLSize)requiredThreadsPerThreadgroup { return requiredThreads_; }
- (MTLComputePipelineReflection *)reflection { return embeddedReflection_; }
- (BOOL)supportIndirectCommandBuffers { return indirectCommands; }
- (BOOL)supportsIndirectCommandBuffers { return [self supportIndirectCommandBuffers]; }
@end

static BOOL rn_has_required_threadgroup(MTLSize size) {
    return size.width || size.height || size.depth;
}

static BOOL rn_matches_required_threadgroup(MTLSize required, MTLSize actual) {
    return !rn_has_required_threadgroup(required) ||
        (required.width == actual.width && required.height == actual.height && required.depth == actual.depth);
}

static BOOL rn_threadgroup_fits(MTLSize size, NSUInteger maxThreads) {
    NSUInteger total;
    return size.width && size.height && size.depth && size.width <= UINT32_MAX &&
        size.height <= UINT32_MAX && size.depth <= UINT32_MAX &&
        !__builtin_mul_overflow(size.width, size.height, &total) &&
        !__builtin_mul_overflow(total, size.depth, &total) && total <= maxThreads;
}

static const RNComputeTGVariant *rn_compute_variant_for(RedNaviMTLComputePipelineState *p, rn_vk *vk,
    const rn_air_tg *tgs, unsigned ntgs, NSString **outWhy);

static rn_vk_buffer *rn_upload_bytes_raw(rn_vk *vk, const void *bytes, size_t len, NSMutableArray<NSValue *> *temps) {
    rn_vk_buffer *buffer = rn_vk_upload_acquire(vk, len ? len : 1);
    if (!buffer) return NULL;
    if (len && bytes) memcpy(rn_vk_buffer_contents(buffer), bytes, len);
    else *(uint8_t *)rn_vk_buffer_contents(buffer) = 0;
    [temps addObject:[NSValue valueWithPointer:buffer]];
    return buffer;
}

static void rn_finish_uploads(rn_vk *vk, NSArray<NSValue *> *temps, BOOL completed) {
    for (NSValue *entry in temps) {
        rn_vk_buffer *buffer = entry.pointerValue;
        if (completed) rn_vk_upload_release(vk, buffer);
        else rn_vk_buffer_destroy(vk, buffer);
    }
}

static BOOL rn_display_role_granted(uint32_t kernelCaps, BOOL isLegacyWindowServer) {
    if (kernelCaps & RN_CAP_DISPLAY_ROLE_ENFORCED)
        return (kernelCaps & RN_CAP_DISPLAY_ROLE) != 0;
    return isLegacyWindowServer;
}

static uint32_t rn_query_control_caps(io_connect_t connection, BOOL *okOut) {
    if (okOut) *okOut = NO;
    if (!connection) return 0u;
    struct rn_uc_caps caps = {0};
    size_t outSize = sizeof(caps);
    const kern_return_t rc = IOConnectCallStructMethod(connection, RN_UC_CAPS, NULL, 0, &caps, &outSize);
    if (rc != kIOReturnSuccess || outSize != sizeof(caps)) return 0u;
    if (okOut) *okOut = YES;
    return caps.caps;
}

static atomic_uint g_direct_scanout_caps;

static io_connect_t rn_direct_scanout_connection(void) {
    static io_connect_t connection;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        const char *directEnv = getenv("RN_MTL_DCN_DIRECT");
        if (directEnv && strcmp(directEnv, "0") == 0) return;
        struct stat mode;
        if (stat("/Users/Shared/rednavi-no-dcn-direct", &mode) == 0) return;
        const BOOL markerPresent = (stat("/Users/Shared/rednavi-dcn-direct", &mode) == 0);
        io_service_t probe = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("RedNaviProbe"));
        if (!probe) return;
        CFTypeRef capable = IORegistryEntryCreateCFProperty(probe, CFSTR("rednavi-dcn-direct-capable"), kCFAllocatorDefault, 0);
        if (capable == kCFBooleanTrue) {
            io_connect_t cand = 0;
            const kern_return_t rc = IOServiceOpen(probe, mach_task_self(), RN_UC_TYPE_CONTROL, &cand);
            if (rc == kIOReturnSuccess && cand) {
                BOOL capsOk = NO;
                const uint32_t kcaps = rn_query_control_caps(cand, &capsOk);
                const BOOL legacyWs = strcmp(getprogname(), "WindowServer") == 0;
                const BOOL kernelDirectGranted = (kcaps & (RN_CAP_DISPLAY_ROLE_ENFORCED | RN_CAP_DISPLAY_ROLE)) ==
                    (RN_CAP_DISPLAY_ROLE_ENFORCED | RN_CAP_DISPLAY_ROLE);
                if (capsOk && (kernelDirectGranted || (markerPresent && rn_display_role_granted(kcaps, legacyWs)))) {
                    connection = cand;
                    atomic_store_explicit(&g_direct_scanout_caps, kcaps, memory_order_release);
                } else {
                    IOServiceClose(cand);
                }
            } else {
                rn_log("DCN scanout lease connection failed (0x%x)", rc);
            }
        }
        if (capable) CFRelease(capable);
        IOObjectRelease(probe);
    });
    return connection;
}

static BOOL rn_direct_scanout_async_fence_capable(void) {
    if (!rn_env_flags()->asyncScanout) return NO;
    return (atomic_load_explicit(&g_direct_scanout_caps, memory_order_acquire) & RN_CAP_DCN_ASYNC_FENCE) != 0u;
}

static BOOL rn_kernel_host_import_capable(void) {
    static BOOL capable;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        io_service_t probe = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("RedNaviProbe"));
        if (!probe) return;
        CFTypeRef hi = IORegistryEntryCreateCFProperty(probe, CFSTR("rednavi-host-import"), kCFAllocatorDefault, 0);
        capable = (hi == kCFBooleanTrue);
        if (hi) CFRelease(hi);
        IOObjectRelease(probe);
    });
    return capable;
}

static atomic_bool g_shared_surface_unsupported;

static BOOL rn_shared_surface_available(void) {
    if (!rn_env_flags()->gpuSharedSurface || atomic_load_explicit(&g_shared_surface_unsupported, memory_order_relaxed))
        return NO;
    static int state;
    static os_unfair_lock stateLock = OS_UNFAIR_LOCK_INIT;
    os_unfair_lock_lock(&stateLock);
    if (!state) {
        rn_vk *vk = rn_vk_shared();
        if (vk) {
            uint32_t caps = 0;
            // Require both the hardened v2 bridge entry points and the kernel's
            // RN_CAP_SHARED_SURFACE capability bit on the same RADV connection.
            // Older kernels or Mesa builds fail closed cleanly.
            if (rn_vk_has_shared_surface_v2(vk) && rn_vk_bridge_caps(vk, &caps) == 0 &&
                (caps & RN_CAP_SHARED_SURFACE) != 0) {
                state = 1;
            } else {
                state = -1;
            }
            if (state < 0) atomic_store_explicit(&g_shared_surface_unsupported, true, memory_order_relaxed);
        }
    }
    const BOOL available = state == 1;
    os_unfair_lock_unlock(&stateLock);
    return available;
}

static BOOL rn_texture_supports_shared_surface(const RedNaviMTLTexture *t) {
    return t && !t->parent && t->surf && !t->surfPlanar && t->img && t->d == 1 && t->levels == 1 && t->samples == 1 && t->alen <= 1 &&
        !rn_surface_requires_pixel_check((uint32_t)t->w, (uint32_t)t->h) &&
        (t->pf == MTLPixelFormatBGRA8Unorm || t->pf == MTLPixelFormatBGRA8Unorm_sRGB ||
         t->pf == MTLPixelFormatRGBA8Unorm || t->pf == MTLPixelFormatRGBA8Unorm_sRGB ||
         t->pf == MTLPixelFormatBGR10A2Unorm || t->pf == MTLPixelFormatRGB10A2Unorm ||
         t->pf == MTLPixelFormatR8Unorm || t->pf == MTLPixelFormatRG8Unorm ||
         t->pf == MTLPixelFormatRGBA16Float);
}

static BOOL rn_texture_supports_shared_surface_query(const RedNaviMTLTexture *t) {
    if (rn_texture_supports_shared_surface(t)) return YES;
    return t && !t->parent && t->surf && t->surfPlanar && t->surfPlane < 8u &&
        t->img && t->d == 1 && t->levels == 1 && t->samples == 1 && t->alen <= 1 &&
        !rn_surface_requires_pixel_check((uint32_t)t->w, (uint32_t)t->h) &&
        (t->pf == MTLPixelFormatR8Unorm || t->pf == MTLPixelFormatRG8Unorm ||
         t->pf == MTLPixelFormatR16Unorm || t->pf == MTLPixelFormatRG16Unorm);
}

static BOOL rn_is_display_role_process(void);

static BOOL rn_can_export_shared_surface(void) {
    // Display-role processes (WindowServer) consume cross-process app surfaces but
    // should not export their own internal/compositor render targets into the
    // global shared-surface table, where self-exports cause severe slot eviction churn.
    return rn_env_flags()->gpuSharedSurface && !rn_is_display_role_process();
}

static uint32_t rn_shared_surface_canonical_format(MTLPixelFormat pf) {
    switch (pf) {
    case MTLPixelFormatBGRA8Unorm_sRGB: return (uint32_t)MTLPixelFormatBGRA8Unorm;
    case MTLPixelFormatRGBA8Unorm_sRGB: return (uint32_t)MTLPixelFormatRGBA8Unorm;
    default: return (uint32_t)pf;
    }
}

static BOOL rn_call_shared_surface(BOOL available, uint32_t op, const RedNaviMTLTexture *t, uint32_t seed,
                                   BOOL alreadyLocked, uint32_t *outBoBytes, uint64_t *outGen,
                                   uint64_t *outToken, uint32_t *outFlags) {
    const BOOL supported = (op == RN_SHARED_SURF_QUERY)
        ? rn_texture_supports_shared_surface_query(t)
        : rn_texture_supports_shared_surface(t);
    if (!available || !supported) return NO;
    const uint64_t bytes64 = (uint64_t)t->w * t->h * t->texel;
    if (!bytes64 || bytes64 > (128u << 20)) return NO;
    uint32_t lockedSeed = seed;
    if (!alreadyLocked) {
        if (IOSurfaceLock(t->surf, kIOSurfaceLockReadOnly, &lockedSeed) != kIOReturnSuccess) return NO;
        // If another writer mutated the IOSurface between GPU completion and publication,
        // refuse to publish stale GPU data over newer content.
        if (op == RN_SHARED_SURF_PUBLISH && lockedSeed != seed) {
            IOSurfaceUnlock(t->surf, kIOSurfaceLockReadOnly, NULL);
            return NO;
        }
    }
    void *baseAddr = IOSurfaceGetBaseAddress(t->surf);
    const size_t allocSize = t->surfAllocSize ? t->surfAllocSize : IOSurfaceGetAllocSize(t->surf);
    BOOL ok = NO;
    struct rn_uc_shared_surface_resp_v2 resp = {0};
    rn_vk *vk = rn_vk_shared();
    const uint32_t sid = (uint32_t)IOSurfaceGetID(t->surf);
    if (baseAddr && (((uintptr_t)baseAddr) & 4095u) == 0 && allocSize && allocSize <= SIZE_MAX - 4095u) {
        const uint64_t backingBytes = ((uint64_t)allocSize + 4095ull) & ~4095ull;
        const uint64_t alignedPayload = (bytes64 + 4095ull) & ~4095ull;
        if (backingBytes >= alignedPayload && backingBytes <= (256ull << 20)) {
            const struct rn_uc_shared_surface_req_v2 req = {
                .op = op,
                .iosurface_id = sid,
                .plane = (uint32_t)t->surfPlane,
                .format = rn_shared_surface_canonical_format(t->pf),
                .width = (uint32_t)t->w,
                .height = (uint32_t)t->h,
                .bytes = (uint32_t)bytes64,
                .iosurface_seed = seed,
                .backing_addr = (uint64_t)(uintptr_t)baseAddr,
                .backing_bytes = backingBytes,
            };
            ok = rn_vk_shared_surface_call_v2(vk, &req, &resp) == 0 && resp.status != 0;
        }
    }
    if (!alreadyLocked) {
        if (IOSurfaceUnlock(t->surf, kIOSurfaceLockReadOnly, NULL) != kIOReturnSuccess) ok = NO;
    }
    if (!ok) return NO;
    rn_vk_shared_surface_note_known(vk, sid);
    if (outBoBytes) *outBoBytes = resp.bo_bytes;
    if (outGen) *outGen = resp.generation;
    if (outToken) *outToken = resp.import_token;
    if (outFlags) *outFlags = resp.flags;
    return YES;
}

typedef struct {
    __unsafe_unretained RedNaviMTLTexture *texture;
    struct rn_uc_dcn_lease lease;
    BOOL skipWriteback;
} RNScanoutCopy;

static BOOL rn_shared_surface_allows_skip_writeback(const RedNaviMTLTexture *t, uint32_t flags, BOOL eagerSkip) {
    if (!t) return NO;
    if (eagerSkip) return YES;
    if ((flags & RN_SHARED_SURF_FLAG_CONSUMER_ACTIVE) == 0) return NO;
    // Keep host CPU RAM mirrored on small UI surfaces (menu bar status items,
    // icons, tooltips <= 256 KiB) while large windows/video stay zero-copy.
    return (uint64_t)t->w * t->h * t->texel > RN_DMA_HASH_ALWAYS_BYTES;
}

static void rn_encode_shared_surface_exports(rn_vk_render_batch *batch, BOOL sharedSurface,
    NSOrderedSet<RedNaviMTLTexture *> *written, const RNScanoutCopy *scanCopies, unsigned scanoutCount,
    NSSet<RedNaviMTLTexture *> *disallowed, NSMutableSet<RedNaviMTLTexture *> * __strong *exportedOut,
    NSMutableSet<RedNaviMTLTexture *> * __strong *mirrorPublishOut) {
    if (!batch || !sharedSurface || !written.count || !rn_can_export_shared_surface()) return;
    rn_vk *vk = rn_vk_shared();
    if (!vk) return;
    const BOOL eagerSkip = rn_env_flags()->gpuSharedSurfaceEager;
    for (RedNaviMTLTexture *t in written) {
        const uint8_t prevState = t->sharedReserveState;
        rn_vk_buffer *vramBuf = t->sharedReserveBuf;
        uint32_t flags = t->sharedReserveFlags;
        t->sharedReserveState = 0;
        t->sharedReserveBuf = NULL;
        t->sharedReserveFlags = 0;
        if (!rn_texture_supports_shared_surface(t) || [disallowed containsObject:t] ||
            !rn_vk_render_batch_writes_image(batch, t->img)) continue;
        BOOL alreadyScanoutSkipped = NO;
        for (unsigned i = 0; i < scanoutCount; i++) {
            if (scanCopies[i].texture == t && scanCopies[i].skipWriteback) { alreadyScanoutSkipped = YES; break; }
        }
        if (alreadyScanoutSkipped || prevState == 2) continue;
        if (prevState != 1 || !vramBuf) {
            const uint32_t curSeed = IOSurfaceGetSeed(t->surf);
            if (!rn_vk_image_shared_export_try_probe(t->img, curSeed)) continue;
            uint32_t boBytes = 0;
            uint64_t tok = 0;
            flags = 0;
            const BOOL reserved = rn_call_shared_surface(sharedSurface, RN_SHARED_SURF_RESERVE, t, 0, NO, &boBytes, NULL, &tok, &flags) &&
                boBytes && tok;
            rn_vk_image_shared_export_note_result(t->img, reserved ? 1 : 0, curSeed);
            if (!reserved) continue;
            vramBuf = rn_vk_image_shared_vram(vk, t->img, tok, boBytes);
            if (!vramBuf) continue;
        }
        if (!rn_vk_render_batch_export_shared(batch, t->img, vramBuf)) continue;
        // Skip host writeback once the kernel confirms a distinct verified GPU consumer
        // is actively reading this surface from VRAM (or when eager mode is requested),
        // while keeping small UI surfaces (<= 256 KiB) mirrored to host RAM.
        const BOOL skipHostWriteback = rn_shared_surface_allows_skip_writeback(t, flags, eagerSkip);
        if (skipHostWriteback) {
            if (!alreadyScanoutSkipped) rn_vk_render_batch_skip_readback(batch, t->img);
            if (exportedOut) {
                if (!*exportedOut) *exportedOut = [NSMutableSet new];
                [*exportedOut addObject:t];
            }
        } else if (mirrorPublishOut) {
            if (!*mirrorPublishOut) *mirrorPublishOut = [NSMutableSet new];
            [*mirrorPublishOut addObject:t];
        }
    }
}

static _Atomic uint64_t g_scanoutDims;

static int rn_direct_scanout_depth_index(void) {
    static _Atomic uint64_t lastQueryNs;
    static _Atomic int cachedDepth;
    const uint64_t now = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    const uint64_t prev = atomic_load_explicit(&lastQueryNs, memory_order_relaxed);
    if (prev && now >= prev && (now - prev) < 500000000ull)
        return atomic_load_explicit(&cachedDepth, memory_order_relaxed);
    atomic_store_explicit(&lastQueryNs, now, memory_order_relaxed);
    int depth = 0;
    io_service_t probe = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("RedNaviProbe"));
    if (probe) {
        CFTypeRef val = IORegistryEntryCreateCFProperty(probe, CFSTR("fb-depth-index"), kCFAllocatorDefault, 0);
        if (val && CFGetTypeID(val) == CFNumberGetTypeID()) {
            int32_t v = 0;
            if (CFNumberGetValue((CFNumberRef)val, kCFNumberSInt32Type, &v)) depth = (v == 1) ? 1 : 0;
        }
        if (val) CFRelease(val);
        IOObjectRelease(probe);
    }
    atomic_store_explicit(&cachedDepth, depth, memory_order_relaxed);
    return depth;
}

static kern_return_t rn_scanout_acquire(io_connect_t connection, RedNaviMTLTexture *texture, struct rn_uc_dcn_lease *lease) {
    const OSType surfFmt = IOSurfaceGetPixelFormat(texture->surf);
    if (texture->parent || texture->d != 1 || texture->surfPlane || IOSurfaceGetPlaneCount(texture->surf) ||
        (surfFmt != 0x42475241u && surfFmt != 0x6c313072u) ||
        texture->w != IOSurfaceGetWidth(texture->surf) || texture->h != IOSurfaceGetHeight(texture->surf)) return kIOReturnUnsupported;
    const uint64_t dims = atomic_load_explicit(&g_scanoutDims, memory_order_relaxed);
    if (dims && texture->scanoutMissStreak >= 2u &&
        (((uint64_t)texture->w << 32) | (uint32_t)texture->h) != dims)
        return kIOReturnNotFound;
    const struct rn_uc_dcn_acquire request = {
        .iosurface_id = IOSurfaceGetID(texture->surf), .width = (uint32_t)texture->w, .height = (uint32_t)texture->h
    };
    size_t size = sizeof(*lease);
    const kern_return_t rc = IOConnectCallStructMethod(connection, RN_UC_DCN_ACQUIRE, &request, sizeof(request), lease, &size);
    if (rc != kIOReturnSuccess) return rc;
    return size == sizeof(*lease) && lease->token ? kIOReturnSuccess : kIOReturnError;
}

static kern_return_t rn_scanout_finish(io_connect_t connection, struct rn_uc_dcn_lease lease, uint32_t seed, BOOL ready) {
    const struct rn_uc_dcn_finish request = {.token = lease.token, .surface = lease.surface, .seed = seed, .ready = ready};
    const kern_return_t rc = IOConnectCallStructMethod(connection, RN_UC_DCN_FINISH, &request, sizeof(request), NULL, NULL);
    if (rc != kIOReturnSuccess) rn_log("DCN scanout lease release failed (0x%x)", rc);
    return rc;
}

static kern_return_t rn_scanout_finish_pending(io_connect_t connection, struct rn_uc_dcn_lease lease, uint32_t seed) {
    const struct rn_uc_dcn_finish request = {
        .token = lease.token, .surface = lease.surface, .seed = seed, .ready = RN_DCN_FINISH_PENDING_GPU
    };
    return IOConnectCallStructMethod(connection, RN_UC_DCN_FINISH, &request, sizeof(request), NULL, NULL);
}

static void rn_note_scanout_probe_result(RedNaviMTLTexture *texture, kern_return_t result) {
    if (result == kIOReturnSuccess) {
        texture->scanoutMissStreak = 0;
        texture->scanoutSkipRemaining = 0;
        atomic_store_explicit(&g_scanoutDims, ((uint64_t)texture->w << 32) | (uint32_t)texture->h, memory_order_relaxed);
    } else if (result == kIOReturnNotFound || result == kIOReturnBadArgument || result == kIOReturnUnsupported) {
        if (texture->scanoutMissStreak < UINT32_MAX) texture->scanoutMissStreak++;
        if (texture->scanoutMissStreak >= 2u) {
            const uint32_t shift = MIN(texture->scanoutMissStreak - 2u, 5u);
            const uint32_t base = (result == kIOReturnBadArgument) ? 64u : 32u;
            texture->scanoutSkipRemaining = MIN(1024u, base << shift);
        }
    }
}

static BOOL rn_stage_scanout(rn_vk *vk, io_connect_t connection, RedNaviMTLTexture *texture, BOOL skippedWriteback) {
    if (texture->scanoutSkipRemaining > 0u) {
        texture->scanoutSkipRemaining--;
        return skippedWriteback ? [texture syncToSurface] : YES;
    }
    struct rn_uc_dcn_lease lease = {0};
    const kern_return_t result = rn_scanout_acquire(connection, texture, &lease);
    rn_note_scanout_probe_result(texture, result);
    if (result != kIOReturnSuccess) return skippedWriteback ? [texture syncToSurface] : YES;
    const uint32_t seed = texture->surfSeed;
    const BOOL copied = rn_vk_scanout_copy_ex(vk, texture->img, lease.surface, rn_direct_scanout_depth_index() == 1);
    if (rn_vk_device_quarantined(vk)) return NO;
    const BOOL finished = rn_scanout_finish(connection, lease, seed, copied) == kIOReturnSuccess;
    if ((!copied || !finished) && skippedWriteback && ![texture syncToSurface]) {
        rn_log("DCN staged scanout IOSurface recovery failed");
        return NO;
    }
    return finished;
}

typedef kern_return_t (*RNScanoutFinishFn)(io_connect_t, struct rn_uc_dcn_lease, uint32_t, BOOL);

static BOOL rn_finish_scanout_copies(io_connect_t connection, const RNScanoutCopy *copies, unsigned count,
                                     BOOL ready, RNScanoutFinishFn finish) {
    BOOL accepted = YES;
    for (unsigned i = 0; i < count; i++) {
        RedNaviMTLTexture *texture = copies[i].texture;
        if (finish(connection, copies[i].lease, texture->surfSeed, ready) == kIOReturnSuccess) continue;
        accepted = NO;
        // A completed GPU copy can still be refused by the display connection.
        // Restore the CPU pixels when this transfer skipped writing them back.
        if (ready && copies[i].skipWriteback && ![texture syncToSurface])
            rn_log("DCN scanout IOSurface recovery failed");
    }
    return accepted;
}

static unsigned rn_encode_scanout_copies(rn_vk_render_batch *batch, io_connect_t connection,
    NSOrderedSet<RedNaviMTLTexture *> *written, RNScanoutCopy copies[2], NSMutableSet<RedNaviMTLTexture *> *unobserved,
    BOOL *abortFailed) {
    unsigned count = 0;
    const BOOL skip = rn_env_flags()->skipScanoutReadback;
    for (RedNaviMTLTexture *texture in written) {
        if (!texture->surf || !rn_vk_render_batch_writes_image(batch, texture->img)) continue;
        if (texture->scanoutSkipRemaining > 0u) {
            texture->scanoutSkipRemaining--;
            [unobserved addObject:texture];
            continue;
        }
        struct rn_uc_dcn_lease lease = {0};
        const kern_return_t result = rn_scanout_acquire(connection, texture, &lease);
        rn_note_scanout_probe_result(texture, result);
        if (result == kIOReturnNotFound || result == kIOReturnBadArgument || result == kIOReturnUnsupported) [unobserved addObject:texture];
        if (result != kIOReturnSuccess) continue;
        if (!rn_vk_render_batch_scanout_ex(batch, texture->img, lease.surface, rn_direct_scanout_depth_index() == 1)) {
            if (rn_scanout_finish(connection, lease, 0, NO) != kIOReturnSuccess) {
                *abortFailed = YES;
                break;
            }
            continue;
        }
        if (skip) rn_vk_render_batch_skip_readback(batch, texture->img);
        copies[count++] = (RNScanoutCopy){texture, lease, skip};
        if (count == 2) break;
    }
    return count;
}

static rn_vk_image *rn_null_texture_for_dim(unsigned dim) {
    static rn_vk_image *nullImages[7];
    static os_unfair_lock lock = OS_UNFAIR_LOCK_INIT;
    unsigned slot = 1;
    rn_vk_image_type type = RN_IMAGE_2D;
    uint32_t depth = 1, layers = 1;
    switch (dim) {
    case 0: slot = 0; type = RN_IMAGE_1D; break;
    case 2: slot = 2; type = RN_IMAGE_3D; depth = 2; break;
    case 3: slot = 3; type = RN_IMAGE_CUBE; layers = 6; break;
    case 8: slot = 4; type = RN_IMAGE_1D_ARRAY; break;
    case 9: slot = 5; type = RN_IMAGE_2D_ARRAY; break;
    case 11: slot = 6; type = RN_IMAGE_CUBE_ARRAY; layers = 6; break;
    default: slot = 1; type = RN_IMAGE_2D; break;
    }
    os_unfair_lock_lock(&lock);
    rn_vk_image *img = nullImages[slot];
    if (!img) {
        rn_vk *vk = rn_vk_shared();
        if (vk) img = nullImages[slot] = rn_vk_image_create_layout(vk, RN_VK_RGBA8, 1, 1, depth, 1, 1, layers, type);
    }
    os_unfair_lock_unlock(&lock);
    return img;
}

// The resources a Metal encoder has bound, turned into the rn_vk arguments of a pipeline's bindings (compute, vertex and fragment stages all use it). Returns an error text or nil.
// Binding slots an encoder keeps per stage, for buffers, textures and samplers alike: 31 is the buffer limit the device reports (maxVertexBuffers, maxFragmentBuffers). The table had 16 and
// dropped every binding above it without a word, so a shader that reads index 16 or more failed with "no buffer bound". Textures 31 to 127 (the device reports 128) are still dropped, now logged.
static BOOL rn_slot_ok(NSUInteger index, const char *what) {
    if (index < RN_MTL_SLOTS) return YES;
    static unsigned said;
    if (said++ < 8) rn_log("%s binding at index %lu dropped: the encoder keeps %d slots", what, (unsigned long)index, RN_MTL_SLOTS);
    return NO;
}

// The resources a Metal encoder has bound, turned into the rn_vk arguments of a pipeline's bindings (compute, vertex and fragment stages all use it). Returns an error text or nil.
// setBytes data becomes a small buffer that is kept in `temps` until the work is done.
static NSMutableArray *rn_batch_keep(void) { static NSMutableArray *k; static dispatch_once_t o; dispatch_once(&o, ^{ k = [NSMutableArray new]; }); return k; }
// A texture of zeros for a texture argument with nothing behind it, by the translator's dimension (rn_air_binding.dim):
// 0=1D, 1=2D, 2=3D, 3=cube, 4=buffer, 8=1DArray, 9=2DArray, 11=CubeArray. Made once each; never written.
static rn_vk_image *rn_null_image(unsigned dim) {
    static rn_vk_image *img[8];
    static rn_vk_buffer *nullTexBuf;
    static os_unfair_lock lock = OS_UNFAIR_LOCK_INIT;
    unsigned k = 1;
    rn_vk_image_type type = RN_IMAGE_2D;
    uint32_t depth = 1, layers = 1;
    switch (dim) {
    case 0: k = 0; type = RN_IMAGE_1D; break;
    case 2: k = 2; type = RN_IMAGE_3D; depth = 2; break;
    case 3: k = 3; type = RN_IMAGE_CUBE; layers = 6; break;
    case 4: k = 4; type = RN_IMAGE_BUFFER; break;
    case 8: k = 5; type = RN_IMAGE_1D_ARRAY; break;
    case 9: k = 6; type = RN_IMAGE_2D_ARRAY; break;
    case 11: k = 7; type = RN_IMAGE_CUBE_ARRAY; layers = 6; break;
    default: k = 1; type = RN_IMAGE_2D; break;
    }
    os_unfair_lock_lock(&lock);
    if (!img[k]) {
        rn_vk *vk = rn_vk_shared();
        if (vk) {
            if (type == RN_IMAGE_BUFFER) {
                if (!nullTexBuf) nullTexBuf = rn_vk_buffer_create(vk, 64);
                if (nullTexBuf) img[k] = rn_vk_image_create_buffer_view(vk, nullTexBuf, RN_VK_RGBA8, 0, 16, 4);
            } else {
                img[k] = rn_vk_image_create_layout(vk, RN_VK_RGBA8, 1, 1, depth, 1, 1, layers, type);
            }
        }
    }
    rn_vk_image *out = img[k];
    os_unfair_lock_unlock(&lock);
    return out;
}
// A kind of the compute encoder's own binding list (not an rn_air kind): the constant blob of a kernel, bound at its synthetic descriptor.
enum { RN_MTL_KERNEL_CONSTANTS = 11 };
// Whether the resources of a stage's bindings fit the encoder's slot tables: each element of an array takes one consecutive Metal index (a storage mip chain takes one: its levels are
// views of one texture). Checked once when a pipeline is prepared, not per draw.
static NSString *rn_slot_ranges(unsigned n, const unsigned *kind, const unsigned *mi, const unsigned *counts) {
    if (n > RN_VK_MAX_BINDINGS) return @"invalid descriptor element count";
    unsigned total = 0;
    for (unsigned i = 0; i < n; i++) {
        const unsigned cnt = counts ? counts[i] : 1;
        if (!cnt || cnt > RN_VK_MAX_BINDINGS - total) return @"invalid descriptor element count";
        total += cnt;
        unsigned limit = 0, span = cnt;
        switch (kind[i] & 0xff) {
        case RN_VK_BUFFER: case RN_VK_UNIFORM_BUFFER:
        case RN_VK_VISIBLE_FUNC_TABLE: case RN_VK_INTERSECTION_FUNC_TABLE:
        case RN_VK_ACCELERATION_STRUCTURE: limit = RN_MTL_MAX_BUFFERS; break;
        case RN_VK_SAMPLED_IMAGE: case RN_VK_STORAGE_IMAGE: case RN_VK_UNIFORM_TEXEL_BUFFER: case RN_VK_STORAGE_TEXEL_BUFFER: limit = RN_MTL_MAX_TEXTURES; break;
        case RN_VK_STORAGE_MIP_CHAIN: limit = RN_MTL_MAX_TEXTURES; span = 1; break;
        case RN_VK_SAMPLER: limit = RN_MTL_MAX_SAMPLERS; break;
        case RN_VK_STATIC_SAMPLER: case RN_AIR_NULL_TEXTURE: case RN_AIR_COLOR_INPUT: case RN_MTL_KERNEL_CONSTANTS:
        case RN_VK_HANDLE_TABLE: case RN_VK_SAMPLER_TABLE: case RN_VK_ROOT_TABLE: case RN_VK_FUNC_TABLE_DIR:
        case RN_VK_EXEC_STATUS: case RN_VK_TESS_FACTORS: case RN_VK_IMAGEBLOCK: case RN_VK_SHADOW_STENCIL:
        case RN_VK_TILE_ATTACHMENT: continue;
        default: return [NSString stringWithFormat:@"unrecognized descriptor kind %u", kind[i] & 0xff];
        }
        if (mi[i] >= limit || span > limit - mi[i])
            return [NSString stringWithFormat:@"resource at Metal index %u spans %u slots (limit %u)", mi[i], span, limit];
    }
    return nil;
}
// A texture buffer reads and writes the memory of its buffer: that buffer is used by the work like one bound as a buffer.
static void rn_note_texel_backing(NSMutableSet *buffers, RedNaviMTLTexture *texture) {
    if (texture && texture->isTexBuffer && texture->srcBuf) [buffers addObject:texture->srcBuf];
}
@class RedNaviMTLAccelerationStructure;
@class RedNaviMTLIntersectionFunctionTable;
static rn_vk_accel_struct *rn_accel_vk_handle(id obj);

typedef struct {
    const void *ptr[8];
    uint32_t len[8];
    rn_vk_buffer *buf[8];
    uint64_t off[8];
    unsigned count;
    unsigned next;
} RNUploadCache;

static NSString *rn_bind_args(rn_vk *vk, rn_vk_render_batch *batch, unsigned n, const unsigned *kind, const unsigned *mi, const unsigned *counts,
                              uint32_t bufMask, uint32_t bytesMask, rn_tex_mask texMask, uint16_t sampMask, uint32_t accelMask,
                              RedNaviMTLBuffer *__unsafe_unretained const *bufs, const uint64_t *offs, const void *const *bytesPtr, const uint32_t *bytesLen,
                              RedNaviMTLTexture *__unsafe_unretained const *texs, RedNaviMTLSamplerState *__unsafe_unretained const *samps,
                              id __unsafe_unretained const *accels,
                              const BOOL *hasSampLod, const float *sampLodMin, const float *sampLodMax,
                              rn_vk_arg *av, NSMutableArray *temps, rn_vk_buffer *kernelConstants, RNUploadCache *uploadCache) {
    unsigned ai = 0;                                    // `av` is per descriptor: a binding of `counts[i]` array elements consumes that many consecutive entries
    for (unsigned i = 0; i < n; i++) {
        const unsigned cnt = counts && counts[i] ? counts[i] : 1;
        for (unsigned j = 0; j < cnt; j++, ai++) {
        if (ai >= RN_VK_MAX_BINDINGS) return [NSString stringWithFormat:@"needs more than %u descriptors in one stage", (unsigned)RN_VK_MAX_BINDINGS];
        // A skipped draw reuses the same output row for the next draw. Replace
        // the whole binding: setBytes has offset zero and must not inherit an
        // arena offset (or an image/sampler) from the rejected draw.
        av[ai] = (rn_vk_arg){0};
        const unsigned m = mi[i] + j;                   // the elements of a Metal array argument take consecutive indices
        switch (kind[i] & 0xff) {
        case RN_MTL_KERNEL_CONSTANTS:
            if (!kernelConstants || cnt != 1) return @"invalid kernel constant binding";
            av[ai].buffer = kernelConstants;
            break;
        case RN_VK_BUFFER:
        case RN_VK_UNIFORM_BUFFER:
            if (m < RN_MTL_MAX_BUFFERS && ((bufMask >> m) & 1u) && bufs[m]) {
                // Vulkan wants the offset of a storage or uniform buffer to be a multiple of the buffer offset alignment and the buffer to reach beyond it. A binding that cannot be
                // made is a reason to skip the draw, not to throw the whole frame away.
                rn_vk_buffer *vb = bufs[m]->b;
                if (!vb) return [NSString stringWithFormat:@"the buffer bound at index %u has no memory of its own", m];
                const BOOL isUbo = (kind[i] & 0xff) == RN_VK_UNIFORM_BUFFER;
                const uint64_t al = vk ? (isUbo ? rn_vk_uniform_offset_alignment(vk) : rn_vk_storage_offset_alignment(vk)) : 4;
                const uint64_t len = rn_vk_buffer_length(vb);
                if ((al & (al - 1)) == 0 ? (offs[m] & (al - 1)) != 0 : (offs[m] % al) != 0)
                    return [NSString stringWithFormat:@"the %s buffer bound at index %u has the offset %lu, which is not a multiple of the offset alignment %lu", isUbo ? "uniform" : "storage", m, (unsigned long)offs[m], (unsigned long)al];
                if (offs[m] >= len) return [NSString stringWithFormat:@"the buffer bound at index %u has the offset %lu, which is beyond its %lu bytes", m, (unsigned long)offs[m], (unsigned long)len];
                av[ai].buffer = vb; av[ai].offset = offs[m]; break;
            }
            if (m < RN_MTL_MAX_BUFFERS && ((bytesMask >> m) & 1u) && bytesPtr && bytesPtr[m]) {
                const uint32_t blen = bytesLen ? bytesLen[m] : 0;
                if (batch) {
                    const void *src = bytesPtr[m];
                    BOOL hit = NO;
                    if (uploadCache) {
                        for (unsigned ci = 0; ci < uploadCache->count; ci++) {
                            if (uploadCache->ptr[ci] == src && uploadCache->len[ci] == blen) {
                                av[ai].buffer = uploadCache->buf[ci];
                                av[ai].offset = uploadCache->off[ci];
                                hit = YES;
                                break;
                            }
                        }
                    }
                    if (!hit) {
                        const BOOL isUbo = (kind[i] & 0xff) == RN_VK_UNIFORM_BUFFER;
                        const size_t al = vk ? (size_t)(isUbo ? rn_vk_uniform_offset_alignment(vk) : rn_vk_storage_offset_alignment(vk)) : 16u;
                        if (!rn_vk_render_batch_upload(batch, src, blen, al, &av[ai].buffer, &av[ai].offset))
                            return @"no memory for constant data";
                        if (uploadCache && blen <= 128u) {
                            const unsigned slot = uploadCache->count < 8u ? uploadCache->count++ : (uploadCache->next++ & 7u);
                            uploadCache->ptr[slot] = src;
                            uploadCache->len[slot] = blen;
                            uploadCache->buf[slot] = av[ai].buffer;
                            uploadCache->off[slot] = av[ai].offset;
                        }
                    }
                    av[ai].range = blen ? blen : 1;
                } else {
                    av[ai].buffer = rn_upload_bytes_raw(vk, bytesPtr[m], blen, temps);
                    if (!av[ai].buffer) return @"no memory for constant data";
                }
                break;
            }
            {
                // Nothing bound: Metal lets an app leave a buffer of the function unbound when the code does not reach it, and AppleMetalOpenGLRenderer does so with the uniform
                // buffer of a GL program that has no uniforms (2026-11-21). The translator still lists the argument, so it gets a buffer of zeros, made once per process.
                static rn_vk_buffer *zeros;
                static dispatch_once_t once;
                dispatch_once(&once, ^{ if (vk) { zeros = rn_vk_buffer_create(vk, 65536); if (zeros) memset(rn_vk_buffer_contents(zeros), 0, 65536); } });
                if (!zeros) return [NSString stringWithFormat:@"no buffer bound at index %u", m];
                av[ai].buffer = zeros;
                av[ai].offset = 0;
                break;
            }
        case RN_AIR_COLOR_INPUT:
        case RN_VK_TILE_ATTACHMENT:
        case RN_VK_HANDLE_TABLE:
        case RN_VK_SAMPLER_TABLE:
        case RN_VK_ROOT_TABLE:
        case RN_VK_FUNC_TABLE_DIR:
        case RN_VK_EXEC_STATUS:
        case RN_VK_TESS_FACTORS:
        case RN_VK_IMAGEBLOCK:
        case RN_VK_SHADOW_STENCIL:
            break;                      // runtime-supplied synthetic tables or pass attachments
        case RN_VK_VISIBLE_FUNC_TABLE:
        case RN_VK_INTERSECTION_FUNC_TABLE:
            if (m < RN_MTL_MAX_BUFFERS && ((bufMask >> m) & 1u) && bufs[m] && bufs[m]->b) {
                av[ai].buffer = bufs[m]->b; av[ai].offset = offs[m];
            }
            break;
        case RN_VK_ACCELERATION_STRUCTURE:
            if (m < RN_MTL_MAX_BUFFERS && ((accelMask >> m) & 1u) && accels && accels[m]) {
                av[ai].accel = rn_accel_vk_handle(accels[m]);
            }
            if (!av[ai].accel) return [NSString stringWithFormat:@"no acceleration structure bound at index %u", m];
            break;
        case RN_AIR_NULL_TEXTURE: {
            if (!(av[ai].image = rn_null_image(kind[i] >> 8))) return @"no memory for a placeholder texture";
            break;
        }
        case RN_VK_STORAGE_MIP_CHAIN:
            // Every element is a level of the one texture of the array's Metal index, never a neighbouring texture.
            if (mi[i] < RN_MTL_MAX_TEXTURES && ((texMask >> mi[i]) & 1ull) && texs[mi[i]] && texs[mi[i]]->img && !texs[mi[i]]->isTexBuffer) { av[ai].image = texs[mi[i]]->img; break; }
            return [NSString stringWithFormat:@"the storage texture at index %u for its mip chain is missing", mi[i]];
        case RN_VK_UNIFORM_TEXEL_BUFFER:
        case RN_VK_STORAGE_TEXEL_BUFFER:
            if (m < RN_MTL_MAX_TEXTURES && ((texMask >> m) & 1ull) && texs[m] && texs[m]->isTexBuffer && texs[m]->img) { av[ai].image = texs[m]->img; break; }
            if ((kind[i] & 0xff) == RN_VK_UNIFORM_TEXEL_BUFFER && (av[ai].image = rn_null_image(4))) break;
            return [NSString stringWithFormat:@"no texture buffer bound at index %u", m];
        case RN_VK_SAMPLED_IMAGE:
        case RN_VK_STORAGE_IMAGE:
            if (m < RN_MTL_MAX_TEXTURES && ((texMask >> m) & 1ull) && texs[m]) {
                RedNaviMTLTexture *__unsafe_unretained tx = texs[m];
                RedNaviMTLTexture *__unsafe_unretained rtx = tx->parent ? tx->parent : tx;
                rn_vk_image *dv = (m < RN_MTL_SLOTS && rtx->displayScan) ? rn_display_vram_peek((__bridge void *)tx) : NULL;
                av[ai].image = dv ? dv : tx->img;
                if (rn_env_flags()->expNullF0 && m == 0 && (kind[i] & 0xff) == RN_VK_SAMPLED_IMAGE && tx->w == 256) { static rn_vk_image *z; if (!z) z = rn_vk_image_create(rn_vk_shared(), RN_VK_BGRA8, 256, 256); av[ai].image = z; }
                break;
            }
            // Nothing bound: AppleMetalOpenGLRenderer leaves a texture unit of its fixed-function shaders unbound when no GL texture is there (2026-11-21); Metal does not check it.
            // A sampled image gets a texture of zeros of the shader's dimension.
            if ((kind[i] & 0xff) == RN_VK_SAMPLED_IMAGE && (av[ai].image = rn_null_image(kind[i] >> 8))) break;
            return [NSString stringWithFormat:@"no texture bound at index %u", m];
        case RN_VK_SAMPLER:
            if (m < RN_MTL_MAX_SAMPLERS && ((sampMask >> m) & 1u) && samps[m]) {
                RedNaviMTLSamplerState *__unsafe_unretained sm = samps[m];
                const BOOL lod = hasSampLod && hasSampLod[m];
                const unsigned use = (kind[i] >> 8) & 3u;
                const uint32_t cmp = use == RN_SAMPLER_USE_COMPARE ? 1u : use == RN_SAMPLER_USE_PLAIN ? 0u : sm->desc.compare_enable;
                if (!lod && cmp == sm->desc.compare_enable) av[ai].sampler = sm->s;
                else av[ai].sampler = [sm samplerForUse:use hasLod:lod lodMin:lod ? sampLodMin[m] : 0.0f lodMax:lod ? sampLodMax[m] : 0.0f];
                break;
            }
            {   // nothing bound (an unbound GL texture unit, as for textures above): a nearest, clamp-to-edge sampler, made once; a binding that compares gets one that compares (Never)
                static rn_vk_sampler *def[2];
                static dispatch_once_t once;
                dispatch_once(&once, ^{
                    rn_vk *vvv = rn_vk_shared();
                    rn_vk_sampler_desc sd = {0, 0, 0, {1, 1, 1}, 0, 0, 0.0f, 1000.0f};
                    def[0] = vvv ? rn_vk_sampler_create(vvv, &sd) : NULL;
                    sd.compare_enable = 1;
                    def[1] = vvv ? rn_vk_sampler_create(vvv, &sd) : NULL;
                });
                rn_vk_sampler *fallback = def[((kind[i] >> 8) & 3u) == RN_SAMPLER_USE_COMPARE];
                if (fallback) { av[ai].sampler = fallback; break; }
            }
            return [NSString stringWithFormat:@"no sampler state bound at index %u", m];
        default: break;
        }
        }
    }
    return nil;
}

// Chunked bump-allocator for per-pass/per-encoder inline bytes (setBytes and >1 viewports/scissors).
typedef struct RNByteSlab {
    struct RNByteSlab *next;
    size_t used, cap;
    uint8_t data[];
} RNByteSlab;

static inline size_t rn_slab_aligned_off(const RNByteSlab *s, size_t align) {
    const uintptr_t base = (uintptr_t)s->data;
    const uintptr_t curAddr = base + s->used;
    const uintptr_t aligned = (curAddr + align - 1) & ~(uintptr_t)(align - 1);
    return (size_t)(aligned - base);
}

static os_unfair_lock g_slabPoolLock = OS_UNFAIR_LOCK_INIT;
static RNByteSlab *g_slabPool[64];
static unsigned g_slabPoolCount;

static RNByteSlab *rn_slab_alloc_grow(RNByteSlab **head, size_t n, size_t align) {
    size_t cap = n + align;
    if (cap < 16384) cap = 16384;
    RNByteSlab *fresh = NULL;
    if (cap == 16384) {
        os_unfair_lock_lock(&g_slabPoolLock);
        if (g_slabPoolCount) fresh = g_slabPool[--g_slabPoolCount];
        os_unfair_lock_unlock(&g_slabPoolLock);
    }
    if (!fresh) {
        fresh = malloc(sizeof(*fresh) + cap);
        if (!fresh) return NULL;
        fresh->cap = cap;
    }
    fresh->used = 0;
    fresh->next = *head;
    *head = fresh;
    return fresh;
}

static inline void *rn_slab_alloc(RNByteSlab **head, const void *src, size_t len, size_t align) {
    if (!align || (align & (align - 1))) align = 16;
    const size_t n = len ? len : 1;
    RNByteSlab *cur = *head;
    size_t off = cur ? rn_slab_aligned_off(cur, align) : 0;
    if (__builtin_expect(!cur || off > cur->cap || n > cur->cap - off, 0)) {
        cur = rn_slab_alloc_grow(head, n, align);
        if (!cur) return NULL;
        off = rn_slab_aligned_off(cur, align);
    }
    void *dst = cur->data + off;
    if (len && src) memcpy(dst, src, len);
    else if (!len) *(uint8_t *)dst = 0;
    cur->used = off + n;
    return dst;
}

static void rn_slab_free(RNByteSlab *head) {
    while (head) {
        RNByteSlab *next = head->next;
        if (head->cap == 16384) {
            os_unfair_lock_lock(&g_slabPoolLock);
            if (g_slabPoolCount < 64) {
                head->next = NULL;
                g_slabPool[g_slabPoolCount++] = head;
                head = NULL;
            }
            os_unfair_lock_unlock(&g_slabPoolLock);
        }
        if (head) free(head);
        head = next;
    }
}

static void rn_slab_splice(RNByteSlab **dst, RNByteSlab **src) {
    RNByteSlab *head = *src;
    if (!head) return;
    RNByteSlab *tail = head;
    while (tail->next) tail = tail->next;
    tail->next = *dst;
    *dst = head;
    *src = NULL;
}

@interface RNByteSlabOwner : NSObject {
@public
    RNByteSlab *head;
}
@end
@implementation RNByteSlabOwner
- (void)dealloc { rn_slab_free(head); }
@end

// In-stream compute barrier recorded by concurrent compute encoders and ICB slots.
@interface RNComputeBarrier : NSObject
@end
@implementation RNComputeBarrier
@end

// Ends a segment of the command buffer the way an event or a fence does (rn_sync_record) and does nothing else. It stands between a record that writes
// an IOSurface through one texture and a later record that uses the same surface through another texture: every texture of a surface has an image of its
// own, and what one writes reaches the other only through the memory of the surface, which a segment writes at its end and reads at its start.
@interface RNSurfaceSync : NSObject
@end
@implementation RNSurfaceSync
@end

// One recorded dispatch.
@interface RNDispatch : NSObject {
@public
    RedNaviMTLComputePipelineState *pso;
    uint32_t bufMask, bytesMask, tgMask, accelMask;
    rn_tex_mask texMask;
    uint16_t sampMask;
    BOOL hasMasks;
    BOOL concurrent;
    RedNaviMTLBuffer *bufs[RN_MTL_MAX_BUFFERS];
    uint64_t offs[RN_MTL_MAX_BUFFERS];
    NSData *bytesAt[RN_MTL_MAX_BUFFERS];
    const void *bytesPtr[RN_MTL_MAX_BUFFERS];
    uint32_t bytesLen[RN_MTL_MAX_BUFFERS];
    RNByteSlabOwner *bytesOwner;
    RedNaviMTLTexture *texs[RN_MTL_MAX_TEXTURES];
    RedNaviMTLSamplerState *samps[RN_MTL_MAX_SAMPLERS];
    RedNaviMTLAccelerationStructure *accels[RN_MTL_MAX_BUFFERS];
    BOOL hasSampLod[RN_MTL_MAX_SAMPLERS];
    float sampLodMin[RN_MTL_MAX_SAMPLERS], sampLodMax[RN_MTL_MAX_SAMPLERS];
    uint32_t tgBytes[RN_MTL_MAX_THREADGROUP];
    uint8_t push[128];
    uint32_t pushLen;
    MTLSize groups, threads, tpt;     // threads: the whole grid in threads
    MTLRegion stageInRegion;
    BOOL hasStageInRegion;
    RedNaviMTLBuffer *indirect;
    NSUInteger offset;
}
@end
@implementation RNDispatch
@end

static NSString *rn_bind_dispatch_args(rn_vk *vk, rn_vk_render_batch *batch, RNDispatch *d, rn_vk_compute *compute,
                                      unsigned nbind, const unsigned *kind, const unsigned *metalIndex, const unsigned *counts,
                                      rn_vk_arg av[RN_VK_MAX_BINDINGS], NSMutableArray<NSValue *> *temps, RNUploadCache *uploadCache) {
    if (d->hasMasks) {
        return rn_bind_args(vk, batch, nbind, kind, metalIndex, counts,
            d->bufMask, d->bytesMask, d->texMask, d->sampMask, d->accelMask,
            d->bufs, d->offs, d->bytesPtr, d->bytesLen, d->texs, d->samps,
            (id __unsafe_unretained const *)d->accels,
            d->hasSampLod, d->sampLodMin, d->sampLodMax, av, temps, rn_vk_compute_constants(compute), uploadCache);
    }
    const void *cBytesPtr[RN_MTL_MAX_BUFFERS];
    uint32_t cBytesLen[RN_MTL_MAX_BUFFERS];
    uint32_t cBufMask = 0, cBytesMask = 0, cAccelMask = 0;
    for (unsigned bi = 0; bi < RN_MTL_MAX_BUFFERS; bi++) {
        if (d->bufs[bi]) cBufMask |= (1u << bi);
        if (d->accels[bi]) cAccelMask |= (1u << bi);
        if (d->bytesPtr[bi]) {
            cBytesMask |= (1u << bi);
            cBytesPtr[bi] = d->bytesPtr[bi];
            cBytesLen[bi] = d->bytesLen[bi];
        } else if (d->bytesAt[bi]) {
            cBytesMask |= (1u << bi);
            cBytesPtr[bi] = d->bytesAt[bi].bytes;
            cBytesLen[bi] = (uint32_t)d->bytesAt[bi].length;
        } else {
            cBytesPtr[bi] = NULL;
            cBytesLen[bi] = 0;
        }
    }
    return rn_bind_args(vk, batch, nbind, kind, metalIndex, counts,
        cBufMask, cBytesMask, UINT64_MAX, UINT16_MAX, cAccelMask,
        d->bufs, d->offs, cBytesPtr, cBytesLen, d->texs, d->samps,
        (id __unsafe_unretained const *)d->accels,
        d->hasSampLod, d->sampLodMin, d->sampLodMax, av, temps, rn_vk_compute_constants(compute), uploadCache);
}

// ---------------------------------------------------------------------------------------------------------------------------------------- render pipelines and passes

// A render pipeline: the translated modules and their bindings are kept, the Vulkan pipeline is made per primitive type (Vulkan fixes the topology in the pipeline, Metal passes it
// with the draw); the triangle list is made at once so that a module RADV refuses is found when the state is created.

// MTLVertexFormat to a VkFormat number (0: not supported). Small integer formats become the "scaled" Vulkan formats (the shader reads floats, as Metal converts them);
// 32-bit integers stay integers.
static unsigned rn_vk_vertex_format(MTLVertexFormat f, int wantInt) {
    switch (f) {
    case MTLVertexFormatUChar: return wantInt ? 13 : 11;    case MTLVertexFormatUChar2: return wantInt ? 20 : 18;
    case MTLVertexFormatUChar3: return wantInt ? 27 : 25;   case MTLVertexFormatUChar4: return wantInt ? 41 : 39;
    case MTLVertexFormatChar: return wantInt ? 14 : 12;     case MTLVertexFormatChar2: return wantInt ? 21 : 19;
    case MTLVertexFormatChar3: return wantInt ? 28 : 26;    case MTLVertexFormatChar4: return wantInt ? 42 : 40;
    case MTLVertexFormatUCharNormalized: return 9;  case MTLVertexFormatUChar2Normalized: return 16; case MTLVertexFormatUChar3Normalized: return 23; case MTLVertexFormatUChar4Normalized: return 37;
    case MTLVertexFormatCharNormalized: return 10;  case MTLVertexFormatChar2Normalized: return 17; case MTLVertexFormatChar3Normalized: return 24; case MTLVertexFormatChar4Normalized: return 38;
    case MTLVertexFormatUChar4Normalized_BGRA: return 44;
    case MTLVertexFormatUShort: return wantInt ? 74 : 72;   case MTLVertexFormatUShort2: return wantInt ? 81 : 79;
    case MTLVertexFormatUShort3: return wantInt ? 88 : 86;  case MTLVertexFormatUShort4: return wantInt ? 95 : 93;
    case MTLVertexFormatShort: return wantInt ? 75 : 73;    case MTLVertexFormatShort2: return wantInt ? 82 : 80;
    case MTLVertexFormatShort3: return wantInt ? 89 : 87;   case MTLVertexFormatShort4: return wantInt ? 96 : 94;
    case MTLVertexFormatUShortNormalized: return 70; case MTLVertexFormatUShort2Normalized: return 77; case MTLVertexFormatUShort3Normalized: return 84; case MTLVertexFormatUShort4Normalized: return 91;
    case MTLVertexFormatShortNormalized: return 71; case MTLVertexFormatShort2Normalized: return 78; case MTLVertexFormatShort3Normalized: return 85; case MTLVertexFormatShort4Normalized: return 92;
    case MTLVertexFormatHalf: return 76;            case MTLVertexFormatHalf2: return 83;           case MTLVertexFormatHalf3: return 90;           case MTLVertexFormatHalf4: return 97;
    case MTLVertexFormatFloat: return 100;          case MTLVertexFormatFloat2: return 103;         case MTLVertexFormatFloat3: return 106;         case MTLVertexFormatFloat4: return 109;
    case MTLVertexFormatInt: return 99;             case MTLVertexFormatInt2: return 102;           case MTLVertexFormatInt3: return 105;           case MTLVertexFormatInt4: return 108;
    case MTLVertexFormatUInt: return 98;            case MTLVertexFormatUInt2: return 101;          case MTLVertexFormatUInt3: return 104;          case MTLVertexFormatUInt4: return 107;
    case MTLVertexFormatInt1010102Normalized: return 65;
    case MTLVertexFormatUInt1010102Normalized: return 64;
    case MTLVertexFormatFloatRG11B10: return 122;   // VK_FORMAT_B10G11R11_UFLOAT_PACK32
    case MTLVertexFormatFloatRGB9E5: return 123;    // VK_FORMAT_E5B9G9R9_UFLOAT_PACK32
    default: return 0;
    }
}

// The numeric type of each vertex shader input by its Location, read from the SPIR-V: 0 float (or not found), 1 unsigned, 2 signed integer. Metal converts a vertex attribute to the
// type the shader declares (UChar into a uint input stays an integer, into a float input becomes a float); Vulkan takes the type from the format, so an integer input needs the
// UINT or SINT format where rn_vk_vertex_format gives the scaled one (Kitty's cell attributes through the OpenGL renderer are UChar and UInt into uint inputs).
static void rn_spv_input_types(NSData *spv, uint8_t types[16]) {
    memset(types, 0, 16);
    const uint32_t *w = spv.bytes; const size_t n = spv.length / 4;
    if (n < 5 || w[0] != 0x07230203) return;
    const uint32_t bound = w[3];
    if (!bound || bound > (1u << 22)) return;
    uint32_t *loc = calloc(bound, 4), *ptr = calloc(bound, 4), *kind = calloc(bound, 4);   // loc: Location + 1; ptr: pointee of an Input pointer type; kind: 1 uint, 2 int, 3 float, or a vector's component type + 0x100
    for (size_t i = 5; loc && ptr && kind && i < n; ) {
        const uint32_t op = w[i] & 0xffff, wc = w[i] >> 16;
        if (!wc || i + wc > n) break;
        if (op == 71 && wc >= 4 && w[i + 2] == 30 && w[i + 1] < bound) loc[w[i + 1]] = w[i + 3] + 1;                 // OpDecorate id Location n
        else if (op == 21 && wc >= 4 && w[i + 1] < bound) kind[w[i + 1]] = w[i + 3] ? 2 : 1;                         // OpTypeInt id width signedness
        else if (op == 22 && wc >= 3 && w[i + 1] < bound) kind[w[i + 1]] = 3;                                        // OpTypeFloat
        else if (op == 23 && wc >= 4 && w[i + 1] < bound && w[i + 2] < bound) kind[w[i + 1]] = 0x100 | (kind[w[i + 2]] & 0xff);   // OpTypeVector id component count
        else if (op == 32 && wc >= 4 && w[i + 2] == 1 && w[i + 1] < bound) ptr[w[i + 1]] = w[i + 3] + 1;             // OpTypePointer id Input type
        i += wc;
    }
    // OpVariable (result type, id, storage class Input 1) comes after the decorations and types, in a second pass
    for (size_t i = 5; loc && ptr && kind && i < n; ) {
        const uint32_t op = w[i] & 0xffff, wc = w[i] >> 16;
        if (!wc || i + wc > n) break;
        if (op == 59 && wc >= 4 && w[i + 3] == 1 && w[i + 1] < bound && w[i + 2] < bound && loc[w[i + 2]] && loc[w[i + 2]] <= 16 && ptr[w[i + 1]]) {
            const uint32_t t = ptr[w[i + 1]] - 1, k = t < bound ? kind[t] & 0xff : 0;
            types[loc[w[i + 2]] - 1] = k == 1 ? 1 : k == 2 ? 2 : 0;
        }
        i += wc;
    }
    free(loc); free(ptr); free(kind);
}
// The integer variant of a scaled VkFormat (USCALED + 2 is UINT, SSCALED + 2 is SINT, for 8- and 16-bit formats), or the format itself.
static unsigned rn_vk_vertex_format_int(unsigned vf) {
    switch (vf) {
    case 11: case 12: case 18: case 19: case 25: case 26: case 39: case 40: case 72: case 73: case 79: case 80: case 86: case 87: case 93: case 94: return vf + 2;
    default: return vf;
    }
}

// MTLBlendFactor / MTLBlendOperation / MTLColorWriteMask to Vulkan's values.
static int rn_vk_blend_factor(MTLBlendFactor f, unsigned *out) {
    switch (f) {
    case MTLBlendFactorZero: *out = 0; return 1;                       case MTLBlendFactorOne: *out = 1; return 1;
    case MTLBlendFactorSourceColor: *out = 2; return 1;                case MTLBlendFactorOneMinusSourceColor: *out = 3; return 1;
    case MTLBlendFactorDestinationColor: *out = 4; return 1;           case MTLBlendFactorOneMinusDestinationColor: *out = 5; return 1;
    case MTLBlendFactorSourceAlpha: *out = 6; return 1;                case MTLBlendFactorOneMinusSourceAlpha: *out = 7; return 1;
    case MTLBlendFactorDestinationAlpha: *out = 8; return 1;           case MTLBlendFactorOneMinusDestinationAlpha: *out = 9; return 1;
    case MTLBlendFactorBlendColor: *out = 10; return 1;                case MTLBlendFactorOneMinusBlendColor: *out = 11; return 1;
    case MTLBlendFactorBlendAlpha: *out = 12; return 1;                case MTLBlendFactorOneMinusBlendAlpha: *out = 13; return 1;
    case MTLBlendFactorSourceAlphaSaturated: *out = 14; return 1;
    case MTLBlendFactorSource1Color: *out = 15; return 1;              case MTLBlendFactorOneMinusSource1Color: *out = 16; return 1;
    case MTLBlendFactorSource1Alpha: *out = 17; return 1;              case MTLBlendFactorOneMinusSource1Alpha: *out = 18; return 1;
    default: return 0;
    }
}
static int rn_vk_blend_op(MTLBlendOperation o, unsigned *out) {
    switch (o) {
    case MTLBlendOperationAdd: *out = 0; return 1;                     case MTLBlendOperationSubtract: *out = 1; return 1;
    case MTLBlendOperationReverseSubtract: *out = 2; return 1;         case MTLBlendOperationMin: *out = 3; return 1;
    case MTLBlendOperationMax: *out = 4; return 1;
    default: return 0;
    }
}
static unsigned rn_vk_write_mask(MTLColorWriteMask m) {
    return ((m & MTLColorWriteMaskRed) ? 1u : 0) | ((m & MTLColorWriteMaskGreen) ? 2u : 0) | ((m & MTLColorWriteMaskBlue) ? 4u : 0) | ((m & MTLColorWriteMaskAlpha) ? 8u : 0);
}

typedef struct {
    uint32_t primitiveKey;
    uint8_t depthClamp, polygonLine, provokingLast, multiViewport, dynStride, depthBoundsTest, customSampleLocs, hasShadingRate;
    rn_vk_depth_state state;
    uint32_t remapsColorAttachments;
    rn_vk_color_layout colors;
} RNRenderVariantKey;

typedef struct {
    RNRenderVariantKey key;
    rn_vk_render *pipe;
} RNRenderVariantEntry;

@interface RedNaviMTLRenderPipelineState : NSObject {
@public
    NSArray<id<MTLDynamicLibrary>> *dynamicLibraries[2];
    NSData *spv[2];                                 // vertex, fragment
    unsigned n[2], kind[2][RN_VK_MAX_BINDINGS], mi[2][RN_VK_MAX_BINDINGS], count[2][RN_VK_MAX_BINDINGS];
    rn_vk_binding binds[2][RN_VK_MAX_BINDINGS];
    rn_vk_sampler_desc sampl[2][RN_VK_MAX_BINDINGS];
    unsigned nt, samples;
    int depthFormat;
    int tfmt[8];
    int dfmt;                                        // RN_VK_D16, D32 or D32S8 when the pipeline has a depth or stencil attachment
    rn_vk_blend blend[8];
    NSString *names[2];                              // vertex and fragment function names (for logs)
    NSString *variant[2];                            // per stage: the function constants it was specialised with and the kinds of its bindings (pass dumps)
    unsigned nvattr, nvlayout;
    rn_vk_vattr vattr[RN_VK_MAX_VERTEX_BINDINGS];
    rn_vk_vlayout vlayout[RN_VK_MAX_VERTEX_BINDINGS];
    BOOL alphaToCoverage, alphaToOne, rasterizerDiscard;
    BOOL dynamicVstride, attachmentless;
    uint32_t dynamicVstrideMask, minDynamicVstride[RN_MTL_MAX_BUFFERS];
    uint32_t vsRequiredSubgroupSize, fsRequiredSubgroupSize;
    BOOL usesHeap;
    uint32_t stagePushBytes[2];
    unsigned npushFields[2];
    rn_vk_push_field pushFields[2][RN_VK_MAX_PUSH_FIELDS];
    _Atomic(rn_vk_render *) byKey[5 * 6];           // by primitive type, cull mode and winding
    os_unfair_lock variantLock;
    RNRenderVariantEntry variantCache[32];
    unsigned variantCount;
    NSMutableDictionary<NSData *, NSValue *> *depthVariants;
    BOOL dead;                                     // the pipeline could not be built: the draws of it do nothing
    NSArray<RedNaviMTLBinding *> *reflBindings[2];
    MTLRenderPipelineReflection *embeddedReflection_;
    BOOL hasReflBindings;
    uint64_t psoCacheTick;
    BOOL indirectCommands;
    NSArray<RedNaviMTLFunctionHandle *> *functionHandles[2];
    NSArray<RedNaviMTLFunctionHandle *> *objectFunctionHandles;
    MTLRenderPipelineDescriptor *sourceDesc;
    // Tessellation state (when isTess is YES).
    BOOL isTess;
    NSData *tcsSpv, *tesSpv;
    uint32_t patchControlPoints, tessPushOffset;
    // Mesh / Object shader state (when isMesh is YES).
    BOOL isMesh;
    NSData *tsSpv, *msSpv;
    uint32_t objLocalSpecIds[4], meshLocalSpecIds[4];
    NSUInteger objThreadExecWidth, meshThreadExecWidth, maxObjThreads, maxMeshThreads, maxMeshGrid;
    NSMutableDictionary<NSData *, NSValue *> *meshVariants;
    // Tile shader state (when isTile is YES).
    BOOL isTile, tileMatchesSize;
    rn_vk_compute *tileCompute;

    id<MTLDevice> dev;
    NSString *label_;
}
- (rn_vk_render *)renderForPrimitive:(unsigned)prim cull:(unsigned)cull clockwise:(BOOL)cw depth:(const rn_vk_depth_state *)depth;
- (rn_vk_render *)renderForPrimitive:(unsigned)prim cull:(unsigned)cull clockwise:(BOOL)cw depthClamp:(BOOL)depthClamp polygonLine:(BOOL)polygonLine depth:(const rn_vk_depth_state *)depth;
- (rn_vk_render *)renderForPrimitive:(unsigned)prim cull:(unsigned)cull clockwise:(BOOL)cw depthClamp:(BOOL)depthClamp polygonLine:(BOOL)polygonLine
                       provokingLast:(BOOL)provokingLast multiViewport:(BOOL)multiViewport dynamicVstride:(BOOL)dynVstride depth:(const rn_vk_depth_state *)depth;
- (rn_vk_render *)renderForPrimitive:(unsigned)prim cull:(unsigned)cull clockwise:(BOOL)cw depthClamp:(BOOL)depthClamp polygonLine:(BOOL)polygonLine
                       provokingLast:(BOOL)provokingLast multiViewport:(BOOL)multiViewport dynamicVstride:(BOOL)dynVstride
                               depth:(const rn_vk_depth_state *)depth colors:(const rn_vk_color_layout *)colors;
- (rn_vk_render *)renderForPrimitive:(unsigned)prim cull:(unsigned)cull clockwise:(BOOL)cw depthClamp:(BOOL)depthClamp polygonLine:(BOOL)polygonLine
                       provokingLast:(BOOL)provokingLast multiViewport:(BOOL)multiViewport dynamicVstride:(BOOL)dynVstride
                     depthBoundsTest:(BOOL)depthBoundsTest depth:(const rn_vk_depth_state *)depth colors:(const rn_vk_color_layout *)colors;
@end
@implementation RedNaviMTLRenderPipelineState
+ (void)load { class_addProtocol(self, @protocol(MTLRenderPipelineState)); }
- (void)dealloc {
    for (int i = 0; i < 5 * 6; i++) {
        rn_vk_render *r = atomic_load_explicit(&byKey[i], memory_order_relaxed);
        if (r) rn_vk_render_destroy(rn_vk_shared(), r);
    }
    for (NSValue *value in depthVariants.allValues) rn_vk_render_destroy(rn_vk_shared(), value.pointerValue);
    for (NSValue *value in meshVariants.allValues) rn_vk_render_destroy(rn_vk_shared(), value.pointerValue);
    if (tileCompute) rn_vk_compute_destroy(rn_vk_shared(), tileCompute);
}
- (id<MTLDevice>)device { return dev; }
- (NSString *)label { return label_; }
- (void)setLabel:(NSString *)l { label_ = [l copy]; }
- (NSUInteger)maxTotalThreadsPerThreadgroup { return maxMeshThreads; }
- (NSUInteger)objectThreadExecutionWidth { return objThreadExecWidth; }
- (NSUInteger)meshThreadExecutionWidth { return meshThreadExecWidth; }
- (NSUInteger)maxTotalThreadsPerObjectThreadgroup { return maxObjThreads; }
- (NSUInteger)maxTotalThreadsPerMeshThreadgroup { return maxMeshThreads; }
- (NSUInteger)maxTotalThreadgroupsPerMeshGrid { return maxMeshGrid; }
- (BOOL)threadgroupSizeMatchesTileSize { return tileMatchesSize; }
- (NSUInteger)imageblockSampleLength { return 0; }
- (BOOL)supportIndirectCommandBuffers { return indirectCommands; }
- (BOOL)supportsIndirectCommandBuffers { return [self supportIndirectCommandBuffers]; }
- (MTLRenderPipelineReflection *)reflection { return embeddedReflection_; }
- (MTLResourceID)gpuResourceID { MTLResourceID r = {0}; return r; }
- (rn_vk_render *)renderForPrimitive:(unsigned)prim cull:(unsigned)cull clockwise:(BOOL)cw depth:(const rn_vk_depth_state *)depth {
    return [self renderForPrimitive:prim cull:cull clockwise:cw depthClamp:NO polygonLine:NO provokingLast:NO multiViewport:NO dynamicVstride:dynamicVstride depth:depth];
}
- (rn_vk_render *)renderForPrimitive:(unsigned)prim cull:(unsigned)cull clockwise:(BOOL)cw depthClamp:(BOOL)depthClamp polygonLine:(BOOL)polygonLine depth:(const rn_vk_depth_state *)depth {
    return [self renderForPrimitive:prim cull:cull clockwise:cw depthClamp:depthClamp polygonLine:polygonLine provokingLast:NO multiViewport:NO dynamicVstride:dynamicVstride depth:depth];
}
- (rn_vk_render *)renderForPrimitive:(unsigned)prim cull:(unsigned)cull clockwise:(BOOL)cw depthClamp:(BOOL)depthClamp polygonLine:(BOOL)polygonLine
                       provokingLast:(BOOL)provokingLast multiViewport:(BOOL)multiViewport dynamicVstride:(BOOL)dynVstride depth:(const rn_vk_depth_state *)depth {
    return [self renderForPrimitive:prim cull:cull clockwise:cw depthClamp:depthClamp polygonLine:polygonLine
       provokingLast:provokingLast multiViewport:multiViewport dynamicVstride:dynVstride depth:depth colors:NULL];
}
- (rn_vk_render *)renderForPrimitive:(unsigned)prim cull:(unsigned)cull clockwise:(BOOL)cw depthClamp:(BOOL)depthClamp polygonLine:(BOOL)polygonLine
                       provokingLast:(BOOL)provokingLast multiViewport:(BOOL)multiViewport dynamicVstride:(BOOL)dynVstride
                               depth:(const rn_vk_depth_state *)depth colors:(const rn_vk_color_layout *)colors {
    return [self renderForPrimitive:prim cull:cull clockwise:cw depthClamp:depthClamp polygonLine:polygonLine
        provokingLast:provokingLast multiViewport:multiViewport dynamicVstride:dynVstride
        depthBoundsTest:NO depth:depth colors:colors];
}
- (rn_vk_render *)renderForPrimitive:(unsigned)prim cull:(unsigned)cull clockwise:(BOOL)cw depthClamp:(BOOL)depthClamp polygonLine:(BOOL)polygonLine
                       provokingLast:(BOOL)provokingLast multiViewport:(BOOL)multiViewport dynamicVstride:(BOOL)dynVstride
                     depthBoundsTest:(BOOL)depthBoundsTest depth:(const rn_vk_depth_state *)depth colors:(const rn_vk_color_layout *)colors {
    return [self renderForPrimitive:prim cull:cull clockwise:cw depthClamp:depthClamp polygonLine:polygonLine
        provokingLast:provokingLast multiViewport:multiViewport dynamicVstride:dynVstride
        depthBoundsTest:depthBoundsTest customSampleLocs:NO hasShadingRate:NO depth:depth colors:colors];
}
- (rn_vk_render *)renderForPrimitive:(unsigned)prim cull:(unsigned)cull clockwise:(BOOL)cw depthClamp:(BOOL)depthClamp polygonLine:(BOOL)polygonLine
                       provokingLast:(BOOL)provokingLast multiViewport:(BOOL)multiViewport dynamicVstride:(BOOL)dynVstride
                     depthBoundsTest:(BOOL)depthBoundsTest customSampleLocs:(BOOL)customSampleLocs hasShadingRate:(BOOL)hasShadingRate
                               depth:(const rn_vk_depth_state *)depth colors:(const rn_vk_color_layout *)colors {
    if (dead || prim > 4 || cull > 2) return NULL;
    rn_vk *vk = rn_vk_shared();
    const BOOL dynRenderState = vk && rn_vk_supports_dynamic_render_state(vk);
    if (dynRenderState) {
        // Cull mode, front face, depth/stencil state, and (within each topology class when EDS2 is present)
        // primitive topology + primitiveRestartEnable are emitted dynamically at draw time.
        cull = 0;
        cw = YES;
        depth = NULL;
        if (rn_vk_supports_dynamic_prim_restart(vk)) {
            if (prim == 4) prim = 3; // TriangleStrip shares pipeline with TriangleList
            else if (prim == 2) prim = 1; // LineStrip shares pipeline with LineList
        }
        if (rn_vk_supports_dynamic_depth_clamp(vk)) depthClamp = NO;
        if (rn_vk_supports_dynamic_polygon_mode(vk)) polygonLine = NO;
        if (rn_vk_supports_dynamic_provoking_vertex(vk)) provokingLast = NO;
    }
    const BOOL wantDynStride = dynamicVstride || dynVstride;
    const BOOL wantStaticBounds = depthBoundsTest && depthFormat != 0 && !rn_vk_supports_dynamic_depth_bounds(vk);
    const unsigned key = prim * 6 + cull * 2 + (cw ? 1 : 0);
    const BOOL useVariantMap = (!dynRenderState && depthFormat) || depthClamp || polygonLine || provokingLast || multiViewport || wantDynStride || wantStaticBounds || customSampleLocs || hasShadingRate || colors;
    if (!useVariantMap) {
        rn_vk_render *cached = atomic_load_explicit(&byKey[key], memory_order_acquire);
        if (cached) return cached;
    } else {
        rn_vk_depth_state depthStateFast = {.depth_compare = MTLCompareFunctionAlways};
        if (!dynRenderState && depthFormat && depth) depthStateFast = *depth;
        RNRenderVariantKey fastKey = {
            key, depthClamp ? 1 : 0, polygonLine ? 1 : 0, provokingLast ? 1 : 0, multiViewport ? 1 : 0,
            wantDynStride ? 1 : 0, wantStaticBounds ? 1 : 0, customSampleLocs ? 1 : 0, hasShadingRate ? 1 : 0, depthStateFast,
            colors != NULL, colors ? *colors : (rn_vk_color_layout){0}
        };
        os_unfair_lock_lock(&variantLock);
        for (unsigned vi = 0; vi < variantCount; vi++) {
            if (memcmp(&variantCache[vi].key, &fastKey, sizeof(fastKey)) == 0) {
                rn_vk_render *hit = variantCache[vi].pipe;
                os_unfair_lock_unlock(&variantLock);
                return hit;
            }
        }
        os_unfair_lock_unlock(&variantLock);
    }
    @synchronized(self) {
    NSData *variantKey = nil;
    RNRenderVariantKey descKey;
    rn_vk_depth_state depthState = {.depth_compare = MTLCompareFunctionAlways};
    if (!dynRenderState && depthFormat && depth) depthState = *depth;
    if (useVariantMap) {
        descKey = (RNRenderVariantKey){
            key, depthClamp ? 1 : 0, polygonLine ? 1 : 0, provokingLast ? 1 : 0, multiViewport ? 1 : 0, wantDynStride ? 1 : 0, wantStaticBounds ? 1 : 0,
            customSampleLocs ? 1 : 0, hasShadingRate ? 1 : 0, depthState, colors != NULL, colors ? *colors : (rn_vk_color_layout){0}};
        variantKey = [NSData dataWithBytes:&descKey length:sizeof(descKey)];
        NSValue *v = depthVariants[variantKey];
        if (v) return v.pointerValue;
    } else {
        rn_vk_render *cached = atomic_load_explicit(&byKey[key], memory_order_relaxed);
        if (cached) return cached;
    }
    if (!vk) return NULL;
    rn_vk_render_desc d;
    memset(&d, 0, sizeof(d));
    d.vs = spv[0].bytes; d.vs_bytes = spv[0].length; d.fs = spv[1].bytes; d.fs_bytes = spv[1].length;
    d.nvbind = n[0]; d.vbinds = binds[0]; d.nfbind = n[1]; d.fbinds = binds[1];
    d.ntargets = nt; d.topology = prim; d.cull_mode = cull; d.front_clockwise = cw;
    d.samples = samples; d.depth_stencil_format = depthFormat; d.depth = depthState;
    d.depth_format = dfmt;
    d.depth_clamp = depthClamp ? 1 : 0;
    d.polygon_line = polygonLine ? 1 : 0;
    d.alpha_to_coverage = alphaToCoverage ? 1 : 0;
    d.alpha_to_one = alphaToOne ? 1 : 0;
    d.rasterizer_discard = rasterizerDiscard ? 1 : 0;
    d.provoking_last = provokingLast ? 1 : 0;
    d.multi_viewport = multiViewport ? 1 : 0;
    d.dynamic_vstride = wantDynStride ? 1 : 0;
    d.attachmentless = attachmentless ? 1 : 0;
    d.dynamic_state = dynRenderState ? 1 : 0;
    d.depth_bounds_test = wantStaticBounds ? 1 : 0;
    d.custom_sample_locations = customSampleLocs ? 1 : 0;
    d.has_shading_rate = hasShadingRate ? 1 : 0;
    d.vs_required_subgroup_size = vsRequiredSubgroupSize;
    d.fs_required_subgroup_size = fsRequiredSubgroupSize;
    d.uses_heap = usesHeap ? 1 : 0;
    d.vs_push_bytes = stagePushBytes[0];
    d.fs_push_bytes = stagePushBytes[1];
    d.nvs_push_fields = npushFields[0];
    d.vs_push_fields = npushFields[0] ? pushFields[0] : NULL;
    d.nfs_push_fields = npushFields[1];
    d.fs_push_fields = npushFields[1] ? pushFields[1] : NULL;
    if (isTess) {
        d.tcs = tcsSpv.bytes; d.tcs_bytes = tcsSpv.length;
        d.tes = tesSpv.bytes; d.tes_bytes = tesSpv.length;
        d.patch_control_points = patchControlPoints ? patchControlPoints : 1u;
        d.tess_push_offset = tessPushOffset;
        d.unified_set0 = 1;
    }
    for (unsigned i = 0; i < nt; i++) { d.target_formats[i] = tfmt[i]; d.blend[i] = blend[i]; }
    d.nvattr = nvattr; d.vattrs = vattr; d.nvlayout = nvlayout; d.vlayouts = vlayout;
    rn_vk_render *result = colors ? rn_vk_render_create_mapped(vk, &d, colors) : rn_vk_render_create(vk, &d);
    if (result && variantKey) {
        if (!depthVariants) depthVariants = [NSMutableDictionary new];
        depthVariants[variantKey] = [NSValue valueWithPointer:result];
        os_unfair_lock_lock(&variantLock);
        if (variantCount < (unsigned)(sizeof(variantCache) / sizeof(variantCache[0]))) {
            variantCache[variantCount++] = (RNRenderVariantEntry){descKey, result};
        }
        os_unfair_lock_unlock(&variantLock);
    } else if (result && !variantKey) {
        atomic_store_explicit(&byKey[key], result, memory_order_release);
    }
    return result;
    }
}
@end

// Per-draw Object (slot 0) and Mesh (slot 1) stage bindings, allocated only for mesh draws.
@interface RNMeshStageState : NSObject {
@public
    uint32_t bufMask[2], bytesMask[2];
    rn_tex_mask texMask[2];
    uint16_t sampMask[2];
    uint32_t accelMask[2];
    __unsafe_unretained RedNaviMTLBuffer *bufs[2][RN_MTL_MAX_BUFFERS];
    uint64_t offs[2][RN_MTL_MAX_BUFFERS];
    const void *bytesPtr[2][RN_MTL_MAX_BUFFERS];
    uint32_t bytesLen[2][RN_MTL_MAX_BUFFERS];
    __unsafe_unretained RedNaviMTLTexture *texs[2][RN_MTL_MAX_TEXTURES];
    __unsafe_unretained RedNaviMTLSamplerState *samps[2][RN_MTL_MAX_SAMPLERS];
    __unsafe_unretained RedNaviMTLAccelerationStructure *accels[2][RN_MTL_MAX_BUFFERS];
    BOOL hasSampLod[2][RN_MTL_MAX_SAMPLERS];
    float sampLodMin[2][RN_MTL_MAX_SAMPLERS], sampLodMax[2][RN_MTL_MAX_SAMPLERS];
    uint32_t objTgLen[RN_MTL_MAX_THREADGROUP];
}
- (instancetype)snapshotCopy;
@end
@implementation RNMeshStageState
- (instancetype)snapshotCopy {
    RNMeshStageState *c = [RNMeshStageState new];
    memcpy(c->bufMask, bufMask, sizeof(bufMask));
    memcpy(c->bytesMask, bytesMask, sizeof(bytesMask));
    memcpy(c->texMask, texMask, sizeof(texMask));
    memcpy(c->sampMask, sampMask, sizeof(sampMask));
    memcpy(c->accelMask, accelMask, sizeof(accelMask));
    memcpy(c->bufs, bufs, sizeof(bufs));
    memcpy(c->offs, offs, sizeof(offs));
    memcpy(c->bytesPtr, bytesPtr, sizeof(bytesPtr));
    memcpy(c->bytesLen, bytesLen, sizeof(bytesLen));
    memcpy(c->texs, texs, sizeof(texs));
    memcpy(c->samps, samps, sizeof(samps));
    memcpy(c->accels, accels, sizeof(accels));
    memcpy(c->hasSampLod, hasSampLod, sizeof(hasSampLod));
    memcpy(c->sampLodMin, sampLodMin, sizeof(sampLodMin));
    memcpy(c->sampLodMax, sampLodMax, sizeof(sampLodMax));
    memcpy(c->objTgLen, objTgLen, sizeof(objTgLen));
    return c;
}
@end

// One recorded draw: the pipeline and what was bound to each stage at that time.
// Resource pointers are non-owning; RNRenderPass->retained holds strong references until dealloc.
enum { RN_DRAW_MAPPED_COLORS = 1u << 24 };
@class RNICBExecution;
typedef struct RNDraw {
    __unsafe_unretained RedNaviMTLRenderPipelineState *pso;
    rn_vk_render *resolvedPipe;
    __unsafe_unretained RNICBExecution *icb;
    NSUInteger icbSlot;
    BOOL hasMasks;
    uint32_t bufMask[2], bytesMask[2], vstrideMask, accelMask[2];
    rn_tex_mask texMask[2];
    uint16_t sampMask[2];
    __unsafe_unretained RedNaviMTLBuffer *bufs[2][RN_MTL_MAX_BUFFERS];
    uint64_t offs[2][RN_MTL_MAX_BUFFERS];
    const void *bytesPtr[2][RN_MTL_MAX_BUFFERS];
    uint32_t bytesLen[2][RN_MTL_MAX_BUFFERS];
    __unsafe_unretained RedNaviMTLTexture *texs[2][RN_MTL_MAX_TEXTURES];
    __unsafe_unretained RedNaviMTLSamplerState *samps[2][RN_MTL_MAX_SAMPLERS];
    __unsafe_unretained RedNaviMTLAccelerationStructure *accels[2][RN_MTL_MAX_BUFFERS];
    BOOL hasSampLod[2][RN_MTL_MAX_SAMPLERS];
    float sampLodMin[2][RN_MTL_MAX_SAMPLERS], sampLodMax[2][RN_MTL_MAX_SAMPLERS];
    uint32_t vstrides[RN_MTL_MAX_BUFFERS];
    BOOL hasViewport, hasScissor, hasBlendColor;
    float blendColor[4];
    double viewport[6];
    uint32_t scissor[4];
    unsigned nviewports;
    double (*extraViewports)[6];
    unsigned nscissors;
    uint32_t (*extraScissors)[4];
    unsigned prim, vertexStart, vertexCount, instanceCount, baseInstance;
    unsigned cull;                                   // MTLCullMode
    BOOL clockwise;
    BOOL depthClamp, polygonLine, provokingLast;
    __unsafe_unretained RedNaviMTLBuffer *indexBuf;  // indexed draws: vertexCount is the index count
    uint64_t indexOffset;
    uint64_t indexLength;                          // explicit range for Metal 4 indexed indirect draws
    BOOL index32;
    int32_t baseVertex;
    __unsafe_unretained RedNaviMTLBuffer *indirect;
    NSUInteger indirectOffset;
    BOOL requiresIndirectFirstInstance;
    rn_vk_depth_state depth;
    uint32_t stencilRef[2];
    BOOL barrierBefore;
    float depthBias[3];
    BOOL hasDepthBounds;
    float depthBounds[2];
    uint32_t visibilityMode;
    uint64_t visibilityOffset;
    uint32_t colorAttachmentMapping;               // packed mapping plus RN_DRAW_MAPPED_COLORS
    // Tessellation draw state.
    BOOL isTess;
    uint8_t patchControlPoints;
    __unsafe_unretained RedNaviMTLBuffer *tessFactorBuf;
    __unsafe_unretained RedNaviMTLBuffer *patchIndexBuf;
    __unsafe_unretained RedNaviMTLBuffer *ctrlPtIndexBuf;
    uint64_t tessFactorOff, patchIndexOff, ctrlPtIndexOff;
    uint32_t tessFactorStride, patchIndexBound;
    float tessFactorScale;
    uint32_t stageBindGen[2];
    uint32_t resourceGen;
    // Mesh/Object draw state.
    BOOL isMesh;
    uint32_t meshGroups[3], objLocal[3], meshLocal[3];
    __unsafe_unretained RNMeshStageState *meshState;
} RNDraw;

// A depth stencil state: the compare functions and stencil operations in Vulkan's numbers (they are Metal's). The stencil reference values are the encoder's, put in when a draw is recorded.
@interface RedNaviMTLDepthStencilState : NSObject {
@public
    rn_vk_ds ds;
    id<MTLDevice> dev;
    NSString *label_;
    rn_vk_depth_state state;
#if __has_include(<Metal/MTL4CommandQueue.h>)
    uint64_t publishedResourceID;
#endif
}
@end
@implementation RedNaviMTLDepthStencilState
+ (void)load { class_addProtocol(self, @protocol(MTLDepthStencilState)); }
- (void)dealloc {
#if __has_include(<Metal/MTL4CommandQueue.h>)
    if (publishedResourceID) rn_mtl4_remove_resource(dev, publishedResourceID);
#endif
}
#if __has_include(<Metal/MTL4CommandQueue.h>)
- (MTLResourceID)gpuResourceID API_AVAILABLE(macos(26.0)) {
    if (rn_mtl4_requested() && rn_vk_is_navi33(rn_vk_shared()))
        return rn_mtl4_publish_resource(dev, self, &publishedResourceID);
    return (MTLResourceID){0};
}
#endif
- (id<MTLDevice>)device { return dev; }
- (NSString *)label { return label_; }
- (void)setLabel:(NSString *)l { label_ = [l copy]; }
// SPI queried by AppleMetalOpenGLRenderer to determine whether a depth/stencil attachment is read or written.
- (BOOL)readsDepth {
    return ds.depth_test &&
           ds.depth_cmp != (unsigned)MTLCompareFunctionAlways &&
           ds.depth_cmp != (unsigned)MTLCompareFunctionNever;
}
- (BOOL)writesDepth { return ds.depth_write != 0; }
- (BOOL)readsStencil { return ds.stencil_test != 0; }
- (BOOL)writesStencil {
    return ds.stencil_test != 0 && (ds.front.write_mask != 0 || ds.back.write_mask != 0);
}
@end

static rn_vk_stencil_state rn_stencil_state(MTLStencilDescriptor *desc) {
    if (!desc) return (rn_vk_stencil_state){.compare = MTLCompareFunctionAlways};
    return (rn_vk_stencil_state){(uint32_t)desc.stencilCompareFunction, (uint32_t)desc.stencilFailureOperation,
        (uint32_t)desc.depthFailureOperation, (uint32_t)desc.depthStencilPassOperation, desc.readMask, desc.writeMask};
}

// Selectors that Metal and its clients send to the plug-in's objects and that the plug-in does not implement (private SPI of the Apple classes: -[MTLTexture protectionOptions] from
// QuartzCore's MetalContext, found with ca_renderer_test): an unrecognized selector throws, which ends the process, so they are answered with a zero of the right kind and logged. The
// kind comes from the Metal protocols (public and SPI) when one declares the selector, else it is an integer. Struct results are not handled (a zero in the integer registers).
static uintptr_t rn_stub_int(id self, SEL _cmd) { return 0; }
static float rn_stub_float(id self, SEL _cmd) { return 0; }
static double rn_stub_double(id self, SEL _cmd) { return 0; }
static const char *rn_selector_types(SEL sel) {
    static const char *const protos[] = {"MTLDevice", "MTLDeviceSPI", "MTLTexture", "MTLTextureSPI", "MTLResource", "MTLResourceSPI", "MTLBuffer", "MTLBufferSPI", "MTLCommandQueue", "MTLCommandQueueSPI", "MTLCommandBuffer",
        "MTLCommandBufferSPI", "MTLCommandEncoder", "MTLRenderCommandEncoder", "MTLRenderCommandEncoderSPI", "MTLComputeCommandEncoder", "MTLComputeCommandEncoderSPI", "MTLBlitCommandEncoder", "MTLBlitCommandEncoderSPI",
        "MTLLibrary", "MTLLibrarySPI", "MTLFunction", "MTLFunctionSPI",
        "MTLRenderPipelineState", "MTLComputePipelineState", "MTLSamplerState", "MTLDepthStencilState", "MTLSharedEvent", "MTLEvent", "MTLDrawable", "MTLHeap", "MTLHeapSPI"};
    for (unsigned i = 0; i < sizeof(protos) / sizeof(protos[0]); i++) {
        Protocol *p = objc_getProtocol(protos[i]);
        if (!p) continue;
        for (int req = 1; req >= 0; req--) {
            struct objc_method_description d = protocol_getMethodDescription(p, sel, req, YES);
            if (d.name && d.types) return d.types;
        }
    }
    return NULL;
}
// Private SPI selectors observed in production (the desktop compositor of the
// bench machine, 2026-11) whose zero/no-op stub is the truthful answer, audited
// one by one (ADA-026):
// - protectionOptions / setProtectionOptions: memory protection is not implemented,
//   so zero IS the truthful value of the getter, and the setter has nothing to apply.
// - setOverrideTriple: the plug-in does not cross-compile AIR for another triple.
// - setSubmissionQueue: / setCompletionQueue: / setGPUPriority: / setBackgroundGPUPriority:
//   queue-lifetime and priority hints; ignoring them costs scheduling quality, never correctness.
// - setResponsibleProcess: ownership bookkeeping for the capture tools.
// Every one of them is either a void setter (no success encoding exists, a no-op is
// the honest answer) or a getter whose zero is the fact. A selector NOT in this
// table still gets the generic zero stub — the alternative is an unrecognized-
// selector throw, which kills the compositor — but it is logged audited=0 and the
// conformance lanes treat unaudited stubs as deviations to review (ADA-026).
static const char *const rn_audited_stubs[] = {
    "protectionOptions", "setProtectionOptions:", "setOverrideTriple:",
    "setSubmissionQueue:", "setGPUPriority:", "setGPUPriority:offset:",
    "setBackgroundGPUPriority:", "setBackgroundGPUPriority:offset:",
    "setCompletionQueue:", "setResponsibleProcess:",
};
static BOOL rn_resolve_default_for(Class target, SEL sel, BOOL isClassMethod) {
    // -originalObject belongs to Metal's tool and capture wrappers (as for the device in plugin.m): AppleMetalOpenGLRenderer asks respondsToSelector: and then talks to the answer, so
    // a stub answering nil sent its texture bindings to nil (2026-11-21). Not answering it makes the caller use the object itself.
    if (sel == sel_registerName("originalObject")) return NO;
    // MTLIOAccelTexture / MTLIOAccelResource do not respond to -length (only MTLBuffer does).
    // QuartzCore probes respondsToSelector:@selector(length) on resources; installing a zero stub
    // falsely reports RedNaviMTLTexture as buffer-like with length 0.
    if (!isClassMethod && target == [RedNaviMTLTexture class] && sel == @selector(length)) return NO;
    const char *types = isClassMethod ? NULL : rn_selector_types(sel);
    const char *r = types ? types : "Q16@0:8";
    while (*r == 'r' || *r == 'n' || *r == 'N' || *r == 'o' || *r == 'O' || *r == 'R' || *r == 'V') r++;
    // An aggregate or vector can require a distinct return convention.
    if (types && (!*r || !strchr("vcCsSiIlLqQB@#:^*fd", *r))) {
        rn_log("rn_stub class=%s selector=%s audited=0: unsupported return encoding %s",
            class_getName(target), sel_getName(sel), r);
        return NO;
    }
    IMP imp = (r[0] == 'f') ? (IMP)rn_stub_float : (r[0] == 'd') ? (IMP)rn_stub_double : (IMP)rn_stub_int;
    class_addMethod(isClassMethod ? object_getClass(target) : target, sel, imp, types ? types : "Q16@0:8");
    const char *nm = sel_getName(sel);
    int audited = 0;
    for (unsigned i = 0; i < sizeof(rn_audited_stubs) / sizeof(rn_audited_stubs[0]); i++)
        if (!strcmp(nm, rn_audited_stubs[i])) { audited = 1; break; }
    rn_log("rn_stub class=%s selector=%s audited=%d: no implementation, answering zero%s",
        class_getName(target), nm, audited, types ? "" : " (no protocol declares it)");
    return YES;
}
BOOL rn_resolve_device_selector(Class cls, SEL sel, BOOL isClassMethod) {
    return rn_resolve_default_for(cls, sel, isClassMethod);
}
static BOOL rn_resolve_default(id self, SEL _cmd, SEL sel) {
    return rn_resolve_default_for((Class)self, sel, NO);
}
static void rn_add_default_resolver(Class c) { class_addMethod(object_getClass(c), @selector(resolveInstanceMethod:), (IMP)rn_resolve_default, "c@::"); }

@interface RNRenderTimestamp : NSObject {
@public
    RedNaviMTLBuffer *buffer;
    uint64_t offset;
    uint32_t afterDraws;
    rn_vk_render_timestamp_stage stage;
}
@end
@implementation RNRenderTimestamp
@end

@class RedNaviMTLRasterizationRateMap;
@class RNTileStageState;
@class RNTileDispatch;

// A render pass: its colour attachments with their load actions and the draws, run when the command buffer is committed.
@interface RNRenderPass : NSObject {
@public
    RedNaviMTLTexture *tex[8];
    RedNaviMTLTexture *resolve[8];
    RedNaviMTLTexture *resolveCandidate[8];          // resolve texture from descriptor (used if deferred storeAction chooses resolve)
    MTLStoreAction colorStoreAction[8];
    RedNaviMTLTexture *depthTexture;
    RedNaviMTLTexture *depthResolveTexture;
    RedNaviMTLTexture *depthResolveCandidate, *stencilResolveCandidate;   // per plane: the descriptor's resolve texture of that plane
    BOOL resolveSameTarget;                          // both planes name the same resolve texture, level, slice and plane
    MTLMultisampleDepthResolveFilter depthFilter;
    MTLMultisampleStencilResolveFilter stencilFilter;
    MTLStoreActionOptions colorOptions[8], depthOptions, stencilOptions;   // the current store action options (a setter overwrites, None clears)
    BOOL hasCustomPositions;                         // the descriptor carries a custom sample position array
    uint32_t samplePositionCount;
    float samplePositions[16][2];
    RedNaviMTLRasterizationRateMap *vrsRateMap;
    NSString *finalProblem;                          // what is wrong with the final load/store/resolve configuration, reported when the encoder ends
    MTLStoreAction depthStoreAction, stencilStoreAction;
    BOOL hasDepthAttachment, hasStencilAttachment;
    RedNaviMTLTexture *splitDepthTex, *splitStencilTex;
    BOOL splitDepthLoad, splitStencilLoad, splitDepthStore, splitStencilStore;
    rn_vk_depth_target depth;
    BOOL clear[8], dontCare[8], store[8];
    BOOL depthLoad;
    float clearColor[8][4];
    unsigned nt;
    RedNaviMTLTexture *depthTex;                     // legacy alias
    BOOL clearDepth, clearStencil;
    float depthValue;
    uint32_t stencilValue;
    RedNaviMTLBuffer *visibilityBuffer;
    rn_vk_visibility_policy visibilityPolicy;
    BOOL supportsColorAttachmentMapping;
    uint32_t attachmentlessW, attachmentlessH, attachmentlessSamples;
    uint32_t areaW, areaH;                           // renderTargetWidth/Height when smaller than attachments (0 = full attachment)
    RNDraw *draws;
    uint32_t drawCount, drawCap;
    RNByteSlab *byteSlabs;
    NSMutableArray *retained;
    const void *seenPtrs[64];
    uint32_t seenCount;
    const void *lastRetained;
    CFMutableSetRef retainedSet;
    NSMutableArray *postCounterOps;                  // end-of-pass timestamp samples
    NSMutableArray<RNRenderTimestamp *> *timestamps;
    NSMutableArray *icbRangeReads;
    BOOL hasICBDraws;
    BOOL singlePsoValid;
    __unsafe_unretained RedNaviMTLRenderPipelineState *singlePso;
}
@end
typedef struct {
    RNDraw *buf;
    uint32_t cap;
} RNDrawBufEntry;
static os_unfair_lock g_drawPoolLock = OS_UNFAIR_LOCK_INIT;
static RNDrawBufEntry g_drawPool[32];
static unsigned g_drawPoolCount;

@implementation RNRenderPass
- (void)dealloc {
    if (draws) {
        if (drawCap >= 16 && drawCap <= 4096) {
            os_unfair_lock_lock(&g_drawPoolLock);
            if (g_drawPoolCount < 32) {
                g_drawPool[g_drawPoolCount++] = (RNDrawBufEntry){draws, drawCap};
                draws = NULL;
            }
            os_unfair_lock_unlock(&g_drawPoolLock);
        }
        if (draws) free(draws);
    }
    rn_slab_free(byteSlabs);
    if (retainedSet) CFRelease(retainedSet);
}
@end

static rn_vk_render *rn_mesh_render_for_draw(RedNaviMTLRenderPipelineState *p, const RNDraw *d,
        const rn_vk_color_layout *colors);

static rn_vk_render *rn_render_pipeline_for_draw(RNRenderPass *__unsafe_unretained pass, const RNDraw *draw) {
    RedNaviMTLRenderPipelineState *__unsafe_unretained pipeline = draw->pso;
    BOOL dynamicStride = pipeline->dynamicVstride;
    for (unsigned i = 0; !dynamicStride && i < pipeline->nvlayout; i++)
        dynamicStride = (draw->vstrideMask & (1u << pipeline->vlayout[i].binding)) != 0;
    const BOOL mapped = (draw->colorAttachmentMapping & RN_DRAW_MAPPED_COLORS) != 0;
    const int passDepthFmt = pass->depthTexture ? rn_vk_format_of(pass->depthTexture->pf) : 0;
    BOOL compatLayout = mapped;
    if (!compatLayout && !pipeline->isMesh && !pipeline->attachmentless &&
        (pass->nt > pipeline->nt || (passDepthFmt != 0 && pipeline->depthFormat == 0))) {
        BOOL ok = (pass->nt >= pipeline->nt);
        for (unsigned i = 0; ok && i < pipeline->nt; i++) {
            const int pf = pass->tex[i] ? rn_vk_format_of(pass->tex[i]->pf) : 0;
            if (pipeline->tfmt[i] && pipeline->tfmt[i] != pf) ok = NO;
        }
        compatLayout = ok;
    }
    rn_vk_color_layout colors = {0};
    if (compatLayout) {
        colors.mapping = mapped ? (draw->colorAttachmentMapping & RN_VK_COLOR_MAP_MASK) : RN_VK_COLOR_MAP_IDENTITY;
        colors.count = pass->nt;
        for (unsigned i = 0; i < pass->nt; i++)
            if (pass->tex[i]) colors.formats[i] = rn_vk_format_of(pass->tex[i]->pf);
        if (passDepthFmt && !pipeline->depthFormat)
            colors.depth_stencil_format = passDepthFmt;
    }
    if (pipeline->isMesh) return rn_mesh_render_for_draw(pipeline, draw, mapped ? &colors : NULL);
    const BOOL useSampleLocs = pass->samplePositionCount > 0;
    const BOOL useVrs = pass->vrsRateMap != nil;
    return [pipeline renderForPrimitive:draw->prim cull:draw->cull clockwise:draw->clockwise
        depthClamp:draw->depthClamp polygonLine:draw->polygonLine provokingLast:draw->provokingLast
        multiViewport:draw->nviewports > 1 || draw->nscissors > 1 dynamicVstride:dynamicStride
        depthBoundsTest:draw->hasDepthBounds && !(draw->depthBounds[0] == 0.0f && draw->depthBounds[1] == 1.0f)
        customSampleLocs:useSampleLocs hasShadingRate:useVrs
        depth:&draw->depth colors:compatLayout ? &colors : NULL];
}

static inline void rn_pass_retain(RNRenderPass *__unsafe_unretained pass, id __unsafe_unretained obj) {
    if (!obj) return;
    const void *p = (__bridge const void *)obj;
    if (pass->lastRetained == p) return;
    if (!pass->retainedSet) {
        for (uint32_t i = 0; i < pass->seenCount; i++) {
            if (pass->seenPtrs[i] == p) { pass->lastRetained = p; return; }
        }
        if (pass->seenCount < 64u) pass->seenPtrs[pass->seenCount++] = p;
        else {
            // Promote the whole identity index; retained remains the sole owner.
            pass->retainedSet = CFSetCreateMutable(kCFAllocatorDefault, 0, NULL);
            if (pass->retainedSet)
                for (uint32_t i = 0; i < pass->seenCount; i++) CFSetAddValue(pass->retainedSet, pass->seenPtrs[i]);
        }
    }
    if (pass->retainedSet) {
        if (CFSetContainsValue(pass->retainedSet, p)) { pass->lastRetained = p; return; }
        CFSetAddValue(pass->retainedSet, p);
    }
    if (!pass->retained) pass->retained = [[NSMutableArray alloc] initWithCapacity:16];
    [pass->retained addObject:obj];
    pass->lastRetained = p;
}

static inline RNDraw *rn_pass_append_draw(RNRenderPass *__unsafe_unretained pass) {
    if (pass->drawCount == pass->drawCap) {
        if (!pass->draws) {
            RNDraw *pooled = NULL;
            uint32_t pooledCap = 0;
            os_unfair_lock_lock(&g_drawPoolLock);
            if (g_drawPoolCount) {
                // Pop the largest pooled buffer so repeated multi-draw passes avoid reallocs.
                unsigned best = 0;
                for (unsigned i = 1; i < g_drawPoolCount; i++)
                    if (g_drawPool[i].cap > g_drawPool[best].cap) best = i;
                pooled = g_drawPool[best].buf;
                pooledCap = g_drawPool[best].cap;
                g_drawPool[best] = g_drawPool[--g_drawPoolCount];
            }
            os_unfair_lock_unlock(&g_drawPoolLock);
            if (pooled) {
                pass->draws = pooled;
                pass->drawCap = pooledCap;
            } else {
                uint32_t next = pass->drawCap ? pass->drawCap * 2u : 16u;
                RNDraw *grown = realloc(pass->draws, (size_t)next * sizeof(*grown));
                if (!grown) return NULL;
                pass->draws = grown;
                pass->drawCap = next;
            }
        } else {
            uint32_t next = pass->drawCap ? pass->drawCap * 2u : 16u;
            RNDraw *grown = realloc(pass->draws, (size_t)next * sizeof(*grown));
            if (!grown) return NULL;
            pass->draws = grown;
            pass->drawCap = next;
        }
    }
    RNDraw *draw = &pass->draws[pass->drawCount++];
    draw->icb = nil;
    draw->icbSlot = 0;
    draw->resolvedPipe = NULL;
    return draw;
}

@class RedNaviMTLCommandBuffer;

// The execution status of one encoder for MTLCommandBufferErrorOptionEncoderExecutionStatus: its label, its debug signposts, and the records it added to the command
// buffer ([first, end)), from which the command buffer derives the state once it has failed (-[RedNaviMTLCommandBuffer encoderInfoStates]).
@interface RNEncoderInfo : NSObject <MTLCommandBufferEncoderInfo> {
@public
    NSString *label_;
    NSMutableArray<NSString *> *signposts;
    NSUInteger first, end;
    BOOL ended;
    MTLCommandEncoderErrorState state;
}
- (void)signpost:(NSString *)string;
@end
@implementation RNEncoderInfo
- (NSString *)label { return label_ ?: @""; }
- (NSArray<NSString *> *)debugSignposts { @synchronized (self) { return signposts ? [signposts copy] : @[]; } }
- (MTLCommandEncoderErrorState)errorState { return state; }
- (void)signpost:(NSString *)string {
    if (!string) return;
    @synchronized (self) { if (!signposts) signposts = [NSMutableArray new]; [signposts addObject:[string copy]]; }
}
@end
// The shader logs of a command buffer: this plug-in runs no shader validation, so the container is always empty.
@interface RNLogContainer : NSObject <MTLLogContainer>
@end
@implementation RNLogContainer
- (NSUInteger)countByEnumeratingWithState:(NSFastEnumerationState *)state objects:(id __unsafe_unretained _Nullable [])buffer count:(NSUInteger)len { return 0; }
@end

@interface RedNaviMTLComputeCommandEncoder : NSObject {
    RedNaviMTLCommandBuffer *cb;
    RedNaviMTLComputePipelineState *pso;
    uint32_t bufMask, bytesMask, tgMask, accelMask;
    rn_tex_mask texMask;
    uint16_t sampMask;
    RedNaviMTLBuffer *bufs[RN_MTL_MAX_BUFFERS];
    uint64_t offs[RN_MTL_MAX_BUFFERS];
    const void *bytesPtr[RN_MTL_MAX_BUFFERS];
    uint32_t bytesLen[RN_MTL_MAX_BUFFERS];
    RNByteSlabOwner *bytesOwner;
    RedNaviMTLTexture *texs[RN_MTL_MAX_TEXTURES];
    RedNaviMTLSamplerState *samps[RN_MTL_MAX_SAMPLERS];
    RedNaviMTLAccelerationStructure *accels[RN_MTL_MAX_BUFFERS];
    BOOL hasSampLod[RN_MTL_MAX_SAMPLERS];
    float sampLodMin[RN_MTL_MAX_SAMPLERS], sampLodMax[RN_MTL_MAX_SAMPLERS];
    uint32_t tgBytes[RN_MTL_MAX_THREADGROUP];
    uint8_t push[128];
    uint32_t pushLen;
    MTLRegion stageInRegion;
    BOOL hasStageInRegion;
@public
    NSMutableArray *postCounterOps;
    MTLDispatchType dispatchType_;              // as the encoder was asked for; the dispatches run in encoding order either way
    RNEncoderInfo *info;                        // with the command buffer's encoder execution status option
@protected
    NSString *label_;
    BOOL ended;
}
- (instancetype)initWithCommandBuffer:(RedNaviMTLCommandBuffer *)c;
@end


// ---------------------------------------------------------------------------------------------------------------------------------------- events
#if __has_include(<os/os_sync_wait_on_address.h>)
#include <os/os_sync_wait_on_address.h>
#endif

static BOOL rn_event_address_wait_enabled(void) {
    static BOOL enabled;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
#if __has_include(<os/os_sync_wait_on_address.h>)
        if (@available(macOS 14.4, *)) {
            const char *v = getenv("RN_MTL_EVENT_ADDRESS_WAIT");
            enabled = !v || strcmp(v, "0") != 0;
        }
#endif
    });
    return enabled;
}

typedef struct {
    _Atomic uint64_t value;  // The first word is the shared-event ABI.
    _Atomic uint32_t generation;
    atomic_bool exported;
} RNEventState;

static const uint64_t rn_shared_event_poll_ns = 16 * NSEC_PER_MSEC;

static void rn_wake_event(RNEventState *state, BOOL shared) {
    atomic_fetch_add(&state->generation, 1);
#if __has_include(<os/os_sync_wait_on_address.h>)
    if (@available(macOS 14.4, *)) {
        os_sync_wake_by_address_all(&state->generation, sizeof(state->generation),
            shared ? OS_SYNC_WAKE_BY_ADDRESS_SHARED : OS_SYNC_WAKE_BY_ADDRESS_NONE);
    }
#endif
}

static BOOL rn_wait_event_generation(RNEventState * _Nonnull state, uint32_t generation, uint64_t timeoutNS, BOOL shared) {
#if __has_include(<os/os_sync_wait_on_address.h>)
    if (rn_event_address_wait_enabled()) {
        if (@available(macOS 14.4, *)) {
            int ret = os_sync_wait_on_address_with_timeout(&state->generation, generation, sizeof(state->generation),
                shared ? OS_SYNC_WAIT_ON_ADDRESS_SHARED : OS_SYNC_WAIT_ON_ADDRESS_NONE,
                OS_CLOCK_MACH_ABSOLUTE_TIME, timeoutNS);
            return ret >= 0 || errno == EINTR || errno == ETIMEDOUT;
        }
    }
#endif
    return NO;
}

static BOOL rn_wait_event(RNEventState *state, uint64_t value, uint64_t timeoutMS, BOOL shared) {
    const uint64_t start = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    const uint64_t budget = timeoutMS <= UINT64_MAX / NSEC_PER_MSEC ? timeoutMS * NSEC_PER_MSEC : UINT64_MAX;
    for (;;) {
        uint32_t generation = atomic_load(&state->generation);
        if (atomic_load(&state->value) >= value) return YES;
        uint64_t elapsed = clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - start;
        if (elapsed >= budget) return NO;
        // Older plug-ins store to the same shared word without waking its waiters.
        uint64_t remaining = budget - elapsed;
        if (atomic_load(&state->exported)) remaining = MIN(remaining, rn_shared_event_poll_ns);
        if (!rn_wait_event_generation(state, generation, remaining, shared)) usleep(200);
    }
}

@interface RedNaviSharedEventHandle : MTLSharedEventHandle <NSSecureCoding> {
@public
    NSString *shmName;
    NSString *label_;
}
@end
@implementation RedNaviSharedEventHandle
+ (BOOL)supportsSecureCoding { return YES; }
- (NSString *)label { return label_; }
- (void)encodeWithCoder:(NSCoder *)c { [c encodeObject:shmName forKey:@"shm"]; [c encodeObject:label_ forKey:@"label"]; }
- (instancetype)initWithCoder:(NSCoder *)c {
    if ((self = [super init])) { shmName = [c decodeObjectOfClass:[NSString class] forKey:@"shm"]; label_ = [c decodeObjectOfClass:[NSString class] forKey:@"label"]; }
    return self;
}
@end

@interface RNEventListener : NSObject {
@public
    uint64_t value;
    dispatch_queue_t queue;
    MTLSharedEventNotificationBlock block;
}
@end
@implementation RNEventListener
@end

@interface RedNaviMTLSharedEvent : NSObject {
@public
    id<MTLDevice> dev;
    NSString *label_;
    NSString *shmName;
    RNEventState *state;
    IOSurfaceRef backingSurface;
    BOOL owner;
    BOOL localOnly;
    BOOL deviceOnly;  // newEvent, distinct from a shared event without a shareable handle
    os_unfair_lock listenerLock;
    NSMutableArray<RNEventListener *> *listeners;
    BOOL crossProcWaiterArmed;
}
- (instancetype)initWithDevice:(id<MTLDevice>)d shmName:(NSString *)name create:(BOOL)create;
- (instancetype)initLocalWithDevice:(id<MTLDevice>)d;
- (void)signalValueAtLeast:(uint64_t)v;
- (BOOL)waitFor:(uint64_t)value timeoutMS:(uint64_t)ms;
@end
@implementation RedNaviMTLSharedEvent
+ (void)load { class_addProtocol(self, @protocol(MTLSharedEvent)); class_addProtocol(self, @protocol(MTLEvent)); }
- (instancetype)initLocalWithDevice:(id<MTLDevice>)d {
    if (!(self = [super init])) return nil;
    void *p = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    if (p == MAP_FAILED) return nil;
    state = p; localOnly = YES; deviceOnly = YES; owner = YES; dev = d;
    listenerLock = OS_UNFAIR_LOCK_INIT;
    return self;
}
- (instancetype)initWithDevice:(id<MTLDevice>)d shmName:(NSString *)name create:(BOOL)create {
    if (!(self = [super init])) return nil;
    static _Atomic unsigned counter;
    if (!create && [name hasPrefix:@"iosurf:"]) {
        const uint32_t sid = (uint32_t)strtoul(name.UTF8String + 7, NULL, 10);
        IOSurfaceRef io = sid ? IOSurfaceLookup(sid) : NULL;
        if (io && IOSurfaceGetAllocSize(io) >= 4096 && IOSurfaceLock(io, 0, NULL) == kIOReturnSuccess) {
            void *p = IOSurfaceGetBaseAddress(io);
            if (p) {
                backingSurface = io;
                state = (RNEventState *)p;
                shmName = [name copy];
                owner = NO;
                dev = d;
                listenerLock = OS_UNFAIR_LOCK_INIT;
                if (!atomic_exchange(&state->exported, true)) rn_wake_event(state, YES);
                return self;
            }
            IOSurfaceUnlock(io, 0, NULL);
        }
        if (io) CFRelease(io);
        return nil;
    }
    if (create) name = [NSString stringWithFormat:@"/rnev.%d.%u", getpid(), atomic_fetch_add(&counter, 1)];
    const int fd = name ? shm_open(name.UTF8String, create ? (O_CREAT | O_EXCL | O_RDWR) : O_RDWR, 0600) : -1;
    if (fd < 0) {
        if (create) {
            // App Sandbox blocks shm_open; fall back to a 4 KiB IOSurface shared by IOSurfaceID
            // so cross-process MTLSharedEvent still works across sandboxed macOS apps.
            NSDictionary *props = @{
                (id)kIOSurfaceWidth : @1024,
                (id)kIOSurfaceHeight : @1,
                (id)kIOSurfaceBytesPerElement : @4,
                (id)kIOSurfaceBytesPerRow : @4096,
                (id)kIOSurfaceAllocSize : @4096,
                (id)kIOSurfacePixelFormat : @(0x42475241u),
            };
            IOSurfaceRef io = IOSurfaceCreate((__bridge CFDictionaryRef)props);
            if (io && IOSurfaceLock(io, 0, NULL) == kIOReturnSuccess) {
                void *p = IOSurfaceGetBaseAddress(io);
                const uint32_t sid = IOSurfaceGetID(io);
                if (p && sid) {
                    memset(p, 0, 4096);
                    backingSurface = io;
                    state = (RNEventState *)p;
                    shmName = [NSString stringWithFormat:@"iosurf:%u", sid];
                    owner = YES;
                    localOnly = NO;
                    dev = d;
                    listenerLock = OS_UNFAIR_LOCK_INIT;
                    return self;
                }
                IOSurfaceUnlock(io, 0, NULL);
            }
            if (io) CFRelease(io);
            static atomic_uint sandboxFallbackLogged;
            if (atomic_fetch_add(&sandboxFallbackLogged, 1) < 4)
                rn_log("shared event %s: shm_open failed (%d), falling back to process-local event (sandbox)", name.UTF8String, errno);
            void *p = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
            if (p == MAP_FAILED) return nil;
            state = p; localOnly = YES; owner = YES; dev = d;
            listenerLock = OS_UNFAIR_LOCK_INIT;
            return self;
        }
        rn_log("shared event %s: shm_open failed (%d)", name ? name.UTF8String : "(nil)", errno);
        return nil;
    }
    if (create && ftruncate(fd, 4096) != 0) { close(fd); shm_unlink(name.UTF8String); return nil; }
    void *p = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    close(fd);
    if (p == MAP_FAILED) { if (create) shm_unlink(name.UTF8String); return nil; }
    state = p; shmName = name; owner = create; dev = d;
    listenerLock = OS_UNFAIR_LOCK_INIT;
    if (!create && !atomic_exchange(&state->exported, true)) rn_wake_event(state, YES);
    return self;
}
- (void)dealloc {
    if (backingSurface) {
        IOSurfaceUnlock(backingSurface, 0, NULL);
        CFRelease(backingSurface);
        backingSurface = NULL;
        state = NULL;
    } else if (state) {
        munmap(state, 4096);
    }
    if (owner && !localOnly && shmName && ![shmName hasPrefix:@"iosurf:"]) shm_unlink(shmName.UTF8String);
}
- (id<MTLDevice>)device { return dev; }
- (NSString *)label { return label_; }
- (void)setLabel:(NSString *)l { label_ = [l copy]; }
- (uint64_t)signaledValue { return atomic_load(&state->value); }
- (void)drainListenersForValue:(uint64_t)cur {
    NSMutableArray<RNEventListener *> *ready = nil;
    os_unfair_lock_lock(&listenerLock);
    for (NSUInteger i = 0; i < listeners.count; ) {
        RNEventListener *entry = listeners[i];
        if (entry->value <= cur) {
            if (!ready) ready = [NSMutableArray new];
            [ready addObject:entry];
            [listeners removeObjectAtIndex:i];
        } else {
            i++;
        }
    }
    os_unfair_lock_unlock(&listenerLock);
    for (RNEventListener *entry in ready) {
        dispatch_async(entry->queue, ^{ entry->block((id<MTLSharedEvent>)self, cur); });
    }
}
- (void)ensureCrossProcWaiter {
    os_unfair_lock_lock(&listenerLock);
    const BOOL shouldArm = !crossProcWaiterArmed && listeners.count > 0;
    if (shouldArm) crossProcWaiterArmed = YES;
    os_unfair_lock_unlock(&listenerLock);
    if (!shouldArm) return;
    __weak RedNaviMTLSharedEvent *weakEvent = self;
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INTERACTIVE, 0), ^{
        for (;;) {
            @autoreleasepool {
                // Keep the shared mapping alive for this wait, even if the
                // caller releases its last reference on another thread.
                __attribute__((objc_precise_lifetime)) RedNaviMTLSharedEvent *event = weakEvent;
                if (!event) return;
                // Snapshot the wake word before the value so a concurrent
                // publication either appears here or breaks the address wait.
                const uint32_t generation = atomic_load(&event->state->generation);
                [event drainListenersForValue:event.signaledValue];

                os_unfair_lock_lock(&event->listenerLock);
                const BOOL hasListeners = event->listeners.count > 0;
                if (!hasListeners) event->crossProcWaiterArmed = NO;
                os_unfair_lock_unlock(&event->listenerLock);
                if (!hasListeners) return;

                // Check every peer publication against the current listener
                // list, including listeners registered while the worker waits.
                // Recheck periodically for peers that only update the value.
                if (!rn_wait_event_generation(event->state, generation, rn_shared_event_poll_ns, YES))
                    usleep(rn_shared_event_poll_ns / NSEC_PER_USEC);
            }
        }
    });
}
- (void)setSignaledValue:(uint64_t)v {
    // MTLSharedEvent is a timeline: a CPU write that does not advance the
    // value is ignored, exactly as a signal encoded after later GPU work is.
    [self signalValueAtLeast:v];
}
- (void)signalValueAtLeast:(uint64_t)v {
    uint64_t cur = atomic_load_explicit(&state->value, memory_order_acquire);
    while (cur < v && !atomic_compare_exchange_weak_explicit(&state->value, &cur, v, memory_order_release, memory_order_acquire)) {}
    if (cur < v) {
        rn_wake_event(state, !localOnly);
        [self drainListenersForValue:v];
    }
}
- (BOOL)waitFor:(uint64_t)value timeoutMS:(uint64_t)ms {
    return rn_wait_event(state, value, ms, !localOnly);
}
- (BOOL)waitUntilSignaledValue:(uint64_t)value timeoutMS:(uint64_t)milliseconds { return [self waitFor:value timeoutMS:milliseconds]; }
- (void)notifyListener:(MTLSharedEventListener *)listener atValue:(uint64_t)value block:(MTLSharedEventNotificationBlock)block {
    dispatch_queue_t q = listener.dispatchQueue ?: dispatch_get_global_queue(QOS_CLASS_DEFAULT, 0);
    MTLSharedEventNotificationBlock b = [block copy];
    if (!b) return;
    uint64_t cur = atomic_load_explicit(&state->value, memory_order_acquire);
    if (cur >= value) {
        dispatch_async(q, ^{ b((id<MTLSharedEvent>)self, cur); });
        return;
    }
    RNEventListener *entry = [RNEventListener new];
    entry->value = value;
    entry->queue = q;
    entry->block = b;
    os_unfair_lock_lock(&listenerLock);
    if (!listeners) listeners = [NSMutableArray new];
    [listeners addObject:entry];
    os_unfair_lock_unlock(&listenerLock);
    cur = atomic_load_explicit(&state->value, memory_order_acquire);
    if (cur >= value) {
        [self drainListenersForValue:cur];
    } else if (atomic_load_explicit(&state->exported, memory_order_acquire)) {
        [self ensureCrossProcWaiter];
    }
}
- (MTLSharedEventHandle *)newSharedEventHandle {
    if (localOnly || !shmName) return nil;
    if (!atomic_exchange(&state->exported, true)) rn_wake_event(state, YES);
    [self ensureCrossProcWaiter];
    RedNaviSharedEventHandle *h = [RedNaviSharedEventHandle new];
    h->shmName = shmName; h->label_ = label_;
    return h;
}
@end

// ---------------------------------------------------------------------------------------------------------------------------------------- counters / timestamps
@interface RedNaviMTLCounter : NSObject <MTLCounter> {
@public
    NSString *name_;
}
@end
@implementation RedNaviMTLCounter
- (NSString *)name { return name_; }
@end

@interface RedNaviMTLCounterSet : NSObject <MTLCounterSet> {
@public
    NSString *name_;
    NSArray<id<MTLCounter>> *counters_;
}
@end
@implementation RedNaviMTLCounterSet
- (NSString *)name { return name_; }
- (NSArray<id<MTLCounter>> *)counters { return counters_; }
@end

@interface RedNaviMTLCounterSampleBuffer : NSObject <MTLCounterSampleBuffer> {
@public
    rn_vk_counter_pool *pool;
    id<MTLDevice> dev;
    NSString *label_;
    NSUInteger sampleCount_;
}
- (instancetype)initWithDevice:(id<MTLDevice>)d descriptor:(MTLCounterSampleBufferDescriptor *)desc error:(NSError **)error;
- (instancetype)initWithDevice:(id<MTLDevice>)d sampleCount:(NSUInteger)sampleCount label:(NSString *)label error:(NSError **)error;
@end
@implementation RedNaviMTLCounterSampleBuffer
+ (void)load { class_addProtocol(self, @protocol(MTLCounterSampleBuffer)); }
- (instancetype)initWithDevice:(id<MTLDevice>)d descriptor:(MTLCounterSampleBufferDescriptor *)desc error:(NSError **)error {
    return [self initWithDevice:d sampleCount:desc.sampleCount label:desc.label error:error];
}
- (instancetype)initWithDevice:(id<MTLDevice>)d sampleCount:(NSUInteger)sampleCount label:(NSString *)label error:(NSError **)error {
    if (error) *error = nil;
    if (!(self = [super init])) return nil;
    rn_vk *vk = rn_vk_shared();
    if (!vk || !sampleCount || sampleCount > UINT32_MAX) {
        if (error) *error = [NSError errorWithDomain:@"RedNaviMTL" code:1 userInfo:@{NSLocalizedDescriptionKey: @"invalid counter sample buffer descriptor"}];
        return nil;
    }
    pool = rn_vk_counter_pool_create(vk, (uint32_t)sampleCount);
    if (!pool) {
        if (error) *error = [NSError errorWithDomain:@"RedNaviMTL" code:2 userInfo:@{NSLocalizedDescriptionKey: @"GPU timestamp query pool creation failed"}];
        return nil;
    }
    dev = d;
    sampleCount_ = sampleCount;
    label_ = [label copy];
    return self;
}
- (void)dealloc { if (pool) rn_vk_counter_pool_destroy(rn_vk_shared(), pool); }
- (id<MTLDevice>)device { return dev; }
- (NSString *)label { return label_; }
- (NSUInteger)sampleCount { return sampleCount_; }
- (NSData *)resolveCounterRange:(NSRange)range {
    rn_vk *vk = rn_vk_shared();
    if (!vk || !pool || !range.length || range.location >= sampleCount_ || range.length > sampleCount_ - range.location) return nil;
    NSMutableData *out = [NSMutableData dataWithLength:range.length * sizeof(uint64_t)];
    if (!out) return nil;
    if (!rn_vk_counter_pool_read(vk, pool, (uint32_t)range.location, (uint32_t)range.length, (uint64_t *)out.mutableBytes)) return nil;
    return out;
}
@end

@interface RNCounterOp : NSObject {
@public
    int kind;                                // 0: write timestamp, 1: resolve counters to buffer
    RedNaviMTLCounterSampleBuffer *csb;
    uint32_t index;
    uint32_t count;
    BOOL bottomOfPipe;
    RedNaviMTLBuffer *dst;
    uint64_t dstOffset;
}
@end
@implementation RNCounterOp
@end

// A record of a command buffer: signal an event or wait for it.
@interface RNEventOp : NSObject {
@public
    RedNaviMTLSharedEvent *event;
    uint64_t value;
    BOOL wait;
}
@end
@implementation RNEventOp
@end

// Each update owns a separate completion ticket. A second update must not
// satisfy a wait that was encoded for an earlier producer.
@interface RNFenceTicket : NSObject
- (BOOL)isSignaled;
- (void)signal;
- (BOOL)wait;
@end

@implementation RNFenceTicket {
    NSCondition *condition;
    RNEventState completion;
}
- (BOOL)isSignaled { return atomic_load_explicit(&completion.value, memory_order_acquire) != 0; }
- (instancetype)init {
    if ((self = [super init]) && !rn_event_address_wait_enabled()) condition = [NSCondition new];
    return self;
}
- (void)signal {
    if (!condition) {
        atomic_store(&completion.value, 1);
        rn_wake_event(&completion, NO);
        return;
    }
    [condition lock];
    atomic_store(&completion.value, 1);
    [condition broadcast];
    [condition unlock];
}
- (BOOL)wait {
    if (!condition) return rn_wait_event(&completion, 1, 10000, NO);
    NSDate *deadline = [NSDate dateWithTimeIntervalSinceNow:10];
    [condition lock];
    while (!atomic_load(&completion.value) && [condition waitUntilDate:deadline]) {}
    BOOL result = atomic_load(&completion.value) != 0;
    [condition unlock];
    return result;
}
@end

@interface RedNaviMTLFence : NSObject <MTLFence>
@property (nonatomic, readonly) id<MTLDevice> device;
@property (copy, nonatomic) NSString *label;
- (instancetype)initWithDevice:(id<MTLDevice>)device;
- (RNFenceTicket *)ticketForWait:(BOOL)wait;
@end

@implementation RedNaviMTLFence {
    RNFenceTicket *latest;
}
- (instancetype)initWithDevice:(id<MTLDevice>)device { if ((self = [super init])) _device = device; return self; }
- (RNFenceTicket *)ticketForWait:(BOOL)wait {
    @synchronized(self) {
        if (!wait) latest = [RNFenceTicket new];
        return latest;
    }
}
@end

@interface RNFenceOp : NSObject {
@public
    RNFenceTicket *ticket;
    BOOL wait;
    BOOL barrierOnly;
}
@end
@implementation RNFenceOp
@end

static RNFenceOp *rn_fence_op(id<MTLDevice> device, id<MTLFence> fence, BOOL wait) {
    RNFenceOp *op = [RNFenceOp new];
    op->wait = wait;
    if ([fence isKindOfClass:[RedNaviMTLFence class]] && fence.device == device)
        op->ticket = [(RedNaviMTLFence *)fence ticketForWait:wait];
    return op;
}

@protocol RNResidencyQueue <NSObject>
- (NSArray *)committedResidencySnapshots;
@end

@interface RedNaviMTLCommandBuffer : NSObject {
@public
    id<MTLCommandQueue> queue;
    id<MTLDevice> dev;
    NSMutableArray *records;                    // RNDispatch and RNRenderPass in the order they were encoded
    NSMutableArray *completed, *scheduled;
    NSMutableArray *presents;                   // drawables to present once the command buffer is done (CAMetalLayer)
    atomic_ulong st;
    RedNaviMTLTexture *legacyFrame;             // the last stored frame for scanout surface 0
    BOOL ran;                                   // the body has started
    BOOL handlersRun;                           // the completed handlers have been called
    BOOL useCounted;                            // rednavi-usecount: the surfaces of queuedTex had their use count raised at the commit
    NSArray *queuedTex;                       // the textures counted as in use from the commit until the body has run (rn_tex_wait_idle)
    NSError *err;
    NSString *label_;
    dispatch_queue_t executionQueue;
    dispatch_queue_t completionHandlers;
    dispatch_group_t scheduling, completion, scheduledHandlersDone, completedHandlersDone;
    os_unfair_lock stateLock;
    _Atomic uint32_t stateBits;                 // bit 0: submitted, bit 1: scheduledDone, bit 2: completedDone, bit 3: externalHandoff
    void (^retireThunk)(void);
    _Atomic uint32_t retireClaimed;
    _Atomic uint32_t asyncScanoutHandedOff;     // 1 when direct scanout lease was handed off with RN_DCN_FINISH_PENDING_GPU
    os_unfair_lock *inlineQueueLock;
    _Atomic uint32_t *inlineQueuePending;
    RNByteSlab *computeByteSlabs;
    BOOL submitted, scheduledPublished;
    atomic_bool usesIndirectCommands; // parallel render children may encode ICBs
    uint64_t commitStart;
    CFTimeInterval kernelStartTime_, kernelEndTime_, gpuStartTime_, gpuEndTime_;
    NSMutableDictionary *userDict_;             // MPS keeps its per-command-buffer state here
    NSArray *residencySnapshots;               // immutable allocation arrays retained through retirement, including quarantine
    NSMutableSet *residencySets_;               // Metal 3.2 command-buffer residency sets
    NSMutableArray *usedResources;              // resources/heaps retained via useResource:/useHeap: through completion
    NSMutableSet *usedWriteTextures;            // textures marked MTLResourceUsageWrite via useResource:
    // MTLCommandBufferErrorOptionEncoderExecutionStatus: where the command buffer was when it first failed, kept to tell each encoder's state afterwards.
    MTLCommandBufferErrorOption errorOptions_;
    NSMutableArray<RNEncoderInfo *> *encoderInfos;
    RNEncoderInfo *openInfo, *failInfo;         // the encoder being encoded; the one that was open at a failure while encoding
    int execPhase, failPhase;                   // 0 encoding, 1 committed and nothing run yet, 2 running the record execIndex, 3 after the last record; failPhase -1: no failure
    NSUInteger execIndex, batchFirst;           // the record being run; the first record of the render submission that is still open (NSNotFound: none)
    NSUInteger failIndex, failBatchFirst, tailFirst;   // the two above at the failure; the first record still unconfirmed after the last one ran (NSNotFound: none)
}
- (NSMutableDictionary *)userDictionary;
- (instancetype)initWithQueue:(id<MTLCommandQueue>)q device:(id<MTLDevice>)d executionQueue:(dispatch_queue_t)worker handlers:(dispatch_queue_t)handlers;
- (void)runRenderPass:(RNRenderPass *)rp;
- (void)fail:(NSString *)why;
- (RNEncoderInfo *)beginEncoderInfo;
- (void)endEncoderInfo:(RNEncoderInfo *)info label:(NSString *)label;
- (NSArray<RNEncoderInfo *> *)encoderInfoStates;
- (void)presentQueuedDrawables;
- (BOOL)commitBodyWithFrame:(RNFrameResources *)frame;
- (BOOL)rn_commit_body:(RNFrameResources *)frame;
- (void)publishScheduled;
- (void)publishCompletion;
- (NSSet *)noCopyBuffersUsedFrom:(NSUInteger)index;
- (void)insertSurfaceSyncAtIndex:(NSUInteger)index;
@end

#include "rn_mtl3_icb.inc"

static void rn_encoder_use_resource(RedNaviMTLCommandBuffer *cb, id<MTLResource> res, MTLResourceUsage usage);
static void rn_encoder_use_heap(RedNaviMTLCommandBuffer *cb, id<MTLHeap> heap);

#include "rn_mtl3_raytracing.inc"
#include "rn_mtl3_sparse_vrs.inc"

@implementation RedNaviMTLComputeCommandEncoder
+ (void)load { class_addProtocol(self, @protocol(MTLComputeCommandEncoder)); class_addProtocol(self, @protocol(MTLCommandEncoder)); }
- (instancetype)initWithCommandBuffer:(RedNaviMTLCommandBuffer *)c { if ((self = [super init])) cb = c; return self; }
- (id<MTLDevice>)device { return cb->dev; }
- (void)updateFence:(id<MTLFence>)fence { [cb->records addObject:rn_fence_op(cb->dev, fence, NO)]; }
- (void)waitForFence:(id<MTLFence>)fence { [cb->records addObject:rn_fence_op(cb->dev, fence, YES)]; }
#if __has_include(<Metal/MTL4CommandQueue.h>)
- (void)barrierAfterQueueStages:(MTLStages)afterQueueStages beforeStages:(MTLStages)beforeStages API_AVAILABLE(macos(26.0)) {
    if (afterQueueStages && beforeStages) {
        RNFenceOp *op = [RNFenceOp new];
        op->barrierOnly = YES;
        [cb->records addObject:op];
    }
}
#endif
- (NSString *)label { return label_; }
- (void)setLabel:(NSString *)l { label_ = [l copy]; if (info) info->label_ = label_; }
- (uint64_t)globalTraceObjectID { return (uint64_t)(uintptr_t)self; }
- (MTLDispatchType)dispatchType { return dispatchType_; }
- (void)setComputePipelineState:(id<MTLComputePipelineState>)state { pso = (RedNaviMTLComputePipelineState *)state; }
- (void)setBuffer:(id<MTLBuffer>)buffer offset:(NSUInteger)offset atIndex:(NSUInteger)index {
    if (index >= RN_MTL_MAX_BUFFERS) return;
    if (!rn_slot_ok(index, "buffer")) return;
    if (bufs[index] != buffer) bufs[index] = (RedNaviMTLBuffer *)buffer;
    offs[index] = offset;
    bytesPtr[index] = NULL;
    bytesLen[index] = 0;
    if (buffer) bufMask |= (1u << index); else bufMask &= ~(1u << index);
    bytesMask &= ~(1u << index);
}
- (void)setBufferOffset:(NSUInteger)offset atIndex:(NSUInteger)index {
    if (index < RN_MTL_MAX_BUFFERS) offs[index] = offset;
}
- (void)setBuffers:(const id<MTLBuffer> __unsafe_unretained [])buffers offsets:(const NSUInteger [])offsets withRange:(NSRange)range {
    for (NSUInteger i = 0; i < range.length; i++) [self setBuffer:buffers[i] offset:offsets[i] atIndex:range.location + i];
}
- (void)setVisibleFunctionTable:(id<MTLVisibleFunctionTable>)visibleFunctionTable atBufferIndex:(NSUInteger)bufferIndex {
    id<MTLBuffer> buf = [visibleFunctionTable isKindOfClass:[RedNaviMTLVisibleFunctionTable class]]
        ? ((RedNaviMTLVisibleFunctionTable *)visibleFunctionTable)->backingBuffer : nil;
    [self setBuffer:buf offset:0 atIndex:bufferIndex];
}
- (void)setVisibleFunctionTables:(const id<MTLVisibleFunctionTable> __unsafe_unretained [])visibleFunctionTables withBufferRange:(NSRange)range {
    for (NSUInteger i = 0; i < range.length; i++)
        [self setVisibleFunctionTable:(visibleFunctionTables ? visibleFunctionTables[i] : nil) atBufferIndex:range.location + i];
}
- (void)setIntersectionFunctionTable:(id<MTLIntersectionFunctionTable>)intersectionFunctionTable atBufferIndex:(NSUInteger)bufferIndex {
    id<MTLBuffer> buf = [intersectionFunctionTable isKindOfClass:[RedNaviMTLIntersectionFunctionTable class]]
        ? ((RedNaviMTLIntersectionFunctionTable *)intersectionFunctionTable)->backingBuffer : nil;
    [self setBuffer:buf offset:0 atIndex:bufferIndex];
}
- (void)setIntersectionFunctionTables:(const id<MTLIntersectionFunctionTable> __unsafe_unretained [])intersectionFunctionTables withBufferRange:(NSRange)range {
    for (NSUInteger i = 0; i < range.length; i++)
        [self setIntersectionFunctionTable:(intersectionFunctionTables ? intersectionFunctionTables[i] : nil) atBufferIndex:range.location + i];
}
- (void)setAccelerationStructure:(id<MTLAccelerationStructure>)accelerationStructure atBufferIndex:(NSUInteger)bufferIndex {
    if (bufferIndex >= RN_MTL_MAX_BUFFERS) return;
    if ([accelerationStructure isKindOfClass:[RedNaviMTLAccelerationStructure class]]) {
        accels[bufferIndex] = (RedNaviMTLAccelerationStructure *)accelerationStructure;
        accelMask |= 1u << bufferIndex;
    } else {
        accels[bufferIndex] = nil;
        accelMask &= ~(1u << bufferIndex);
    }
}
// Constant data. A hand-made SPIR-V pipeline has push constants at one index; for a translated kernel every [[buffer(n)]] is a storage buffer, also the one the app fills with
// setBytes, so the bytes are kept in the command buffer's bump slab and uploaded when the command buffer runs.
- (void)setBytes:(const void *)bytes length:(NSUInteger)length atIndex:(NSUInteger)index {
    if (index >= RN_MTL_MAX_BUFFERS) return;
    if (!rn_slot_ok(index, "buffer")) return;
    if (pso && index == pso->pushIndex) {
        if (length > sizeof(push)) length = sizeof(push);
        memcpy(push, bytes, length);
        pushLen = (uint32_t)length;
        return;
    }
    if (bytes && length > 0 && length <= 128u && bytesPtr[index] &&
        bytesLen[index] == (uint32_t)length && memcmp(bytesPtr[index], bytes, length) == 0) {
        bytesMask |= (1u << index);
        if (bufs[index]) bufs[index] = nil;
        bufMask &= ~(1u << index);
        return;
    }
    void *copy = rn_slab_alloc(&cb->computeByteSlabs, bytes, length, 16);
    if (!copy) { [cb fail:@"out of memory for inline compute bytes"]; return; }
    bytesPtr[index] = copy;
    bytesLen[index] = (uint32_t)length;
    bytesMask |= (1u << index);
    if (bufs[index]) bufs[index] = nil;
    bufMask &= ~(1u << index);
}
- (void)setTexture:(id<MTLTexture>)texture atIndex:(NSUInteger)index {
    if (index < RN_MTL_MAX_TEXTURES) {
        texs[index] = (RedNaviMTLTexture *)texture;
        if (texture) texMask |= RN_TM_BIT(index); else texMask &= ~RN_TM_BIT(index);
    }
}
- (void)setThreadgroupMemoryLength:(NSUInteger)length atIndex:(NSUInteger)index {
    if (index >= RN_MTL_MAX_THREADGROUP) return;
    tgBytes[index] = length > UINT32_MAX ? UINT32_MAX : (uint32_t)length;
    if (length) tgMask |= (1u << index); else tgMask &= ~(1u << index);
}
- (void)setTextures:(const id<MTLTexture> __unsafe_unretained [])textures withRange:(NSRange)range {
    for (NSUInteger i = 0; i < range.length; i++) [self setTexture:textures[i] atIndex:range.location + i];
}
- (void)setSamplerState:(id<MTLSamplerState>)sampler atIndex:(NSUInteger)index {
    if (index < RN_MTL_MAX_SAMPLERS) {
        samps[index] = (RedNaviMTLSamplerState *)sampler;
        hasSampLod[index] = NO;
        if (sampler) sampMask |= (uint16_t)(1u << index); else sampMask &= (uint16_t)~(1u << index);
    }
}
- (void)setSamplerStates:(const id<MTLSamplerState> __unsafe_unretained [])samplers withRange:(NSRange)range {
    for (NSUInteger i = 0; i < range.length; i++) [self setSamplerState:samplers[i] atIndex:range.location + i];
}
- (void)setSamplerState:(id<MTLSamplerState>)sampler lodMinClamp:(float)lodMinClamp lodMaxClamp:(float)lodMaxClamp atIndex:(NSUInteger)index {
    if (index < RN_MTL_MAX_SAMPLERS) {
        samps[index] = (RedNaviMTLSamplerState *)sampler;
        hasSampLod[index] = YES;
        sampLodMin[index] = lodMinClamp;
        sampLodMax[index] = lodMaxClamp;
        if (sampler) sampMask |= (uint16_t)(1u << index); else sampMask &= (uint16_t)~(1u << index);
    }
}
- (void)setSamplerStates:(const id<MTLSamplerState> __unsafe_unretained [])samplers lodMinClamps:(const float [])lodMinClamps lodMaxClamps:(const float [])lodMaxClamps withRange:(NSRange)range {
    for (NSUInteger i = 0; i < range.length; i++)
        [self setSamplerState:samplers[i] lodMinClamp:lodMinClamps ? lodMinClamps[i] : 0.0f lodMaxClamp:lodMaxClamps ? lodMaxClamps[i] : 1000.0f atIndex:range.location + i];
}
- (void)setStageInRegion:(MTLRegion)region { stageInRegion = region; hasStageInRegion = YES; }
- (void)setStageInRegionWithIndirectBuffer:(id<MTLBuffer>)indirectBuffer indirectBufferOffset:(NSUInteger)indirectBufferOffset {
    hasStageInRegion = NO;                                      // a region that cannot be read replaces nothing silently: the earlier one is cleared too
    if (![indirectBuffer isKindOfClass:[RedNaviMTLBuffer class]]) return;
    RedNaviMTLBuffer *ib = (RedNaviMTLBuffer *)indirectBuffer;
    const uint8_t *p = ib->b ? rn_vk_buffer_contents(ib->b) : NULL;
    if (p && indirectBufferOffset <= ib->len && 6 * sizeof(uint32_t) <= ib->len - indirectBufferOffset) {
        uint32_t v[6];
        memcpy(v, p + indirectBufferOffset, sizeof(v));
        stageInRegion = MTLRegionMake3D(v[0], v[1], v[2], v[3], v[4], v[5]);
        hasStageInRegion = YES;
    }
}
- (void)sampleCountersInBuffer:(id<MTLCounterSampleBuffer>)sampleBuffer atSampleIndex:(NSUInteger)sampleIndex withBarrier:(BOOL)barrier {
    if (![sampleBuffer isKindOfClass:[RedNaviMTLCounterSampleBuffer class]]) return;
    RNCounterOp *op = [RNCounterOp new];
    op->kind = 0; op->csb = (RedNaviMTLCounterSampleBuffer *)sampleBuffer;
    op->index = (uint32_t)sampleIndex; op->bottomOfPipe = barrier;
    [cb->records addObject:op];
}
// A threadgroup shape is valid when no axis is zero, the product does not wrap and fits the pipeline's maximum, and every axis fits the 32-bit encoding Vulkan gets.
static inline BOOL rn_compute_local_valid(RedNaviMTLComputeCommandEncoder *__unsafe_unretained self, MTLSize tpt) {
    RedNaviMTLComputePipelineState *__unsafe_unretained p = self->pso;
    const NSUInteger cap = p ? [(id<MTLComputePipelineState>)p maxTotalThreadsPerThreadgroup] : 0;
    if (!rn_threadgroup_fits(tpt, cap)) {
        [self->cb fail:[NSString stringWithFormat:@"invalid threadgroup size %lux%lux%lu (the pipeline allows at most %lu threads)", (unsigned long)tpt.width, (unsigned long)tpt.height, (unsigned long)tpt.depth, (unsigned long)cap]];
        return NO;
    }
    if (!rn_matches_required_threadgroup(p->requiredThreads_, tpt)) {
        [self->cb fail:@"The threadgroup shape does not match the pipeline's requiredThreadsPerThreadgroup"];
        return NO;
    }
    return YES;
}
static inline void rn_capture_dispatch_state(RedNaviMTLComputeCommandEncoder *__unsafe_unretained self, RNDispatch *d) {
    d->pso = self->pso;
    d->hasMasks = YES;
    d->concurrent = self->dispatchType_ == MTLDispatchTypeConcurrent;
    d->bufMask = self->bufMask;
    d->bytesMask = self->bytesMask;
    d->texMask = self->texMask;
    d->sampMask = self->sampMask;
    d->tgMask = self->tgMask;
    d->accelMask = self->accelMask;
    for (uint32_t m = self->accelMask; m; m &= m - 1) {
        const unsigned i = (unsigned)__builtin_ctz(m);
        d->accels[i] = self->accels[i];
    }
    for (uint32_t m = self->bufMask; m; m &= m - 1) {
        const unsigned i = (unsigned)__builtin_ctz(m);
        d->bufs[i] = self->bufs[i];
        d->offs[i] = self->offs[i];
    }
    if (self->bytesMask) {
        d->bytesOwner = self->bytesOwner;
        for (uint32_t m = self->bytesMask; m; m &= m - 1) {
            const unsigned i = (unsigned)__builtin_ctz(m);
            d->bytesPtr[i] = self->bytesPtr[i];
            d->bytesLen[i] = self->bytesLen[i];
        }
    }
    for (rn_tex_mask m = self->texMask; m; ) {
        const unsigned i = rn_tm_pop(&m);
        d->texs[i] = self->texs[i];
    }
    for (uint16_t m = self->sampMask; m; m &= m - 1) {
        const unsigned i = (unsigned)__builtin_ctz(m);
        d->samps[i] = self->samps[i];
        d->hasSampLod[i] = self->hasSampLod[i];
        if (self->hasSampLod[i]) { d->sampLodMin[i] = self->sampLodMin[i]; d->sampLodMax[i] = self->sampLodMax[i]; }
    }
    if (self->tgMask) memcpy(d->tgBytes, self->tgBytes, sizeof(self->tgBytes));
    d->pushLen = self->pushLen;
    if (self->pushLen) memcpy(d->push, self->push, self->pushLen);
    d->stageInRegion = self->stageInRegion;
    d->hasStageInRegion = self->hasStageInRegion;
}
- (void)captureDispatchState:(RNDispatch *)d {
    rn_capture_dispatch_state(self, d);
}
static RNDispatch *rn_compute_record_dispatch(RedNaviMTLComputeCommandEncoder *__unsafe_unretained self,
                                              MTLSize groups, MTLSize threads, MTLSize tpt) {
    if (!self->pso) { rn_log("dispatch without a pipeline state"); return nil; }
    RNDispatch *d = [RNDispatch new];
    rn_capture_dispatch_state(self, d);
    d->groups = groups;
    d->threads = threads;
    d->tpt = tpt;
    [self->cb->records addObject:d];
    return d;
}
- (BOOL)localIsValid:(MTLSize)tpt { return rn_compute_local_valid(self, tpt); }
- (RNDispatch *)record:(MTLSize)groups grid:(MTLSize)threads threads:(MTLSize)tpt {
    return rn_compute_record_dispatch(self, groups, threads, tpt);
}
- (void)dispatchThreadgroups:(MTLSize)tg threadsPerThreadgroup:(MTLSize)tpt {
    if (!rn_compute_local_valid(self, tpt)) return;
    if (!tg.width || !tg.height || !tg.depth) return;               // an empty grid is a no-op
    NSUInteger gw, gh, gd;
    if (tg.width > UINT32_MAX || tg.height > UINT32_MAX || tg.depth > UINT32_MAX || __builtin_mul_overflow(tg.width, tpt.width, &gw) || __builtin_mul_overflow(tg.height, tpt.height, &gh) ||
        __builtin_mul_overflow(tg.depth, tpt.depth, &gd) || gw > UINT32_MAX || gh > UINT32_MAX || gd > UINT32_MAX) {
        [cb fail:@"the dispatch is larger than 32 bits per axis"];
        return;
    }
    rn_compute_record_dispatch(self, tg, MTLSizeMake(gw, gh, gd), tpt);
}
- (void)dispatchThreadgroupsWithIndirectBuffer:(id<MTLBuffer>)buffer indirectBufferOffset:(NSUInteger)offset threadsPerThreadgroup:(MTLSize)local {
    if (![buffer isKindOfClass:[RedNaviMTLBuffer class]]) { [cb fail:@"indirect dispatch needs a RedNavi buffer"]; return; }
    if (!rn_compute_local_valid(self, local)) return;
    RNDispatch *dispatch = rn_compute_record_dispatch(self, MTLSizeMake(0, 0, 0), MTLSizeMake(0, 0, 0), local);
    if (dispatch) { dispatch->indirect = (RedNaviMTLBuffer *)buffer; dispatch->offset = offset; }
}
- (void)dispatchThreads:(MTLSize)threads threadsPerThreadgroup:(MTLSize)tpt {
    if (!rn_compute_local_valid(self, tpt)) return;
    if (!threads.width || !threads.height || !threads.depth) return;   // an empty grid is a no-op
    if (threads.width > UINT32_MAX || threads.height > UINT32_MAX || threads.depth > UINT32_MAX) { [cb fail:@"the grid is larger than 32 bits per axis"]; return; }
    MTLSize g = {threads.width / tpt.width + (threads.width % tpt.width != 0), threads.height / tpt.height + (threads.height % tpt.height != 0), threads.depth / tpt.depth + (threads.depth % tpt.depth != 0)};
    rn_compute_record_dispatch(self, g, threads, tpt);
}
- (void)recordIndirectExecution:(RNICBExecution *)work {
    RNICBComputeBatch *batch = [RNICBComputeBatch new];
    batch->execution = work;
    batch->tmpl = [RNDispatch new];
    [self captureDispatchState:batch->tmpl];
    [cb->records addObject:batch];
}
- (void)executeCommandsInBuffer:(id<MTLIndirectCommandBuffer>)commands withRange:(NSRange)range {
    RNICBExecution *work = rn_icb_execution(cb, commands, range, rn_icb_compute_types);
    if (work) [self recordIndirectExecution:work];
}
- (void)executeCommandsInBuffer:(id<MTLIndirectCommandBuffer>)commands indirectBuffer:(id<MTLBuffer>)rangeBuffer
           indirectBufferOffset:(NSUInteger)offset {
    RNICBRangeRead *read = rn_icb_dynamic_range(cb, commands, rangeBuffer, offset, rn_icb_compute_types);
    if (read) {
        [cb->records addObject:read];
        [self recordIndirectExecution:read->execution];
    }
}
- (void)endEncoding {
    if (ended) return;
    ended = YES;
    if (postCounterOps) [cb->records addObjectsFromArray:postCounterOps];
    [cb endEncoderInfo:info label:label_];
}
// Concurrent encoders omit inter-dispatch compute barriers until an explicit memoryBarrier is recorded.
- (void)memoryBarrierWithScope:(MTLBarrierScope)scope {
    if (scope && dispatchType_ == MTLDispatchTypeConcurrent) [cb->records addObject:[RNComputeBarrier new]];
}
- (void)memoryBarrierWithResources:(const id<MTLResource> __unsafe_unretained [])resources count:(NSUInteger)count {
    (void)resources;
    if (count && dispatchType_ == MTLDispatchTypeConcurrent) [cb->records addObject:[RNComputeBarrier new]];
}
- (void)useResource:(id<MTLResource>)resource usage:(MTLResourceUsage)usage {
    rn_encoder_use_resource(cb, resource, usage);
}
- (void)useResources:(const id<MTLResource> __unsafe_unretained [])resources count:(NSUInteger)count usage:(MTLResourceUsage)usage {
    for (NSUInteger i = 0; i < count; i++) rn_encoder_use_resource(cb, resources[i], usage);
}
- (void)useHeap:(id<MTLHeap>)heap { rn_encoder_use_heap(cb, heap); }
- (void)useHeaps:(const id<MTLHeap> __unsafe_unretained [])heaps count:(NSUInteger)count {
    for (NSUInteger i = 0; i < count; i++) rn_encoder_use_heap(cb, heaps[i]);
}
- (void)insertDebugSignpost:(NSString *)string { [info signpost:string]; }
- (void)pushDebugGroup:(NSString *)string {}
- (void)popDebugGroup {}
@end


// ---------------------------------------------------------------------------------------------------------------------------------------- blit encoder
// Copies and fills are done on the CPU at commit, in order with the passes and dispatches: buffers are host memory and a texture's host copy is current after every pass (the
// render and compute paths copy what the GPU wrote back into it), so a blit between them is a memcpy and the destination texture is marked as written by the host (it is uploaded
// before its next use on the GPU). Mip generation executes as a Vulkan blit.
@interface RNBlit : NSObject {
@public
    int kind;                                        // 0 buffer to texture, 1 texture to buffer, 2 texture to texture, 3 buffer to buffer, 4 fill
    RedNaviMTLBuffer *sb, *db;
    RedNaviMTLTexture *st, *dt;
    NSUInteger soff, doff, sbpr, dbpr, size;
    NSUInteger sbpi, dbpi, sourceLevel, sourceSlice, destLevel, destSlice;
    MTLOrigin so, dorg;
    MTLSize sz;
    uint8_t value;
    MTLBlitOption blitOptions;
}
@end
@implementation RNBlit
@end

// ---------------------------------------------------------------------------------------------------------------------------------------- the file of a hang
// The GPU of 2026-11-19 stopped in the middle of a frame and the state of the card died with the reboot, so the state of a hang has to be written down at the
// moment the wait gives up. The recorder of the hang (RedNaviMTL/rn_hang.c) keeps the memory and writes the file; the Metal layer fills it in.

// The description of a command buffer for the file that is written when the GPU stops: the passes, their targets and the draws.
static void rn_describe_records(void *ctx, void *records, FILE *out) {
    (void)ctx;
    NSMutableArray *recs = (__bridge NSMutableArray *)records;
    if (!recs) { fprintf(out, "no records\n"); return; }
    for (id rec in recs) {
        if ([rec isKindOfClass:[RNRenderPass class]]) {
            RNRenderPass *rp = rec;
            fprintf(out, "pass with %u draws\n", (unsigned)rp->drawCount);
            for (unsigned i = 0; i < rp->nt; i++) {
                RedNaviMTLTexture *t = rp->tex[i];
                if (!t) { fprintf(out, "  target %u: none\n", i); continue; }
                fprintf(out, "  target %u: %lux%lu format %lu%s\n", i, (unsigned long)t->w, (unsigned long)t->h,
                        (unsigned long)t->pf, t->surf ? " (IOSurface)" : "");
            }
            for (uint32_t di = 0; di < rp->drawCount; di++) {
                const RNDraw *dw = &rp->draws[di];
                fprintf(out, "  draw: %s / %s, %u vertices x %u instances\n",
                        dw->pso && dw->pso->names[0] ? [dw->pso->names[0] UTF8String] : "-",
                        dw->pso && dw->pso->names[1] ? [dw->pso->names[1] UTF8String] : "-",
                        dw->vertexCount, dw->instanceCount);
            }
        } else if ([rec isKindOfClass:[RNBlit class]]) fprintf(out, "blit\n");
        else if ([rec isKindOfClass:[RNDispatch class]]) fprintf(out, "compute dispatch\n");
    }
}

// The digest of a command buffer: the names of the pipelines it draws with. It is kept for the last submissions, so that the file of a hang
// shows what the command buffers around it did.
static void rn_digest_records(id records, char *out, size_t len) {
    if (!len) return;
    out[0] = 0;
    size_t used = 0;
    RedNaviMTLRenderPipelineState *lastPso = nil;
    for (id rec in records) {
        if (![rec isKindOfClass:[RNRenderPass class]]) continue;
        RNRenderPass *rp = rec;
        const uint32_t digestCount = (rp->singlePsoValid && rp->drawCount) ? 1u : rp->drawCount;
        for (uint32_t di = 0; di < digestCount; di++) {
            const RNDraw *dw = &rp->draws[di];
            if (dw->pso == lastPso && used) continue;
            lastPso = dw->pso;
            const char *v = dw->pso && dw->pso->names[0] ? [dw->pso->names[0] UTF8String] : "-";
            const char *f = dw->pso && dw->pso->names[1] ? [dw->pso->names[1] UTF8String] : "-";
            const size_t vl = strlen(v), fl = strlen(f), sep = used ? 1 : 0;
            if (used + sep + vl + 1 + fl >= len) {
                size_t rem = len - 1 - used;
                if (rem && sep) { out[used++] = ' '; rem--; }
                const size_t cv = MIN(vl, rem);
                if (cv) { memcpy(out + used, v, cv); used += cv; rem -= cv; }
                if (rem) { out[used++] = '/'; rem--; }
                const size_t cf = MIN(fl, rem);
                if (cf) { memcpy(out + used, f, cf); used += cf; }
                out[used] = 0;
                return;
            }
            if (sep) out[used++] = ' ';
            memcpy(out + used, v, vl); used += vl;
            out[used++] = '/';
            memcpy(out + used, f, fl); used += fl;
            out[used] = 0;
        }
    }
}

// The state of the card, read out of the IORegistry of the probe: the latches of the hub, of the graphics queue and the counters of the
// driver. The probe publishes them as dictionaries of numbers, and they die with the machine, so they are read at the moment the wait gives up.
static void rn_hang_read_state(rn_hang *h) {
    io_service_t probe = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("RedNaviProbe"));
    if (!probe) { rn_hang_state(h, "probe", "not found"); return; }
    // The names of the properties that the probe publishes (RedNavi/kern_probe.cpp): the latches of the two memory hubs, the state of the
    // graphics queue, the counters of the queues that stopped and the state of the virtual memory.
    static const char *const props[] = {"navi33-mmhub-vm", "navi33-gfx-queue", "navi33-queue-stall", "navi33-vm"};
    for (unsigned i = 0; i < sizeof(props) / sizeof(props[0]); i++) {
        CFStringRef key = CFStringCreateWithCString(kCFAllocatorDefault, props[i], kCFStringEncodingUTF8);
        if (!key) { rn_hang_state(h, props[i], "not published"); continue; }
        CFTypeRef value = IORegistryEntryCreateCFProperty(probe, key, kCFAllocatorDefault, 0);
        CFRelease(key);
        if (!value) { rn_hang_state(h, props[i], "not published"); continue; }
        if (CFGetTypeID(value) == CFDictionaryGetTypeID()) {
            CFIndex count = CFDictionaryGetCount((CFDictionaryRef)value);
            if (count > 64) count = 64;                 // the arrays below hold 64 entries: a bigger dictionary would write over them
            const void *keys[64], *values[64];
            CFDictionaryGetKeysAndValues((CFDictionaryRef)value, keys, values);
            for (CFIndex k = 0; k < count; k++) {
                char name[96], text[96], line[192];
                if (CFGetTypeID(keys[k]) != CFStringGetTypeID()) continue;
                if (!CFStringGetCString((CFStringRef)keys[k], name, sizeof(name), kCFStringEncodingUTF8)) continue;
                if (CFGetTypeID(values[k]) == CFNumberGetTypeID()) {
                    int64_t number = 0;
                    if (CFNumberGetValue((CFNumberRef)values[k], kCFNumberSInt64Type, &number))
                        snprintf(text, sizeof(text), "0x%llx", (unsigned long long)number);
                    else
                        snprintf(text, sizeof(text), "?");
                } else {
                    snprintf(text, sizeof(text), "?");
                }
                snprintf(line, sizeof(line), "%s.%s", props[i], name);
                rn_hang_state(h, line, text);
            }
        } else if (CFGetTypeID(value) == CFStringGetTypeID()) {
            char text[96];
            if (CFStringGetCString((CFStringRef)value, text, sizeof(text), kCFStringEncodingUTF8))
                rn_hang_state(h, props[i], text);
            else
                rn_hang_state(h, props[i], "?");
        } else {
            rn_hang_state(h, props[i], "not a dictionary");
        }
        CFRelease(value);
    }
    IOObjectRelease(probe);
}

// What the plug-in does when the GPU stops: it writes down what the command buffer was doing and what the card said about it.
static void rn_hang_report(void *ctx, const char *path, uint64_t serial, int wait_result, int recovered) {
    (void)ctx;
    if (!g_hang) return;
    rn_hang_clear_state(g_hang);
    rn_hang_read_state(g_hang);
    static const char *const dirs[] = {"/Users/Shared/rednavi-hangs", "/Users/Shared", "/private/tmp"};
    const char *file = NULL;
    for (unsigned i = 0; i < sizeof(dirs) / sizeof(dirs[0]) && !file; i++)
        file = rn_hang_dump(g_hang, dirs[i], serial, path, wait_result, recovered, rn_describe_records, NULL);
    rn_log("the GPU stopped: %s", file ? file : "the file could not be written");
}

static rn_vk_image *rn_display_vram_get(rn_vk *vk, RedNaviMTLTexture *rt, BOOL create);

static BOOL rn_blit_can_run_on_gpu(RNBlit *b) {
    if (!b || !rn_env_flags()->gpuBlits) return NO;
    switch (b->kind) {
    case 0: return b->sb && b->sb->b && b->dt && b->dt->img && !b->dt->srcBuf && !b->dt->srcRaw;
    case 1: return b->st && b->st->img && b->db && b->db->b && !b->st->srcBuf && !b->st->srcRaw;
    case 2: return b->st && b->st->img && b->dt && b->dt->img &&
                   !b->st->srcBuf && !b->st->srcRaw && !b->dt->srcBuf && !b->dt->srcRaw;
    case 3: return b->sb && b->sb->b && b->db && b->db->b;
    case 4: return b->db && b->db->b;
    case 5: return b->dt && b->dt->img && !b->dt->srcBuf && !b->dt->srcRaw;
    case 6: return b->db && b->db->b && b->db->cpuShadow != NULL;
    default: return NO;
    }
}

static BOOL rn_blit_is_overlapping(RNBlit *b) {
    if (!b) return NO;
    if (b->kind == 3 && b->sb && b->sb == b->db && b->size) {
        if (b->soff <= b->sb->len && b->size <= b->sb->len - b->soff &&
            b->doff <= b->db->len && b->size <= b->db->len - b->doff)
            return b->soff < b->doff + b->size && b->doff < b->soff + b->size;
    }
    if (b->kind == 2 && b->st && b->dt && b->sz.width && b->sz.height && b->sz.depth) {
        RedNaviMTLTexture *sr = b->st, *dr = b->dt;
        NSUInteger sl = b->sourceLevel, ss = b->sourceSlice, dl = b->destLevel, ds = b->destSlice;
        while (sr->parent) { sl += sr->relativeLevel; ss += sr->relativeSlice; sr = sr->parent; }
        while (dr->parent) { dl += dr->relativeLevel; ds += dr->relativeSlice; dr = dr->parent; }
        if (sr == dr && sl == dl && ss == ds) {
            return b->so.x < b->dorg.x + b->sz.width && b->dorg.x < b->so.x + b->sz.width &&
                   b->so.y < b->dorg.y + b->sz.height && b->dorg.y < b->so.y + b->sz.height &&
                   b->so.z < b->dorg.z + b->sz.depth && b->dorg.z < b->so.z + b->sz.depth;
        }
    }
    return NO;
}

static BOOL rn_pf_is_depth_stencil(MTLPixelFormat pf) {
    return pf == MTLPixelFormatDepth16Unorm || pf == MTLPixelFormatDepth32Float || pf == MTLPixelFormatStencil8 || pf == MTLPixelFormatDepth24Unorm_Stencil8 ||
           pf == MTLPixelFormatDepth32Float_Stencil8 || pf == MTLPixelFormatX32_Stencil8 || pf == MTLPixelFormatX24_Stencil8;
}
// These formats hold both planes of a combined image: a copy to or from a buffer needs an explicit plane.
static BOOL rn_pf_needs_plane(MTLPixelFormat pf) {
    return pf == MTLPixelFormatDepth24Unorm_Stencil8 || pf == MTLPixelFormatDepth32Float_Stencil8 || pf == MTLPixelFormatX32_Stencil8 || pf == MTLPixelFormatX24_Stencil8;
}

// What is wrong with the blit options of a buffer<->texture copy, judged the same way on the GPU and the CPU route and before an empty copy is let through as a no-op: unknown or
// conflicting options, a multisampled texture, a plane the format lacks, a combined or stencil-only format with no plane named, a plane option on a colour texture.
static NSString *rn_buffer_blit_option_problem(RedNaviMTLTexture *t, uint32_t aspect) {
    if (aspect == UINT32_MAX) return @"blit: conflicting or unknown blit options";
    if (t->samples > 1) return @"blit: copies between a buffer and a multisampled texture are not supported";
    if (rn_pf_is_depth_stencil(t->pf)) {
        const BOOL stencilOnly = t->pf == MTLPixelFormatStencil8 || t->pf == MTLPixelFormatX32_Stencil8 || t->pf == MTLPixelFormatX24_Stencil8;
        const BOOL depthOnly = t->pf == MTLPixelFormatDepth16Unorm || t->pf == MTLPixelFormatDepth32Float;
        if ((aspect == RN_VK_BLIT_ASPECT_DEPTH && stencilOnly) || (aspect == RN_VK_BLIT_ASPECT_STENCIL && depthOnly)) return @"blit: the requested plane is not in this texture";
        if (rn_pf_needs_plane(t->pf) && aspect == RN_VK_BLIT_ASPECT_DEFAULT) return @"blit: a combined depth and stencil texture needs a plane option";
    } else if (aspect != RN_VK_BLIT_ASPECT_DEFAULT) {
        return @"blit: a plane option needs a depth or stencil texture";
    }
    return nil;
}

// UINT32_MAX: both plane options together, or an option this plug-in does not know.
static uint32_t rn_blit_aspect_of(MTLBlitOption opt) {
    switch (opt) {
    case MTLBlitOptionNone: return RN_VK_BLIT_ASPECT_DEFAULT;
    case MTLBlitOptionDepthFromDepthStencil: return RN_VK_BLIT_ASPECT_DEPTH;
    case MTLBlitOptionStencilFromDepthStencil: return RN_VK_BLIT_ASPECT_STENCIL;
    default: return UINT32_MAX;
    }
}

static BOOL rn_blit_region_fits_vk(MTLOrigin origin, MTLSize size, NSUInteger level, NSUInteger slice) {
    return level <= UINT32_MAX && slice <= UINT32_MAX &&
        origin.x <= UINT32_MAX && origin.y <= UINT32_MAX && origin.z <= UINT32_MAX &&
        size.width <= UINT32_MAX && size.height <= UINT32_MAX && size.depth <= UINT32_MAX;
}

static BOOL rn_texture_copy_fits_vk(RNBlit *b) {
    return rn_blit_region_fits_vk(b->so, b->sz, b->sourceLevel, b->sourceSlice) &&
        rn_blit_region_fits_vk(b->dorg, b->sz, b->destLevel, b->destSlice);
}

static int rn_encode_gpu_blit(rn_vk_render_batch *batch, RNBlit *b, NSMutableArray<NSValue *> *uploads, NSString **outErr) {
    if (!batch || !b) { if (outErr) *outErr = @"blit: missing batch or record"; return -1; }
    int rc = 0;
    const uint32_t aspectSel = rn_blit_aspect_of(b->blitOptions);
    switch (b->kind) {
    case 0:
        if (!b->sb || !b->dt) { if (outErr) *outErr = aspectSel == UINT32_MAX ? @"blit: conflicting or unknown blit options" : @"blit: a texture or buffer is missing"; return -1; }
        { NSString *problem = rn_buffer_blit_option_problem(b->dt, aspectSel); if (problem) { if (outErr) *outErr = problem; return -1; } }
        if (!b->sz.width || !b->sz.height || !b->sz.depth) return 1;
        if (!rn_blit_region_fits_vk(b->dorg, b->sz, b->destLevel, b->destSlice)) {
            if (outErr) *outErr = @"blit: invalid texture subresource or region";
            return -1;
        }
        rc = rn_vk_render_batch_copy_buffer_to_image_aspect(batch, b->sb->b, b->soff, b->sbpr, b->sbpi, b->dt->img,
            (uint32_t)b->destLevel, (uint32_t)b->destSlice, (uint32_t)b->dorg.x, (uint32_t)b->dorg.y, (uint32_t)b->dorg.z,
            (uint32_t)b->sz.width, (uint32_t)b->sz.height, (uint32_t)b->sz.depth, aspectSel);
        if (rc < 0 && outErr) *outErr = @"blit: invalid buffer-to-texture copy";
        return rc;
    case 1:
        if (!b->st || !b->db) { if (outErr) *outErr = aspectSel == UINT32_MAX ? @"blit: conflicting or unknown blit options" : @"blit: a texture or buffer is missing"; return -1; }
        { NSString *problem = rn_buffer_blit_option_problem(b->st, aspectSel); if (problem) { if (outErr) *outErr = problem; return -1; } }
        if (!b->sz.width || !b->sz.height || !b->sz.depth) return 1;
        if (!rn_blit_region_fits_vk(b->so, b->sz, b->sourceLevel, b->sourceSlice)) {
            if (outErr) *outErr = @"blit: invalid texture subresource or region";
            return -1;
        }
        rc = rn_vk_render_batch_copy_image_to_buffer_aspect(batch, b->st->img, (uint32_t)b->sourceLevel, (uint32_t)b->sourceSlice,
            (uint32_t)b->so.x, (uint32_t)b->so.y, (uint32_t)b->so.z, (uint32_t)b->sz.width, (uint32_t)b->sz.height, (uint32_t)b->sz.depth,
            b->db->b, b->doff, b->dbpr, b->dbpi, aspectSel);
        if (rc < 0 && outErr) *outErr = @"blit: invalid texture-to-buffer copy";
        return rc;
    case 2:
        if (!b->st || !b->dt) { if (outErr) *outErr = @"blit: a texture is missing"; return -1; }
        if (!b->sz.width || !b->sz.height || !b->sz.depth) return 1;
        if (!rn_texture_copy_fits_vk(b)) {
            if (outErr) *outErr = @"blit: invalid texture subresource or region";
            return -1;
        }
        rc = rn_vk_render_batch_copy_image_subresource(batch, b->st->img, (uint32_t)b->sourceLevel, (uint32_t)b->sourceSlice,
            (uint32_t)b->so.x, (uint32_t)b->so.y, (uint32_t)b->so.z, b->dt->img, (uint32_t)b->destLevel, (uint32_t)b->destSlice,
            (uint32_t)b->dorg.x, (uint32_t)b->dorg.y, (uint32_t)b->dorg.z, (uint32_t)b->sz.width, (uint32_t)b->sz.height, (uint32_t)b->sz.depth);
        if (rc < 0 && outErr) *outErr = @"blit: invalid texture-to-texture copy";
        return rc;
    case 3:
        if (!b->sb || !b->db) { if (outErr) *outErr = @"blit: a buffer range is outside its buffer"; return -1; }
        rc = rn_vk_render_batch_copy_buffer(batch, b->sb->b, b->soff, b->db->b, b->doff, b->size);
        if (rc < 0 && outErr) *outErr = @"blit: a buffer range is outside its buffer";
        return rc;
    case 4: {
        if (!b->db) { if (outErr) *outErr = @"fillBuffer: the range is outside the buffer"; return -1; }
        rn_vk_buffer *scratch = NULL;
        rc = rn_vk_render_batch_fill_buffer(batch, b->db->b, b->doff, b->size, b->value, &scratch);
        if (scratch) [uploads addObject:[NSValue valueWithPointer:scratch]];
        if (rc < 0 && outErr) *outErr = @"fillBuffer: the range is outside the buffer";
        return rc;
    }
    case 5:
        if (!b->dt) { if (outErr) *outErr = @"generateMipmaps: texture format or layout is unsupported"; return -1; }
        rc = rn_vk_render_batch_generate_mipmaps(batch, b->dt->img);
        if (rc < 0 && outErr) *outErr = @"generateMipmaps: texture format or layout is unsupported";
        return rc;
    case 6: {
        if (!b->db || !b->db->b || !b->db->cpuShadow) return 1;
        BOOL clearedDirty = NO;
        @synchronized (b->db) {
            if (b->db->hasDirtyRange_) {
                b->db->hasDirtyRange_ = NO;
                b->db->dirtyLo_ = 0;
                b->db->dirtyHi_ = 0;
                clearedDirty = YES;
            }
        }
        if (clearedDirty) atomic_fetch_sub_explicit(&g_managed_dirty, 1, memory_order_release);
        rn_vk_render_batch_resource_barrier(batch);
        rc = rn_vk_render_batch_copy_buffer(batch, b->db->b, 0, b->db->cpuShadow, 0, b->db->len);
        if (rc < 0 && outErr) *outErr = @"synchronizeResource: managed buffer readback failed";
        return rc;
    }
    default:
        if (outErr) *outErr = @"blit: unknown operation";
        return -1;
    }
}

// A depth or stencil plane between a mapped buffer and a texture when one VkBufferImageCopy cannot do it (an offset that is not a multiple of 4, say): the rows are repacked tight into a
// staging buffer and one aspect copy runs on the card, synchronously. Padding of the client buffer is never touched; nothing is written back unless the batch finished. A private buffer
// that would need this is refused (no wrong-byte memcpy).
static NSString *rn_stage_depth_blit(rn_vk *vk, RNBlit *b, uint32_t aspect) {
    const BOOL up = b->kind == 0;
    RedNaviMTLTexture *t = up ? b->dt : b->st;
    RedNaviMTLBuffer *bf = up ? b->sb : b->db;
    const MTLOrigin o = up ? b->dorg : b->so;
    const NSUInteger level = up ? b->destLevel : b->sourceLevel, slice = up ? b->destSlice : b->sourceSlice;
    const NSUInteger bpr = up ? b->sbpr : b->dbpr, bpi = up ? b->sbpi : b->dbpi, off = up ? b->soff : b->doff;
    if (!b->sz.width || !b->sz.height || !b->sz.depth) return nil;
    if (!vk || !t->img || !bf->b) return @"blit: the depth or stencil copy has no image or buffer";
    uint8_t *raw = (uint8_t *)rn_vk_buffer_contents(bf->b);
    if (!raw) return @"blit: a depth or stencil copy that needs repacking is not supported for a private buffer";
    const NSUInteger levelW = t->w >> (level < 63 ? level : 63), levelH = t->h >> (level < 63 ? level : 63), levelD = t->ttype == MTLTextureType3D ? t->d >> (level < 63 ? level : 63) : 1;
    const MTLSize levelExtent = MTLSizeMake(levelW ? levelW : 1, levelH ? levelH : 1, levelD ? levelD : 1);
    if (level >= t->levels || slice >= rn_vk_image_layers(t->img) || !rn_texture_region_fits(o, b->sz, levelExtent) || level > UINT32_MAX || slice > UINT32_MAX || o.x > UINT32_MAX || o.y > UINT32_MAX || o.z > UINT32_MAX ||
        b->sz.width > UINT32_MAX || b->sz.height > UINT32_MAX || b->sz.depth > UINT32_MAX) return @"blit: invalid texture subresource or region";
    const NSUInteger texel = aspect == RN_VK_BLIT_ASPECT_STENCIL ? 1u : (rn_pf_needs_plane(t->pf) ? 4u : t->texel);
    NSUInteger rowBytes, span, last, plane, total;
    if (__builtin_mul_overflow(b->sz.width, texel, &rowBytes) || bpr < rowBytes) return @"blit: bytesPerRow is smaller than a row of the region";
    if (__builtin_mul_overflow(b->sz.height - 1, bpr, &span) || __builtin_add_overflow(span, rowBytes, &span) || (b->sz.depth > 1 && bpi < span) ||
        __builtin_mul_overflow(b->sz.depth - 1, bpi, &last) || __builtin_add_overflow(last, span, &last) || off > bf->len || last > bf->len - off)
        return @"blit: the region is outside the buffer";
    if (__builtin_mul_overflow(rowBytes, b->sz.height, &plane) || __builtin_mul_overflow(plane, b->sz.depth, &total)) return @"blit: the region is too large";
    rn_vk_buffer *scratch = rn_vk_upload_acquire(vk, total);
    uint8_t *sc = scratch ? (uint8_t *)rn_vk_buffer_contents(scratch) : NULL;
    if (!sc) { if (scratch) rn_vk_buffer_destroy(vk, scratch); return @"blit: staging allocation failed"; }
    if (up)
        for (NSUInteger z = 0; z < b->sz.depth; z++) for (NSUInteger y = 0; y < b->sz.height; y++)
            memcpy(sc + z * plane + y * rowBytes, raw + off + z * bpi + y * bpr, rowBytes);
    rn_vk_render_batch *batch = rn_vk_render_batch_begin(vk);
    if (!batch) { rn_vk_upload_release(vk, scratch); return @"blit: no render batch"; }
    const int rc = up
        ? rn_vk_render_batch_copy_buffer_to_image_aspect(batch, scratch, 0, rowBytes, plane, t->img, (uint32_t)level, (uint32_t)slice, (uint32_t)o.x, (uint32_t)o.y, (uint32_t)o.z,
              (uint32_t)b->sz.width, (uint32_t)b->sz.height, (uint32_t)b->sz.depth, aspect)
        : rn_vk_render_batch_copy_image_to_buffer_aspect(batch, t->img, (uint32_t)level, (uint32_t)slice, (uint32_t)o.x, (uint32_t)o.y, (uint32_t)o.z,
              (uint32_t)b->sz.width, (uint32_t)b->sz.height, (uint32_t)b->sz.depth, scratch, 0, rowBytes, plane, aspect);
    if (rc != 1) {
        rn_vk_render_batch_abort(batch);
        rn_vk_upload_release(vk, scratch);
        return @"blit: this depth or stencil region cannot be copied (layout, plane, format or multisampling)";
    }
    const int frc = rn_vk_render_batch_finish(batch);
    if (frc) {
        if (frc == RN_VK_UNCONFIRMED) rn_vk_buffer_destroy(vk, scratch);   // possibly still in flight: never recycled
        else rn_vk_upload_release(vk, scratch);
        return @"blit: the depth or stencil copy did not complete";
    }
    if (!up)
        for (NSUInteger z = 0; z < b->sz.depth; z++) for (NSUInteger y = 0; y < b->sz.height; y++)
            memcpy(raw + off + z * bpi + y * bpr, sc + z * plane + y * rowBytes, rowBytes);
    rn_vk_upload_release(vk, scratch);
    return nil;
}

// A copy that has no raw host path (depth, stencil, multisampled): one synchronous batch through the same encoder as the GPU route, which validates it; a copy the encoder would
// leave to a host fallback (an overlap) is refused here, never done raw.
static NSString *rn_sync_gpu_blit(rn_vk *vk, RNBlit *b) {
    if (!vk || !b->st || !b->dt || !b->st->img || !b->dt->img) return @"blit: a texture has no image";
    rn_vk_render_batch *batch = rn_vk_render_batch_begin(vk);
    if (!batch) return @"blit: no render batch";
    NSString *why = nil;
    const int rc = rn_encode_gpu_blit(batch, b, nil, &why);
    if (rc != 1) {
        rn_vk_render_batch_abort(batch);
        return why ?: @"blit: this depth, stencil or multisampled copy is not valid (overlap, format, aspect or subresource)";
    }
    return rn_vk_render_batch_finish(batch) ? @"blit: the copy did not complete" : nil;
}

static void rn_copy_texture_blocks(uint8_t *dp, const uint8_t *sp,
                                   NSUInteger sox, NSUInteger soy, NSUInteger soz, NSUInteger sew, NSUInteger seh,
                                   NSUInteger dox, NSUInteger doy, NSUInteger doz, NSUInteger dew, NSUInteger deh,
                                   NSUInteger bw, NSUInteger bh, NSUInteger depth, NSUInteger texel) {
    if (!bw || !bh || !depth) return;
    const BOOL sameSubresource = (sp == dp);
    const BOOL reverseZ = sameSubresource && doz > soz;
    if (sameSubresource && bw == sew && bw == dew) {
        // A single memmove handles overlapping full rows; slices may still have gaps.
        const NSUInteger row = bw * texel, bytes = bh * row;
        const uint8_t *src = sp + (soz * seh + soy) * row;
        uint8_t *dst = dp + (doz * deh + doy) * row;
        if (depth == 1 || (bh == seh && bh == deh)) {
            memmove(dst, src, depth * bytes);
        } else {
            for (NSUInteger zi = 0; zi < depth; zi++) {
                const NSUInteger z = reverseZ ? depth - 1 - zi : zi;
                memmove(dst + z * deh * row, src + z * seh * row, bytes);
            }
        }
        return;
    }
    const BOOL reverseY = sameSubresource && doz == soz && doy > soy;
    for (NSUInteger zi = 0; zi < depth; zi++) {
        const NSUInteger z = reverseZ ? (depth - 1 - zi) : zi;
        for (NSUInteger yi = 0; yi < bh; yi++) {
            const NSUInteger y = reverseY ? (bh - 1 - yi) : yi;
            const NSUInteger srcIndex = (((soz + z) * seh + soy + y) * sew + sox) * texel;
            const NSUInteger dstIndex = (((doz + z) * deh + doy + y) * dew + dox) * texel;
            memmove(dp + dstIndex, sp + srcIndex, bw * texel);
        }
    }
}

static NSString *rn_run_blit(RNBlit *b) {
    rn_vk *vk = rn_vk_shared();
    switch (b->kind) {
    case 0: case 1: {
        RedNaviMTLTexture *t = b->kind == 0 ? b->dt : b->st;
        RedNaviMTLBuffer *bf = b->kind == 0 ? b->sb : b->db;
        const MTLOrigin o = b->kind == 0 ? b->dorg : b->so;
        const NSUInteger bpr = b->kind == 0 ? b->sbpr : b->dbpr, off = b->kind == 0 ? b->soff : b->doff;
        if (!t || !bf) {
            static int said; if (said < 40) { said++; rn_log("blit kind %d failed: texture %p (alen %lu, %lux%lu fmt %lu type %ld), buffer %p, region %lux%lu at (%lu,%lu), bpr %lu", b->kind, (__bridge void *)t, t ? (unsigned long)t->alen : 0ul, t ? (unsigned long)t->w : 0ul, t ? (unsigned long)t->h : 0ul, t ? (unsigned long)t->pf : 0ul, t ? (long)t->ttype : -1l, (__bridge void *)bf, (unsigned long)b->sz.width, (unsigned long)b->sz.height, (unsigned long)o.x, (unsigned long)o.y, (unsigned long)bpr); }
            return @"blit: a texture or buffer is missing";
        }
        const uint32_t aspectSel = rn_blit_aspect_of(b->blitOptions);
        { NSString *problem = rn_buffer_blit_option_problem(t, aspectSel); if (problem) return problem; }
        if (!b->sz.width || !b->sz.height || !b->sz.depth) return nil;      // a legitimate empty copy needs no mirror and no realization
        if (rn_pf_is_depth_stencil(t->pf) && (aspectSel != RN_VK_BLIT_ASPECT_DEFAULT || rn_pf_needs_plane(t->pf))) return rn_stage_depth_blit(vk, b, aspectSel);
        MTLSize extent;
        uint8_t *tex = b->kind == 0 ? [t subresource:b->destLevel slice:b->destSlice extent:&extent] :
            [t subresource:b->sourceLevel slice:b->sourceSlice extent:&extent];
        if (!tex || !rn_texture_region_fits(o, b->sz, extent)) return @"blit: invalid texture subresource or region";
        if (!b->sz.width || !b->sz.height || !b->sz.depth) return nil;
        const NSUInteger bd = t->blockDim ? t->blockDim : 1;
        if ((o.x % bd) || (o.y % bd)) return @"blit: compressed texture origin is not block-aligned";
        const NSUInteger bw = (b->sz.width + bd - 1) / bd, bh = (b->sz.height + bd - 1) / bd;
        const NSUInteger ew = (extent.width + bd - 1) / bd, eh = (extent.height + bd - 1) / bd;
        const NSUInteger ox = o.x / bd, oy = o.y / bd;
        const NSUInteger rowBytes = bw * t->texel;
        if (bpr < rowBytes) return @"blit: bytesPerRow is smaller than a row of the region";
        NSUInteger bpi = b->kind == 0 ? b->sbpi : b->dbpi;
        NSUInteger span, last;
        if (__builtin_mul_overflow(bh - 1, bpr, &span) || __builtin_add_overflow(span, rowBytes, &span) ||
            (b->sz.depth > 1 && bpi < span) || __builtin_mul_overflow(b->sz.depth - 1, bpi, &last) ||
            __builtin_add_overflow(last, span, &last) || off > bf->len || last > bf->len - off) return @"blit: the region is outside the buffer";
        uint8_t *rawBuf = (uint8_t *)rn_vk_buffer_contents(bf->b);
        rn_vk_buffer *stage = NULL;
        uint8_t *buf = rawBuf ? rawBuf + off : NULL;
        if (!buf) {
            stage = vk ? rn_vk_upload_acquire(vk, last) : NULL;
            if (!stage) return @"blit: staging allocation failed for private buffer";
            if (b->kind == 0 || bpr > rowBytes || (b->sz.depth > 1 && bpi > span)) {
                if (!rn_vk_buffer_copy(vk, bf->b, off, stage, 0, last)) {
                    rn_vk_buffer_destroy(vk, stage);
                    return @"blit: private buffer staging read failed";
                }
            }
            buf = (uint8_t *)rn_vk_buffer_contents(stage);
        }
        for (NSUInteger z = 0; z < b->sz.depth; z++) for (NSUInteger y = 0; y < bh; y++) {
            uint8_t *tp = tex + (((o.z + z) * eh + oy + y) * ew + ox) * t->texel;
            uint8_t *bp = buf + z * bpi + y * bpr;
            if (b->kind == 0) memcpy(tp, bp, rowBytes); else memcpy(bp, tp, rowBytes);
        }
        if (stage) {
            int ok = 1;
            if (b->kind == 1) ok = rn_vk_buffer_copy(vk, stage, 0, bf->b, off, last);
            if (ok) rn_vk_upload_release(vk, stage);
            else rn_vk_buffer_destroy(vk, stage);
            if (!ok) return @"blit: private buffer staging write failed";
        }
        if (rn_diag && rn_env_flags()->logArrays && t->ttype == MTLTextureType2DArray && rawBuf) rn_log("blit kind %d: 2D array %lux%lux%lu, region %lux%lux%lu at (%lu,%lu,%lu), buffer %p offset %lu bpr %lu, first bytes %08x", b->kind, (unsigned long)t->w, (unsigned long)t->h, (unsigned long)t->d, (unsigned long)b->sz.width, (unsigned long)b->sz.height, (unsigned long)b->sz.depth, (unsigned long)o.x, (unsigned long)o.y, (unsigned long)o.z, (__bridge void *)bf, (unsigned long)off, (unsigned long)bpr, *(const uint32_t *)(rawBuf + off + 6 * bpr + 8));
        if (b->kind == 0) rn_vk_image_host_wrote(t->img);
        return nil;
    }
    case 2: {
        RedNaviMTLTexture *s2 = b->st, *d2 = b->dt;
        if (!s2 || !d2) return @"blit: a texture is missing";
        if (rn_pf_is_depth_stencil(s2->pf) != rn_pf_is_depth_stencil(d2->pf)) return @"blit: a depth or stencil texture cannot be copied to or from a colour texture";
        if (rn_pf_is_depth_stencil(s2->pf) || s2->samples > 1 || d2->samples > 1) return rn_sync_gpu_blit(vk, b);   // depth, stencil and multisampled images have no raw host mirror
        const NSUInteger sbd = s2->blockDim ? s2->blockDim : 1, dbd = d2->blockDim ? d2->blockDim : 1;
        if (s2->texel != d2->texel || sbd != dbd) return @"blit: the textures have different texel sizes";
        MTLSize src, dst;
        const uint8_t *sp = [s2 subresource:b->sourceLevel slice:b->sourceSlice extent:&src];
        uint8_t *dp = [d2 subresource:b->destLevel slice:b->destSlice extent:&dst];
        if (!sp || !dp || !rn_texture_region_fits(b->so, b->sz, src) || !rn_texture_region_fits(b->dorg, b->sz, dst))
            return @"blit: invalid texture subresource or region";
        if ((b->so.x % sbd) || (b->so.y % sbd) || (b->dorg.x % dbd) || (b->dorg.y % dbd))
            return @"blit: compressed texture origin is not block-aligned";
        const NSUInteger bw = (b->sz.width + sbd - 1) / sbd, bh = (b->sz.height + sbd - 1) / sbd;
        const NSUInteger sew = (src.width + sbd - 1) / sbd, seh = (src.height + sbd - 1) / sbd;
        const NSUInteger dew = (dst.width + dbd - 1) / dbd, deh = (dst.height + dbd - 1) / dbd;
        const NSUInteger sox = b->so.x / sbd, soy = b->so.y / sbd, dox = b->dorg.x / dbd, doy = b->dorg.y / dbd;
        rn_copy_texture_blocks(dp, sp, sox, soy, b->so.z, sew, seh,
                               dox, doy, b->dorg.z, dew, deh, bw, bh, b->sz.depth, s2->texel);
        rn_vk_image_host_wrote(d2->img);
        return nil;

    }
    case 3: {
        if (!b->sb || !b->db || b->soff > b->sb->len || b->size > b->sb->len - b->soff ||
            b->doff > b->db->len || b->size > b->db->len - b->doff) return @"blit: a buffer range is outside its buffer";
        if (!b->size) return nil;
        uint8_t *sp = (uint8_t *)rn_vk_buffer_contents(b->sb->b);
        uint8_t *dp = (uint8_t *)rn_vk_buffer_contents(b->db->b);
        if (sp && dp) {
            memmove(dp + b->doff, sp + b->soff, b->size);
            return nil;
        }
        if (b->sb != b->db && vk && rn_vk_buffer_copy(vk, b->sb->b, b->soff, b->db->b, b->doff, b->size))
            return nil;
        rn_vk_buffer *stage = vk ? rn_vk_upload_acquire(vk, b->size) : NULL;
        if (!stage) return @"blit: staging allocation failed for private buffer copy";
        int ok = sp ? (memcpy(rn_vk_buffer_contents(stage), sp + b->soff, b->size), 1)
                    : rn_vk_buffer_copy(vk, b->sb->b, b->soff, stage, 0, b->size);
        if (ok) {
            ok = dp ? (memcpy(dp + b->doff, rn_vk_buffer_contents(stage), b->size), 1)
                    : rn_vk_buffer_copy(vk, stage, 0, b->db->b, b->doff, b->size);
        }
        if (ok) rn_vk_upload_release(vk, stage);
        else rn_vk_buffer_destroy(vk, stage);
        return ok ? nil : @"blit: private buffer copy failed";
    }
    case 4: {
        if (!b->db || b->doff > b->db->len || b->size > b->db->len - b->doff) return @"fillBuffer: the range is outside the buffer";
        if (!b->size) return nil;
        uint8_t *dp = (uint8_t *)rn_vk_buffer_contents(b->db->b);
        if (dp) {
            memset(dp + b->doff, b->value, b->size);
            return nil;
        }
        const size_t chunkMax = MIN((size_t)b->size, (size_t)(4u << 20));
        rn_vk_buffer *stage = vk ? rn_vk_upload_acquire(vk, chunkMax) : NULL;
        if (!stage) return @"fillBuffer: staging allocation failed for private buffer";
        memset(rn_vk_buffer_contents(stage), b->value, chunkMax);
        int ok = 1;
        for (NSUInteger pos = 0; ok && pos < b->size; pos += chunkMax) {
            const size_t chunk = MIN(chunkMax, (size_t)(b->size - pos));
            ok = rn_vk_buffer_copy(vk, stage, 0, b->db->b, b->doff + pos, chunk);
        }
        if (ok) rn_vk_upload_release(vk, stage);
        else rn_vk_buffer_destroy(vk, stage);
        return ok ? nil : @"fillBuffer: private buffer fill failed";
    }
    case 5:
        return b->dt && rn_vk_generate_mipmaps(vk, b->dt->img) ? nil : @"generateMipmaps: texture format or layout is unsupported";
    case 6: {
        // MTLStorageModeManaged synchronization: order prior GPU writes and refresh CPU staging copy.
        if (vk) (void)rn_vk_resource_barrier(vk);
        if (b->db) {
            BOOL clearedDirty = NO;
            @synchronized (b->db) {
                if (b->db->hasDirtyRange_) {
                    b->db->hasDirtyRange_ = NO;
                    b->db->dirtyLo_ = 0;
                    b->db->dirtyHi_ = 0;
                    clearedDirty = (b->db->cpuShadow != NULL);
                }
            }
            if (clearedDirty) atomic_fetch_sub_explicit(&g_managed_dirty, 1, memory_order_release);
            if (b->db->cpuShadow && b->db->b && vk) {
                if (!rn_vk_buffer_copy(vk, b->db->b, 0, b->db->cpuShadow, 0, b->db->len))
                    return @"synchronizeResource: managed buffer readback failed";
            }
        }
        if (b->dt && b->dt->img && vk) {
            (void)rn_vk_image_sync_to_host(vk, b->dt->img);
        }
        return nil;
    }
    }
    return @"blit: unknown operation";
}

@interface RedNaviMTLBlitCommandEncoder : NSObject {
    RedNaviMTLCommandBuffer *cb;
    NSString *label_;
@public
    NSMutableArray *postCounterOps;
    RNEncoderInfo *info;                        // with the command buffer's encoder execution status option
@protected
    BOOL ended;
}
- (instancetype)initWithCommandBuffer:(RedNaviMTLCommandBuffer *)c;
@end
@implementation RedNaviMTLBlitCommandEncoder
+ (void)load { class_addProtocol(self, @protocol(MTLBlitCommandEncoder)); class_addProtocol(self, @protocol(MTLCommandEncoder)); }
- (instancetype)initWithCommandBuffer:(RedNaviMTLCommandBuffer *)c { if ((self = [super init])) cb = c; return self; }
- (id<MTLDevice>)device { return cb->dev; }
- (NSString *)label { return label_; }
- (void)setLabel:(NSString *)l { label_ = [l copy]; if (info) info->label_ = label_; }
- (uint64_t)globalTraceObjectID { return (uint64_t)(uintptr_t)self; }
- (RNBlit *)add:(int)kind {
    RNBlit *b = [RNBlit new];
    b->kind = kind;
    [cb->records addObject:b];
    return b;
}
- (void)copyFromBuffer:(id<MTLBuffer>)buf sourceOffset:(NSUInteger)so sourceBytesPerRow:(NSUInteger)bpr sourceBytesPerImage:(NSUInteger)bpi sourceSize:(MTLSize)size toTexture:(id<MTLTexture>)tex
      destinationSlice:(NSUInteger)slice destinationLevel:(NSUInteger)level destinationOrigin:(MTLOrigin)origin {
    RNBlit *b = [self add:0];
    b->sb = (RedNaviMTLBuffer *)buf; b->soff = so; b->sbpr = bpr; b->dt = (RedNaviMTLTexture *)tex; b->dorg = origin; b->sz = size;
    b->sbpi = bpi; b->destLevel = level; b->destSlice = slice;
}
- (void)copyFromBuffer:(id<MTLBuffer>)buf sourceOffset:(NSUInteger)so sourceBytesPerRow:(NSUInteger)bpr sourceBytesPerImage:(NSUInteger)bpi sourceSize:(MTLSize)size toTexture:(id<MTLTexture>)tex
      destinationSlice:(NSUInteger)slice destinationLevel:(NSUInteger)level destinationOrigin:(MTLOrigin)origin options:(MTLBlitOption)options {
    RNBlit *b = [self add:0];
    b->sb = (RedNaviMTLBuffer *)buf; b->soff = so; b->sbpr = bpr; b->dt = (RedNaviMTLTexture *)tex; b->dorg = origin; b->sz = size;
    b->sbpi = bpi; b->destLevel = level; b->destSlice = slice; b->blitOptions = options;
}
- (void)copyFromTexture:(id<MTLTexture>)tex sourceSlice:(NSUInteger)slice sourceLevel:(NSUInteger)level sourceOrigin:(MTLOrigin)origin sourceSize:(MTLSize)size toBuffer:(id<MTLBuffer>)buf
      destinationOffset:(NSUInteger)doff destinationBytesPerRow:(NSUInteger)bpr destinationBytesPerImage:(NSUInteger)bpi {
    RNBlit *b = [self add:1];
    b->st = (RedNaviMTLTexture *)tex; b->so = origin; b->sz = size; b->db = (RedNaviMTLBuffer *)buf; b->doff = doff; b->dbpr = bpr;
    b->dbpi = bpi; b->sourceLevel = level; b->sourceSlice = slice;
}
- (void)copyFromTexture:(id<MTLTexture>)tex sourceSlice:(NSUInteger)slice sourceLevel:(NSUInteger)level sourceOrigin:(MTLOrigin)origin sourceSize:(MTLSize)size toBuffer:(id<MTLBuffer>)buf
      destinationOffset:(NSUInteger)doff destinationBytesPerRow:(NSUInteger)bpr destinationBytesPerImage:(NSUInteger)bpi options:(MTLBlitOption)options {
    RNBlit *b = [self add:1];
    b->st = (RedNaviMTLTexture *)tex; b->so = origin; b->sz = size; b->db = (RedNaviMTLBuffer *)buf; b->doff = doff; b->dbpr = bpr;
    b->dbpi = bpi; b->sourceLevel = level; b->sourceSlice = slice; b->blitOptions = options;
}
- (void)copyFromTexture:(id<MTLTexture>)src sourceSlice:(NSUInteger)ss sourceLevel:(NSUInteger)sl sourceOrigin:(MTLOrigin)so sourceSize:(MTLSize)size toTexture:(id<MTLTexture>)dst
       destinationSlice:(NSUInteger)ds destinationLevel:(NSUInteger)dl destinationOrigin:(MTLOrigin)dorg {
    RNBlit *b = [self add:2];
    b->st = (RedNaviMTLTexture *)src; b->so = so; b->sz = size; b->dt = (RedNaviMTLTexture *)dst; b->dorg = dorg;
    b->sourceLevel = sl; b->sourceSlice = ss; b->destLevel = dl; b->destSlice = ds;
}
// The size of a mip level, never zero and safe for any level number.
static MTLSize rn_copy_mip_extent(id<MTLTexture> t, NSUInteger level) {
    const NSUInteger bits = sizeof(NSUInteger) * 8;
    if (level >= bits) return MTLSizeMake(1, 1, 1);
    return MTLSizeMake(MAX((NSUInteger)1, t.width >> level), MAX((NSUInteger)1, t.height >> level), MAX((NSUInteger)1, t.depth >> level));
}
- (void)copyFromTexture:(id<MTLTexture>)src toTexture:(id<MTLTexture>)dst {
    // as the SDK describes: the source mip M with the dimensions of the destination's first mip, else the destination mip M with those of the source's first
    const NSUInteger sourceLevels = src.mipmapLevelCount, destLevels = dst.mipmapLevelCount;
    NSUInteger sl = NSUIntegerMax, dl = NSUIntegerMax;
    const MTLSize d0 = rn_copy_mip_extent(dst, 0), s0 = rn_copy_mip_extent(src, 0);
    for (NSUInteger m = 0; m < sourceLevels && sl == NSUIntegerMax; m++) {
        const MTLSize e = rn_copy_mip_extent(src, m);
        if (e.width == d0.width && e.height == d0.height && e.depth == d0.depth) { sl = m; dl = 0; }
    }
    for (NSUInteger m = 0; m < destLevels && sl == NSUIntegerMax; m++) {
        const MTLSize e = rn_copy_mip_extent(dst, m);
        if (e.width == s0.width && e.height == s0.height && e.depth == s0.depth) { sl = 0; dl = m; }
    }
    if (sl == NSUIntegerMax) { [cb fail:@"blit: no mip level of one texture has the size of the first mip of the other"]; return; }
    const NSUInteger levels = MIN(sourceLevels - sl, destLevels - dl), slices = MIN(rn_texture_slice_count(src), rn_texture_slice_count(dst));
    [self copyFromTexture:src sourceSlice:0 sourceLevel:sl toTexture:dst destinationSlice:0 destinationLevel:dl sliceCount:slices levelCount:levels];
}
static MTLPixelFormat rn_linear_equiv_format(MTLPixelFormat pf) {
    switch (pf) {
    case MTLPixelFormatR8Unorm_sRGB: return MTLPixelFormatR8Unorm;
    case MTLPixelFormatRG8Unorm_sRGB: return MTLPixelFormatRG8Unorm;
    case MTLPixelFormatRGBA8Unorm_sRGB: return MTLPixelFormatRGBA8Unorm;
    case MTLPixelFormatBGRA8Unorm_sRGB: return MTLPixelFormatBGRA8Unorm;
    case MTLPixelFormatBC1_RGBA_sRGB: return MTLPixelFormatBC1_RGBA;
    case MTLPixelFormatBC2_RGBA_sRGB: return MTLPixelFormatBC2_RGBA;
    case MTLPixelFormatBC3_RGBA_sRGB: return MTLPixelFormatBC3_RGBA;
    case MTLPixelFormatBC7_RGBAUnorm_sRGB: return MTLPixelFormatBC7_RGBAUnorm;
    default: return pf;
    }
}
- (void)copyFromTexture:(id<MTLTexture>)src sourceSlice:(NSUInteger)ss sourceLevel:(NSUInteger)sl toTexture:(id<MTLTexture>)dst destinationSlice:(NSUInteger)ds destinationLevel:(NSUInteger)dl sliceCount:(NSUInteger)n levelCount:(NSUInteger)lc {
    // every pair is checked before any record is appended: a bad request leaves no partial sequence
    const NSUInteger sourceSlices = rn_texture_slice_count(src), destSlices = rn_texture_slice_count(dst);
    const BOOL fmtOk = (rn_linear_equiv_format(src.pixelFormat) == rn_linear_equiv_format(dst.pixelFormat));
    if (!fmtOk || src.sampleCount != dst.sampleCount) { [cb fail:@"blit: the textures differ in pixel format or sample count"]; return; }
    if (ss > sourceSlices || n > sourceSlices - ss || ds > destSlices || n > destSlices - ds ||
        sl > src.mipmapLevelCount || lc > src.mipmapLevelCount - sl || dl > dst.mipmapLevelCount || lc > dst.mipmapLevelCount - dl) {
        [cb fail:@"blit: the slice or mip range is outside a texture"];
        return;
    }
    for (NSUInteger level = 0; level < lc; level++) {
        const MTLSize a = rn_copy_mip_extent(src, sl + level), c = rn_copy_mip_extent(dst, dl + level);
        if (a.width != c.width || a.height != c.height || a.depth != c.depth) { [cb fail:@"blit: a source mip and its destination mip differ in size"]; return; }
    }
    const MTLOrigin origin = MTLOriginMake(0, 0, 0);
    for (NSUInteger level = 0; level < lc; level++) {
        const MTLSize size = rn_copy_mip_extent(src, sl + level);
        for (NSUInteger slice = 0; slice < n; slice++)
            [self copyFromTexture:src sourceSlice:ss + slice sourceLevel:sl + level sourceOrigin:origin sourceSize:size
                       toTexture:dst destinationSlice:ds + slice destinationLevel:dl + level destinationOrigin:origin];
    }
}
- (void)copyFromBuffer:(id<MTLBuffer>)src sourceOffset:(NSUInteger)so toBuffer:(id<MTLBuffer>)dst destinationOffset:(NSUInteger)doff size:(NSUInteger)size {
    RNBlit *b = [self add:3];
    b->sb = (RedNaviMTLBuffer *)src; b->soff = so; b->db = (RedNaviMTLBuffer *)dst; b->doff = doff; b->size = size;
}
- (void)recordICBBlit:(RedNaviMTLIndirectCommandBuffer *)source destination:(RedNaviMTLIndirectCommandBuffer *)destination
                  range:(NSRange)range destinationIndex:(NSUInteger)index {
    if (!range.length) return;
    RNICBBlit *blit = [RNICBBlit new];
    blit->source = source;
    blit->destination = destination;
    blit->range = range;
    blit->destinationIndex = index;
    atomic_store_explicit(&cb->usesIndirectCommands, true, memory_order_relaxed);
    [cb->records addObject:blit];
}
- (void)resetCommandsInBuffer:(id<MTLIndirectCommandBuffer>)buffer withRange:(NSRange)range {
    RedNaviMTLIndirectCommandBuffer *checked = rn_icb_checked(cb, buffer, range);
    if (checked) [self recordICBBlit:nil destination:checked range:range destinationIndex:0];
}
- (void)copyIndirectCommandBuffer:(id<MTLIndirectCommandBuffer>)source sourceRange:(NSRange)range
                      destination:(id<MTLIndirectCommandBuffer>)destination destinationIndex:(NSUInteger)index {
    RedNaviMTLIndirectCommandBuffer *src = rn_icb_checked(cb, source, range);
    RedNaviMTLIndirectCommandBuffer *dst = rn_icb_checked(cb, destination, NSMakeRange(index, range.length));
    if (!src || !dst) return;
    MTLIndirectCommandBufferDescriptor *a = src->descriptor, *b = dst->descriptor;
    if ((a.commandTypes & ~b.commandTypes) || a.inheritPipelineState != b.inheritPipelineState ||
        a.inheritBuffers != b.inheritBuffers || a.maxVertexBufferBindCount > b.maxVertexBufferBindCount ||
        a.maxFragmentBufferBindCount > b.maxFragmentBufferBindCount || a.maxKernelBufferBindCount > b.maxKernelBufferBindCount) {
        [cb fail:@"Indirect command buffer copy has incompatible descriptors"];
        return;
    }
    if (@available(macOS 14.0, *)) {
        if ((a.supportDynamicAttributeStride && !b.supportDynamicAttributeStride) ||
            a.maxKernelThreadgroupMemoryBindCount > b.maxKernelThreadgroupMemoryBindCount) {
            [cb fail:@"Indirect command buffer copy exceeds the destination layout"];
            return;
        }
    }
    [self recordICBBlit:src destination:dst range:range destinationIndex:index];
}
- (void)optimizeIndirectCommandBuffer:(id<MTLIndirectCommandBuffer>)buffer withRange:(NSRange)range {
    RedNaviMTLIndirectCommandBuffer *checked = rn_icb_checked(cb, buffer, range);
    if (checked) [self recordICBBlit:checked destination:nil range:range destinationIndex:0];
}
- (void)fillBuffer:(id<MTLBuffer>)buf range:(NSRange)range value:(uint8_t)value {
    RNBlit *b = [self add:4];
    b->db = (RedNaviMTLBuffer *)buf; b->doff = range.location; b->size = range.length; b->value = value;
}
- (void)generateMipmapsForTexture:(id<MTLTexture>)texture {
    RNBlit *b = [self add:5];
    if ([texture isKindOfClass:[RedNaviMTLTexture class]]) b->dt = (RedNaviMTLTexture *)texture;
}
- (void)synchronizeResource:(id<MTLResource>)resource {
    if ([resource isKindOfClass:[RedNaviMTLBuffer class]]) {
        RNBlit *b = [self add:6];
        b->db = (RedNaviMTLBuffer *)resource;
    } else if ([resource isKindOfClass:[RedNaviMTLTexture class]]) {
        RNBlit *b = [self add:6];
        b->dt = (RedNaviMTLTexture *)resource;
    }
}
- (void)synchronizeTexture:(id<MTLTexture>)texture slice:(NSUInteger)slice level:(NSUInteger)level {
    if ([texture isKindOfClass:[RedNaviMTLTexture class]]) {
        RNBlit *b = [self add:6];
        b->dt = (RedNaviMTLTexture *)texture;
        b->destSlice = slice;
        b->destLevel = level;
    }
}
- (void)optimizeContentsForGPUAccess:(id<MTLTexture>)texture {}
- (void)optimizeContentsForGPUAccess:(id<MTLTexture>)texture slice:(NSUInteger)slice level:(NSUInteger)level {}
- (void)optimizeContentsForCPUAccess:(id<MTLTexture>)texture {}
- (void)optimizeContentsForCPUAccess:(id<MTLTexture>)texture slice:(NSUInteger)slice level:(NSUInteger)level {}
- (void)sampleCountersInBuffer:(id<MTLCounterSampleBuffer>)sampleBuffer atSampleIndex:(NSUInteger)sampleIndex withBarrier:(BOOL)barrier {
    if (![sampleBuffer isKindOfClass:[RedNaviMTLCounterSampleBuffer class]]) return;
    RNCounterOp *op = [RNCounterOp new];
    op->kind = 0; op->csb = (RedNaviMTLCounterSampleBuffer *)sampleBuffer;
    op->index = (uint32_t)sampleIndex; op->bottomOfPipe = barrier;
    [cb->records addObject:op];
}
- (void)resolveCounters:(id<MTLCounterSampleBuffer>)sampleBuffer inRange:(NSRange)range destinationBuffer:(id<MTLBuffer>)destinationBuffer destinationOffset:(NSUInteger)destinationOffset {
    if (![sampleBuffer isKindOfClass:[RedNaviMTLCounterSampleBuffer class]] || ![destinationBuffer isKindOfClass:[RedNaviMTLBuffer class]]) return;
    RNCounterOp *op = [RNCounterOp new];
    op->kind = 1; op->csb = (RedNaviMTLCounterSampleBuffer *)sampleBuffer;
    op->index = (uint32_t)range.location; op->count = (uint32_t)range.length;
    op->dst = (RedNaviMTLBuffer *)destinationBuffer; op->dstOffset = destinationOffset;
    [cb->records addObject:op];
}
- (void)updateFence:(id<MTLFence>)fence { [cb->records addObject:rn_fence_op(cb->dev, fence, NO)]; }
- (void)waitForFence:(id<MTLFence>)fence { [cb->records addObject:rn_fence_op(cb->dev, fence, YES)]; }
#if __has_include(<Metal/MTL4CommandQueue.h>)
- (void)barrierAfterQueueStages:(MTLStages)afterQueueStages beforeStages:(MTLStages)beforeStages API_AVAILABLE(macos(26.0)) {
    if (afterQueueStages && beforeStages) {
        RNFenceOp *op = [RNFenceOp new];
        op->barrierOnly = YES;
        [cb->records addObject:op];
    }
}
#endif
- (void)endEncoding {
    if (ended) return;
    ended = YES;
    if (postCounterOps) [cb->records addObjectsFromArray:postCounterOps];
    [cb endEncoderInfo:info label:label_];
}
- (void)insertDebugSignpost:(NSString *)string { [info signpost:string]; }
- (void)pushDebugGroup:(NSString *)string {}
- (void)popDebugGroup {}
@end


static void rn_apply_depth_store(RNRenderPass *pass);
static NSString *rn_final_store_problem(RNRenderPass *pass);
static uint32_t rn_depth_resolve_mode(MTLMultisampleDepthResolveFilter f);
@interface RedNaviMTLRenderCommandEncoder : NSObject {
@public
    RedNaviMTLCommandBuffer *cb;
    RNRenderPass *pass;
    RedNaviMTLRenderPipelineState *pso;
    RedNaviMTLBuffer *tessFactorBuf;
    uint64_t tessFactorOff;
    uint32_t tessFactorStride;
    float tessFactorScale;
    RNMeshStageState *meshState;
    RNTileStageState *tileState;
    uint32_t bufMask[2], bytesMask[2], vstrideMask, accelMask[2];
    rn_tex_mask texMask[2];
    uint16_t sampMask[2];
    RedNaviMTLBuffer *bufs[2][RN_MTL_MAX_BUFFERS];
    uint64_t offs[2][RN_MTL_MAX_BUFFERS];
    const void *bytesPtr[2][RN_MTL_MAX_BUFFERS];
    uint32_t bytesLen[2][RN_MTL_MAX_BUFFERS];
    RedNaviMTLTexture *texs[2][RN_MTL_MAX_TEXTURES];
    RedNaviMTLSamplerState *samps[2][RN_MTL_MAX_SAMPLERS];
    RedNaviMTLAccelerationStructure *accels[2][RN_MTL_MAX_BUFFERS];
    BOOL hasSampLod[2][RN_MTL_MAX_SAMPLERS];
    float sampLodMin[2][RN_MTL_MAX_SAMPLERS], sampLodMax[2][RN_MTL_MAX_SAMPLERS];
    uint32_t vstrides[RN_MTL_MAX_BUFFERS];
    BOOL hasViewport, hasScissor, hasBlendColor;
    float blendColor[4];
    double viewport[6];
    uint32_t scissor[4];
    unsigned nviewports;
    double viewports[RN_VK_MAX_VIEWPORTS][6];
    unsigned nscissors;
    uint32_t scissors[RN_VK_MAX_VIEWPORTS][4];
    unsigned cullMode;                               // MTLCullMode, default none
    BOOL counterClockwise;                           // MTLWinding, default clockwise
    RedNaviMTLDepthStencilState *depthState;
    uint32_t stencilRef[2];
    BOOL barrierBeforeDraw;
    BOOL depthClamp, polygonLine, provokingLast;
    float depthBias[3];
    BOOL hasDepthBounds;
    float depthBounds[2];
    uint32_t visibilityMode;
    uint64_t visibilityOffset;
    uint32_t colorAttachmentMapping;
    BOOL inheritsColorAttachmentMapping;
    NSMutableArray<RNFenceOp *> *fenceUpdates;
    NSString *label_;
    BOOL ended;
    NSMutableArray *vertexSnapshots;                 // the snapshots of the vertex data of this encoder's draws (diagnostics)
    unsigned drawNo;
    BOOL hasDiagLog;
    uint32_t stageBindGen[2];
    uint32_t resourceGen;
@package
    RNEncoderInfo *info;                             // with the command buffer's encoder execution status option (the master of a parallel encoder holds it, not the children)
    BOOL parallelChild;                              // a child of a parallel render encoder: ending it publishes nothing to the command buffer
    NSMutableArray<RNFenceOp *> *parallelWaits;      // the fence waits of a child, hoisted before the merged pass
}
- (instancetype)initWithCommandBuffer:(RedNaviMTLCommandBuffer *)c pass:(RNRenderPass *)p;
- (BOOL)isEnded;
- (RedNaviMTLCommandBuffer *)commandBuffer;
- (RNRenderPass *)renderPass;
- (NSArray<RNFenceOp *> *)fenceUpdateOps;
- (void)setDrawColorAttachmentMapping:(uint32_t)mapping;
- (void)setInheritsColorAttachmentMapping:(BOOL)inherits;
- (void)appendFenceUpdates:(NSArray<RNFenceOp *> *)ops;
- (RNDraw *)recordIndirectDraw:(MTLPrimitiveType)primitive buffer:(id<MTLBuffer>)buffer offset:(NSUInteger)offset
                   indexBuffer:(id<MTLBuffer>)indexBuffer indexOffset:(NSUInteger)indexOffset indexType:(MTLIndexType)type;
@end

// The snapshots of the vertex data of the draws of the encoder, to tell whether the client rewrites the data of the earlier
// draws while the rest of the pass is encoded. The list holds at most RN_SNAPSHOT_MAX entries: an unbounded list made
// every draw compare itself with every draw that came before it since the start of the process, which is quadratic in the number of draws and brought
// the window server to a crawl (one frame took a minute).
#define RN_SNAPSHOT_MAX 32
#define RN_LOG_DRAWS_MAX 16             // the draws of a pass whose buffers are written down: the dump of one draw is a kilobyte

#if __has_include(<Metal/MTL4CommandQueue.h>)
static BOOL rn_mtl4_is_render_pipeline(id<MTLRenderPipelineState> state);
static BOOL rn_mtl4_pipeline_inherits_color_mapping(id<MTLRenderPipelineState> state);
static BOOL rn_mtl4_read_color_mapping(MTLLogicalToPhysicalColorAttachmentMap * _Nullable map, uint32_t *out);
static id<MTLRenderPipelineState> _Nullable rn_mtl4_resolve_render_pipeline(id<MTLRenderPipelineState> state,
    MTLPixelFormat depth, MTLPixelFormat stencil, NSError * _Nullable * _Nullable error);
#endif

@implementation RedNaviMTLRenderCommandEncoder
+ (void)load { class_addProtocol(self, @protocol(MTLRenderCommandEncoder)); class_addProtocol(self, @protocol(MTLCommandEncoder)); }
- (instancetype)initWithCommandBuffer:(RedNaviMTLCommandBuffer *)c pass:(RNRenderPass *)p {
    if ((self = [super init])) {
        cb = c;
        pass = p;
        tessFactorScale = 1.0f;
        colorAttachmentMapping = RN_VK_COLOR_MAP_IDENTITY;
        const RNEnvFlags *env = rn_env_flags();
        hasDiagLog = env->logBuffers || env->logRewrite;
        stageBindGen[0] = 1u;
        stageBindGen[1] = 1u;
        resourceGen = 1u;
    }
    return self;
}
- (void)noteLabel:(NSString *)l { if (info) info->label_ = [l copy]; }
- (id<MTLDevice>)device { return cb->dev; }
- (void)setDrawColorAttachmentMapping:(uint32_t)mapping { colorAttachmentMapping = mapping; }
- (void)setInheritsColorAttachmentMapping:(BOOL)inherits { inheritsColorAttachmentMapping = inherits; }
#if __has_include(<Metal/MTL4CommandQueue.h>)
- (void)setColorAttachmentMap:(MTLLogicalToPhysicalColorAttachmentMap * _Nullable)map {
    uint32_t mapping;
    if (!pass || !rn_mtl4_read_color_mapping(map, &mapping)) {
        [cb fail:@"Color attachment mapping requires an open render pass and valid indices"];
        return;
    }
    // The legacy SDK descriptor has no supportColorAttachmentMapping property.
    // An explicit map opts the legacy encoder into the mapped render path.
    pass->supportsColorAttachmentMapping = YES;
    [self setDrawColorAttachmentMapping:mapping];
}
#endif
- (NSString *)label { return label_; }
- (void)setLabel:(NSString *)l { label_ = [l copy]; if (info) info->label_ = label_; }
- (uint64_t)globalTraceObjectID { return (uint64_t)(uintptr_t)self; }
- (void)setRenderPipelineState:(id<MTLRenderPipelineState>)state {
#if __has_include(<Metal/MTL4CommandQueue.h>)
    inheritsColorAttachmentMapping = rn_mtl4_pipeline_inherits_color_mapping(state);
#endif
    if (state != pso) {
#if __has_include(<Metal/MTL4CommandQueue.h>)
        if (rn_mtl4_is_render_pipeline(state)) {
            RedNaviMTLTexture *depth = pass->splitDepthTex ?: pass->depthTexture;
            RedNaviMTLTexture *stencil = pass->splitStencilTex ?: pass->depthTexture;
            NSError *error = nil;
            state = rn_mtl4_resolve_render_pipeline(state, pass->hasDepthAttachment ? depth.pixelFormat : MTLPixelFormatInvalid,
                pass->hasStencilAttachment ? stencil.pixelFormat : MTLPixelFormatInvalid, &error);
            if (!state) [cb fail:error.localizedDescription ?: @"Render pipeline rejected the attachment formats"];
        }
#endif
        pso = (RedNaviMTLRenderPipelineState *)state;
        rn_pass_retain(pass, state);
        if (++resourceGen == 0) resourceGen = 1u;
    }
}
- (void)bindBuffer:(id<MTLBuffer>)b offset:(NSUInteger)o index:(NSUInteger)i stage:(int)st {
    if (rn_env_flags()->logBuffers) rn_log("trace: set%sBuffer %p off %lu idx %lu", st ? "Fragment" : "Vertex", b, (unsigned long)o, (unsigned long)i);
    if (i < RN_MTL_MAX_BUFFERS) {
        if (b != bufs[st][i]) {
            if (b) rn_pass_retain(pass, b);
            if (++resourceGen == 0) resourceGen = 1u;
        }
        bufs[st][i] = (RedNaviMTLBuffer *)b;
        offs[st][i] = o;
        bytesPtr[st][i] = NULL;
        bytesLen[st][i] = 0;
        if (b) bufMask[st] |= (1u << i); else bufMask[st] &= ~(1u << i);
        bytesMask[st] &= ~(1u << i);
        if (st == 0) vstrideMask &= ~(1u << i);
        if (++stageBindGen[st] == 0) stageBindGen[st] = 1u;
    }
}
static inline void rn_render_bind_bytes(RedNaviMTLRenderCommandEncoder *__unsafe_unretained self,
                                        const void *bytes, NSUInteger len, NSUInteger i, int st) {
    if (i >= RN_MTL_MAX_BUFFERS) return;
    // Reuse the immutable pass slab pointer when consecutive draws push identical inline bytes.
    const void *prev = self->bytesPtr[st][i];
    if (bytes && len > 0 && len <= 128u && prev && self->bytesLen[st][i] == (uint32_t)len) {
        BOOL same = NO;
        if (len >= 4u) {
            uint32_t a, b;
            memcpy(&a, prev, 4u);
            memcpy(&b, bytes, 4u);
            if (a == b && (len == 4u || memcmp((const uint8_t *)prev + 4u, (const uint8_t *)bytes + 4u, len - 4u) == 0))
                same = YES;
        } else if (memcmp(prev, bytes, len) == 0) {
            same = YES;
        }
        if (same) {
            if (self->bufs[st][i]) {
                self->bufs[st][i] = nil;
                if (++self->resourceGen == 0) self->resourceGen = 1u;
            }
            self->bytesMask[st] |= (1u << i);
            self->bufMask[st] &= ~(1u << i);
            if (st == 0) self->vstrideMask &= ~(1u << i);
            return;
        }
    }
    void *copy = rn_slab_alloc(&self->pass->byteSlabs, bytes, len, 16);
    if (!copy) { [self->cb fail:@"out of memory for inline bytes"]; return; }
    self->bytesPtr[st][i] = copy;
    self->bytesLen[st][i] = (uint32_t)len;
    if (self->bufs[st][i]) {
        self->bufs[st][i] = nil;
        if (++self->resourceGen == 0) self->resourceGen = 1u;
    }
    self->bytesMask[st] |= (1u << i);
    self->bufMask[st] &= ~(1u << i);
    if (st == 0) self->vstrideMask &= ~(1u << i);
    if (++self->stageBindGen[st] == 0) self->stageBindGen[st] = 1u;
}
- (void)bindBytes:(const void *)bytes length:(NSUInteger)len index:(NSUInteger)i stage:(int)st {
    rn_render_bind_bytes(self, bytes, len, i, st);
}
- (void)setVertexBuffer:(id<MTLBuffer>)buffer offset:(NSUInteger)offset atIndex:(NSUInteger)index { [self bindBuffer:buffer offset:offset index:index stage:0]; }
- (void)setVertexBuffer:(id<MTLBuffer>)buffer offset:(NSUInteger)offset attributeStride:(NSUInteger)stride atIndex:(NSUInteger)index {
    [self bindBuffer:buffer offset:offset index:index stage:0];
    if (index < RN_MTL_MAX_BUFFERS && stride != MTLAttributeStrideStatic) { vstrides[index] = (uint32_t)stride; vstrideMask |= (1u << index); }
}
- (void)setVertexBuffers:(const id<MTLBuffer> __unsafe_unretained [])buffers offsets:(const NSUInteger [])offsets withRange:(NSRange)range {
    for (NSUInteger i = 0; i < range.length; i++) [self bindBuffer:buffers[i] offset:offsets[i] index:range.location + i stage:0];
}
- (void)setVertexBuffers:(const id<MTLBuffer> __unsafe_unretained [])buffers offsets:(const NSUInteger [])offsets attributeStrides:(const NSUInteger [])strides withRange:(NSRange)range {
    for (NSUInteger i = 0; i < range.length; i++)
        [self setVertexBuffer:buffers[i] offset:offsets[i] attributeStride:strides ? strides[i] : MTLAttributeStrideStatic atIndex:range.location + i];
}
- (void)setVertexBufferOffset:(NSUInteger)offset atIndex:(NSUInteger)index { if (rn_env_flags()->logBuffers) rn_log("trace: setVertexBufferOffset off %lu idx %lu", (unsigned long)offset, (unsigned long)index); if (index < RN_MTL_MAX_BUFFERS && offs[0][index] != offset) { offs[0][index] = offset; if (++stageBindGen[0] == 0) stageBindGen[0] = 1u; } }
- (void)setVertexBufferOffset:(NSUInteger)offset attributeStride:(NSUInteger)stride atIndex:(NSUInteger)index {
    [self setVertexBufferOffset:offset atIndex:index];
    if (index < RN_MTL_MAX_BUFFERS && stride != MTLAttributeStrideStatic) { vstrides[index] = (uint32_t)stride; vstrideMask |= (1u << index); }
}
- (void)setVertexBytes:(const void *)bytes length:(NSUInteger)length atIndex:(NSUInteger)index { rn_render_bind_bytes(self, bytes, length, index, 0); }
- (void)setVertexBytes:(const void *)bytes length:(NSUInteger)length attributeStride:(NSUInteger)stride atIndex:(NSUInteger)index {
    rn_render_bind_bytes(self, bytes, length, index, 0);
    if (index < RN_MTL_MAX_BUFFERS && stride != MTLAttributeStrideStatic) { vstrides[index] = (uint32_t)stride; vstrideMask |= (1u << index); }
}
- (void)setFragmentBuffer:(id<MTLBuffer>)buffer offset:(NSUInteger)offset atIndex:(NSUInteger)index { [self bindBuffer:buffer offset:offset index:index stage:1]; }
- (void)setFragmentBuffers:(const id<MTLBuffer> __unsafe_unretained [])buffers offsets:(const NSUInteger [])offsets withRange:(NSRange)range {
    for (NSUInteger i = 0; i < range.length; i++) [self bindBuffer:buffers[i] offset:offsets[i] index:range.location + i stage:1];
}
- (void)setFragmentBufferOffset:(NSUInteger)offset atIndex:(NSUInteger)index { if (rn_env_flags()->logBuffers) rn_log("trace: setFragmentBufferOffset off %lu idx %lu", (unsigned long)offset, (unsigned long)index); if (index < RN_MTL_MAX_BUFFERS && offs[1][index] != offset) { offs[1][index] = offset; if (++stageBindGen[1] == 0) stageBindGen[1] = 1u; } }
- (void)setFragmentBytes:(const void *)bytes length:(NSUInteger)length atIndex:(NSUInteger)index { rn_render_bind_bytes(self, bytes, length, index, 1); }
- (void)setVertexVisibleFunctionTable:(id<MTLVisibleFunctionTable>)functionTable atBufferIndex:(NSUInteger)bufferIndex {
    id<MTLBuffer> buf = [functionTable isKindOfClass:[RedNaviMTLVisibleFunctionTable class]]
        ? ((RedNaviMTLVisibleFunctionTable *)functionTable)->backingBuffer : nil;
    if (functionTable) rn_pass_retain(pass, functionTable);
    [self bindBuffer:buf offset:0 index:bufferIndex stage:0];
}
- (void)setVertexVisibleFunctionTables:(const id<MTLVisibleFunctionTable> __unsafe_unretained [])functionTables withBufferRange:(NSRange)range {
    for (NSUInteger i = 0; i < range.length; i++)
        [self setVertexVisibleFunctionTable:(functionTables ? functionTables[i] : nil) atBufferIndex:range.location + i];
}
- (void)setFragmentVisibleFunctionTable:(id<MTLVisibleFunctionTable>)functionTable atBufferIndex:(NSUInteger)bufferIndex {
    id<MTLBuffer> buf = [functionTable isKindOfClass:[RedNaviMTLVisibleFunctionTable class]]
        ? ((RedNaviMTLVisibleFunctionTable *)functionTable)->backingBuffer : nil;
    if (functionTable) rn_pass_retain(pass, functionTable);
    [self bindBuffer:buf offset:0 index:bufferIndex stage:1];
}
- (void)setFragmentVisibleFunctionTables:(const id<MTLVisibleFunctionTable> __unsafe_unretained [])functionTables withBufferRange:(NSRange)range {
    for (NSUInteger i = 0; i < range.length; i++)
        [self setFragmentVisibleFunctionTable:(functionTables ? functionTables[i] : nil) atBufferIndex:range.location + i];
}
- (void)setVertexIntersectionFunctionTable:(id<MTLIntersectionFunctionTable>)intersectionFunctionTable atBufferIndex:(NSUInteger)bufferIndex {
    id<MTLBuffer> buf = [intersectionFunctionTable isKindOfClass:[RedNaviMTLIntersectionFunctionTable class]]
        ? ((RedNaviMTLIntersectionFunctionTable *)intersectionFunctionTable)->backingBuffer : nil;
    if (intersectionFunctionTable) rn_pass_retain(pass, intersectionFunctionTable);
    [self bindBuffer:buf offset:0 index:bufferIndex stage:0];
}
- (void)setVertexIntersectionFunctionTables:(const id<MTLIntersectionFunctionTable> __unsafe_unretained [])intersectionFunctionTables withBufferRange:(NSRange)range {
    for (NSUInteger i = 0; i < range.length; i++)
        [self setVertexIntersectionFunctionTable:(intersectionFunctionTables ? intersectionFunctionTables[i] : nil) atBufferIndex:range.location + i];
}
- (void)setFragmentIntersectionFunctionTable:(id<MTLIntersectionFunctionTable>)intersectionFunctionTable atBufferIndex:(NSUInteger)bufferIndex {
    id<MTLBuffer> buf = [intersectionFunctionTable isKindOfClass:[RedNaviMTLIntersectionFunctionTable class]]
        ? ((RedNaviMTLIntersectionFunctionTable *)intersectionFunctionTable)->backingBuffer : nil;
    if (intersectionFunctionTable) rn_pass_retain(pass, intersectionFunctionTable);
    [self bindBuffer:buf offset:0 index:bufferIndex stage:1];
}
- (void)setFragmentIntersectionFunctionTables:(const id<MTLIntersectionFunctionTable> __unsafe_unretained [])intersectionFunctionTables withBufferRange:(NSRange)range {
    for (NSUInteger i = 0; i < range.length; i++)
        [self setFragmentIntersectionFunctionTable:(intersectionFunctionTables ? intersectionFunctionTables[i] : nil) atBufferIndex:range.location + i];
}
- (void)setVertexAccelerationStructure:(id<MTLAccelerationStructure>)accelerationStructure atBufferIndex:(NSUInteger)bufferIndex {
    if (bufferIndex >= RN_MTL_MAX_BUFFERS) return;
    if ([accelerationStructure isKindOfClass:[RedNaviMTLAccelerationStructure class]]) {
        rn_pass_retain(pass, accelerationStructure);
        accels[0][bufferIndex] = (RedNaviMTLAccelerationStructure *)accelerationStructure;
        accelMask[0] |= 1u << bufferIndex;
    } else {
        accels[0][bufferIndex] = nil;
        accelMask[0] &= ~(1u << bufferIndex);
    }
    if (++stageBindGen[0] == 0) stageBindGen[0] = 1u;
}
- (void)setFragmentAccelerationStructure:(id<MTLAccelerationStructure>)accelerationStructure atBufferIndex:(NSUInteger)bufferIndex {
    if (bufferIndex >= RN_MTL_MAX_BUFFERS) return;
    if ([accelerationStructure isKindOfClass:[RedNaviMTLAccelerationStructure class]]) {
        rn_pass_retain(pass, accelerationStructure);
        accels[1][bufferIndex] = (RedNaviMTLAccelerationStructure *)accelerationStructure;
        accelMask[1] |= 1u << bufferIndex;
    } else {
        accels[1][bufferIndex] = nil;
        accelMask[1] &= ~(1u << bufferIndex);
    }
    if (++stageBindGen[1] == 0) stageBindGen[1] = 1u;
}
- (void)setVertexTexture:(id<MTLTexture>)t atIndex:(NSUInteger)i { if (i < RN_MTL_MAX_TEXTURES && t != texs[0][i]) { if (t) rn_pass_retain(pass, t); texs[0][i] = (RedNaviMTLTexture *)t; if (t) texMask[0] |= RN_TM_BIT(i); else texMask[0] &= ~RN_TM_BIT(i); if (++stageBindGen[0] == 0) stageBindGen[0] = 1u; if (++resourceGen == 0) resourceGen = 1u; } }
- (void)setFragmentTexture:(id<MTLTexture>)t atIndex:(NSUInteger)i { if (i < RN_MTL_MAX_TEXTURES && t != texs[1][i]) { if (t) rn_pass_retain(pass, t); texs[1][i] = (RedNaviMTLTexture *)t; if (t) texMask[1] |= RN_TM_BIT(i); else texMask[1] &= ~RN_TM_BIT(i); if (++stageBindGen[1] == 0) stageBindGen[1] = 1u; if (++resourceGen == 0) resourceGen = 1u; } }
- (void)setVertexTextures:(const id<MTLTexture> __unsafe_unretained [])t withRange:(NSRange)r { for (NSUInteger i = 0; i < r.length; i++) [self setVertexTexture:t[i] atIndex:r.location + i]; }
- (void)setFragmentTextures:(const id<MTLTexture> __unsafe_unretained [])t withRange:(NSRange)r { for (NSUInteger i = 0; i < r.length; i++) [self setFragmentTexture:t[i] atIndex:r.location + i]; }
- (void)setVertexSamplerState:(id<MTLSamplerState>)s atIndex:(NSUInteger)i { if (i < RN_MTL_MAX_SAMPLERS && (s != samps[0][i] || hasSampLod[0][i])) { if (s && s != samps[0][i]) rn_pass_retain(pass, s); samps[0][i] = (RedNaviMTLSamplerState *)s; hasSampLod[0][i] = NO; if (s) sampMask[0] |= (1u << i); else sampMask[0] &= ~(1u << i); if (++stageBindGen[0] == 0) stageBindGen[0] = 1u; } }
- (void)setFragmentSamplerState:(id<MTLSamplerState>)s atIndex:(NSUInteger)i { if (i < RN_MTL_MAX_SAMPLERS && (s != samps[1][i] || hasSampLod[1][i])) { if (s && s != samps[1][i]) rn_pass_retain(pass, s); samps[1][i] = (RedNaviMTLSamplerState *)s; hasSampLod[1][i] = NO; if (s) sampMask[1] |= (1u << i); else sampMask[1] &= ~(1u << i); if (++stageBindGen[1] == 0) stageBindGen[1] = 1u; } }
- (void)setVertexSamplerStates:(const id<MTLSamplerState> __unsafe_unretained [])s withRange:(NSRange)r { for (NSUInteger i = 0; i < r.length; i++) [self setVertexSamplerState:s[i] atIndex:r.location + i]; }
- (void)setFragmentSamplerStates:(const id<MTLSamplerState> __unsafe_unretained [])s withRange:(NSRange)r { for (NSUInteger i = 0; i < r.length; i++) [self setFragmentSamplerState:s[i] atIndex:r.location + i]; }
- (void)setVertexSamplerState:(id<MTLSamplerState>)s lodMinClamp:(float)lodMin lodMaxClamp:(float)lodMax atIndex:(NSUInteger)i {
    if (i < RN_MTL_MAX_SAMPLERS) { if (s && s != samps[0][i]) rn_pass_retain(pass, s); samps[0][i] = (RedNaviMTLSamplerState *)s; hasSampLod[0][i] = YES; sampLodMin[0][i] = lodMin; sampLodMax[0][i] = lodMax; if (s) sampMask[0] |= (1u << i); else sampMask[0] &= ~(1u << i); if (++stageBindGen[0] == 0) stageBindGen[0] = 1u; }
}
- (void)setFragmentSamplerState:(id<MTLSamplerState>)s lodMinClamp:(float)lodMin lodMaxClamp:(float)lodMax atIndex:(NSUInteger)i {
    if (i < RN_MTL_MAX_SAMPLERS) { if (s && s != samps[1][i]) rn_pass_retain(pass, s); samps[1][i] = (RedNaviMTLSamplerState *)s; hasSampLod[1][i] = YES; sampLodMin[1][i] = lodMin; sampLodMax[1][i] = lodMax; if (s) sampMask[1] |= (1u << i); else sampMask[1] &= ~(1u << i); if (++stageBindGen[1] == 0) stageBindGen[1] = 1u; }
}
- (void)setVertexSamplerStates:(const id<MTLSamplerState> __unsafe_unretained [])s lodMinClamps:(const float [])lodMin lodMaxClamps:(const float [])lodMax withRange:(NSRange)r {
    for (NSUInteger i = 0; i < r.length; i++) [self setVertexSamplerState:s[i] lodMinClamp:lodMin ? lodMin[i] : 0.0f lodMaxClamp:lodMax ? lodMax[i] : 1000.0f atIndex:r.location + i];
}
- (void)setFragmentSamplerStates:(const id<MTLSamplerState> __unsafe_unretained [])s lodMinClamps:(const float [])lodMin lodMaxClamps:(const float [])lodMax withRange:(NSRange)r {
    for (NSUInteger i = 0; i < r.length; i++) [self setFragmentSamplerState:s[i] lodMinClamp:lodMin ? lodMin[i] : 0.0f lodMaxClamp:lodMax ? lodMax[i] : 1000.0f atIndex:r.location + i];
}
- (void)setViewport:(MTLViewport)v {
    hasViewport = YES; nviewports = 1;
    viewport[0] = v.originX; viewport[1] = v.originY; viewport[2] = v.width; viewport[3] = v.height; viewport[4] = v.znear; viewport[5] = v.zfar;
    memcpy(viewports[0], viewport, sizeof(viewport));
}
- (void)setViewports:(const MTLViewport *)vps count:(NSUInteger)count {
    if (!count || !vps) return;
    if (count > RN_VK_MAX_VIEWPORTS) { [cb fail:[NSString stringWithFormat:@"setViewports: %lu viewports, the limit is %d", (unsigned long)count, RN_VK_MAX_VIEWPORTS]]; return; }
    hasViewport = YES; nviewports = (unsigned)count;
    for (NSUInteger i = 0; i < count; i++) {
        viewports[i][0] = vps[i].originX; viewports[i][1] = vps[i].originY; viewports[i][2] = vps[i].width;
        viewports[i][3] = vps[i].height; viewports[i][4] = vps[i].znear; viewports[i][5] = vps[i].zfar;
    }
    memcpy(viewport, viewports[0], sizeof(viewport));
}
- (void)setScissorRect:(MTLScissorRect)r {
    hasScissor = YES; nscissors = 1;
    scissor[0] = (uint32_t)r.x; scissor[1] = (uint32_t)r.y; scissor[2] = (uint32_t)r.width; scissor[3] = (uint32_t)r.height;
    memcpy(scissors[0], scissor, sizeof(scissor));
}
- (void)setScissorRects:(const MTLScissorRect *)rects count:(NSUInteger)count {
    if (!count || !rects) return;
    if (count > RN_VK_MAX_VIEWPORTS) { [cb fail:[NSString stringWithFormat:@"setScissorRects: %lu rectangles, the limit is %d", (unsigned long)count, RN_VK_MAX_VIEWPORTS]]; return; }
    hasScissor = YES; nscissors = (unsigned)count;
    for (NSUInteger i = 0; i < count; i++) {
        scissors[i][0] = (uint32_t)rects[i].x; scissors[i][1] = (uint32_t)rects[i].y;
        scissors[i][2] = (uint32_t)rects[i].width; scissors[i][3] = (uint32_t)rects[i].height;
    }
    memcpy(scissor, scissors[0], sizeof(scissor));
}
// Unimplemented render state is logged on first use.
- (void)ignored:(const char *)what {
    static NSMutableSet *seen;
    NSString *k = @(what);
    BOOL first;
    @synchronized([RedNaviMTLRenderCommandEncoder class]) {
        if (!seen) seen = [NSMutableSet new];
        first = ![seen containsObject:k];
        if (first) [seen addObject:k];
    }
    if (first) rn_log("render encoder: %s is not implemented, ignored", what);
}
- (BOOL)isEnded { @synchronized(self) { return ended; } }
- (RedNaviMTLCommandBuffer *)commandBuffer { return cb; }
- (RNRenderPass *)renderPass { return pass; }
- (NSArray<RNFenceOp *> *)fenceUpdateOps { return fenceUpdates; }
- (void)appendFenceUpdates:(NSArray<RNFenceOp *> *)ops {
    if (!ops.count) return;
    if (!fenceUpdates) fenceUpdates = [NSMutableArray new];
    [fenceUpdates addObjectsFromArray:ops];
}
- (void)setDepthClipMode:(MTLDepthClipMode)m { depthClamp = (m == MTLDepthClipModeClamp); }
- (void)setProvokingVertexMode:(NSUInteger)m { provokingLast = (m == 1); }
- (void)setVisibilityResultMode:(MTLVisibilityResultMode)m offset:(NSUInteger)o {
    visibilityMode = (m == MTLVisibilityResultModeCounting) ? 2u : (m == MTLVisibilityResultModeBoolean) ? 1u : 0u;
    visibilityOffset = (uint64_t)o;
}
- (void)applyColorStoreAction:(MTLStoreAction)action atIndex:(NSUInteger)index {
    if (!pass || index >= 8 || !pass->tex[index]) return;
    pass->colorStoreAction[index] = action;
    pass->store[index] = action != MTLStoreActionDontCare && action != MTLStoreActionMultisampleResolve;
    if (action == MTLStoreActionMultisampleResolve || action == MTLStoreActionStoreAndMultisampleResolve)
        pass->resolve[index] = pass->resolveCandidate[index];
    else
        pass->resolve[index] = nil;
}
- (void)applyDepthStencilStoreActions { rn_apply_depth_store(pass); }
- (void)setColorStoreAction:(MTLStoreAction)action atIndex:(NSUInteger)colorAttachmentIndex { [self applyColorStoreAction:action atIndex:colorAttachmentIndex]; }
- (void)setColorStoreActionOptions:(MTLStoreActionOptions)storeActionOptions atIndex:(NSUInteger)colorAttachmentIndex { if (pass && colorAttachmentIndex < 8) pass->colorOptions[colorAttachmentIndex] = storeActionOptions; }
- (void)setDepthStoreAction:(MTLStoreAction)action { if (pass) { pass->depthStoreAction = action; [self applyDepthStencilStoreActions]; } }
- (void)setDepthStoreActionOptions:(MTLStoreActionOptions)storeActionOptions { if (pass) pass->depthOptions = storeActionOptions; }
- (void)setStencilStoreAction:(MTLStoreAction)action { if (pass) { pass->stencilStoreAction = action; [self applyDepthStencilStoreActions]; } }
- (void)setStencilStoreActionOptions:(MTLStoreActionOptions)storeActionOptions { if (pass) pass->stencilOptions = storeActionOptions; }
- (void)sampleCountersInBuffer:(id<MTLCounterSampleBuffer>)sampleBuffer atSampleIndex:(NSUInteger)sampleIndex withBarrier:(BOOL)barrier {
    if (![sampleBuffer isKindOfClass:[RedNaviMTLCounterSampleBuffer class]]) return;
    RNCounterOp *op = [RNCounterOp new];
    op->kind = 0; op->csb = (RedNaviMTLCounterSampleBuffer *)sampleBuffer;
    op->index = (uint32_t)sampleIndex; op->bottomOfPipe = barrier;
    if (!pass->postCounterOps) pass->postCounterOps = [NSMutableArray new];
    [pass->postCounterOps addObject:op];
}
- (void)textureBarrier { barrierBeforeDraw = YES; }
- (void)setCullMode:(MTLCullMode)m { cullMode = (unsigned)m; }
- (void)setFrontFacingWinding:(MTLWinding)w { counterClockwise = w == MTLWindingCounterClockwise; }
- (void)setTriangleFillMode:(MTLTriangleFillMode)m { polygonLine = (m == MTLTriangleFillModeLines); }
- (void)setDepthStencilState:(id<MTLDepthStencilState>)s {
    depthState = [s isKindOfClass:[RedNaviMTLDepthStencilState class]] ? (RedNaviMTLDepthStencilState *)s : nil;
}
- (void)setDepthBias:(float)d slopeScale:(float)s clamp:(float)c {
    depthBias[0] = d;
    depthBias[1] = s;
    depthBias[2] = c;
}
- (void)setDepthTestMinBound:(float)minBound maxBound:(float)maxBound {
    if (minBound < 0.0f || maxBound > 1.0f || minBound > maxBound || !(minBound == minBound) || !(maxBound == maxBound)) {
        [cb fail:@"depth test bounds must satisfy 0 <= minBound <= maxBound <= 1"];
        return;
    }
    hasDepthBounds = (minBound != 0.0f || maxBound != 1.0f);
    depthBounds[0] = minBound;
    depthBounds[1] = maxBound;
}
- (void)setBlendColorRed:(float)r green:(float)g blue:(float)b alpha:(float)a { hasBlendColor = YES; blendColor[0] = r; blendColor[1] = g; blendColor[2] = b; blendColor[3] = a; }
- (void)setStencilReferenceValue:(uint32_t)v { [self setStencilFrontReferenceValue:v backReferenceValue:v]; }
- (void)setStencilFrontReferenceValue:(uint32_t)front backReferenceValue:(uint32_t)back { stencilRef[0] = front; stencilRef[1] = back; }
static inline RNDraw *rn_capture_draw_state(RedNaviMTLRenderCommandEncoder *__unsafe_unretained self) {
    RNDraw *d = rn_pass_append_draw(self->pass);
    if (!d) { [self->cb fail:@"out of memory for draw"]; return NULL; }
    d->depth = self->depthState ? self->depthState->state : (rn_vk_depth_state){.depth_compare = MTLCompareFunctionAlways};
    memcpy(d->stencilRef, self->stencilRef, sizeof(self->stencilRef));
    memcpy(d->depthBias, self->depthBias, sizeof(self->depthBias));
    d->hasDepthBounds = self->hasDepthBounds;
    d->depthBounds[0] = self->depthBounds[0];
    d->depthBounds[1] = self->depthBounds[1];
    d->barrierBefore = self->barrierBeforeDraw;
    self->barrierBeforeDraw = NO;
    d->pso = self->pso;
    if (self->pass->drawCount == 1u) {
        self->pass->singlePso = self->pso;
        self->pass->singlePsoValid = !self->parallelChild;
    } else if (self->pass->singlePsoValid && self->pass->singlePso != self->pso) {
        self->pass->singlePsoValid = NO;
    }
    d->stageBindGen[0] = self->parallelChild ? 0u : self->stageBindGen[0];
    d->stageBindGen[1] = self->parallelChild ? 0u : self->stageBindGen[1];
    d->resourceGen = self->parallelChild ? 0u : self->resourceGen;
    d->hasMasks = YES;
    d->bufMask[0] = self->bufMask[0]; d->bufMask[1] = self->bufMask[1];
    d->bytesMask[0] = self->bytesMask[0]; d->bytesMask[1] = self->bytesMask[1];
    d->texMask[0] = self->texMask[0]; d->texMask[1] = self->texMask[1];
    d->sampMask[0] = self->sampMask[0]; d->sampMask[1] = self->sampMask[1];
    d->accelMask[0] = self->accelMask[0]; d->accelMask[1] = self->accelMask[1];
    d->vstrideMask = self->vstrideMask;
    d->colorAttachmentMapping = self->inheritsColorAttachmentMapping && self->pass->supportsColorAttachmentMapping
        ? RN_DRAW_MAPPED_COLORS | self->colorAttachmentMapping : 0;
    for (int s = 0; s < 2; s++) {
        for (uint32_t m = self->bufMask[s]; m; m &= m - 1) { const unsigned i = (unsigned)__builtin_ctz(m); d->bufs[s][i] = self->bufs[s][i]; d->offs[s][i] = self->offs[s][i]; }
        for (uint32_t m = self->bytesMask[s]; m; m &= m - 1) { const unsigned i = (unsigned)__builtin_ctz(m); d->bytesPtr[s][i] = self->bytesPtr[s][i]; d->bytesLen[s][i] = self->bytesLen[s][i]; }
        for (rn_tex_mask m = self->texMask[s]; m; ) { const unsigned i = rn_tm_pop(&m); d->texs[s][i] = self->texs[s][i]; }
        for (uint32_t m = self->accelMask[s]; m; m &= m - 1) { const unsigned i = (unsigned)__builtin_ctz(m); d->accels[s][i] = self->accels[s][i]; }
        for (uint16_t m = self->sampMask[s]; m; m &= m - 1) {
            const unsigned i = (unsigned)__builtin_ctz(m);
            d->samps[s][i] = self->samps[s][i];
            d->hasSampLod[s][i] = self->hasSampLod[s][i];
            if (self->hasSampLod[s][i]) { d->sampLodMin[s][i] = self->sampLodMin[s][i]; d->sampLodMax[s][i] = self->sampLodMax[s][i]; }
        }
    }
    if (self->vstrideMask) {
        for (uint32_t m = self->vstrideMask; m; m &= m - 1) { const unsigned i = (unsigned)__builtin_ctz(m); d->vstrides[i] = self->vstrides[i]; }
    }
    d->hasViewport = self->hasViewport; if (self->hasViewport) memcpy(d->viewport, self->viewport, sizeof(self->viewport));
    d->hasScissor = self->hasScissor; if (self->hasScissor) memcpy(d->scissor, self->scissor, sizeof(self->scissor));
    d->nviewports = self->nviewports;
    d->extraViewports = (self->nviewports > 1)
        ? rn_slab_alloc(&self->pass->byteSlabs, self->viewports, (size_t)self->nviewports * sizeof(self->viewports[0]), 8)
        : NULL;
    if (self->nviewports > 1 && !d->extraViewports) { self->pass->drawCount--; [self->cb fail:@"out of memory for viewports"]; return NULL; }
    d->nscissors = self->nscissors;
    d->extraScissors = (self->nscissors > 1)
        ? rn_slab_alloc(&self->pass->byteSlabs, self->scissors, (size_t)self->nscissors * sizeof(self->scissors[0]), 4)
        : NULL;
    if (self->nscissors > 1 && !d->extraScissors) { self->pass->drawCount--; [self->cb fail:@"out of memory for scissors"]; return NULL; }
    d->hasBlendColor = self->hasBlendColor; if (self->hasBlendColor) memcpy(d->blendColor, self->blendColor, sizeof(self->blendColor));
    d->prim = d->vertexStart = d->vertexCount = d->instanceCount = d->baseInstance = 0;
    d->cull = self->cullMode; d->clockwise = !self->counterClockwise;
    d->depthClamp = self->depthClamp; d->polygonLine = self->polygonLine; d->provokingLast = self->provokingLast;
    d->indexBuf = nil; d->indexOffset = 0; d->indexLength = 0; d->index32 = NO; d->baseVertex = 0;
    d->indirect = nil; d->indirectOffset = 0; d->requiresIndirectFirstInstance = NO;
    d->visibilityMode = self->visibilityMode; d->visibilityOffset = self->visibilityOffset;
    d->resolvedPipe = NULL;
    d->isTess = NO;
    d->patchControlPoints = 0;
    d->tessFactorBuf = nil; d->patchIndexBuf = nil; d->ctrlPtIndexBuf = nil;
    d->tessFactorOff = 0; d->patchIndexOff = 0; d->ctrlPtIndexOff = 0;
    d->tessFactorStride = 0; d->patchIndexBound = 0; d->tessFactorScale = 1.0f;
    d->isMesh = NO;
    memset(d->meshGroups, 0, sizeof(d->meshGroups));
    memset(d->objLocal, 0, sizeof(d->objLocal));
    memset(d->meshLocal, 0, sizeof(d->meshLocal));
    d->meshState = nil;
    return d;
}
- (RNDraw *)captureDrawState {
    return rn_capture_draw_state(self);
}
static void rn_encode_draw_primitives(RedNaviMTLRenderCommandEncoder *__unsafe_unretained self,
                                      MTLPrimitiveType type, NSUInteger start, NSUInteger count,
                                      NSUInteger instances, NSUInteger base) {
    if (!self->pso) { rn_log("draw without a render pipeline state"); return; }
    if (!instances) return;
    RNDraw *d = rn_capture_draw_state(self);
    if (!d) return;
    d->prim = (unsigned)type; d->vertexStart = (unsigned)start; d->vertexCount = (unsigned)count; d->instanceCount = (unsigned)instances; d->baseInstance = (unsigned)base;
    self->drawNo++;
    if (__builtin_expect(self->hasDiagLog, 0)) {
        if (rn_env_flags()->logBuffers) {                                 // what is bound at the draw
            char bl[400] = ""; int o2 = 0;
            for (int st = 0; st < 2; st++) for (int i = 0; i < RN_MTL_MAX_BUFFERS; i++) {
                if (((d->bufMask[st] >> i) & 1u) && d->bufs[st][i] && o2 < 360) o2 += snprintf(bl + o2, sizeof(bl) - o2, " %c%d=%p+%lu", st ? 'f' : 'v', i, d->bufs[st][i], (unsigned long)d->offs[st][i]);
                else if (((d->bytesMask[st] >> i) & 1u) && d->bytesPtr[st][i] && o2 < 360) o2 += snprintf(bl + o2, sizeof(bl) - o2, " %c%d=bytes(%u)", st ? 'f' : 'v', i, d->bytesLen[st][i]);
            }
            rn_log("  encode: draw #%u binds:%s", self->drawNo - 1, bl);
        }
        if (rn_env_flags()->logRewrite || (rn_diag && rn_env_flags()->logBuffers)) {                                 // does anything rewrite the vertex data of the earlier draws while the rest is encoded?
            if (!self->vertexSnapshots) self->vertexSnapshots = [NSMutableArray new];
            for (NSMutableDictionary *sn in self->vertexSnapshots) {
                RedNaviMTLBuffer *sb = sn[@"buf"];
                if (!sb || !sb->b) continue;
                const NSUInteger snapOff = [sn[@"off"] unsignedLongValue];
                NSData *old = sn[@"data"];
                if (snapOff > sb->len || old.length > sb->len - snapOff) continue;
                const uint8_t *basePtr = (const uint8_t *)rn_vk_buffer_contents(sb->b);
                if (!basePtr) continue;
                const uint8_t *bp = basePtr + snapOff;
                if (memcmp(bp, old.bytes, old.length)) {
                    rn_log("  REWRITTEN: draw #%u's vertex data (buffer %p offset %lu) changed before draw #%u was encoded", [sn[@"n"] unsignedIntValue], sb, (unsigned long)snapOff, self->drawNo - 1);
                    sn[@"data"] = [NSData dataWithBytes:bp length:old.length];
                }
            }
            if (((d->bufMask[0] >> 1) & 1u) && d->bufs[0][1] && d->bufs[0][1]->b && d->offs[0][1] < d->bufs[0][1]->len && rn_vk_buffer_contents(d->bufs[0][1]->b)) {
                const NSUInteger snapLen = MIN((NSUInteger)96, d->bufs[0][1]->len - d->offs[0][1]);
                [self->vertexSnapshots addObject:[@{@"buf": d->bufs[0][1], @"off": @(d->offs[0][1]), @"n": @(self->drawNo - 1), @"data": [NSData dataWithBytes:(const uint8_t *)rn_vk_buffer_contents(d->bufs[0][1]->b) + d->offs[0][1] length:snapLen]} mutableCopy]];
                while (self->vertexSnapshots.count > RN_SNAPSHOT_MAX) [self->vertexSnapshots removeObjectAtIndex:0];
            }
        }
        if (rn_env_flags()->logBuffers && ((d->bufMask[0] >> 1) & 1u) && d->bufs[0][1] && d->bufs[0][1]->b && d->offs[0][1] < d->bufs[0][1]->len && self->pass->drawCount <= RN_LOG_DRAWS_MAX) {  // the same bytes as at run time (the first draws of the pass: the dump of one draw is a line, but there are thousands of draws in a frame)
            self->drawNo++;
            char bl[400] = ""; int o2 = 0;
            for (int st = 0; st < 2; st++) for (int i = 0; i < RN_MTL_SLOTS; i++) {
                if (((d->bufMask[st] >> i) & 1u) && d->bufs[st][i] && o2 < 360) o2 += snprintf(bl + o2, sizeof(bl) - o2, " %c%d=%p+%lu", st ? 'f' : 'v', i, d->bufs[st][i], (unsigned long)d->offs[st][i]);
                else if (((d->bytesMask[st] >> i) & 1u) && d->bytesPtr[st][i] && o2 < 360) o2 += snprintf(bl + o2, sizeof(bl) - o2, " %c%d=bytes(%u)", st ? 'f' : 'v', i, d->bytesLen[st][i]);
            }
            rn_log("  encode: draw #%u binds:%s", self->drawNo - 1, bl);
        }
        if ((rn_diag && rn_env_flags()->logBuffers) && ((d->bufMask[0] >> 1) & 1u) && d->bufs[0][1] && d->bufs[0][1]->b && rn_vk_buffer_contents(d->bufs[0][1]->b)) {                // the same bytes as at run time, to tell whether the arena is rewritten in between
            const uint8_t *bp = (const uint8_t *)rn_vk_buffer_contents(d->bufs[0][1]->b) + d->offs[0][1];
            const NSUInteger dumpLen = MIN((NSUInteger)32, d->bufs[0][1]->len - d->offs[0][1]);
            char hx[100] = ""; for (NSUInteger j = 0; j < dumpLen; j++) snprintf(hx + 2 * j, 4, "%02x", bp[j]);
            rn_log("  encode: draw %u of the pass, v buffer 1 %p offset %lu: %s", (unsigned)self->pass->drawCount, d->bufs[0][1], (unsigned long)d->offs[0][1], hx);
        }
    }
}
- (void)drawPrimitives:(MTLPrimitiveType)type vertexStart:(NSUInteger)start vertexCount:(NSUInteger)count instanceCount:(NSUInteger)instances baseInstance:(NSUInteger)base {
    rn_encode_draw_primitives(self, type, start, count, instances, base);
}
- (void)drawIndexedPrimitives:(MTLPrimitiveType)type indexCount:(NSUInteger)count indexType:(MTLIndexType)indexType indexBuffer:(id<MTLBuffer>)indexBuffer indexBufferOffset:(NSUInteger)offset
                instanceCount:(NSUInteger)instances baseVertex:(NSInteger)baseVertex baseInstance:(NSUInteger)base {
    if (!pso) { rn_log("indexed draw without a render pipeline state"); return; }
    if (!instances || !count) return;
    rn_encode_draw_primitives(self, type, 0, count, instances, base);
    RNDraw *d = pass->drawCount ? &pass->draws[pass->drawCount - 1] : NULL;
    if (!d) return;
    rn_pass_retain(pass, indexBuffer);
    d->indexBuf = (RedNaviMTLBuffer *)indexBuffer; d->indexOffset = offset; d->index32 = indexType == MTLIndexTypeUInt32; d->baseVertex = (int32_t)baseVertex;
}
- (void)drawIndexedPrimitives:(MTLPrimitiveType)type indexCount:(NSUInteger)count indexType:(MTLIndexType)indexType indexBuffer:(id<MTLBuffer>)indexBuffer indexBufferOffset:(NSUInteger)offset instanceCount:(NSUInteger)instances {
    [self drawIndexedPrimitives:type indexCount:count indexType:indexType indexBuffer:indexBuffer indexBufferOffset:offset instanceCount:instances baseVertex:0 baseInstance:0];
}
- (void)drawIndexedPrimitives:(MTLPrimitiveType)type indexCount:(NSUInteger)count indexType:(MTLIndexType)indexType indexBuffer:(id<MTLBuffer>)indexBuffer indexBufferOffset:(NSUInteger)offset {
    [self drawIndexedPrimitives:type indexCount:count indexType:indexType indexBuffer:indexBuffer indexBufferOffset:offset instanceCount:1 baseVertex:0 baseInstance:0];
}
- (void)drawPrimitives:(MTLPrimitiveType)type vertexStart:(NSUInteger)start vertexCount:(NSUInteger)count instanceCount:(NSUInteger)instances { rn_encode_draw_primitives(self, type, start, count, instances, 0); }
- (void)drawPrimitives:(MTLPrimitiveType)type vertexStart:(NSUInteger)start vertexCount:(NSUInteger)count { rn_encode_draw_primitives(self, type, start, count, 1, 0); }
- (RNDraw *)recordIndirectDraw:(MTLPrimitiveType)primitive buffer:(id<MTLBuffer>)buffer offset:(NSUInteger)offset
                   indexBuffer:(id<MTLBuffer>)indexBuffer indexOffset:(NSUInteger)indexOffset indexType:(MTLIndexType)type {
    if (!pso) return NULL;
    if (![buffer isKindOfClass:[RedNaviMTLBuffer class]] ||
        (indexBuffer && ![indexBuffer isKindOfClass:[RedNaviMTLBuffer class]])) {
        [cb fail:@"indirect draw requires RedNavi buffers"];
        return NULL;
    }
    const NSUInteger previous = pass->drawCount;
    [self drawPrimitives:primitive vertexStart:0 vertexCount:0];
    if (pass->drawCount == previous) return NULL;
    RNDraw *draw = &pass->draws[previous];
    rn_pass_retain(pass, buffer);
    draw->indirect = (RedNaviMTLBuffer *)buffer;
    draw->indirectOffset = offset;
    if (indexBuffer) {
        rn_pass_retain(pass, indexBuffer);
        draw->indexBuf = (RedNaviMTLBuffer *)indexBuffer;
        draw->indexOffset = indexOffset;
        draw->index32 = type == MTLIndexTypeUInt32;
    }
    return draw;
}
- (void)drawPrimitives:(MTLPrimitiveType)type indirectBuffer:(id<MTLBuffer>)buffer indirectBufferOffset:(NSUInteger)offset {
    [self recordIndirectDraw:type buffer:buffer offset:offset indexBuffer:nil indexOffset:0 indexType:MTLIndexTypeUInt16];
}
- (void)drawIndexedPrimitives:(MTLPrimitiveType)type indexType:(MTLIndexType)indexType indexBuffer:(id<MTLBuffer>)indexBuffer indexBufferOffset:(NSUInteger)indexOffset
        indirectBuffer:(id<MTLBuffer>)indirect indirectBufferOffset:(NSUInteger)offset {
    if (!pso) return;
    if (!indexBuffer) { [cb fail:@"indirect indexed draw requires an index buffer"]; return; }
    [self recordIndirectDraw:type buffer:indirect offset:offset indexBuffer:indexBuffer indexOffset:indexOffset indexType:indexType];
}
- (void)recordIndirectExecution:(RNICBExecution *)work {
    rn_pass_retain(pass, work);
    RNDraw *draw = [self captureDrawState];
    if (!draw) return;
    draw->icb = work;
    draw->icbSlot = 0;
    pass->hasICBDraws = YES;
}
- (void)executeCommandsInBuffer:(id<MTLIndirectCommandBuffer>)commands withRange:(NSRange)range {
    RNICBExecution *work = rn_icb_execution(cb, commands, range, rn_icb_render_types);
    if (work) [self recordIndirectExecution:work];
}
- (void)executeCommandsInBuffer:(id<MTLIndirectCommandBuffer>)commands indirectBuffer:(id<MTLBuffer>)rangeBuffer
           indirectBufferOffset:(NSUInteger)offset {
    RNICBRangeRead *read = rn_icb_dynamic_range(cb, commands, rangeBuffer, offset, rn_icb_render_types);
    if (read) {
        if (!pass->icbRangeReads) pass->icbRangeReads = [NSMutableArray new];
        [pass->icbRangeReads addObject:read];
        [self recordIndirectExecution:read->execution];
    }
}
- (void)updateFence:(id<MTLFence>)fence afterStages:(MTLRenderStages)stages {
    if (!fenceUpdates) fenceUpdates = [NSMutableArray new];
    [fenceUpdates addObject:rn_fence_op(cb->dev, fence, NO)];
}
- (void)waitForFence:(id<MTLFence>)fence beforeStages:(MTLRenderStages)stages {
    if (parallelChild) { [parallelWaits addObject:rn_fence_op(cb->dev, fence, YES)]; return; }
    [cb->records addObject:rn_fence_op(cb->dev, fence, YES)];
}
- (void)endEncoding {
    if (parallelChild) { @synchronized(self) { ended = YES; } return; }
    if (ended) return;
    ended = YES;
    NSString *problem = rn_final_store_problem(pass);       // the final load, store and resolve configuration is judged once, here
    if (problem) { [cb fail:problem]; [cb endEncoderInfo:info label:label_]; return; }
    if (pass->icbRangeReads) [cb->records addObjectsFromArray:pass->icbRangeReads];
    [cb->records addObject:pass];
    if (pass->postCounterOps) [cb->records addObjectsFromArray:pass->postCounterOps];
    if (fenceUpdates) [cb->records addObjectsFromArray:fenceUpdates];
    [cb endEncoderInfo:info label:label_];
}
- (void)memoryBarrierWithScope:(MTLBarrierScope)scope afterStages:(MTLRenderStages)a beforeStages:(MTLRenderStages)b {
    if (scope) barrierBeforeDraw = YES;
}
- (void)memoryBarrierWithResources:(const id<MTLResource> __unsafe_unretained [])resources count:(NSUInteger)count
                      afterStages:(MTLRenderStages)a beforeStages:(MTLRenderStages)b {
    if (count) barrierBeforeDraw = YES;
}
#if __has_include(<Metal/MTL4CommandQueue.h>)
- (void)barrierAfterQueueStages:(MTLStages)afterQueueStages beforeStages:(MTLStages)beforeStages API_AVAILABLE(macos(26.0)) {
    if (!afterQueueStages || !beforeStages) return;
    RNFenceOp *op = [RNFenceOp new];
    op->barrierOnly = YES;
    if (parallelChild) { [parallelWaits addObject:op]; return; }
    [cb->records addObject:op];
}
#endif
- (void)useResource:(id<MTLResource>)resource usage:(MTLResourceUsage)usage {
    rn_encoder_use_resource(cb, resource, usage);
}
- (void)useResources:(const id<MTLResource> __unsafe_unretained [])resources count:(NSUInteger)count usage:(MTLResourceUsage)usage {
    for (NSUInteger i = 0; i < count; i++) rn_encoder_use_resource(cb, resources[i], usage);
}
- (void)useResource:(id<MTLResource>)resource usage:(MTLResourceUsage)usage stages:(MTLRenderStages)stages {
    (void)stages;
    rn_encoder_use_resource(cb, resource, usage);
}
- (void)useResources:(const id<MTLResource> __unsafe_unretained [])resources count:(NSUInteger)count usage:(MTLResourceUsage)usage stages:(MTLRenderStages)stages {
    (void)stages;
    for (NSUInteger i = 0; i < count; i++) rn_encoder_use_resource(cb, resources[i], usage);
}
- (void)useHeap:(id<MTLHeap>)heap { rn_encoder_use_heap(cb, heap); }
- (void)useHeaps:(const id<MTLHeap> __unsafe_unretained [])heaps count:(NSUInteger)count {
    for (NSUInteger i = 0; i < count; i++) rn_encoder_use_heap(cb, heaps[i]);
}
- (void)useHeap:(id<MTLHeap>)heap stages:(MTLRenderStages)stages {
    (void)stages;
    rn_encoder_use_heap(cb, heap);
}
- (void)useHeaps:(const id<MTLHeap> __unsafe_unretained [])heaps count:(NSUInteger)count stages:(MTLRenderStages)stages {
    (void)stages;
    for (NSUInteger i = 0; i < count; i++) rn_encoder_use_heap(cb, heaps[i]);
}
- (void)insertDebugSignpost:(NSString *)string { [info signpost:string]; }
- (void)pushDebugGroup:(NSString *)string {}
- (void)popDebugGroup {}
@end

// A parallel render encoder: one Vulkan render pass whose draws are encoded by several children, possibly on different threads. The master is an ordinary serial
// encoder that carries the attachments, the load and store actions and the pass counters; every child records into a pass of its own, and ending the parent merges the
// children into the master pass in the order the children were created.
@interface RedNaviMTLParallelRenderCommandEncoder : NSObject <MTLParallelRenderCommandEncoder> {
    RedNaviMTLRenderCommandEncoder *master;
    NSMutableArray<RedNaviMTLRenderCommandEncoder *> *children;
    NSString *label_;
    BOOL ended;
}
- (instancetype)initWithMaster:(RedNaviMTLRenderCommandEncoder *)m;
@end

@implementation RedNaviMTLParallelRenderCommandEncoder
- (instancetype)initWithMaster:(RedNaviMTLRenderCommandEncoder *)m {
    if ((self = [super init])) { master = m; children = [NSMutableArray new]; }
    return self;
}
- (id<MTLDevice>)device { return [master commandBuffer]->dev; }
- (NSString *)label { return label_; }
- (void)setLabel:(NSString *)l { label_ = [l copy]; [master noteLabel:label_]; }
- (uint64_t)globalTraceObjectID { return (uint64_t)(uintptr_t)self; }
- (void)insertDebugSignpost:(NSString *)string { [master insertDebugSignpost:string]; }
- (void)pushDebugGroup:(NSString *)string {}
- (void)popDebugGroup {}
- (void)setColorStoreAction:(MTLStoreAction)action atIndex:(NSUInteger)index { [master setColorStoreAction:action atIndex:index]; }
- (void)setColorStoreActionOptions:(MTLStoreActionOptions)options atIndex:(NSUInteger)index { [master setColorStoreActionOptions:options atIndex:index]; }
- (void)setDepthStoreAction:(MTLStoreAction)action { [master setDepthStoreAction:action]; }
- (void)setDepthStoreActionOptions:(MTLStoreActionOptions)options { [master setDepthStoreActionOptions:options]; }
- (void)setStencilStoreAction:(MTLStoreAction)action { [master setStencilStoreAction:action]; }
- (void)setStencilStoreActionOptions:(MTLStoreActionOptions)options { [master setStencilStoreActionOptions:options]; }
- (id<MTLRenderCommandEncoder>)renderCommandEncoder {
    @synchronized(self) {
        if (ended) return nil;
        RNRenderPass *rp = [RNRenderPass new];
        RedNaviMTLRenderCommandEncoder *child = [[RedNaviMTLRenderCommandEncoder alloc] initWithCommandBuffer:[master commandBuffer] pass:rp];
        child->parallelChild = YES;
        child->parallelWaits = [NSMutableArray new];
        [children addObject:child];
        return (id)child;
    }
}
- (void)endEncoding {
    @synchronized(self) {
        if (ended) return;
        ended = YES;
        RedNaviMTLCommandBuffer *cb = [master commandBuffer];
        NSString *problem = nil;
        NSMutableSet *produced = [NSMutableSet new];
        for (RedNaviMTLRenderCommandEncoder *child in children) {
            if (![child isEnded]) { problem = @"parallel render encoder ended with a child encoder that was not ended"; break; }
            for (RNFenceOp *op in [child fenceUpdateOps]) if (op->ticket) [produced addObject:op->ticket];
        }
        if (!problem)
            for (RedNaviMTLRenderCommandEncoder *child in children) {
                for (RNFenceOp *op in child->parallelWaits)
                    if (op->ticket && [produced containsObject:op->ticket]) { problem = @"parallel render encoder child waits for a fence that a child of the same parallel encoder updates"; break; }
                if (problem) break;
            }
        if (problem) {
            [cb fail:problem];
            return;
        } else {
            RNRenderPass *mp = [master renderPass];
            NSMutableArray *postOps = [NSMutableArray new];
            uint32_t total = mp->drawCount;
            RNRenderPass *first = nil;
            for (RedNaviMTLRenderCommandEncoder *child in children) {
                RNRenderPass *cp = [child renderPass];
                if (cp->drawCount > UINT32_MAX - total) { [cb fail:@"too many draws in parallel render pass"]; return; }
                total += cp->drawCount;
                if (!first && cp->drawCount) first = cp;
            }
            // The master only needs a contiguous array. If the first nonempty
            // child already owns one large enough, append later draws in place.
            if (!mp->draws && first && first->drawCap >= total) {
                mp->draws = first->draws;
                mp->drawCap = first->drawCap;
                mp->drawCount = first->drawCount;
                first->draws = NULL;
                first->drawCap = first->drawCount = 0;
            } else if (total > mp->drawCap) {
                uint32_t next = mp->drawCap ? mp->drawCap : 16u;
                while (next < total && next <= UINT32_MAX / 2u) next *= 2u;
                if (next < total) next = total;
                RNDraw *grown = realloc(mp->draws, (size_t)next * sizeof(*grown));
                if (!grown) { [cb fail:@"out of memory merging parallel draws"]; return; }
                mp->draws = grown;
                mp->drawCap = next;
            }
            for (RedNaviMTLRenderCommandEncoder *child in children) {
                [cb->records addObjectsFromArray:child->parallelWaits];
                RNRenderPass *cp = [child renderPass];
                if (cp->drawCount) {
                    memcpy(mp->draws + mp->drawCount, cp->draws, (size_t)cp->drawCount * sizeof(*mp->draws));
                    mp->drawCount += cp->drawCount;
                }
                mp->singlePsoValid = NO;
                if (cp->hasICBDraws) mp->hasICBDraws = YES;
                rn_slab_splice(&mp->byteSlabs, &cp->byteSlabs);
                if (cp->retained.count) {
                    if (!mp->retained) mp->retained = [[NSMutableArray alloc] initWithCapacity:cp->retained.count];
                    [mp->retained addObjectsFromArray:cp->retained];
                }
                if (cp->icbRangeReads.count) {
                    if (!mp->icbRangeReads) mp->icbRangeReads = [NSMutableArray new];
                    [mp->icbRangeReads addObjectsFromArray:cp->icbRangeReads];
                }
                if (cp->postCounterOps) [postOps addObjectsFromArray:cp->postCounterOps];
            }
            if (postOps.count) {
                if (mp->postCounterOps) [postOps addObjectsFromArray:mp->postCounterOps];
                mp->postCounterOps = postOps;
            }
            for (RedNaviMTLRenderCommandEncoder *child in children) [master appendFenceUpdates:[child fenceUpdateOps]];
        }
        [children removeAllObjects];
        [master endEncoding];
    }
}
@end

// Time spent in -commit (the work runs on the caller's thread): a line every five seconds, to see where a slow client waits.
// Where a commit spends its time (logged with the 5 s line): 0 whole render passes, 1 the Vulkan part of them, 2 waiting for the card, 3 copying surfaces and buffers in, 4 caller buffers in and out,
// 5 render pipelines made (translation and Vulkan), 6 the completed handlers. Ticks of mach_absolute_time.
extern uint64_t rn_vk_fence_ticks;
extern uint64_t rn_vk_bufstat[6];
extern uint64_t rn_vk_imgstat[3];
static _Atomic uint64_t g_ph[8];
static inline void rn_ph(int i, uint64_t t0) { atomic_fetch_add(&g_ph[i], mach_absolute_time() - t0); }
static _Atomic uint64_t g_frames, g_framegapmax, g_framelast, g_framelong, g_passes;   // frames that reached the scanout, the longest gap between two (ticks), gaps over 12 ms, render passes
// Measurement: a frame that comes from the same card copy as the one before it. CoreDisplay goes round its ring, so two in a row from one surface mean that one frame of the
// compositor was spread over two command buffers, and the first copy put an unfinished picture on the screen. Counted in all, and those less than 4 ms after the one before.
static _Atomic uint64_t g_framesame, g_framesamefast;
static _Atomic(void *) g_framesrc;
static void rn_frame_note(void *src) {
    static mach_timebase_info_data_t tb;
    if (!tb.denom) mach_timebase_info(&tb);
    const uint64_t now = mach_absolute_time(), last = atomic_exchange(&g_framelast, now);
    const BOOL same = atomic_exchange(&g_framesrc, src) == src;
    atomic_fetch_add(&g_frames, 1);
    if (!last) return;
    const uint64_t gap = (now - last) * tb.numer / tb.denom;          // ns
    if (same) { atomic_fetch_add(&g_framesame, 1); if (gap < 4000000ull) atomic_fetch_add(&g_framesamefast, 1); }
    uint64_t m = atomic_load(&g_framegapmax);
    while (gap > m && !atomic_compare_exchange_weak(&g_framegapmax, &m, gap)) {}
    if (gap > 12000000ull) atomic_fetch_add(&g_framelong, 1);
}
static void rn_commit_stats(uint64_t ticks) {
    if (!rn_diag) return;                                // the statistics are diagnostics: only with /Users/Shared/rednavi-log
    static mach_timebase_info_data_t tb;
    static uint64_t sum, worst, count, since;
    static os_unfair_lock lock = OS_UNFAIR_LOCK_INIT;
    static dispatch_once_t once;
    dispatch_once(&once, ^{ mach_timebase_info(&tb); });
    os_unfair_lock_lock(&lock);
    sum += ticks; count++; if (ticks > worst) worst = ticks;
    const uint64_t now = mach_absolute_time();
    if (!since) since = now;
    if ((now - since) * tb.numer / tb.denom > 5000000000ull) {
        // The counters are drained here and not on every commit: the commit runs sixty times a second and the line is written every five
        // seconds, so a drain on every commit threw away the counts of the seconds in between.
        rn_seed_audit audit;
        rn_seed_audit_take(&audit);
        const long capq = atomic_exchange(&g_cap_queries, 0);
        const long sampled = atomic_exchange(&g_client_sampled, 0);
        const long sampleChanged = atomic_exchange(&g_client_sample_changed, 0);
        const long lateCand = atomic_exchange(&g_late_candidates, 0);
        const unsigned long lateBytes = atomic_exchange(&g_late_candidate_bytes, 0);
        const long lateRewrap = atomic_exchange(&g_late_rewrapped, 0);
        rn_vk *lvk = rn_vk_shared();
        unsigned recImages = 0, recStages = 0;
        if (lvk) rn_vk_recycle_stats(lvk, &recImages, &recStages);
        static unsigned lastRecImages, lastRecStages;
        const unsigned dRecImages = recImages - lastRecImages, dRecStages = recStages - lastRecStages;
        lastRecImages = recImages; lastRecStages = recStages;
        rn_log("commit: %llu command buffers in 5 s, %.2f ms each on average, %.2f ms at worst; textures alive %ld (%lu MB), made so far %ld; copies of the caller's memory %ld, gone %ld, read-only %ld, textures gone %ld; capability questions %ld; seed audit: %ld comparisons, %ld with the seed moved, %ld with the content changed and the seed still; in the last 5 s: client textures sampled %ld, changed %ld; surface images recycled %u, host copies %u; late writeback candidates %ld (%.1f MB), rewrapped %ld", count, (double)sum * tb.numer / tb.denom / 1e6 / count, (double)worst * tb.numer / tb.denom / 1e6, (long)g_tex_live, (unsigned long)g_tex_bytes >> 20, (long)g_tex_made, (long)g_nocopy_copied, (long)g_nocopy_gone, (long)g_nocopy_ro, (long)g_clientgone, capq, audit.compared, audit.seed_moved, audit.changed_wo_seed, sampled, sampleChanged, dRecImages, dRecStages, lateCand, lateBytes / 1048576.0, lateRewrap);
        { double ph[8]; for (int i = 0; i < 8; i++) ph[i] = (double)atomic_exchange(&g_ph[i], 0) * tb.numer / tb.denom / 1e6; ph[2] = (double)__atomic_exchange_n(&rn_vk_fence_ticks, 0, __ATOMIC_RELAXED) * tb.numer / tb.denom / 1e6;
          rn_log("commit time in ms: render passes %.0f (vulkan %.0f, card wait %.0f), surfaces in %.0f, caller buffers %.0f, pipelines %.0f, handlers %.0f", ph[0], ph[1], ph[2], ph[3], ph[4], ph[5], ph[6]); }
        { uint64_t bs[6]; for (int i = 0; i < 5; i++) bs[i] = __atomic_exchange_n(&rn_vk_bufstat[i], 0, __ATOMIC_RELAXED); bs[5] = rn_vk_bufstat[5];
          rn_log("buffer cache: %llu hits, %llu small misses, %llu big (largest %llu bytes), %llu kept, %llu dropped", bs[0], bs[1], bs[2], bs[5], bs[3], bs[4]); }
        { uint64_t is[3]; for (int i = 0; i < 3; i++) is[i] = __atomic_exchange_n(&rn_vk_imgstat[i], 0, __ATOMIC_RELAXED);
          rn_log("images: %llu reused from the pool, %llu made, %llu kept on free", is[0], is[1], is[2]); }
        rn_log("frames: %llu reached the scanout in 5 s, longest gap %.1f ms, %llu gaps over 12 ms, %llu render passes, %llu from the same surface as the frame before (%llu of them within 4 ms)", (unsigned long long)atomic_exchange(&g_frames, 0), (double)atomic_exchange(&g_framegapmax, 0) / 1e6, (unsigned long long)atomic_exchange(&g_framelong, 0), (unsigned long long)atomic_exchange(&g_passes, 0), (unsigned long long)atomic_exchange(&g_framesame, 0), (unsigned long long)atomic_exchange(&g_framesamefast, 0));
        rn_log("commit: %llu command buffers in 5 s, %.2f ms each on average, %.2f ms at worst; textures alive %ld (%lu MB), made so far %ld", count, (double)sum * tb.numer / tb.denom / 1e6 / count, (double)worst * tb.numer / tb.denom / 1e6, (long)g_tex_live, (unsigned long)g_tex_bytes >> 20, (long)g_tex_made);
        sum = worst = count = 0; since = now;
        rn_sites_report();
    }
    os_unfair_lock_unlock(&lock);
}

// Pass-by-pass capture (touch /Users/Shared/rednavi-passdump-arm: each touch makes one capture per process): every render pass of the next frame
// that has a target of 48 pixels or more on both sides is written as /private/var/tmp/rnpass/<n>_<w>x<h>.png (its first target as the card has it after the pass, read back through the host
// copy), with a line in index.txt (shaders of the first and last draw, formats, load and store, count of NaN and Inf texels of a 16-bit float target; those texels are drawn magenta and cyan).
// The next 80 passes, in the order they ran (a window that redraws, like Activity Monitor with its graphs, gives its own passes, then the final pass into the scanout).
static int g_pd_left; static unsigned g_pd_seq;
// The last source bytes rn_srcdump read, per IOSurface (RGBA, rows packed), for rn_cmpdump.
static struct { unsigned id; uint8_t *px; size_t w, h, pitch; BOOL compared; } g_src_cache[8]; static unsigned g_src_next;
static pthread_mutex_t g_src_lock = PTHREAD_MUTEX_INITIALIZER;   // commit bodies of several queues can reach the capture code at once
static float rn_half(uint16_t h) {
    const uint32_t e = (h >> 10) & 31, m = h & 1023; float f;
    if (!e) f = ldexpf((float)m, -24); else if (e == 31) f = m ? NAN : INFINITY; else f = ldexpf((float)(m | 1024), (int)e - 25);
    return (h & 0x8000) ? -f : f;
}
static char g_pd_dir[64];
// Called by rn_vk once the batch has run: the target of pass <seq> after draw <draw>, as <dir>/snap_<seq>_d<draw>.png.
static void rn_snap_write(unsigned seq, unsigned draw, uint32_t w, uint32_t h, const uint8_t *bgra) {
    if (!g_pd_dir[0]) return;
    uint8_t *px = malloc((size_t)w * h * 4);
    if (!px) return;
    for (size_t i = 0; i < (size_t)w * h; i++) { px[i * 4] = bgra[i * 4 + 2]; px[i * 4 + 1] = bgra[i * 4 + 1]; px[i * 4 + 2] = bgra[i * 4]; px[i * 4 + 3] = 255; }
    if (w == h && w <= 256) {   // a shadow pass: the target with its alpha, as the card has it after this draw
        char rp_[128]; snprintf(rp_, sizeof(rp_), "%s/snap_%03u_d%03u_%ux%u.raw", g_pd_dir, seq, draw, w, h);
        FILE *rf = fopen(rp_, "wb"); if (rf) { fwrite(bgra, 4, (size_t)w * h, rf); fclose(rf); chmod(rp_, 0644); }
    }
    char path[128]; snprintf(path, sizeof(path), "%s/snap_%03u_d%03u.png", g_pd_dir, seq, draw);
    CGColorSpaceRef cs = CGColorSpaceCreateDeviceRGB();
    CGDataProviderRef dp = CGDataProviderCreateWithData(NULL, px, (size_t)w * h * 4, NULL);
    CGImageRef im = CGImageCreate(w, h, 8, 32, (size_t)w * 4, cs, kCGImageAlphaNoneSkipLast | kCGBitmapByteOrderDefault, dp, NULL, false, kCGRenderingIntentDefault);
    CFURLRef url = CFURLCreateFromFileSystemRepresentation(NULL, (const UInt8 *)path, strlen(path), false);
    CGImageDestinationRef dst = im ? CGImageDestinationCreateWithURL(url, CFSTR("public.png"), 1, NULL) : NULL;
    if (dst) { CGImageDestinationAddImage(dst, im, NULL); CGImageDestinationFinalize(dst); CFRelease(dst); chmod(path, 0644); }
    CFRelease(url); if (im) CGImageRelease(im); CGDataProviderRelease(dp); CGColorSpaceRelease(cs);
    free(px);
}
// A texture whose card copy differs from its host copy, as <dir>/tex_<pass>_d<draw>.png: host copy on the left, card copy on the right, eight times larger (one byte per texel as grey,
// two as red and green, four as colour on the top row and alpha as grey on the bottom row).
static void rn_tex_pair_png(unsigned seq, unsigned draw, uint32_t w, uint32_t h, unsigned texel, const uint8_t *hc, const uint8_t *cc) {
    if (!g_pd_dir[0] || !w || !h || (texel != 1 && texel != 2 && texel != 4)) return;
    const unsigned S = 8, G = 16, rows = texel == 4 ? 2 : 1;
    const size_t W = (size_t)w * S * 2 + G, H = (size_t)h * S * rows;
    uint8_t *px = calloc(W * H, 4);
    if (!px) return;
    for (int side = 0; side < 2; side++) {
        const uint8_t *src = side ? cc : hc;
        for (size_t y = 0; y < h; y++) for (size_t x = 0; x < w; x++) {
            const uint8_t *t = src + (y * w + x) * texel; uint8_t c[4] = {0, 0, 0, 255}, a[4] = {0, 0, 0, 255};
            if (texel == 1) { c[0] = c[1] = c[2] = t[0]; }
            else if (texel == 2) { c[0] = t[0]; c[1] = t[1]; }
            else { c[0] = t[2]; c[1] = t[1]; c[2] = t[0]; a[0] = a[1] = a[2] = t[3]; }
            for (unsigned r = 0; r < rows; r++) for (unsigned dy = 0; dy < S; dy++) for (unsigned dx = 0; dx < S; dx++) {
                uint8_t *d = px + (((y + r * h) * S + dy) * W + (side ? w * S + G : 0) + x * S + dx) * 4;
                memcpy(d, r ? a : c, 4);
            }
        }
    }
    char path[128]; snprintf(path, sizeof(path), "%s/tex_%03u_d%03u.png", g_pd_dir, seq, draw);
    CGColorSpaceRef cs = CGColorSpaceCreateDeviceRGB();
    CGDataProviderRef dp = CGDataProviderCreateWithData(NULL, px, W * H * 4, NULL);
    CGImageRef im = CGImageCreate(W, H, 8, 32, W * 4, cs, kCGImageAlphaNoneSkipLast | kCGBitmapByteOrderDefault, dp, NULL, false, kCGRenderingIntentDefault);
    CFURLRef url = CFURLCreateFromFileSystemRepresentation(NULL, (const UInt8 *)path, strlen(path), false);
    CGImageDestinationRef dst = im ? CGImageDestinationCreateWithURL(url, CFSTR("public.png"), 1, NULL) : NULL;
    if (dst) { CGImageDestinationAddImage(dst, im, NULL); CGImageDestinationFinalize(dst); CFRelease(dst); chmod(path, 0644); }
    CFRelease(url); if (im) CGImageRelease(im); CGDataProviderRelease(dp); CGColorSpaceRelease(cs);
    free(px);
}
static int g_pd_small = 400;        // passes of small targets that may still be dumped (they do not count against g_pd_left)
static BOOL rn_passdump_on(void) {
    // /Users/Shared/rednavi-passdump-live: while the file exists the budgets are refilled whenever they run out, so a long gesture (dragging a window, 60 frames a second) is captured whole.
    // The captures are large (a few MB a frame): create the file, do the gesture for a few seconds, remove it.
    if (!rn_diag) return NO;                // a stat every 20 ms of passes otherwise
    static struct timespec lastLive; struct timespec nowt; clock_gettime(CLOCK_MONOTONIC, &nowt);
    if (g_pd_left <= 0 && (nowt.tv_sec - lastLive.tv_sec) * 1000 + (nowt.tv_nsec - lastLive.tv_nsec) / 1000000 >= 20) {
        lastLive = nowt;
        struct stat lst;
        if (stat("/Users/Shared/rednavi-passdump-live", &lst) == 0) {
            if (!g_pd_dir[0]) {
                mkdir("/private/var/tmp/rnpass", 0755); chmod("/private/var/tmp/rnpass", 0755);
                snprintf(g_pd_dir, sizeof(g_pd_dir), "/private/var/tmp/rnpass/%d", (int)getpid());
                mkdir(g_pd_dir, 0755); chmod(g_pd_dir, 0755);
                g_pd_seq = 0; rn_vk_snap_hook = rn_snap_write;
            }
            g_pd_left = 240; g_pd_small = 400;
        }
    }
    if (g_pd_left > 0) return YES;
    // A touch of the file arms one capture: the file's modification time is compared with the one this process last acted on (WindowServer runs as _windowserver and cannot remove
    // a file of the user in /Users/Shared). Each process writes into its own directory, /private/var/tmp/rnpass/<pid>.
    static time_t seen; struct stat st;
    if (stat("/Users/Shared/rednavi-passdump-arm", &st) != 0 || st.st_mtime == seen) return NO;
    seen = st.st_mtime;
    mkdir("/private/var/tmp/rnpass", 0755); chmod("/private/var/tmp/rnpass", 0755);
    snprintf(g_pd_dir, sizeof(g_pd_dir), "/private/var/tmp/rnpass/%d", (int)getpid());
    mkdir(g_pd_dir, 0755); chmod(g_pd_dir, 0755);
    g_pd_left = 240; g_pd_small = 400; g_pd_seq = 0;
    rn_vk_snap_hook = rn_snap_write;
    return YES;
}
static void rn_passdump(RNRenderPass *rp, rn_vk_image *img, NSUInteger nd) {
    RedNaviMTLTexture *t = rp->tex[0];
    if (!t || !img || t->w < 48 || t->h < 48) return;
    const uint8_t *src = rn_vk_image_staging(img);
    if (!src) return;
    const size_t n = t->w * t->h;
    const MTLPixelFormat pf = t->pf;
    uint8_t *px = malloc(n * 4);
    if (!px) return;
    unsigned long nan = 0, inf = 0; BOOL ok = YES;
    if (pf == MTLPixelFormatBGRA8Unorm || pf == MTLPixelFormatBGRA8Unorm_sRGB || pf == MTLPixelFormatRGBA8Unorm || pf == MTLPixelFormatRGBA8Unorm_sRGB) {
        const BOOL bgra = pf == MTLPixelFormatBGRA8Unorm || pf == MTLPixelFormatBGRA8Unorm_sRGB;
        for (size_t i = 0; i < n; i++) { px[4*i] = src[4*i + (bgra ? 2 : 0)]; px[4*i+1] = src[4*i+1]; px[4*i+2] = src[4*i + (bgra ? 0 : 2)]; px[4*i+3] = 255; }
    } else if (pf == MTLPixelFormatRGBA16Float) {
        const uint16_t *h = (const uint16_t *)src;
        for (size_t i = 0; i < n; i++) {
            float c[4]; for (int k = 0; k < 4; k++) c[k] = rn_half(h[4*i + k]);
            if (c[0] != c[0] || c[1] != c[1] || c[2] != c[2]) { nan++; px[4*i] = 255; px[4*i+1] = 0; px[4*i+2] = 255; px[4*i+3] = 255; continue; }
            if (isinf(c[0]) || isinf(c[1]) || isinf(c[2])) { inf++; px[4*i] = 0; px[4*i+1] = 255; px[4*i+2] = 255; px[4*i+3] = 255; continue; }
            for (int k = 0; k < 3; k++) { float v = c[k] < 0 ? 0 : c[k] > 1 ? 1 : c[k]; px[4*i + k] = (uint8_t)(v * 255.f + .5f); }
            px[4*i+3] = 255;
        }
    } else if (pf == MTLPixelFormatR8Unorm) {
        for (size_t i = 0; i < n; i++) { px[4*i] = px[4*i+1] = px[4*i+2] = src[i]; px[4*i+3] = 255; }
    } else ok = NO;
    char path[96]; snprintf(path, sizeof(path), "%s/%03u_%lux%lu.png", g_pd_dir, g_pd_seq, (unsigned long)t->w, (unsigned long)t->h);
    if (ok) {
        CGColorSpaceRef cs = CGColorSpaceCreateDeviceRGB();
        CGDataProviderRef dp = CGDataProviderCreateWithData(NULL, px, n * 4, NULL);
        CGImageRef im = CGImageCreate(t->w, t->h, 8, 32, t->w * 4, cs, kCGImageAlphaNoneSkipLast | kCGBitmapByteOrderDefault, dp, NULL, false, kCGRenderingIntentDefault);
        CFURLRef url = CFURLCreateFromFileSystemRepresentation(NULL, (const UInt8 *)path, strlen(path), false);
        CGImageDestinationRef dst = im ? CGImageDestinationCreateWithURL(url, CFSTR("public.png"), 1, NULL) : NULL;
        if (dst) { CGImageDestinationAddImage(dst, im, NULL); CGImageDestinationFinalize(dst); CFRelease(dst); chmod(path, 0644); }
        CFRelease(url); if (im) CGImageRelease(im); CGDataProviderRelease(dp); CGColorSpaceRelease(cs);
    }
    if (t->w == t->h && t->w >= 93 && t->w <= 256 && (pf == MTLPixelFormatBGRA8Unorm || pf == MTLPixelFormatBGRA8Unorm_sRGB || pf == MTLPixelFormatRGBA8Unorm)) {   // the shadow shapes: the PNG drops the alpha, so the target as the card has it
        char rpth[112]; snprintf(rpth, sizeof(rpth), "%s/%03u_%lux%lu_target.raw", g_pd_dir, g_pd_seq, (unsigned long)t->w, (unsigned long)t->h);
        FILE *rf = fopen(rpth, "wb"); if (rf) { fwrite(src, 4, n, rf); fclose(rf); chmod(rpth, 0644); }
    }
    if (ok && t->surf && (pf == MTLPixelFormatBGRA8Unorm || pf == MTLPixelFormatBGRA8Unorm_sRGB)) rn_cmpdump(t->surf, t->w, t->h, px, g_pd_seq);
    free(px);
    RNDraw *d0 = nd ? &rp->draws[0] : NULL, *d1 = nd ? &rp->draws[nd - 1] : NULL;
    char ipath[96]; snprintf(ipath, sizeof(ipath), "%s/index.txt", g_pd_dir);
    FILE *f = fopen(ipath, "a");
    if (f) {
        fprintf(f, "%03u %lux%lu pf %lu %s: %lu draws, first %s + %s, last %s + %s, blend %d, targets %u, clear %d store %d, surf %u%s%s\n", g_pd_seq, (unsigned long)t->w, (unsigned long)t->h, (unsigned long)pf, ok ? "png" : "FORMAT NOT DUMPED", (unsigned long)nd,
                d0 && d0->pso && d0->pso->names[0] ? d0->pso->names[0].UTF8String : "-", d0 && d0->pso && d0->pso->names[1] ? d0->pso->names[1].UTF8String : "-",
                d1 && d1->pso && d1->pso->names[0] ? d1->pso->names[0].UTF8String : "-", d1 && d1->pso && d1->pso->names[1] ? d1->pso->names[1].UTF8String : "-",
                d0 && d0->pso ? d0->pso->blend[0].enabled : 0, rp->nt, rp->clear[0], rp->store[0], t->surf ? (unsigned)IOSurfaceGetID(t->surf) : 0u, nan ? " NaN" : "", inf ? " Inf" : "");
        if (nan || inf) fprintf(f, "    %lu NaN texels, %lu Inf texels\n", nan, inf);
        fclose(f); chmod(ipath, 0644);
    }
    {   // every draw of the pass: shaders, the rectangle it covers (viewport and scissor), blend, and the textures it samples (size, format, IOSurface), as <n>_draws.txt
        char dpath[112]; snprintf(dpath, sizeof(dpath), "%s/%03u_draws.txt", g_pd_dir, g_pd_seq);
        FILE *df = fopen(dpath, "w");
        if (df) {
            for (NSUInteger k = 0; k < nd; k++) {
                RNDraw *d = &rp->draws[k];
                int x0 = 0, y0 = 0, x1 = (int)t->w, y1 = (int)t->h;
                if (d->hasViewport) { x0 = (int)d->viewport[0]; y0 = (int)d->viewport[1]; x1 = (int)(d->viewport[0] + d->viewport[2]); y1 = (int)(d->viewport[1] + d->viewport[3]); }
                if (d->hasScissor) { int a = (int)d->scissor[0], b = (int)d->scissor[1], c = a + (int)d->scissor[2], e = b + (int)d->scissor[3]; if (a > x0) x0 = a; if (b > y0) y0 = b; if (c < x1) x1 = c; if (e < y1) y1 = e; }
                fprintf(df, "%3lu %s + %s [%s ; %s] rect (%d,%d)-(%d,%d) blend %d %u verts x %u inst:", (unsigned long)k, d->pso && d->pso->names[0] ? d->pso->names[0].UTF8String : "-", d->pso && d->pso->names[1] ? d->pso->names[1].UTF8String : "-", d->pso && d->pso->variant[0] ? d->pso->variant[0].UTF8String : "-", d->pso && d->pso->variant[1] ? d->pso->variant[1].UTF8String : "-",
                        x0, y0, x1, y1, d->pso ? d->pso->blend[0].enabled : 0, (unsigned)d->vertexCount, (unsigned)d->instanceCount);
                for (int st = 0; st < 2; st++) for (int i = 0; i < RN_MTL_SLOTS; i++) {
                    if (!((d->texMask[st] >> i) & 1ull)) continue;
                    RedNaviMTLTexture *tx = d->texs[st][i];
                    if (tx) fprintf(df, " %c%d=%lux%lu/pf%lu/surf%u%s", st ? 'f' : 'v', i, (unsigned long)tx->w, (unsigned long)tx->h, (unsigned long)tx->pf, tx->surf ? (unsigned)IOSurfaceGetID(tx->surf) : 0u, tx->img && rn_vk_image_is_host(tx->img) ? "H" : "");
                }
                fputc('\n', df);
                const BOOL shadowDraw = d->pso && ((d->pso->names[0] && [d->pso->names[0] containsString:@"Shadow"]) || (d->pso->names[1] && [d->pso->names[1] containsString:@"Shadow"]) || (t->w == t->h && (t->w == 93 || t->w == 137 || t->w == 161 || t->w == 174 || t->w == 249 || t->w == 256)));   // the window shadow: its draws, and every draw into a square target of shadow size
                if (d->pso && (shadowDraw || (d->pso->variant[1] && ([d->pso->variant[1] containsString:@"fc_image_function0=0a"] || [d->pso->variant[1] containsString:@"fc_image_function0=0b"] || [d->pso->variant[1] containsString:@"fc_image_function0=a"])))) {
                    // the analytic (border and disc) draws, whole, for an offline replay: <n>_d<k>.bin = u32 magic RND1, u32 vertices, u32 instances, u32 blend, i32 x0 y0 x1 y1, u32 target w h, u32 buffers,
                    // then per buffer u32 stage, u32 index, u32 length, the bytes (at most 32 KB), then per stage (vertex, fragment) u32 count and per binding u32 binding, kind, Metal index, then the vertex attributes and layouts; and the two SPIR-V modules of the pipeline as <n>_d<k>_v.spv and _f.spv
                    char bpath[128]; snprintf(bpath, sizeof(bpath), "%s/%03u_d%lu.bin", g_pd_dir, g_pd_seq, (unsigned long)k);
                    FILE *bf = fopen(bpath, "w");
                    if (bf) {
                        uint32_t nb = 0, hdr[12] = {0x31444e52u, (uint32_t)d->vertexCount, (uint32_t)d->instanceCount, (uint32_t)(d->pso->blend[0].enabled), (uint32_t)x0, (uint32_t)y0, (uint32_t)x1, (uint32_t)y1, (uint32_t)t->w, (uint32_t)t->h, 0, 0};
                        for (int st = 0; st < 2; st++) for (int i = 0; i < RN_MTL_SLOTS; i++) if ((((d->bufMask[st] >> i) & 1u) && d->bufs[st][i]) || (((d->bytesMask[st] >> i) & 1u) && d->bytesPtr[st][i])) nb++;
                        hdr[10] = nb; fwrite(hdr, 4, 12, bf);
                        for (int st = 0; st < 2; st++) for (int i = 0; i < RN_MTL_SLOTS; i++) {
                            const uint8_t *bp = NULL; NSUInteger len = 0;
                            if (((d->bufMask[st] >> i) & 1u) && d->bufs[st][i]) { const uint8_t *raw = rn_vk_buffer_contents(d->bufs[st][i]->b); if (raw) { bp = raw + d->offs[st][i]; len = d->bufs[st][i]->len - d->offs[st][i]; } }
                            else if (((d->bytesMask[st] >> i) & 1u) && d->bytesPtr[st][i]) { bp = d->bytesPtr[st][i]; len = d->bytesLen[st][i]; }
                            if (!bp) continue;
                            if (len > 32768) len = 32768;
                            uint32_t h3[3] = {(uint32_t)st, (uint32_t)i, (uint32_t)len}; fwrite(h3, 4, 3, bf); fwrite(bp, 1, len, bf);
                        }
                        for (int s2 = 0; s2 < 2; s2++) {    // the bindings of each stage: u32 count, then per binding u32 descriptor binding, kind (RN_VK_*), Metal index
                            uint32_t cnt = d->pso->n[s2]; fwrite(&cnt, 4, 1, bf);
                            for (unsigned q = 0; q < cnt; q++) { uint32_t h3[3] = {d->pso->binds[s2][q].binding, d->pso->binds[s2][q].kind, d->pso->mi[s2][q]}; fwrite(h3, 4, 3, bf); }
                        }
                        { uint32_t cnt = d->pso->nvattr; fwrite(&cnt, 4, 1, bf);       // the vertex input: u32 count, per attribute u32 location, binding, format (VkFormat), offset; then u32 count, per layout u32 binding, stride, per instance
                          for (unsigned q = 0; q < cnt; q++) { uint32_t h4[4] = {d->pso->vattr[q].location, d->pso->vattr[q].binding, d->pso->vattr[q].format, d->pso->vattr[q].offset}; fwrite(h4, 4, 4, bf); }
                          cnt = d->pso->nvlayout; fwrite(&cnt, 4, 1, bf);
                          for (unsigned q = 0; q < cnt; q++) { uint32_t h3[3] = {d->pso->vlayout[q].binding, d->pso->vlayout[q].stride, d->pso->vlayout[q].per_instance}; fwrite(h3, 4, 3, bf); } }
                        { double vp[6] = {d->hasViewport ? d->viewport[0] : 0, d->hasViewport ? d->viewport[1] : 0, d->hasViewport ? d->viewport[2] : (double)t->w, d->hasViewport ? d->viewport[3] : (double)t->h, d->hasViewport ? d->viewport[4] : 0, d->hasViewport ? d->viewport[5] : 1};
                          uint32_t sc[4] = {d->hasScissor ? (uint32_t)d->scissor[0] : 0, d->hasScissor ? (uint32_t)d->scissor[1] : 0, d->hasScissor ? (uint32_t)d->scissor[2] : (uint32_t)t->w, d->hasScissor ? (uint32_t)d->scissor[3] : (uint32_t)t->h};
                          const rn_vk_blend *bl = &d->pso->blend[0];
                          uint32_t st[12] = {(uint32_t)bl->enabled, bl->src_rgb, bl->dst_rgb, bl->op_rgb, bl->src_a, bl->dst_a, bl->op_a, bl->write_mask, (uint32_t)d->prim, (uint32_t)d->cull, (uint32_t)d->clockwise, 0};
                          fwrite(vp, 8, 6, bf); fwrite(sc, 4, 4, bf); fwrite(st, 4, 12, bf); }       // the state of the draw: viewport (6 doubles), scissor (4 u32), then blend enabled, src rgb, dst rgb, op rgb, src a, dst a, op a, write mask, primitive, cull, clockwise, 0
                        {   // the indexing: u32 indexed (0 or 1), u32 32-bit indices, i32 base vertex, u32 first vertex, u32 index bytes (at most 64 KB), the index bytes (vertices is then the index count)
                            uint32_t ix[5] = {d->indexBuf ? 1u : 0u, d->index32 ? 1u : 0u, (uint32_t)d->baseVertex, (uint32_t)d->vertexStart, 0};
                            NSUInteger ilen = d->indexBuf ? (NSUInteger)d->vertexCount * (d->index32 ? 4 : 2) : 0;
                            if (d->indexBuf && d->indexOffset + ilen > d->indexBuf->len) ilen = d->indexBuf->len > d->indexOffset ? d->indexBuf->len - d->indexOffset : 0;
                            if (ilen > 65536) ilen = 65536;
                            const uint8_t *ib = d->indexBuf ? rn_vk_buffer_contents(d->indexBuf->b) : NULL;
                            if (!ib) ilen = 0;
                            ix[4] = (uint32_t)ilen; fwrite(ix, 4, 5, bf);
                            if (ilen) fwrite(ib + d->indexOffset, 1, ilen, bf);
                        }
                        fclose(bf); chmod(bpath, 0644);
                    }
                    for (int s2 = 0; s2 < 2; s2++) if (d->pso->spv[s2]) {
                        char sp[128]; snprintf(sp, sizeof(sp), "%s/%03u_d%lu_%c.spv", g_pd_dir, g_pd_seq, (unsigned long)k, s2 ? 'f' : 'v');
                        [d->pso->spv[s2] writeToFile:[NSString stringWithUTF8String:sp] atomically:NO]; chmod(sp, 0644);
                    }
                    // the textures the draw binds, as raw bytes (at most 1 MB each): <n>_d<k>_t<stage><index>_<w>x<h>_pf<format>.raw is the host copy the card is given (w * h * texel bytes) and, for a texture over an
                    // IOSurface, ..._surf.raw is the surface's own bytes (rows are the surface's pitch apart: the pitch is in the name). Compare the two to see whether the upload changed anything.
                    for (int st = 0; st < 2; st++) for (int i = 0; i < RN_MTL_SLOTS; i++) {
                        if (!((d->texMask[st] >> i) & 1ull)) continue;
                        RedNaviMTLTexture *tx = d->texs[st][i];
                        if (!tx || !tx->img || tx->d > 1 || !shadowDraw) continue;   // the shadow draws only
                        const size_t nbt = (size_t)tx->w * tx->h * tx->texel;
                        if (!nbt || nbt > (1u << 20)) continue;
                        const uint8_t *hp = rn_vk_image_staging(tx->img);
                        char tp[192]; snprintf(tp, sizeof(tp), "%s/%03u_d%lu_t%c%d_%lux%lu_pf%lu.raw", g_pd_dir, g_pd_seq, (unsigned long)k, st ? 'f' : 'v', i, (unsigned long)tx->w, (unsigned long)tx->h, (unsigned long)tx->pf);
                        if (hp) { FILE *tf = fopen(tp, "w"); if (tf) { fwrite(hp, 1, nbt, tf); fclose(tf); chmod(tp, 0644); } }
                        if (tx->surf && IOSurfaceGetPlaneCount(tx->surf) == 0 && IOSurfaceLock(tx->surf, kIOSurfaceLockReadOnly, NULL) == kIOReturnSuccess) {
                            const size_t pitch = IOSurfaceGetBytesPerRow(tx->surf), sh = IOSurfaceGetHeight(tx->surf);
                            snprintf(tp, sizeof(tp), "%s/%03u_d%lu_t%c%d_%lux%lu_pf%lu_pitch%lu_surf.raw", g_pd_dir, g_pd_seq, (unsigned long)k, st ? 'f' : 'v', i, (unsigned long)tx->w, (unsigned long)tx->h, (unsigned long)tx->pf, (unsigned long)pitch);
                            if (pitch * sh <= (1u << 20)) { FILE *tf = fopen(tp, "w"); if (tf) { fwrite(IOSurfaceGetBaseAddress(tx->surf), 1, pitch * sh, tf); fclose(tf); chmod(tp, 0644); } }
                            IOSurfaceUnlock(tx->surf, kIOSurfaceLockReadOnly, NULL);
                        }
                    }
                }
                if (k < 8 || d->vertexCount > 6) {      // what is bound at each buffer index of the first draws: setBytes data or a client buffer, the first 64 bytes as floats and the size
                    // the first six draws are dumped in full (the six vertices of a quad with their stride), the others as 16 floats
                    for (int st = 0; st < 2; st++) for (int i = 0; i < RN_MTL_SLOTS; i++) {
                        const uint8_t *bp = NULL; NSUInteger len = 0;
                        if (((d->bufMask[st] >> i) & 1u) && d->bufs[st][i]) { const uint8_t *raw = rn_vk_buffer_contents(d->bufs[st][i]->b); if (raw) { bp = raw + d->offs[st][i]; len = d->bufs[st][i]->len - d->offs[st][i]; } }
                        else if (((d->bytesMask[st] >> i) & 1u) && d->bytesPtr[st][i]) { bp = d->bytesPtr[st][i]; len = d->bytesLen[st][i]; }
                        if (!bp) continue;
                        fprintf(df, "      %c%d %s %lu bytes:", st ? 'f' : 'v', i, ((d->bufMask[st] >> i) & 1u) && d->bufs[st][i] ? "buffer" : "bytes", (unsigned long)len);
                        for (NSUInteger j = 0; j < (k < 6 ? 96 : 16) && (j + 1) * 4 <= len; j++) { float fv; memcpy(&fv, bp + 4 * j, 4); fprintf(df, " %g", fv); }
                        fputc('\n', df);
                    }
                }
            }
            fclose(df); chmod(dpath, 0644);
        }
    }
    {   // textures the pass sampled, read back from the card and compared with the host copy they came from: <dir>/verify.txt (mismatches, and one summary line per pass)
        RedNaviMTLTexture *seen[96]; unsigned ns = 0, checked = 0, bad = 0, skipped = 0;
        char vpath[112]; snprintf(vpath, sizeof(vpath), "%s/verify.txt", g_pd_dir);
        FILE *vf = fopen(vpath, "a");
        for (NSUInteger k = 0; k < nd && vf; k++) {
            RNDraw *d = &rp->draws[k];
            for (int st = 0; st < 2; st++) for (int i = 0; i < RN_MTL_SLOTS; i++) {
                if (!((d->texMask[st] >> i) & 1ull)) continue;
                RedNaviMTLTexture *tx = d->texs[st][i];
                if (!tx || !tx->img || tx == t) continue;
                BOOL dup = NO; for (unsigned q = 0; q < ns; q++) if (seen[q] == tx) dup = YES;
                if (dup || ns >= 96) continue;
                seen[ns++] = tx;
                size_t nd_ = 0, first = 0;
                uint8_t *hc = NULL, *cc = NULL;
                if (rn_vk_image_verify(rn_vk_shared(), tx->img, &nd_, &first, &hc, &cc)) { skipped++; continue; }
                checked++;
                if (nd_) { bad++; fprintf(vf, "pass %03u draw %lu %c%d %lux%lu pf%lu surf %u: %lu bytes differ, first at byte %lu\n", g_pd_seq, (unsigned long)k, st ? 'f' : 'v', i, (unsigned long)tx->w, (unsigned long)tx->h, (unsigned long)tx->pf, tx->surf ? (unsigned)IOSurfaceGetID(tx->surf) : 0u, (unsigned long)nd_, (unsigned long)first);
                    if (hc && cc) {   // where: per row the count of bytes that differ and the first and last column, then the first 32 differing bytes (host copy, card), and how the texture was made
                        fprintf(vf, "    made over %s; %u bytes per texel\n", tx->srcBuf ? "a buffer" : (tx->srcRaw ? "client memory" : "replaceRegion/blit"), tx->texel);
                        for (NSUInteger y = 0; y < tx->h; y++) { unsigned cnt = 0; long c0 = -1, c1 = -1; for (NSUInteger x = 0; x < tx->w * tx->texel; x++) if (hc[y * tx->w * tx->texel + x] != cc[y * tx->w * tx->texel + x]) { cnt++; if (c0 < 0) c0 = (long)x; c1 = (long)x; } if (cnt) fprintf(vf, "    row %lu: %u differ, columns %ld..%ld\n", (unsigned long)y, cnt, c0, c1); }
                        if (tx->srcBuf || tx->srcRaw) {   // who is behind: the caller's memory now, against the host copy and against the card's copy
                            const uint8_t *csrc = tx->srcBuf ? (const uint8_t *)[(id<MTLBuffer>)tx->srcBuf contents] + tx->srcOff : tx->srcRaw;
                            unsigned long okRows = 0, eqHost = 0, eqCard = 0; uint8_t row[4096];
                            for (NSUInteger y = 0; y < tx->h && tx->w * tx->texel <= sizeof(row); y++) {
                                if (!rn_copy_from_caller(row, csrc + y * tx->srcBpr, tx->w * tx->texel)) continue;
                                okRows++;
                                if (!memcmp(row, hc + y * tx->w * tx->texel, tx->w * tx->texel)) eqHost++;
                                if (!memcmp(row, cc + y * tx->w * tx->texel, tx->w * tx->texel)) eqCard++;
                            }
                            fprintf(vf, "    caller's memory now: %lu rows read, %lu equal the host copy, %lu equal the card's copy (of %lu rows)\n", okRows, eqHost, eqCard, (unsigned long)tx->h);
                        }
                        {   // the host copy when the upload was recorded and when it was submitted, against the card's copy and the host copy now
                            const uint8_t *rec, *sb, *af; const size_t nb = (size_t)tx->w * tx->h * tx->texel;
                            if (!rn_vk_image_hist(tx->img, &rec, &sb, &af) && af) fprintf(vf, "    card copy right after the upload: %s the host copy now, %s the card's copy now\n", !memcmp(af, hc, nb) ? "equals" : "differs from", !memcmp(af, cc, nb) ? "equals" : "differs from");
                            if (!rn_vk_image_hist(tx->img, &rec, &sb, &af))
                                fprintf(vf, "    at the last upload: recorded copy %s the host copy now and %s the card's copy; copy at submit %s the host copy now and %s the card's copy\n", !memcmp(rec, hc, nb) ? "equals" : "differs from", !memcmp(rec, cc, nb) ? "equals" : "differs from", !memcmp(sb, hc, nb) ? "equals" : "differs from", !memcmp(sb, cc, nb) ? "equals" : "differs from");
                            else fprintf(vf, "    no upload recorded during the capture for this image\n");
                        }
                        {   // does the card's copy equal the host copy of another texture of this pass (aliasing), or share its VkImage?
                            const size_t nb = (size_t)tx->w * tx->h * tx->texel;
                            for (unsigned q = 0; q < ns; q++) {
                                RedNaviMTLTexture *o = seen[q];
                                if (o == tx) continue;
                                if (o->img == tx->img) fprintf(vf, "    shares the image with another texture of this pass: %lux%lu pf%lu\n", (unsigned long)o->w, (unsigned long)o->h, (unsigned long)o->pf);
                                if ((size_t)o->w * o->h * o->texel == nb && rn_vk_image_staging(o->img) && !memcmp(rn_vk_image_staging(o->img), cc, nb)) fprintf(vf, "    card copy equals the host copy of another texture: %lux%lu pf%lu\n", (unsigned long)o->w, (unsigned long)o->h, (unsigned long)o->pf);
                            }
                        }
                        rn_tex_pair_png(g_pd_seq, (unsigned)k, (uint32_t)tx->w, (uint32_t)tx->h, tx->texel, hc, cc);
                        unsigned shown = 0; for (size_t q = 0; q < (size_t)tx->w * tx->h * tx->texel && shown < 32; q++) if (hc[q] != cc[q]) { fprintf(vf, "    byte %lu: host %02x card %02x\n", (unsigned long)q, hc[q], cc[q]); shown++; }
                    }
                }
                free(hc); free(cc);
            }
        }
        if (vf) { fprintf(vf, "pass %03u: %u textures, %u compared, %u differ, %u not compared\n", g_pd_seq, ns, checked, bad, skipped); fclose(vf); chmod(vpath, 0644); }
    }
    g_pd_seq++; g_pd_left--;
}
// The bytes of an IOSurface as the plug-in reads them in syncFromSurface (BGRA8 only), as <dir>/src_<surface id>_<n>.png, at most 60 per capture and only while a capture is running (g_pd_left).
// Pass <n> of the same surface is then compared with the last src_ file written before it: a glitch already in the source is not made by the card.
static void rn_srcdump(IOSurfaceRef surf, const uint8_t *src, size_t pitch, size_t w, size_t h) {
    static unsigned done, doneBig; static int dirpid;
    if (g_pd_left <= 0 || !g_pd_dir[0]) return;
    if (dirpid != (int)getpid()) { dirpid = (int)getpid(); done = 0; doneBig = 0; }
    const OSType fmt = IOSurfaceGetPixelFormat(surf);
    if (fmt != 'BGRA') return;
    uint8_t *px = malloc(w * h * 4);
    if (!px) return;
    for (size_t y = 0; y < h; y++) for (size_t x = 0; x < w; x++) { const uint8_t *s = src + y * pitch + x * 4; uint8_t *d = px + (y * w + x) * 4; d[0] = s[2]; d[1] = s[1]; d[2] = s[0]; d[3] = 255; }
    // The src_ PNG is written for at most 60 sources (and not for the big full-screen ones); the bytes are always kept for rn_cmpdump, so a window surface that is read late in a capture is still compared.
    // Window-sized sources (over 0.6 M pixels: an app window) have a budget of their own, 24 per process, so the ring surfaces of full-screen size cannot use up the 60.
    const BOOL big = w * h > 600000;
    if ((big ? doneBig < 24 : done < 60) && w * h <= 9000000) {
        char path[112]; snprintf(path, sizeof(path), "%s/src_%u_%02u_p%03u.png", g_pd_dir, (unsigned)IOSurfaceGetID(surf), big ? 100 + doneBig++ : done++, g_pd_seq);
        CGColorSpaceRef cs = CGColorSpaceCreateDeviceRGB();
        CGDataProviderRef dp = CGDataProviderCreateWithData(NULL, px, w * h * 4, NULL);
        CGImageRef im = CGImageCreate(w, h, 8, 32, w * 4, cs, kCGImageAlphaNoneSkipLast | kCGBitmapByteOrderDefault, dp, NULL, false, kCGRenderingIntentDefault);
        CFURLRef url = CFURLCreateFromFileSystemRepresentation(NULL, (const UInt8 *)path, strlen(path), false);
        CGImageDestinationRef dst = im ? CGImageDestinationCreateWithURL(url, CFSTR("public.png"), 1, NULL) : NULL;
        if (dst) { CGImageDestinationAddImage(dst, im, NULL); CGImageDestinationFinalize(dst); CFRelease(dst); chmod(path, 0644); }
        CFRelease(url); if (im) CGImageRelease(im); CGDataProviderRelease(dp); CGColorSpaceRelease(cs);
    }
    // keep the surface's bytes (RGBA, rows packed) for rn_cmpdump: the cache holds the last source of up to 8 surfaces
    {
        int slot = -1;
        pthread_mutex_lock(&g_src_lock);
        for (int i = 0; i < 8; i++) if (g_src_cache[i].id == (unsigned)IOSurfaceGetID(surf)) { slot = i; break; }
        if (slot < 0) { slot = (int)(g_src_next++ % 8); }
        free(g_src_cache[slot].px);
        g_src_cache[slot].px = px; g_src_cache[slot].id = (unsigned)IOSurfaceGetID(surf); g_src_cache[slot].w = w; g_src_cache[slot].h = h;
        g_src_cache[slot].pitch = pitch; g_src_cache[slot].compared = NO;
        pthread_mutex_unlock(&g_src_lock);
    }
}

// Side by side: the first render pass into a surface that rn_srcdump saw is compared with the bytes of that surface as the CPU had them just before (IOSurface locked read-only, rows read at
// IOSurfaceGetBytesPerRow, the padding of a row never looked at). Written as <dir>/cmp_<surface id>_p<pass>.png: source | card after the pass | red where they differ, and a line in
// <dir>/cmp.txt: texels that differ, the first and last row with a difference, how many rows differ over more than half of their width, and the longest run of such rows. A pass that loads the
// surface and draws two rectangles (what a window's first pass is) should leave most texels equal: horizontal dark bands then show as full-width rows of differences, either already
// in the source (the CPU side of the upload) or only after the pass (the card).
static void rn_cmpdump_body(IOSurfaceRef surf, size_t w, size_t h, const uint8_t *gpu, unsigned seq);
static void rn_cmpdump(IOSurfaceRef surf, size_t w, size_t h, const uint8_t *gpu, unsigned seq) {
    pthread_mutex_lock(&g_src_lock); rn_cmpdump_body(surf, w, h, gpu, seq); pthread_mutex_unlock(&g_src_lock);
}
static void rn_cmpdump_body(IOSurfaceRef surf, size_t w, size_t h, const uint8_t *gpu, unsigned seq) {
    const unsigned id = (unsigned)IOSurfaceGetID(surf);
    int slot = -1;
    for (int i = 0; i < 8; i++) if (g_src_cache[i].id == id && g_src_cache[i].px) { slot = i; break; }
    if (slot < 0 || g_src_cache[slot].compared || g_src_cache[slot].w != w || g_src_cache[slot].h != h) return;
    g_src_cache[slot].compared = YES;
    if (w * h > 1500000) return; // a full-screen pass rewrites the whole surface: the comparison says nothing there
    const uint8_t *sp = g_src_cache[slot].px;
    const BOOL three = w * 3 <= 16384;
    const size_t ow = w * (three ? 3 : 2);
    uint8_t *out = malloc(ow * h * 4);
    if (!out) return;
    unsigned long diff = 0, bandRows = 0, runLen = 0, maxRun = 0; long firstRow = -1, lastRow = -1;
    for (size_t y = 0; y < h; y++) {
        unsigned long rowDiff = 0;
        for (size_t x = 0; x < w; x++) {
            const uint8_t *a = sp + (y * w + x) * 4, *b = gpu + (y * w + x) * 4;
            uint8_t *o = out + (y * ow + x) * 4, *o2 = out + (y * ow + w + x) * 4;
            memcpy(o, a, 4); memcpy(o2, b, 4);
            const BOOL ne = a[0] != b[0] || a[1] != b[1] || a[2] != b[2];
            if (ne) rowDiff++;
            if (three) { uint8_t *o3 = out + (y * ow + 2 * w + x) * 4; o3[0] = ne ? 255 : 0; o3[1] = 0; o3[2] = 0; o3[3] = 255; }
        }
        diff += rowDiff;
        if (rowDiff) { if (firstRow < 0) firstRow = (long)y; lastRow = (long)y; }
        if (rowDiff * 2 > w) { bandRows++; runLen++; if (runLen > maxRun) maxRun = runLen; } else runLen = 0;
    }
    char path[128]; snprintf(path, sizeof(path), "%s/cmp_%u_p%03u.png", g_pd_dir, id, seq);
    CGColorSpaceRef cs = CGColorSpaceCreateDeviceRGB();
    CGDataProviderRef dp = CGDataProviderCreateWithData(NULL, out, ow * h * 4, NULL);
    CGImageRef im = CGImageCreate(ow, h, 8, 32, ow * 4, cs, kCGImageAlphaNoneSkipLast | kCGBitmapByteOrderDefault, dp, NULL, false, kCGRenderingIntentDefault);
    CFURLRef url = CFURLCreateFromFileSystemRepresentation(NULL, (const UInt8 *)path, strlen(path), false);
    CGImageDestinationRef dst = im ? CGImageDestinationCreateWithURL(url, CFSTR("public.png"), 1, NULL) : NULL;
    if (dst) { CGImageDestinationAddImage(dst, im, NULL); CGImageDestinationFinalize(dst); CFRelease(dst); chmod(path, 0644); }
    CFRelease(url); if (im) CGImageRelease(im); CGDataProviderRelease(dp); CGColorSpaceRelease(cs);
    free(out);
    char cpath[112]; snprintf(cpath, sizeof(cpath), "%s/cmp.txt", g_pd_dir);
    FILE *f = fopen(cpath, "a");
    if (f) {
        fprintf(f, "surf %u pass %03u %lux%lu (source pitch %lu bytes, packed %lu): %lu texels differ, rows %ld..%ld, %lu rows differ over more than half their width (longest run %lu)\n",
                id, seq, (unsigned long)w, (unsigned long)h, (unsigned long)g_src_cache[slot].pitch, (unsigned long)(w * 4), diff, firstRow, lastRow, bandRows, maxRun);
        fclose(f); chmod(cpath, 0644);
    }
}

// Trace aid (only with /Users/Shared/rednavi-trace): the picture a big render pass left in its IOSurface, as /private/var/tmp/rednavi-trace-<n>.png, at most one every three seconds.
static void rn_trace_dump(RedNaviMTLTexture *t, unsigned draws) {
    static uint64_t last; static unsigned seq;
    const uint64_t now = mach_absolute_time();
    static mach_timebase_info_data_t tb; if (!tb.denom) mach_timebase_info(&tb);
    if (last && (now - last) * tb.numer / tb.denom < 3000000000ull) return;
    if (!t->surf || draws < 20 || t->pf != MTLPixelFormatBGRA8Unorm) return;
    last = now;
    if (IOSurfaceLock(t->surf, kIOSurfaceLockReadOnly, NULL) != kIOReturnSuccess) return;
    const size_t pitch = IOSurfaceGetBytesPerRow(t->surf);
    CGColorSpaceRef cs = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
    CGContextRef cg = CGBitmapContextCreate(IOSurfaceGetBaseAddress(t->surf), t->w, t->h, 8, pitch, cs, kCGImageAlphaNoneSkipFirst | kCGBitmapByteOrder32Little);
    CGImageRef img = cg ? CGBitmapContextCreateImage(cg) : NULL;
    if (img) {
        char path[128]; snprintf(path, sizeof(path), "/private/var/tmp/rednavi-trace-%u.png", seq++ % 8);
        CFURLRef url = CFURLCreateFromFileSystemRepresentation(NULL, (const UInt8 *)path, strlen(path), false);
        CGImageDestinationRef dst = CGImageDestinationCreateWithURL(url, CFSTR("public.png"), 1, NULL);
        if (dst) { CGImageDestinationAddImage(dst, img, NULL); CGImageDestinationFinalize(dst); CFRelease(dst); chmod(path, 0644); }
        CFRelease(url); CGImageRelease(img);
        rn_log("trace: wrote %s (%lux%lu, %u draws)", path, (unsigned long)t->w, (unsigned long)t->h, draws);
    }
    if (cg) CGContextRelease(cg);
    CGColorSpaceRelease(cs);
    IOSurfaceUnlock(t->surf, kIOSurfaceLockReadOnly, NULL);
}

// Background queue for Metal async shader/pipeline compilation APIs (completionHandler:).
// Bounded concurrency prevents memory/thread spikes when apps submit bursts of PSO compiles.
static dispatch_queue_t rn_compile_queue(void) {
    static dispatch_queue_t q;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        dispatch_queue_attr_t attr = dispatch_queue_attr_make_with_qos_class(DISPATCH_QUEUE_CONCURRENT, QOS_CLASS_USER_INITIATED, 0);
        q = dispatch_queue_create("org.rednavi.metal.compile", attr);
    });
    return q;
}

static void rn_compile_async(BOOL heavy, void (^work)(void)) {
    static dispatch_semaphore_t heavyLimit;
    static dispatch_once_t once;
    dispatch_once(&once, ^{ heavyLimit = dispatch_semaphore_create(4); });
    void (^copyWork)(void) = [work copy];
    dispatch_async(rn_compile_queue(), ^{
        if (heavy) dispatch_semaphore_wait(heavyLimit, DISPATCH_TIME_FOREVER);
        @autoreleasepool {
            copyWork();
        }
        if (heavy) dispatch_semaphore_signal(heavyLimit);
    });
}

// Frames may overlap while their storage is disjoint or a GPU dependency
// orders their accesses. Work that needs a host fallback drains the frame ring.
@interface RNBufferAccess : NSObject {
@public
    RedNaviMTLBuffer *buffer;
    BOOL write;
    BOOL exact;
    NSUInteger start, end;                         // half-open byte range when exact
}
@end

@implementation RNBufferAccess
@end

@interface RNFrameResources : NSObject {
@public
    NSMutableSet *reads, *writes, *heaps;
    NSMutableSet *wholeBufferReads, *wholeBufferWrites;
    BOOL hasExactBufferReads, hasExactBufferWrites;
    NSMutableSet<RedNaviMTLTexture *> *surfaceReads;
    NSMutableSet<RedNaviMTLTexture *> *surfaceWrites;
    NSMutableSet *stagingUploads;
    NSMutableArray<RNBufferAccess *> *bufferAccesses;
    NSMutableArray *leadingWaits;
    NSMutableArray *trailingSignals;
    NSUInteger firstWorkIndex, lastWorkIndex;
    BOOL hasRenderPass, hasTexture, hasSurface, hasHostTexture, hasCompute, buffersOnlyCompute, hasBlit, hasFence, deviceDependency, deviceSignal, gpuDependencySafe, allBlitsDeviceSafe;
    id<MTLDevice> dependencyDevice;
    id<MTLCommandQueue> commandQueue;
    BOOL gpuSubmitted;    // Protected by frameCondition.
    BOOL batchSubmitted;  // Protected by frameCondition: batch accepted on vk->queue.
    NSMutableSet<RNFrameResources *> *gpuPredecessors;
    unsigned gpuEventWaits, gpuFenceWaits;
    uint32_t totalDraws;
    atomic_bool gpuFailed;
}
@end

@implementation RNFrameResources
- (instancetype)init {
    if ((self = [super init])) {
        reads = [NSMutableSet new];
        writes = [NSMutableSet new];
        heaps = [NSMutableSet new];
        surfaceReads = [NSMutableSet new];
        stagingUploads = [NSMutableSet new];
        bufferAccesses = [NSMutableArray new];
    }
    return self;
}
- (instancetype)initFast {
    if ((self = [super init])) {
        reads = [NSMutableSet new];
        writes = [NSMutableSet new];
    }
    return self;
}
@end

static NSCondition *frameCondition;
static NSMutableArray<RNFrameResources *> *pendingFrames;
static NSLock *frameRecording;
static dispatch_queue_t frameRetirement;
static unsigned synchronousUsers, synchronousWaiters, frameWaiters;
static _Atomic uint32_t g_pendingFrameCount = 0;
static atomic_bool frameOverlapDisabled;
static _Thread_local unsigned inCommandHandler;

static BOOL rn_probe_display_role_active(BOOL isLegacyWindowServer) {
    io_service_t probe = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("RedNaviProbe"));
    if (!probe) return isLegacyWindowServer;
    io_connect_t conn = 0;
    BOOL granted = isLegacyWindowServer;
    if (IOServiceOpen(probe, mach_task_self(), RN_UC_TYPE_CONTROL, &conn) == kIOReturnSuccess && conn) {
        BOOL capsOk = NO;
        const uint32_t kcaps = rn_query_control_caps(conn, &capsOk);
        if (capsOk) granted = rn_display_role_granted(kcaps, isLegacyWindowServer);
        IOServiceClose(conn);
    }
    IOObjectRelease(probe);
    return granted;
}

typedef struct {
    size_t retainedCommands;
    size_t retainedTextures;
    size_t retainedBytes;
    size_t droppedOverCap;
} RNQuarantineStats;

static os_unfair_lock g_quarantineLock = OS_UNFAIR_LOCK_INIT;
static NSMutableArray *g_quarantinedObjects;
static RNQuarantineStats g_quarantineStats;
static const size_t kRNQuarantineMaxObjects = 256;

// Track DMA-retained objects separately from command-buffer error completion
// with a hard object cap and explicit reclamation only after hardware ownership
// has cleared (ADA-030).
static BOOL rn_quarantine_retain_object(id obj, BOOL isTexture, size_t bytes) {
    if (!obj) return NO;
    os_unfair_lock_lock(&g_quarantineLock);
    if (!g_quarantinedObjects) g_quarantinedObjects = [[NSMutableArray alloc] initWithCapacity:16];
    for (id existing in g_quarantinedObjects) {
        if (existing == obj) {
            os_unfair_lock_unlock(&g_quarantineLock);
            return YES;
        }
    }
    if (g_quarantinedObjects.count >= kRNQuarantineMaxObjects) {
        g_quarantineStats.droppedOverCap++;
        os_unfair_lock_unlock(&g_quarantineLock);
        return NO;
    }
    [g_quarantinedObjects addObject:obj];
    if (isTexture) g_quarantineStats.retainedTextures++;
    else g_quarantineStats.retainedCommands++;
    g_quarantineStats.retainedBytes += bytes;
    os_unfair_lock_unlock(&g_quarantineLock);
    return YES;
}

static RNQuarantineStats rn_quarantine_snapshot(void) {
    os_unfair_lock_lock(&g_quarantineLock);
    const RNQuarantineStats snap = g_quarantineStats;
    os_unfair_lock_unlock(&g_quarantineLock);
    return snap;
}

static size_t rn_quarantine_reclaim_when(BOOL safeToReclaim) {
    if (!safeToReclaim) return 0;
    os_unfair_lock_lock(&g_quarantineLock);
    const size_t count = g_quarantinedObjects.count;
    [g_quarantinedObjects removeAllObjects];
    g_quarantineStats.retainedCommands = 0;
    g_quarantineStats.retainedTextures = 0;
    g_quarantineStats.retainedBytes = 0;
    os_unfair_lock_unlock(&g_quarantineLock);
    return count;
}

static size_t rn_quarantine_reclaim_if_safe(rn_vk *vk) {
    return rn_quarantine_reclaim_when(!vk || !rn_vk_device_quarantined(vk));
}

static BOOL rn_is_display_role_process(void) {
    static BOOL displayRole;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        const BOOL isWindowServer = !strcmp(getprogname(), "WindowServer");
        displayRole = rn_probe_display_role_active(isWindowServer);
    });
    return displayRole;
}

static BOOL rn_async_frames_enabled(void) {
    static BOOL enabled;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        const char *value = getenv("RN_MTL_ASYNC_FRAMES");
        // Default on (W4) for ordinary clients. A display-role process stays
        // synchronous unless the kernel advertises fence-aware DCN async scanout
        // (RN_CAP_DCN_ASYNC_FENCE) via an active direct-scanout lease, in which
        // case commitAndWaitUntilSubmitted returns at scheduled for DCN-handed-off
        // frames and still waits until completed for all other external IOSurface
        // handoffs (ADA-006 / ADA-007).
        const BOOL displayRole = rn_is_display_role_process();
        const BOOL displayAsyncScanout = !value && displayRole &&
            rn_direct_scanout_connection() != 0 && rn_direct_scanout_async_fence_capable();
        enabled = value ? (strcmp(value, "0") != 0) : (!displayRole || displayAsyncScanout);
        if (enabled) {
            frameCondition = [NSCondition new];
            pendingFrames = [NSMutableArray new];
            frameRecording = [NSLock new];
            dispatch_queue_attr_t hiAttr = dispatch_queue_attr_make_with_qos_class(DISPATCH_QUEUE_SERIAL, QOS_CLASS_USER_INTERACTIVE, 0);
            frameRetirement = dispatch_queue_create("org.rednavi.metal.retirement", hiAttr);
        }
    });
    return enabled;
}

static BOOL rn_gpu_dependency_resources(RNFrameResources *frame) {
    if (frame->heaps.count) return NO;
    for (NSSet *accesses in @[frame->reads, frame->writes]) {
        for (id resource in accesses) {
            if ([resource isKindOfClass:[RedNaviMTLBuffer class]]) {
                RedNaviMTLBuffer *buffer = resource;
                if (!buffer->b || buffer->userPtr) return NO;
            } else if ([resource isKindOfClass:[RedNaviMTLTexture class]]) {
                RedNaviMTLTexture *texture = resource;
                if (texture->storageMode_ != MTLStorageModePrivate || texture->surf || texture->displayScan ||
                    !rn_vk_image_is_device_only(texture->img)) return NO;
            } else {
                return NO;
            }
        }
    }
    return YES;
}

// RAW/WAR/WAW set intersections can only be disproved by disjoint exact
// ranges. If either frame uses only whole buffers, membership is sufficient.
static inline BOOL rn_frames_need_range_check(RNFrameResources *a, RNFrameResources *b) {
    return (a->hasExactBufferReads || a->hasExactBufferWrites) &&
           (b->hasExactBufferReads || b->hasExactBufferWrites);
}

// A buffer root can be shared by operations whose byte ranges are disjoint.
// Any access whose full extent is unknown remains whole-object conservative.
static BOOL rn_buffer_accesses_conflict(RNFrameResources *a, RNFrameResources *b, RedNaviMTLBuffer *buffer) {
    BOOL foundA = NO, foundB = NO;
    for (RNBufferAccess *aa in a->bufferAccesses) {
        if (aa->buffer != buffer) continue;
        foundA = YES;
        for (RNBufferAccess *bb in b->bufferAccesses) {
            if (bb->buffer != buffer) continue;
            foundB = YES;
            if (!aa->write && !bb->write) continue;
            if (!aa->exact || !bb->exact) return YES;
            if (aa->start < bb->end && bb->start < aa->end) return YES;
        }
    }
    return !foundA || !foundB;
}

// Tiny sets and early hits need no size queries. On a longer traversal, try
// the smaller side instead. A strict size decrease allows at most one switch.
enum { RN_CHECK_SET_SIZE_AT = 4 };
static BOOL rn_frame_access_conflict(RNFrameResources *pending, NSSet *scan, RNFrameResources *frame, NSSet *probe) {
    if (!rn_frames_need_range_check(pending, frame))
        return [scan intersectsSet:probe];
    unsigned visited = 0;
    for (id resource in scan) {
        if (++visited == RN_CHECK_SET_SIZE_AT && probe.count < scan.count)
            return rn_frame_access_conflict(pending, probe, frame, scan);
        if (![probe containsObject:resource]) continue;
        if (![resource isKindOfClass:[RedNaviMTLBuffer class]] ||
            rn_buffer_accesses_conflict(pending, frame, resource)) return YES;
    }
    return NO;
}

static BOOL rn_same_queue_conflict_safe(RNFrameResources *pending, NSSet *scan, RNFrameResources *frame, NSSet *probe,
                                        BOOL pendingWrite, BOOL frameWrite, BOOL *sawConflict) {
    const BOOL checkRanges = rn_frames_need_range_check(pending, frame);
    unsigned visited = 0;
    for (id resource in scan) {
        // Swap only the sets; frameWrite still describes the consumer.
        if (++visited == RN_CHECK_SET_SIZE_AT && probe.count < scan.count)
            return rn_same_queue_conflict_safe(pending, probe, frame, scan, pendingWrite, frameWrite, sawConflict);
        if (![probe containsObject:resource]) continue;
        if ([resource isKindOfClass:[RedNaviMTLBuffer class]]) {
            RedNaviMTLBuffer *buffer = resource;
            if (checkRanges && !rn_buffer_accesses_conflict(pending, frame, buffer)) continue;
            *sawConflict = YES;
            if (!buffer->b || buffer->userPtr || buffer->heapOwner) return NO;
            // Private buffers have no CPU mapping (RAW/WAR/WAW all stay on GPU).
            // Shared/Managed buffers are safe for GPU-to-GPU RAW (frame does not mutate them).
            if (buffer.storageMode != MTLStorageModePrivate && frameWrite) return NO;
        } else if ([resource isKindOfClass:[RedNaviMTLTexture class]]) {
            RedNaviMTLTexture *texture = resource;
            *sawConflict = YES;
            if (!pending->allBlitsDeviceSafe || !frame->allBlitsDeviceSafe) return NO;
            if (texture->storageMode_ != MTLStorageModePrivate || texture->surf || texture->displayScan ||
                !rn_vk_image_is_device_only(texture->img)) return NO;
        } else {
            // IOSurface ID (NSNumber) or unknown resource must wait for full retirement.
            return NO;
        }
    }
    return YES;
}

static BOOL rn_surface_read_overlap_likely_unchanged(RedNaviMTLTexture *t) {
    if (!t || !t->surf || !t->img || !t->surfSeedValid) return NO;
    if (!rn_env_flags()->surfaceLockCache || rn_env_flags()->disableAssetReuse) return NO;
    if (rn_surface_requires_pixel_check((uint32_t)t->w, (uint32_t)t->h)) return NO;
    const uint32_t liveSeed = IOSurfaceGetSeed(t->surf);
    if (liveSeed != t->surfSeed) return NO;
    if (rn_vk_image_gpu_seed_matches(t->img, liveSeed)) return YES;
    if (!rn_vk_image_is_initialized(t->img) || rn_vk_image_has_host_upload(t->img)) return NO;
    uint32_t lastSeed = 0;
    int untrusted = 0;
    unsigned clean = 0;
    const int seedValid = rn_vk_image_surface_seed(t->img, &lastSeed, &untrusted, &clean);
    if (!seedValid || lastSeed != liveSeed) return NO;
    if (rn_vk_image_is_shared_direct(t->img) || rn_vk_image_shared_vram_gen(t->img) != 0) return YES;
    if (t->surfPlanar && rn_surface_seed_fast_path_enabled() && !untrusted && liveSeed != 0 &&
        rn_vk_image_host_imported(t->img)) return YES;
    return (size_t)t->w * t->h * t->texel > RN_DMA_HASH_ALWAYS_BYTES &&
        !untrusted && clean >= RN_SEED_WARMUP && rn_surface_seed_fast_path_enabled();
}

static BOOL rn_surface_reads_conflict(RNFrameResources *pending, RNFrameResources *frame) {
    if (!pending->surfaceReads.count || !frame->surfaceReads.count) return NO;
    NSSet<RedNaviMTLTexture *> *scan = pending->surfaceReads.count <= frame->surfaceReads.count
        ? pending->surfaceReads : frame->surfaceReads;
    NSSet<RedNaviMTLTexture *> *probe = (scan == pending->surfaceReads)
        ? frame->surfaceReads : pending->surfaceReads;
    for (RedNaviMTLTexture *t in scan) {
        if (![probe containsObject:t]) continue;
        // Concurrent read-only IOSurface overlap is safe once `pending` has submitted
        // its batch and `t` is unchanged (zero host upload / VkImage mutation);
        // rn_import_segment_dma re-verifies before any mutation if a seed moves mid-flight.
        if (!pending->batchSubmitted ||
            (pending->stagingUploads && [pending->stagingUploads containsObject:t]) ||
            !rn_surface_read_overlap_likely_unchanged(t)) {
            return YES;
        }
    }
    return NO;
}

static void rn_wait_other_frames_using_texture(RNFrameResources *current, RedNaviMTLTexture *texture) {
    if (!frameCondition || !current || !texture) return;
    while (texture->parent) texture = texture->parent;
    NSNumber *surfaceID = texture->surf ? @(IOSurfaceGetID(texture->surf)) : nil;
    [frameCondition lock];
    for (;;) {
        BOOL busy = NO;
        for (RNFrameResources *pending in pendingFrames) {
            if (pending == current || !pending->batchSubmitted) continue;
            if ([pending->reads containsObject:texture] || [pending->writes containsObject:texture] ||
                [pending->stagingUploads containsObject:texture] ||
                (surfaceID && ([pending->reads containsObject:surfaceID] || [pending->writes containsObject:surfaceID]))) {
                busy = YES;
                break;
            }
        }
        if (!busy) break;
        frameWaiters++;
        [frameCondition wait];
        frameWaiters--;
    }
    [frameCondition unlock];
}

static BOOL rn_frame_available_ex(RNFrameResources *frame,
                                  RNFrameResources *__unsafe_unretained *chainOut,
                                  unsigned *chainCount, unsigned chainCap) {
    if (synchronousUsers || synchronousWaiters || pendingFrames.count >= RN_VK_FRAME_SLOTS) return NO;
    const BOOL allowSameQueue = rn_env_flags()->sameQueueOverlap && frame->commandQueue != nil;
    for (RNFrameResources *pending in pendingFrames) {
        if ([frame->gpuPredecessors containsObject:pending]) {
            // A host access may have allocated staging before we reserved
            // this frame. Wait for retirement if either batch now
            // has a host-side dependency.
            if ((frame->hasTexture && !rn_gpu_dependency_resources(frame)) ||
                (pending->hasTexture && !rn_gpu_dependency_resources(pending))) return NO;
            continue;
        }
        if ((pending->stagingUploads && [pending->stagingUploads intersectsSet:frame->reads]) ||
            rn_surface_reads_conflict(pending, frame)) return NO;
        if (frame->heaps && pending->heaps) {
            for (id<MTLHeap> heap in frame->heaps)
                if ([pending->heaps containsObject:heap] && rn_heap_is_aliased(heap)) return NO;
        }
        if (allowSameQueue && pending->commandQueue == frame->commandQueue &&
            pending->batchSubmitted && !atomic_load(&pending->gpuFailed)) {
            BOOL sawConflict = NO;
            if (!rn_same_queue_conflict_safe(pending, pending->writes, frame, frame->writes, YES, YES, &sawConflict) ||
                !rn_same_queue_conflict_safe(pending, pending->writes, frame, frame->reads, YES, NO, &sawConflict) ||
                !rn_same_queue_conflict_safe(pending, pending->reads, frame, frame->writes, NO, YES, &sawConflict))
                return NO;
            if (sawConflict && chainOut && chainCount && *chainCount < chainCap)
                chainOut[(*chainCount)++] = pending;
        } else if (rn_frame_access_conflict(pending, pending->writes, frame, frame->writes) ||
                   rn_frame_access_conflict(pending, pending->writes, frame, frame->reads) ||
                   rn_frame_access_conflict(pending, pending->reads, frame, frame->writes)) {
            return NO;
        }
    }
    return YES;
}

static BOOL rn_frame_available(RNFrameResources *frame) {
    return rn_frame_available_ex(frame, NULL, NULL, 0);
}

static void rn_wait_for_texture_idle(RedNaviMTLTexture *texture) {
    if (!frameCondition || !texture) return;
    while (texture->parent) texture = texture->parent;
    NSNumber *surfaceID = texture->surf ? @(IOSurfaceGetID(texture->surf)) : nil;
    id<MTLHeap> heap = texture->heapOwner;
    [frameCondition lock];
    for (;;) {
        BOOL busy = NO;
        for (RNFrameResources *pending in pendingFrames) {
            if ([pending->reads containsObject:texture] || [pending->writes containsObject:texture] ||
                [pending->stagingUploads containsObject:texture] ||
                (surfaceID && ([pending->reads containsObject:surfaceID] || [pending->writes containsObject:surfaceID])) ||
                (heap && [pending->heaps containsObject:heap] && rn_heap_is_aliased(heap))) {
                busy = YES;
                break;
            }
        }
        if (!busy) break;
        frameWaiters++;
        [frameCondition wait];
        frameWaiters--;
    }
    [frameCondition unlock];
}

static RNFrameResources *rn_frame_enter(RNFrameResources *frame) {
    RNFrameResources *__unsafe_unretained stackChain[RN_VK_FRAME_SLOTS];
    unsigned chainCount = 0;
    [frameCondition lock];
    while (frame && !frameOverlapDisabled) {
        chainCount = 0;
        if (rn_frame_available_ex(frame, stackChain, &chainCount, RN_VK_FRAME_SLOTS)) break;
        frameWaiters++;
        [frameCondition wait];
        frameWaiters--;
    }
    if (frameOverlapDisabled) frame = nil;
    if (frame) {
        if (chainCount) {
            if (!frame->gpuPredecessors) frame->gpuPredecessors = [NSMutableSet setWithCapacity:chainCount];
            for (unsigned i = 0; i < chainCount; i++) [frame->gpuPredecessors addObject:stackChain[i]];
        }
        [pendingFrames addObject:frame];
        atomic_store_explicit(&g_pendingFrameCount, (uint32_t)pendingFrames.count, memory_order_release);
    } else {
        synchronousWaiters++;
        while (pendingFrames.count) [frameCondition wait];
        synchronousWaiters--;
        synchronousUsers++;
    }
    [frameCondition unlock];
    return frame;
}

static RNFrameResources *rn_frame_try_enter(RNFrameResources *frame) {
    if (!frame || frameOverlapDisabled) return nil;
    RNFrameResources *__unsafe_unretained stackChain[RN_VK_FRAME_SLOTS];
    unsigned chainCount = 0;
    [frameCondition lock];
    if (frameOverlapDisabled || !rn_frame_available_ex(frame, stackChain, &chainCount, RN_VK_FRAME_SLOTS)) {
        [frameCondition unlock];
        return nil;
    }
    if (chainCount) {
        if (!frame->gpuPredecessors) frame->gpuPredecessors = [NSMutableSet setWithCapacity:chainCount];
        for (unsigned i = 0; i < chainCount; i++) [frame->gpuPredecessors addObject:stackChain[i]];
    }
    [pendingFrames addObject:frame];
    atomic_store_explicit(&g_pendingFrameCount, (uint32_t)pendingFrames.count, memory_order_release);
    [frameCondition unlock];
    return frame;
}

static void rn_frame_leave(RNFrameResources *frame) {
    [frameCondition lock];
    if (frame) {
        [pendingFrames removeObjectIdenticalTo:frame];
        atomic_store_explicit(&g_pendingFrameCount, (uint32_t)pendingFrames.count, memory_order_release);
    } else synchronousUsers--;
    if (frameWaiters || synchronousWaiters) [frameCondition broadcast];
    [frameCondition unlock];
}

#include "rn_surface_writers.h"
#include "rn_surface_import_alias.h"

static BOOL rn_reserve_texture(RNFrameResources *__unsafe_unretained frame, RedNaviMTLTexture *__unsafe_unretained t, BOOL write) {
    if (!t) return YES;
    while (t->parent) t = t->parent;
    if (t->srcBuf || t->srcRaw) return NO;
    frame->hasTexture = YES;
    if (t->storageMode_ != MTLStorageModePrivate) frame->hasHostTexture = YES;
    NSMutableSet *accesses = write ? frame->writes : frame->reads;
    if (t->surf) {
        frame->hasSurface = YES;
        frame->hasHostTexture = YES;
        [accesses addObject:@(IOSurfaceGetID(t->surf))];
        if (!write) {
            if (!frame->surfaceReads) frame->surfaceReads = [NSMutableSet new];
            [frame->surfaceReads addObject:t];
        } else {
            if (!frame->surfaceWrites) frame->surfaceWrites = [NSMutableSet new];
            [frame->surfaceWrites addObject:t];
        }
    }
    [accesses addObject:t];
    if (t->heapOwner) {
        if (!frame->heaps) frame->heaps = [NSMutableSet new];
        [frame->heaps addObject:t->heapOwner];
    }
    return YES;
}

static BOOL rn_buffer_range_valid(RedNaviMTLBuffer *b, NSUInteger offset, NSUInteger size) {
    return b && offset <= b->len && size <= b->len - offset;
}

static BOOL rn_reserve_buffer_span(RNFrameResources *__unsafe_unretained frame, RedNaviMTLBuffer *__unsafe_unretained b, BOOL write, NSUInteger offset, NSUInteger size, BOOL exact) {
    if (!b) return YES;
    if (b->userPtr && !b->userZeroCopy) return NO;
    NSMutableSet *accesses = write ? frame->writes : frame->reads;
    if (exact) {
        if (write) frame->hasExactBufferWrites = YES;
        else frame->hasExactBufferReads = YES;
    } else if (!(write ? frame->hasExactBufferWrites : frame->hasExactBufferReads)) {
        // Every buffer in this access set is whole so far. No second set
        // is needed for the usual draw/dispatch-only frame.
        if ([accesses containsObject:b]) return YES;
    } else {
        // Only mixed whole/range workloads need a separate membership index.
        NSMutableSet *whole = write ? frame->wholeBufferWrites : frame->wholeBufferReads;
        if (!whole) {
            whole = [NSMutableSet new];
            for (RNBufferAccess *prior in frame->bufferAccesses)
                if (!prior->exact && prior->write == write) [whole addObject:prior->buffer];
            if (write) frame->wholeBufferWrites = whole;
            else frame->wholeBufferReads = whole;
        }
        if ([whole containsObject:b]) return YES;
        [whole addObject:b];
    }
    [accesses addObject:b];
    if (b->heapOwner) {
        if (!frame->heaps) frame->heaps = [NSMutableSet new];
        [frame->heaps addObject:b->heapOwner];
    }
    RNBufferAccess *access = [RNBufferAccess new];
    access->buffer = b;
    access->write = write;
    access->exact = exact;
    access->start = offset;
    access->end = offset + size;
    if (!frame->bufferAccesses) frame->bufferAccesses = [NSMutableArray new];
    [frame->bufferAccesses addObject:access];
    return YES;
}

static BOOL rn_reserve_buffer(RNFrameResources *__unsafe_unretained frame, RedNaviMTLBuffer *__unsafe_unretained b, BOOL write) {
    return rn_reserve_buffer_span(frame, b, write, 0, b ? b->len : 0, NO);
}

static BOOL rn_reserve_buffer_range(RNFrameResources *frame, RedNaviMTLBuffer *b, BOOL write, NSUInteger offset, NSUInteger size) {
    const BOOL exact = rn_buffer_range_valid(b, offset, size) && b->implicitZeroDone;
    return rn_reserve_buffer_span(frame, b, write, exact ? offset : 0, exact ? size : (b ? b->len : 0), exact);
}

static BOOL rn_resolve_dispatch_pipeline(rn_vk *vk, RNDispatch *d, rn_vk_compute **outCompute,
    unsigned *outNbind, const unsigned **outKind, const unsigned **outMetalIndex,
    const unsigned **outCounts, NSString **outErr);

static BOOL rn_reserve_direct_dispatch(RNFrameResources *frame, RNDispatch *dispatch, BOOL *outBuffersOnly) {
    RedNaviMTLComputePipelineState *__unsafe_unretained pipeline = dispatch->pso;
    if (!pipeline || !pipeline->c || dispatch->indirect) return NO;
    if (!dispatch->tpt.width || !dispatch->tpt.height || !dispatch->tpt.depth ||
        dispatch->tpt.width > UINT32_MAX || dispatch->tpt.height > UINT32_MAX || dispatch->tpt.depth > UINT32_MAX)
        return NO;
    if (pipeline->dyn) {
        if (dispatch->threads.width > UINT32_MAX || dispatch->threads.height > UINT32_MAX || dispatch->threads.depth > UINT32_MAX)
            return NO;
    } else {
        if (dispatch->groups.width > UINT32_MAX || dispatch->groups.height > UINT32_MAX || dispatch->groups.depth > UINT32_MAX)
            return NO;
    }
    rn_vk *vk = rn_vk_shared_if_open();
    rn_vk_compute *compute = pipeline->c;
    unsigned nbind = pipeline->nbind;
    const unsigned *kinds = pipeline->kind;
    const unsigned *metalIndex = pipeline->metalIndex;
    const unsigned *counts = pipeline->count;
    if (pipeline->tgMask) {
        if (!vk) return NO;
        NSString *ignored = nil;
        if (!rn_resolve_dispatch_pipeline(vk, dispatch, &compute, &nbind, &kinds, &metalIndex, &counts, &ignored))
            return NO;
    }
    if (vk) {
        const uint32_t local[3] = {(uint32_t)dispatch->tpt.width, (uint32_t)dispatch->tpt.height, (uint32_t)dispatch->tpt.depth};
        if (!rn_vk_compute_local_size_fits(vk, compute, local)) return NO;
    }
    // Reserve every bound buffer/texture conservatively for read, then promote shader-writable bindings to write.
    BOOL anyTex = NO, anyHeapOrUser = NO;
    if (dispatch->hasMasks) {
        for (uint32_t m = dispatch->bufMask; m; m &= m - 1) {
            RedNaviMTLBuffer *__unsafe_unretained buffer = dispatch->bufs[(unsigned)__builtin_ctz(m)];
            if (!buffer) continue;
            if (buffer->userPtr || buffer->heapOwner) anyHeapOrUser = YES;
            if (!rn_reserve_buffer(frame, buffer, NO)) return NO;
        }
        for (rn_tex_mask m = dispatch->texMask; m; ) {
            RedNaviMTLTexture *__unsafe_unretained tex = dispatch->texs[rn_tm_pop(&m)];
            if (!tex) continue;
            anyTex = YES;
            if (tex->isTexBuffer) {
                if (!rn_reserve_buffer(frame, tex->srcBuf, NO)) return NO;
            } else if (!rn_reserve_texture(frame, tex, NO)) {
                return NO;
            }
        }
    } else {
        for (unsigned slot = 0; slot < RN_MTL_MAX_TEXTURES; slot++) {
            RedNaviMTLTexture *__unsafe_unretained tex = dispatch->texs[slot];
            if (!tex) continue;
            anyTex = YES;
            if (tex->isTexBuffer) { if (!rn_reserve_buffer(frame, tex->srcBuf, NO)) return NO; }
            else if (!rn_reserve_texture(frame, tex, NO)) return NO;
        }
        for (unsigned slot = 0; slot < RN_MTL_MAX_BUFFERS; slot++) {
            RedNaviMTLBuffer *__unsafe_unretained buffer = dispatch->bufs[slot];
            if (!buffer) continue;
            if (buffer->userPtr || buffer->heapOwner) anyHeapOrUser = YES;
            if (!rn_reserve_buffer(frame, buffer, NO)) return NO;
        }
    }
    const uint64_t storageAlign = vk ? rn_vk_storage_offset_alignment(vk) : 4u;
    const uint64_t uniformAlign = vk ? rn_vk_uniform_offset_alignment(vk) : 4u;
    BOOL allBufKinds = YES;
    for (unsigned i = 0; i < nbind; i++) {
        const unsigned kind = kinds[i] & 0xff;
        if (kind == RN_MTL_KERNEL_CONSTANTS) continue;
        if (kind == RN_VK_STATIC_SAMPLER || kind == RN_AIR_NULL_TEXTURE) { allBufKinds = NO; continue; }
        const unsigned start = metalIndex[i], count = MAX(counts[i], 1u);
        if (kind == RN_VK_BUFFER || kind == RN_VK_UNIFORM_BUFFER) {
            if (start >= RN_MTL_MAX_BUFFERS || count > RN_MTL_MAX_BUFFERS - start) return NO;
            const uint64_t align = kind == RN_VK_UNIFORM_BUFFER ? uniformAlign : storageAlign;
            for (unsigned slot = start; slot < start + count; slot++) {
                if ((!dispatch->hasMasks || ((dispatch->bytesMask >> slot) & 1u)) && (dispatch->bytesPtr[slot] || dispatch->bytesAt[slot])) continue;
                RedNaviMTLBuffer *__unsafe_unretained buffer = (!dispatch->hasMasks || ((dispatch->bufMask >> slot) & 1u)) ? dispatch->bufs[slot] : nil;
                if (!buffer || !buffer->b) return NO;
                if (align && (dispatch->offs[slot] % align) != 0) return NO;
                if (dispatch->offs[slot] >= buffer->len) return NO;
                // Respect shader writability metadata so read-only storage buffers can overlap across frames;
                // stay conservative when SPIR-V override debugging is active or metadata is absent.
                const BOOL bufWrite = (kind == RN_VK_BUFFER) &&
                    (!vk || !compute || rn_vk_compute_binding_writable(compute, i) || rn_env_flags()->spvOverrideDir);
                if (!rn_reserve_buffer(frame, buffer, bufWrite)) return NO;
            }
        } else if (kind == RN_VK_SAMPLED_IMAGE || kind == RN_VK_STORAGE_IMAGE || kind == RN_VK_STORAGE_MIP_CHAIN) {
            allBufKinds = NO;
            const unsigned span = kind == RN_VK_STORAGE_MIP_CHAIN ? 1u : count;
            if (start >= RN_MTL_MAX_TEXTURES || span > RN_MTL_MAX_TEXTURES - start) return NO;
            const BOOL storage = kind == RN_VK_STORAGE_IMAGE || kind == RN_VK_STORAGE_MIP_CHAIN;
            for (unsigned slot = start; slot < start + span; slot++) {
                RedNaviMTLTexture *__unsafe_unretained tex = (!dispatch->hasMasks || ((dispatch->texMask >> slot) & 1ull)) ? dispatch->texs[slot] : nil;
                if (!tex || !tex->img || tex->isTexBuffer) return NO;
                if (storage) {
                    if (vk && !rn_vk_image_can_store_or_proxy(tex->img)) return NO;
                    if (!rn_reserve_texture(frame, tex, YES)) return NO;
                }
            }
        } else if (kind == RN_VK_UNIFORM_TEXEL_BUFFER || kind == RN_VK_STORAGE_TEXEL_BUFFER) {
            allBufKinds = NO;
            if (start >= RN_MTL_MAX_TEXTURES || count > RN_MTL_MAX_TEXTURES - start) return NO;
            const BOOL storage = kind == RN_VK_STORAGE_TEXEL_BUFFER;
            for (unsigned slot = start; slot < start + count; slot++) {
                RedNaviMTLTexture *__unsafe_unretained tex = (!dispatch->hasMasks || ((dispatch->texMask >> slot) & 1ull)) ? dispatch->texs[slot] : nil;
                if (!tex || !tex->isTexBuffer || !tex->srcBuf || !tex->srcBuf->b) return NO;
                if (storage && !rn_reserve_buffer(frame, tex->srcBuf, YES)) return NO;
            }
        } else if (kind == RN_VK_SAMPLER) {
            allBufKinds = NO;
            if (start >= RN_MTL_MAX_SAMPLERS || count > RN_MTL_MAX_SAMPLERS - start) return NO;
            for (unsigned slot = start; slot < start + count; slot++) {
                RedNaviMTLSamplerState *__unsafe_unretained samp = (!dispatch->hasMasks || ((dispatch->sampMask >> slot) & 1u)) ? dispatch->samps[slot] : nil;
                if (!samp) return NO;
            }
        } else {
            return NO;
        }
    }
    if (outBuffersOnly)
        *outBuffersOnly = !pipeline->tgMask && !anyTex && !anyHeapOrUser && allBufKinds &&
            (!vk || rn_vk_compute_uses_buffers_only(compute));
    return YES;
}

static BOOL rn_gpu_dependency_frame_blit(RNBlit *blit);

static BOOL rn_frame_all_blits_device_safe(RNFrameResources *frame, RedNaviMTLCommandBuffer *cb) {
    if (!frame->hasBlit) return YES;
    for (NSUInteger i = frame->firstWorkIndex; i <= frame->lastWorkIndex; i++) {
        id work = cb->records[i];
        if ([work isKindOfClass:[RNBlit class]] && !rn_gpu_dependency_frame_blit(work)) return NO;
    }
    return YES;
}

static RNFrameResources *rn_frame_resources(NSArray *records) {
    const RNEnvFlags *env = rn_env_flags();
    if (frameOverlapDisabled || !records.count || env->dumpPasses || env->disableRenderBatch) return nil;
    const BOOL shaderOverrides = env->spvOverrideDir;
    RNFrameResources *frame = [[RNFrameResources alloc] initFast];
    frame->allBlitsDeviceSafe = YES;
    BOOL seenWork = NO, seenTrailingSignal = NO;
    unsigned passCount = 0, dispatchCount = 0;
    BOOL seenBlit = NO;
    BOOL allDispatchesBuffersOnly = YES;
    NSUInteger firstWork = NSNotFound, lastWork = NSNotFound;
    for (NSUInteger idx = 0; idx < records.count; idx++) {
        id record = records[idx];
        const BOOL eventOp = [record isKindOfClass:[RNEventOp class]];
        if (eventOp || [record isKindOfClass:[RNFenceOp class]]) {
            BOOL wait, deviceOnly;
            if (eventOp) {
                RNEventOp *op = record;
                if (![op->event isKindOfClass:[RedNaviMTLSharedEvent class]]) return nil;
                wait = op->wait;
                deviceOnly = op->event->deviceOnly;
            } else {
                RNFenceOp *op = record;
                if (!env->gpuSync || !op->ticket) return nil;
                frame->hasFence = YES;
                wait = op->wait;
                deviceOnly = YES;
            }
            frame->deviceDependency |= deviceOnly;
            if (wait) {
                // Check leading waits before reserving a frame slot.
                if (seenWork || seenTrailingSignal) return nil;
                if (!frame->leadingWaits) frame->leadingWaits = [NSMutableArray new];
                [frame->leadingWaits addObject:record];
                continue;
            }
            // Only trailing event signals (after all GPU work, e.g. Dawn/Graphite frame fence) overlap cleanly.
            if (!seenWork) return nil;
            seenTrailingSignal = YES;
            frame->deviceSignal |= deviceOnly;
            if (!frame->trailingSignals) frame->trailingSignals = [NSMutableArray new];
            [frame->trailingSignals addObject:record];
            continue;
        }
        if (seenTrailingSignal) return nil;
        if ([record isKindOfClass:[RNCounterOp class]]) return nil;
        if ([record isKindOfClass:[RNBlit class]]) {
            RNBlit *bl = record;
            seenBlit = YES;
            if (!rn_blit_can_run_on_gpu(bl) || rn_blit_is_overlapping(bl)) return nil;
            BOOL buffersReserved;
            if (bl->kind == 3) {
                buffersReserved = rn_reserve_buffer_range(frame, bl->sb, NO, bl->soff, bl->size) &&
                    rn_reserve_buffer_range(frame, bl->db, YES, bl->doff, bl->size);
            } else if (bl->kind == 4) {
                buffersReserved = rn_reserve_buffer_range(frame, bl->db, YES, bl->doff, bl->size);
            } else {
                // Row pitches, compressed blocks and mip tails make the byte
                // footprint of buffer/texture copies nontrivial; keep those
                // whole-object conservative until their extent is modelled.
                buffersReserved = rn_reserve_buffer(frame, bl->sb, NO) && rn_reserve_buffer(frame, bl->db, YES);
            }
            if (!buffersReserved || !rn_reserve_texture(frame, bl->st, NO) || !rn_reserve_texture(frame, bl->dt, YES)) return nil;
            if (!seenWork) { seenWork = YES; firstWork = idx; }
            lastWork = idx;
            continue;
        }
        if ([record isKindOfClass:[RNComputeBarrier class]]) continue;
        if ([record isKindOfClass:[RNDispatch class]]) {
            BOOL dispatchBuffersOnly = NO;
            ++dispatchCount;
            if ((passCount && passCount + dispatchCount > RN_VK_RENDER_BATCH_LIMIT) ||
                !rn_reserve_direct_dispatch(frame, record, &dispatchBuffersOnly)) return nil;
            allDispatchesBuffersOnly &= dispatchBuffersOnly;
            if (!seenWork) { seenWork = YES; firstWork = idx; }
            lastWork = idx;
            continue;
        }
        if (![record isKindOfClass:[RNRenderPass class]]) return nil;
        frame->hasRenderPass = YES;
        if (++passCount > RN_VK_RENDER_BATCH_LIMIT || passCount + dispatchCount > RN_VK_RENDER_BATCH_LIMIT) return nil;
        RNRenderPass *pass = record;
        frame->totalDraws += pass->drawCount;
        if (pass->splitDepthTex || pass->splitStencilTex) return nil;
        if (!rn_reserve_texture(frame, pass->depthTexture, YES) ||
            !rn_reserve_texture(frame, pass->depthResolveTexture, YES) ||
            !rn_reserve_buffer(frame, pass->visibilityBuffer, YES)) return nil;
        for (RNRenderTimestamp *timestamp in pass->timestamps)
            if (!rn_reserve_buffer_range(frame, timestamp->buffer, YES, timestamp->offset, sizeof(uint64_t))) return nil;
        for (unsigned i = 0; i < pass->nt; i++)
            if (!rn_reserve_texture(frame, pass->tex[i], YES) || !rn_reserve_texture(frame, pass->resolve[i], YES)) return nil;
        RedNaviMTLTexture *__unsafe_unretained lastReadTex = nil;
        RedNaviMTLBuffer *__unsafe_unretained lastReadBuf = nil;
        uint32_t lastResGen = 0;
        for (uint32_t di = 0; di < pass->drawCount; di++) {
            const RNDraw *draw = &pass->draws[di];
            if (draw->indexBuf && draw->indexBuf != lastReadBuf) {
                if (!rn_reserve_buffer(frame, draw->indexBuf, NO)) return nil;
                lastReadBuf = draw->indexBuf;
            }
            if (draw->indirect && draw->indirect != lastReadBuf) {
                if (!rn_reserve_buffer(frame, draw->indirect, NO)) return nil;
                lastReadBuf = draw->indirect;
            }
            if (draw->resourceGen && draw->resourceGen == lastResGen && !draw->isTess && !draw->isMesh) continue;
            RedNaviMTLRenderPipelineState *__unsafe_unretained pipeline = draw->pso;
            for (unsigned stage = 0; stage < 2; stage++) {
                if (draw->hasMasks) {
                    for (rn_tex_mask m = draw->texMask[stage]; m; ) {
                        RedNaviMTLTexture *__unsafe_unretained t = draw->texs[stage][rn_tm_pop(&m)];
                        if (t && t != lastReadTex) {
                            if (!rn_reserve_texture(frame, t, NO)) return nil;
                            lastReadTex = t;
                        }
                    }
                    for (uint32_t m = draw->bufMask[stage]; m; m &= m - 1) {
                        RedNaviMTLBuffer *__unsafe_unretained b = draw->bufs[stage][__builtin_ctz(m)];
                        if (b && b != lastReadBuf) {
                            if (!rn_reserve_buffer(frame, b, NO)) return nil;
                            lastReadBuf = b;
                        }
                    }
                } else {
                    for (unsigned i = 0; i < RN_MTL_MAX_TEXTURES; i++)
                        if (!rn_reserve_texture(frame, draw->texs[stage][i], NO)) return nil;
                    for (unsigned i = 0; i < RN_MTL_MAX_BUFFERS; i++)
                        if (!rn_reserve_buffer(frame, draw->bufs[stage][i], NO)) return nil;
                }
                if (!pipeline) continue;
                for (unsigned i = 0; i < pipeline->n[stage]; i++) {
                    const unsigned index = pipeline->mi[stage][i], kind = pipeline->kind[stage][i] & 0xff, cnt = pipeline->count[stage][i];
                    if (kind != RN_VK_STORAGE_IMAGE && kind != RN_VK_STORAGE_MIP_CHAIN && kind != RN_VK_BUFFER) continue;
                    const unsigned span = kind == RN_VK_STORAGE_MIP_CHAIN ? 1 : MAX(1u, cnt);
                    for (unsigned e = 0; e < span; e++) {
                        const unsigned slot = index + e;
                        if ((kind == RN_VK_STORAGE_IMAGE || kind == RN_VK_STORAGE_MIP_CHAIN) &&
                            slot < RN_MTL_MAX_TEXTURES && (!draw->hasMasks || ((draw->texMask[stage] >> slot) & 1ull)) &&
                            !rn_reserve_texture(frame, draw->texs[stage][slot], YES)) return nil;
                        if (kind == RN_VK_BUFFER && slot < RN_MTL_MAX_BUFFERS && (pipeline->binds[stage][i].writable || shaderOverrides) &&
                            (!draw->hasMasks || ((draw->bufMask[stage] >> slot) & 1u)) &&
                            !rn_reserve_buffer(frame, draw->bufs[stage][slot], YES)) return nil;
                    }
                }
            }
            if (!draw->isTess && !draw->isMesh) lastResGen = draw->resourceGen;
        }
        if (!seenWork) { seenWork = YES; firstWork = idx; }
        lastWork = idx;
    }
    if (!seenWork) return nil;
    frame->hasBlit = seenBlit;
    if (dispatchCount && !env->gpuSync) return nil;
    frame->hasCompute = dispatchCount != 0;
    frame->buffersOnlyCompute = dispatchCount != 0 && !passCount && !seenBlit && allDispatchesBuffersOnly;
    frame->firstWorkIndex = firstWork;
    frame->lastWorkIndex = lastWork;
    // A surface written through one texture and used through another has to pass through its memory in between (RNSurfaceSync): a frame is one segment.
    if (frame->surfaceWrites.count) {
        RNSurfaceWriters writers = {0};
        for (RedNaviMTLTexture *written in frame->surfaceWrites)
            if (rn_surface_writer_access(&writers, written, YES)) return nil;
        for (RedNaviMTLTexture *other in frame->surfaceReads)
            if (rn_surface_writer_access(&writers, other, NO)) return nil;
    }
    return frame;
}

static void rn_command_accepted(void *context) {
    [(__bridge RedNaviMTLCommandBuffer *)context publishScheduled];
}

typedef struct {
    void *command, *frame;
    BOOL deferPublishScheduled;
} RNFrameSubmission;

static void rn_frame_accepted(void *context) {
    RNFrameSubmission *submission = context;
    RNFrameResources *frame = (__bridge RNFrameResources *)submission->frame;
    if (frame->gpuDependencySafe && rn_env_flags()->gpuSubmitWait && frame->deviceSignal) {
        [frameCondition lock];
        frame->gpuSubmitted = YES;
        [frameCondition unlock];
    }
    if (!submission->deferPublishScheduled) rn_command_accepted(submission->command);
}

static void rn_call_command_handlers(NSArray *handlers, id<MTLCommandBuffer> command) {
    inCommandHandler++;
    for (MTLCommandBufferHandler handler in handlers) handler(command);
    inCommandHandler--;
}

static BOOL rn_sync_record(id record) {
    if ([record isKindOfClass:[RNFenceOp class]]) return !((RNFenceOp *)record)->barrierOnly;
    return [record isKindOfClass:[RNEventOp class]] ||
        [record isKindOfClass:[RNICBBlit class]] || [record isKindOfClass:[RNICBRangeRead class]] ||
        [record isKindOfClass:[RNSurfaceSync class]];
}

// Resolve CPU slot state after preceding dependencies have retired.
static BOOL rn_icb_prepare_segment(RedNaviMTLCommandBuffer *cb, NSUInteger first) {
    if (!atomic_load_explicit(&cb->usesIndirectCommands, memory_order_relaxed)) return YES;
    NSUInteger i = first;
    while (i < cb->records.count) {
        id record = cb->records[i];
        if (rn_sync_record(record)) break;
        NSString *problem = nil;
        if ([record isKindOfClass:[RNICBComputeBatch class]]) {
            NSMutableArray *expanded = [NSMutableArray new];
            problem = rn_icb_expand_compute_batch(record, expanded);
            if (!problem) {
                [cb->records replaceObjectsInRange:NSMakeRange(i, 1) withObjectsFromArray:expanded];
                i += expanded.count;
                continue;
            }
        } else if ([record isKindOfClass:[RNRenderPass class]]) {
            RNRenderPass *pass = record;
            if (pass->hasICBDraws) problem = rn_icb_expand_pass(pass);
        }
        if (problem) {
            cb->execPhase = 2;
            cb->execIndex = i;
            [cb fail:problem];
            return NO;
        }
        i++;
    }
    return YES;
}

static RNFenceOp *rn_fence_update(id record) {
    if (![record isKindOfClass:[RNFenceOp class]]) return nil;
    RNFenceOp *op = record;
    return !op->wait && op->ticket ? op : nil;
}

static BOOL rn_gpu_dependency_matches(id signal, id wait, id<MTLDevice> device) {
    if ([signal isKindOfClass:[RNEventOp class]] && [wait isKindOfClass:[RNEventOp class]]) {
        RNEventOp *s = signal, *w = wait;
        return !s->wait && w->wait && s->event == w->event && s->value >= w->value &&
            [s->event isKindOfClass:[RedNaviMTLSharedEvent class]] &&
            s->event->deviceOnly && s->event->dev == device;
    }
    RNFenceOp *s = rn_fence_update(signal);
    if (!s || ![wait isKindOfClass:[RNFenceOp class]]) return NO;
    RNFenceOp *w = wait;
    return w->wait && w->ticket == s->ticket;
}

static BOOL rn_gpu_dependency_buffer_blit(RNBlit *blit) {
    if ((blit->kind != 3 && blit->kind != 4) || !rn_blit_can_run_on_gpu(blit) ||
        !blit->size || ((blit->doff | blit->size) & 3) || !blit->db || !blit->db->b ||
        blit->db->userPtr || blit->db->heapOwner) return NO;
    const size_t destLength = rn_vk_buffer_length(blit->db->b);
    if (blit->doff > destLength || blit->size > destLength - blit->doff) return NO;
    if (blit->kind == 4) return YES;
    if (!blit->sb || !blit->sb->b || blit->sb->userPtr || blit->sb->heapOwner || (blit->soff & 3)) return NO;
    const size_t sourceLength = rn_vk_buffer_length(blit->sb->b);
    return blit->soff <= sourceLength && blit->size <= sourceLength - blit->soff && !rn_blit_is_overlapping(blit);
}

static BOOL rn_gpu_dependency_color_subresource(RedNaviMTLTexture *texture) {
    const MTLPixelFormat format = texture->pf;
    if (rn_pf_is_depth_stencil(format)) return NO;
    // The Vulkan validators below resolve a view's mip and layer against its
    // backing image. Limit this path to 2D color data without reinterpretation.
    for (RedNaviMTLTexture *view = texture; view; view = view->parent) {
        if (view->pf != format || view->samples != 1 ||
            (view->ttype != MTLTextureType2D && view->ttype != MTLTextureType2DArray)) return NO;
    }
    return YES;
}

static BOOL rn_gpu_dependency_buffer_texture_blit(RNBlit *blit) {
    if (!rn_blit_can_run_on_gpu(blit) || blit->blitOptions != MTLBlitOptionNone) return NO;
    const BOOL upload = blit->kind == 0;
    RedNaviMTLTexture *texture = upload ? blit->dt : blit->st;
    // This path uses the color layout directly, without block or plane repacking.
    if (!texture || !texture->img || !rn_gpu_dependency_color_subresource(texture) || texture->blockDim != 1) return NO;
    const MTLOrigin origin = upload ? blit->dorg : blit->so;
    const MTLSize size = blit->sz;
    const NSUInteger level = upload ? blit->destLevel : blit->sourceLevel;
    const NSUInteger slice = upload ? blit->destSlice : blit->sourceSlice;
    if (!rn_blit_region_fits_vk(origin, size, level, slice)) return NO;
    RedNaviMTLBuffer *buffer = upload ? blit->sb : blit->db;
    if (!buffer || !buffer->b) return NO;
    return rn_vk_buffer_image_copy_can_encode(texture->img, (uint32_t)level, (uint32_t)slice,
        (uint32_t)origin.x, (uint32_t)origin.y, (uint32_t)origin.z,
        (uint32_t)size.width, (uint32_t)size.height, (uint32_t)size.depth,
        buffer->b, upload ? blit->soff : blit->doff, upload ? blit->sbpr : blit->dbpr,
        upload ? blit->sbpi : blit->dbpi, RN_VK_BLIT_ASPECT_DEFAULT);
}

static BOOL rn_gpu_dependency_texture_copy(RNBlit *blit) {
    if (!rn_blit_can_run_on_gpu(blit) || !rn_texture_copy_fits_vk(blit)) return NO;
    RedNaviMTLTexture *src = blit->st, *dst = blit->dt;
    if (!src || !src->img || !dst || !dst->img || !rn_gpu_dependency_color_subresource(src) || !rn_gpu_dependency_color_subresource(dst) || src->pf != dst->pf) return NO;
    return rn_vk_image_copy_can_encode(src->img, (uint32_t)blit->sourceLevel, (uint32_t)blit->sourceSlice,
        (uint32_t)blit->so.x, (uint32_t)blit->so.y, (uint32_t)blit->so.z,
        dst->img, (uint32_t)blit->destLevel, (uint32_t)blit->destSlice,
        (uint32_t)blit->dorg.x, (uint32_t)blit->dorg.y, (uint32_t)blit->dorg.z,
        (uint32_t)blit->sz.width, (uint32_t)blit->sz.height, (uint32_t)blit->sz.depth);
}

static BOOL rn_gpu_dependency_frame_blit(RNBlit *blit) {
    switch (blit->kind) {
    case 0: case 1: return rn_gpu_dependency_buffer_texture_blit(blit);
    case 2: return rn_gpu_dependency_texture_copy(blit);
    case 5:
        return rn_blit_can_run_on_gpu(blit) && blit->dt && blit->dt->img && !blit->dt->parent && blit->dt->ttype == MTLTextureType2D &&
            rn_gpu_dependency_color_subresource(blit->dt) &&
            rn_vk_image_mipmaps_can_encode(blit->dt->img);
    case 6:
        return rn_blit_can_run_on_gpu(blit) && blit->db && blit->db->b && blit->db->cpuShadow != NULL &&
            !blit->db->userPtr && !blit->db->heapOwner;
    default: return rn_gpu_dependency_buffer_blit(blit);
    }
}

// The consumer must encode without a host fallback and end the batch before
// publication of this in-command signal.
static BOOL rn_gpu_wait_pair(NSArray *records, NSUInteger signalIndex, id<MTLDevice> device) {
    if (signalIndex >= records.count || records.count - signalIndex < 3 ||
        !rn_gpu_dependency_matches(records[signalIndex], records[signalIndex + 1], device)) return NO;
    id consumer = records[signalIndex + 2];
    return [consumer isKindOfClass:[RNBlit class]] && rn_gpu_dependency_buffer_blit(consumer);
}

static BOOL rn_gpu_dependency_frame(RNFrameResources *frame, RedNaviMTLCommandBuffer *cb) {
    const RNEnvFlags *env = rn_env_flags();
    if (!env->gpuSync || !frame->deviceDependency || cb->presents.count) return NO;
    if (frame->buffersOnlyCompute) return YES;
    if (frame->hasRenderPass && (env->logBuffers || env->expNullF0 || rn_trace_file_present())) return NO;
    if ((frame->hasTexture || frame->hasRenderPass || frame->hasCompute) && !rn_gpu_dependency_resources(frame)) return NO;
    unsigned renderPasses = 0;
    for (NSUInteger i = frame->firstWorkIndex; i <= frame->lastWorkIndex; i++) {
        id work = cb->records[i];
        if ([work isKindOfClass:[RNComputeBarrier class]]) continue;
        if (frame->hasCompute && [work isKindOfClass:[RNDispatch class]]) continue;
        if (frame->hasRenderPass && [work isKindOfClass:[RNRenderPass class]]) {
            // The recorder flushes at the render-pass limit. The dependency
            // path requires the final submission to cover the entire batch.
            if (++renderPasses == RN_VK_RENDER_BATCH_LIMIT && i != frame->lastWorkIndex) return NO;
        } else if (!rn_gpu_dependency_frame_blit(work)) {
            return NO;
        }
    }
    return YES;
}

static RNFrameResources *rn_submitted_producer(RNFrameResources *frame, id wait) {
    if (!frame->gpuDependencySafe || !rn_env_flags()->gpuSubmitWait) return nil;
    RNFrameResources *producer = nil;
    [frameCondition lock];
    for (RNFrameResources *candidate in pendingFrames) {
        if (!candidate->gpuSubmitted || candidate->dependencyDevice != frame->dependencyDevice ||
            atomic_load(&candidate->gpuFailed)) continue;
        for (id signal in candidate->trailingSignals) {
            if (rn_gpu_dependency_matches(signal, wait, frame->dependencyDevice)) {
                producer = candidate;
                break;
            }
        }
        if (producer) break;
    }
    [frameCondition unlock];
    return producer;
}

static BOOL rn_frame_dependency_failed(RNFrameResources *frame) {
    if (!frame) return NO;
    for (RNFrameResources *producer in frame->gpuPredecessors)
        if (atomic_load(&producer->gpuFailed)) return YES;
    return NO;
}

static NSString *rn_frame_wait(RNFrameResources *frame, RedNaviMTLCommandBuffer *cb, id record) {
    const BOOL fence = [record isKindOfClass:[RNFenceOp class]];
    RNFenceOp *f = fence ? record : nil;
    RNEventOp *e = fence ? nil : record;
    if (fence ? [f->ticket isSignaled] : e->event.signaledValue >= e->value) return nil;
    RNFrameResources *producer = fence || e->event->deviceOnly ? rn_submitted_producer(frame, record) : nil;
    if (producer) {
        if (!frame->gpuPredecessors) frame->gpuPredecessors = [NSMutableSet new];
        [frame->gpuPredecessors addObject:producer];
        if (fence) frame->gpuFenceWaits++;
        else frame->gpuEventWaits++;
        return nil;
    }
    // An unsatisfied dependency with no accepted producer must not reserve
    // a Vulkan submission or hold the frame recorder.
    // Keep the scheduling notification of the existing CPU fence path.
    if (fence) [cb publishScheduled];
    const uint64_t start = rn_profile_start();
    const BOOL ready = fence ? [f->ticket wait] : [e->event waitFor:e->value timeoutMS:10000];
    rn_profile_end("dependency_wait", fence ? "host_fence" : "host_event", start, 0, ready ? 0 : -1);
    if (ready) return nil;
    if (fence) return @"waiting for the fence timed out";
    return [NSString stringWithFormat:@"waiting for an event to reach %llu timed out after 10 s (it is at %llu)",
        e->value, e->event.signaledValue];
}

static void rn_frame_publish_signal(id record) {
    if ([record isKindOfClass:[RNFenceOp class]]) {
        RNFenceOp *op = record;
        [op->ticket signal];
    } else {
        RNEventOp *op = record;
        [op->event signalValueAtLeast:op->value];
    }
}

typedef struct {
    __unsafe_unretained RedNaviMTLTexture *texture;
    uint64_t sharedGen;
    rn_surface_digest digest;
    uint32_t seed;
    BOOL digestValid;
} RNDmaEntry;

enum { RN_DMA_INLINE = 32 };
typedef struct {
    RNDmaEntry stackEntries[RN_DMA_INLINE];
    rn_vk_host_copy stackCopies[RN_DMA_INLINE];
    RNDmaEntry *entries;
    rn_vk_host_copy *copies;
    unsigned count;
    size_t bytes;
    uint64_t started;
} RNDmaImport;

static void rn_reset_dma_import(RNDmaImport *dma) {
    dma->entries = NULL;
    dma->copies = NULL;
    dma->count = 0;
    dma->bytes = 0;
    dma->started = 0;
}

static void rn_free_dma_import(RNDmaImport *dma) {
    if (dma->entries != dma->stackEntries) free(dma->entries);
    rn_reset_dma_import(dma);
}

// Only actual copies consume slots. On spill, allocate once for the remaining
// worst case; keep the Vulkan copy descriptors contiguous after the metadata.
static BOOL rn_append_dma_import(RNDmaImport *dma, size_t limit, RNDmaEntry entry,
                                 rn_vk_host_copy copy, size_t bytes) {
    if (dma->count >= limit || dma->count == UINT_MAX) return NO;
    if (!dma->count) {
        dma->entries = dma->stackEntries;
        dma->copies = dma->stackCopies;
    } else if (dma->count == RN_DMA_INLINE) {
        _Static_assert(sizeof(RNDmaEntry) % _Alignof(rn_vk_host_copy) == 0, "DMA copy alignment");
        const size_t stride = sizeof(RNDmaEntry) + sizeof(rn_vk_host_copy);
        if (limit > SIZE_MAX / stride) return NO;
        RNDmaEntry *entries = malloc(limit * stride);
        if (!entries) return NO;
        rn_vk_host_copy *copies = (rn_vk_host_copy *)(entries + limit);
        memcpy(entries, dma->stackEntries, sizeof(dma->stackEntries));
        memcpy(copies, dma->stackCopies, sizeof(dma->stackCopies));
        dma->entries = entries;
        dma->copies = copies;
    }
    dma->entries[dma->count] = entry;
    dma->copies[dma->count++] = copy;
    dma->bytes += bytes;
    return YES;
}

static RNDmaImport *rn_move_dma_import(RNDmaImport *src) {
    if (!src || !src->count) return NULL;
    RNDmaImport *dst = malloc(sizeof(*dst));
    if (!dst) return NULL;
    dst->count = src->count;
    dst->bytes = src->bytes;
    dst->started = src->started;
    if (src->entries == src->stackEntries) {
        memcpy(dst->stackEntries, src->stackEntries, src->count * sizeof(*dst->stackEntries));
        memcpy(dst->stackCopies, src->stackCopies, src->count * sizeof(*dst->stackCopies));
        dst->entries = dst->stackEntries;
        dst->copies = dst->stackCopies;
    } else {
        dst->entries = src->entries;
        dst->copies = src->copies;
    }
    rn_reset_dma_import(src);
    return dst;
}

static BOOL rn_finish_dma_import(RNDmaImport *dma, BOOL succeeded) {
    if (!dma->count) { rn_free_dma_import(dma); return YES; }
    BOOL unlockOk = YES;
    for (unsigned i = 0; i < dma->count; i++) {
        const RNDmaEntry *entry = &dma->entries[i];
        RedNaviMTLTexture *t = entry->texture;
        const uint64_t sgen = entry->sharedGen;
        const BOOL unlocked = sgen ? YES : (IOSurfaceUnlock(t->surf, kIOSurfaceLockReadOnly, NULL) == kIOReturnSuccess);
        unlockOk &= unlocked;
        if (succeeded && unlocked) {
            int untrusted = 0;
            unsigned clean = 0;
            (void)rn_vk_image_surface_seed(t->img, NULL, &untrusted, &clean);
            t->surfSeed = entry->seed;
            t->surfSeedValid = YES;
            t->seedUntrusted = untrusted != 0;
            t->seedClean = clean;
            if (sgen) {
                rn_vk_image_set_shared_vram_gen(t->img, sgen);
                rn_vk_image_set_host_imported(t->img, 0);
            } else {
                rn_vk_image_set_shared_vram_gen(t->img, 0);
                rn_vk_image_set_host_imported(t->img, 1);
                if (entry->digestValid)
                    rn_vk_image_set_host_digest(t->img, entry->digest.lo, entry->digest.hi, 1);
                else
                    rn_vk_image_set_host_digest(t->img, 0, 0, 0);
            }
            rn_vk_image_set_surface_seed(t->img, entry->seed, 1, untrusted, clean);
        }
    }
    rn_profile_end("import", "gpu_host_copy", dma->started, dma->bytes, succeeded && unlockOk ? 0 : -1);
    rn_free_dma_import(dma);
    return unlockOk;
}

static BOOL rn_fallback_dma_import(RNDmaImport *dma) {
    // A published shared-VRAM generation can have stale CPU pixels. Abort
    // the import and release any read locks held by the other entries.
    for (unsigned i = 0; i < dma->count; i++) {
        if (dma->entries[i].sharedGen) {
            rn_finish_dma_import(dma, NO);
            return NO;
        }
    }
    BOOL ok = YES;
    for (unsigned i = 0; i < dma->count; i++)
        ok &= IOSurfaceUnlock(dma->entries[i].texture->surf, kIOSurfaceLockReadOnly, NULL) == kIOReturnSuccess;
    rn_profile_end("import", "gpu_host_copy", dma->started, dma->bytes, -1);
    for (unsigned i = 0; ok && i < dma->count; i++) {
        if (![dma->entries[i].texture syncFromSurface]) { ok = NO; break; }
        [dma->entries[i].texture syncFromBuffer];
    }
    rn_free_dma_import(dma);
    return ok;
}

static BOOL rn_dispatch_can_batch_direct(RNDispatch *d, const RNEnvFlags *env) {
    return d && !d->indirect && d->pso && d->pso->c &&
        env && !env->disableRenderBatch && !env->dumpPasses;
}

static BOOL rn_resolve_dispatch_pipeline(rn_vk *vk, RNDispatch *d, rn_vk_compute **outCompute,
    unsigned *outNbind, const unsigned **outKind, const unsigned **outMetalIndex,
    const unsigned **outCounts, NSString **outErr) {
    RedNaviMTLComputePipelineState *p = d->pso;
    rn_vk_compute *compute = p->c;
    unsigned nbind = p->nbind;
    const unsigned *kind = p->kind;
    const unsigned *metalIndex = p->metalIndex;
    const unsigned *counts = p->count;
    if (p->tgMask) {
        rn_air_tg tgs[RN_MTL_MAX_THREADGROUP];
        unsigned ntgs = 0;
        for (unsigned i = 0; i < RN_MTL_MAX_THREADGROUP; i++) {
            if ((p->tgMask & (1u << i)) && d->tgBytes[i]) tgs[ntgs++] = (rn_air_tg){i, d->tgBytes[i]};
        }
        if (ntgs) {
            const RNComputeTGVariant *v = rn_compute_variant_for(p, vk, tgs, ntgs, outErr);
            if (!v) return NO;
            compute = v->c;
            nbind = v->nbind;
            kind = v->kind;
            metalIndex = v->metalIndex;
            counts = v->count;
        }
    }
    *outCompute = compute;
    *outNbind = nbind;
    *outKind = kind;
    *outMetalIndex = metalIndex;
    *outCounts = counts;
    return YES;
}

// Import the next segment after its event or fence dependencies have fired.
static void rn_mesh_scan_textures(id meshStateObj, void (^note)(RedNaviMTLTexture *, BOOL, BOOL));
static void rn_mesh_scan_nocopy(id meshStateObj, NSMutableSet *out);
static void rn_tile_scan_textures(id rec, void (^note)(RedNaviMTLTexture *, BOOL, BOOL));
static void rn_tile_scan_nocopy(id rec, NSMutableSet *out);

// Whether a texture is another texture of an IOSurface that a record before it wrote in this segment.
static BOOL rn_surface_alias_of(RedNaviMTLTexture *t, RNSurfaceWriters *written) {
    while (t && t->parent) t = t->parent;
    if (!t || !t->surf) return NO;
    return rn_surface_writer_access(written, t, NO);
}

// Whether a record uses such a texture. Every texture it has bound counts, read or written: a record that only overwrites the surface gets a boundary
// it would not need, which costs a copy and not a wrong picture.
static BOOL rn_record_uses_surface_alias(id rec, RNSurfaceWriters *written) {
    if ([rec isKindOfClass:[RNRenderPass class]]) {
        RNRenderPass *rp = rec;
        for (unsigned i = 0; i < rp->nt; i++)
            if (rn_surface_alias_of(rp->tex[i], written) || rn_surface_alias_of(rp->resolve[i], written)) return YES;
        if (rn_surface_alias_of(rp->depthTexture, written)) return YES;
        __block BOOL meshAlias = NO;
        for (uint32_t di = 0; di < rp->drawCount; di++) {
            const RNDraw *draw = &rp->draws[di];
            for (unsigned stage = 0; stage < 2; stage++) {
                if (draw->hasMasks) {
                    for (rn_tex_mask m = draw->texMask[stage]; m; )
                        if (rn_surface_alias_of(draw->texs[stage][rn_tm_pop(&m)], written)) return YES;
                } else {
                    for (unsigned i = 0; i < RN_MTL_MAX_TEXTURES; i++)
                        if (rn_surface_alias_of(draw->texs[stage][i], written)) return YES;
                }
            }
            if (draw->meshState) {
                rn_mesh_scan_textures(draw->meshState, ^(RedNaviMTLTexture *t, BOOL read, BOOL wrote) {
                    (void)read; (void)wrote;
                    if (rn_surface_alias_of(t, written)) meshAlias = YES;
                });
                if (meshAlias) return YES;
            }
        }
        return NO;
    }
    if ([rec isKindOfClass:[RNBlit class]]) {
        RNBlit *bl = rec;
        return rn_surface_alias_of(bl->st, written) || rn_surface_alias_of(bl->dt, written);
    }
    if ([rec isKindOfClass:[RNDispatch class]]) {
        RNDispatch *dp = rec;
        if (dp->hasMasks) {
            for (rn_tex_mask m = dp->texMask; m; )
                if (rn_surface_alias_of(dp->texs[rn_tm_pop(&m)], written)) return YES;
        } else {
            for (unsigned i = 0; i < RN_MTL_MAX_TEXTURES; i++)
                if (rn_surface_alias_of(dp->texs[i], written)) return YES;
        }
        return NO;
    }
    __block BOOL alias = NO;
    rn_tile_scan_textures(rec, ^(RedNaviMTLTexture *t, BOOL read, BOOL wrote) {
        (void)read; (void)wrote;
        if (rn_surface_alias_of(t, written)) alias = YES;
    });
    return alias;
}

// Do not import inaccessible video pixels or reuse a previous frame. Substitute
// only in the compositor's local image; never publish it back to the producer.
static BOOL rn_blank_unreadable_video(RedNaviMTLTexture *t, rn_vk *vk, BOOL displayRead, IOReturn status) {
    if (!displayRead || !t->surfPlanar || !t->surf || t->parent || !t->img ||
        (status != kIOReturnNotReadable && status != kIOReturnNotPermitted &&
         status != kIOReturnNotPrivileged && status != KERN_PROTECTION_FAILURE) ||
        IOSurfaceGetPixelFormat(t->surf) != '420v' || IOSurfaceGetPlaneCount(t->surf) != 2) return NO;
    if (!((t->surfPlane == 0 && t->pf == MTLPixelFormatR8Unorm && t->texel == 1) ||
          (t->surfPlane == 1 && t->pf == MTLPixelFormatRG8Unorm && t->texel == 2))) return NO;
    if (!rn_vk_image_ensure_staging_ex(vk, t->img, 0)) return NO;
    void *dst = rn_vk_image_staging_unzeroed(t->img);
    if (!dst) return NO;
    memset(dst, t->surfPlane ? 128 : 16, (size_t)t->w * t->h * t->texel);
    rn_vk_image_clear_stage_needs_zero(t->img);
    rn_vk_image_host_wrote(t->img);
    rn_vk_image_set_host_imported(t->img, 0);
    rn_vk_image_set_shared_vram_gen(t->img, 0);
    rn_vk_image_set_mirror_valid(t->img, 0);
    rn_vk_image_set_surface_seed(t->img, 0, 0, t->seedUntrusted, 0);
    t->surfSeedValid = NO;
    return YES;
}

static BOOL rn_video_read_only_in_segment(RedNaviMTLTexture *t, NSOrderedSet *written, BOOL cpuRead) {
    if (cpuRead || !rn_is_display_role_process()) return NO;
    for (RedNaviMTLTexture *w in written)
        if (w->surf && w->surfId == t->surfId) return NO;
    return YES;
}

static void rn_report_surface_import(RedNaviMTLTexture *t, const char *step, int code) {
    static atomic_uint reports;
    unsigned n = atomic_fetch_add_explicit(&reports, 1, memory_order_relaxed) + 1;
    if (n <= 4 || !(n & (n - 1)))
        os_log_error(OS_LOG_DEFAULT, "RedNavi IOSurface %{public}s code=%x sid=%u plane=%lu fmt=%x size=%lux%lu (occurrence %u)",
                     step, code, (unsigned)t->surfId, (unsigned long)t->surfPlane, IOSurfaceGetPixelFormat(t->surf),
                     (unsigned long)t->w, (unsigned long)t->h, n);
}

// Publish its CPU-visible writes before signaling any later dependency.
// `splitter` (the command buffer when it runs its records in segments, nil for a frame) gets a boundary put in before the first record that uses a
// surface an earlier record of the segment wrote through another texture (RNSurfaceSync): the segment that is imported here ends there.
static BOOL rn_import_segment_dma_frame(NSArray *records, NSUInteger first, NSMutableOrderedSet<RedNaviMTLTexture *> *surfWritten,
                                        RNDmaImport *deferred, NSMutableSet<RedNaviMTLTexture *> *outDisallowSharedExport,
                                        NSMutableSet<RedNaviMTLTexture *> *outSurfaceReads, RedNaviMTLCommandBuffer *splitter,
                                        RNFrameResources *activeFrame) {
    static BOOL hostImportEnabled;
    static dispatch_once_t hostImportOnce;
    dispatch_once(&hostImportOnce, ^{
        const char *value = getenv("RN_MTL_IOSURFACE_HOST_IMPORT");
#ifdef RN_MTL_OFFSCREEN_TEST
        hostImportEnabled = value && strcmp(value, "1") == 0;
#else
        // Host import eligibility is a kernel capability, uniform across clients: the kext advertises it
        // through the rednavi-host-import property and refuses any mapping whose resource shape or access
        // does not fit, so a client that cannot use the import falls back to the copy, as before. The win is
        // largest where big host-written surfaces are read every frame (the render services of CoreSimulator
        // pass every frame of the device through IOSurfaces of the size of its screen: comparing and copying
        // one on the CPU took 36 ms a frame on 2026-11-28, the card reading the pages of the surface 5 ms).
        hostImportEnabled = value ? (strcmp(value, "0") != 0) : rn_kernel_host_import_capable();
#endif
    });
    const BOOL sharedSurface = rn_shared_surface_available();
    const BOOL gpuShare = rn_env_flags()->gpuSharedSurface && sharedSurface != 0;
    __block NSMutableOrderedSet<RedNaviMTLTexture *> *surfAll = nil;
    __block NSMutableOrderedSet<RedNaviMTLTexture *> *surfRead = nil;
    NSMutableSet<RedNaviMTLTexture *> *cpuReads = nil;
    NSMutableSet<RedNaviMTLTexture *> *nonRenderWrites = nil;
    __block NSMutableSet<RedNaviMTLTexture *> *disallowSharedDirect = nil;
    void (^disallowDirect)(RedNaviMTLTexture *) = ^(RedNaviMTLTexture *t) {
        while (t && t->parent) t = t->parent;
        if (!t || !t->surf) return;
        if (!disallowSharedDirect) disallowSharedDirect = [NSMutableSet new];
        [disallowSharedDirect addObject:t];
    };
    void (^checkSampledViewDirect)(RedNaviMTLTexture *) = ^(RedNaviMTLTexture *t) {
        if (!t || !t->parent) return;
        RedNaviMTLTexture *root = t;
        while (root->parent) root = root->parent;
        if (!root->surf) return;
        const BOOL sameFmt = (t->pf == root->pf);
        const BOOL srgbPair =
            (t->pf == MTLPixelFormatBGRA8Unorm && root->pf == MTLPixelFormatBGRA8Unorm_sRGB) ||
            (t->pf == MTLPixelFormatBGRA8Unorm_sRGB && root->pf == MTLPixelFormatBGRA8Unorm) ||
            (t->pf == MTLPixelFormatRGBA8Unorm && root->pf == MTLPixelFormatRGBA8Unorm_sRGB) ||
            (t->pf == MTLPixelFormatRGBA8Unorm_sRGB && root->pf == MTLPixelFormatRGBA8Unorm);
        if ((!sameFmt && !srgbPair) || t->levels != 1 || t->alen != 1 || t->ttype != MTLTextureType2D || !rn_swizzle_is_default(t->swz))
            disallowDirect(root);
    };
    const BOOL trackCpuReads = hostImportEnabled || gpuShare || rn_env_flags()->skipScanoutSourceReadback;
    const BOOL trackNonRenderWrites = gpuShare || rn_env_flags()->skipScanoutSourceReadback || rn_env_flags()->gpuWriteback;
    RNSurfaceWriters writers = {0};
    RNSurfaceWriters *segmentWriters = splitter ? &writers : NULL;
    [surfWritten removeAllObjects];
    [outDisallowSharedExport removeAllObjects];
    void (^note)(RedNaviMTLTexture *, BOOL, BOOL) = ^(RedNaviMTLTexture *t, BOOL read, BOOL written) {
        while (t && t->parent) t = t->parent;
        if (!t || (!t->surf && !t->srcBuf && !t->srcRaw)) return;
        if (!surfAll) surfAll = [NSMutableOrderedSet orderedSet];
        [surfAll addObject:t];
        if (read) {
            if (!surfRead) surfRead = [NSMutableOrderedSet orderedSet];
            [surfRead addObject:t];
        }
        if (written) {
            [surfWritten addObject:t];
            if (segmentWriters && t->surf) rn_surface_writer_access(segmentWriters, t, YES);
        }
    };
    const RNEnvFlags *env = rn_env_flags();
    const BOOL canDefer = deferred && first < records.count &&
        ([records[first] isKindOfClass:[RNRenderPass class]] ||
         ([records[first] isKindOfClass:[RNBlit class]] && rn_blit_can_run_on_gpu(records[first])) ||
         ([records[first] isKindOfClass:[RNDispatch class]] && rn_dispatch_can_batch_direct(records[first], env)));
    for (NSUInteger idx = first; idx < records.count; idx++) {
        id rec = records[idx];
        if (rn_sync_record(rec)) break;
        if (writers.count && rn_record_uses_surface_alias(rec, &writers)) {
            [splitter insertSurfaceSyncAtIndex:idx];
            if (rn_profile_start()) rn_profile_emit("segment_split", "iosurface_alias", 0, 0, 0, -1);
            break;
        }
        if ([rec isKindOfClass:[RNRenderPass class]]) {
            RNRenderPass *rp = rec;
            const BOOL partialArea = (rp->areaW != 0 || rp->areaH != 0);
            for (unsigned i = 0; i < rp->nt; i++) {
                const BOOL loaded = partialArea || (!rp->clear[i] && !rp->dontCare[i]);
                note(rp->tex[i], loaded, rp->store[i]);
                note(rp->resolve[i], NO, YES);
                disallowDirect(rp->tex[i]);
                disallowDirect(rp->resolve[i]);
            }
            note(rp->depthTexture, rp->depthLoad || partialArea, !rp->depth.discard);
            disallowDirect(rp->depthTexture);
            for (uint32_t di = 0; di < rp->drawCount; di++) {
                const RNDraw *draw = &rp->draws[di];
                RedNaviMTLRenderPipelineState *pipeline = draw->pso;
                if (!pipeline) continue;
                const BOOL isUnified = pipeline->isTess || pipeline->isMesh;
                for (unsigned stage = 0; stage < 2; stage++) {
                    if (!isUnified && draw->hasMasks && !draw->texMask[stage]) continue;
                    for (unsigned i = 0; i < pipeline->n[stage]; i++) {
                        const unsigned rawIndex = pipeline->mi[stage][i];
                        const unsigned stTag = (rawIndex >> 16) & 0xffffu;
                        const unsigned index = rawIndex & 0xffffu;
                        const unsigned kind = pipeline->kind[stage][i] & 0xff, cnt = pipeline->count[stage][i];
                        if (kind != RN_VK_SAMPLED_IMAGE && kind != RN_VK_STORAGE_IMAGE) continue;
                        const unsigned targetStage = (isUnified && stTag <= 1u) ? stTag : stage;
                        if (isUnified && stTag >= 2u) continue;
                        for (unsigned e = 0; e < (cnt ? cnt : 1); e++) {
                            const unsigned slot = index + e;
                            if (slot < RN_MTL_MAX_TEXTURES && (!draw->hasMasks || ((draw->texMask[targetStage] >> slot) & 1ull))) {
                                RedNaviMTLTexture *boundTex = draw->texs[targetStage][slot];
                                note(boundTex, YES, kind == RN_VK_STORAGE_IMAGE);
                                if (kind == RN_VK_STORAGE_IMAGE) disallowDirect(boundTex);
                                else checkSampledViewDirect(boundTex);
                            }
                        }
                    }
                }
                if (draw->meshState) rn_mesh_scan_textures(draw->meshState, note);
            }
        } else if ([rec isKindOfClass:[RNBlit class]]) {
            RNBlit *bl = rec;
            note(bl->st, YES, NO);
            disallowDirect(bl->st);
            disallowDirect(bl->dt);
            const BOOL gpuBlit = rn_blit_can_run_on_gpu(bl) && !rn_blit_is_overlapping(bl);
            const BOOL fullDestOverwrite = gpuBlit && bl->dt && !bl->dt->parent &&
                (bl->kind == 0 || bl->kind == 2) && bl->blitOptions == MTLBlitOptionNone &&
                bl->dt->ttype == MTLTextureType2D && bl->dt->levels == 1 && bl->dt->alen == 1 &&
                bl->destLevel == 0 && bl->destSlice == 0 &&
                bl->dorg.x == 0 && bl->dorg.y == 0 && bl->dorg.z == 0 &&
                bl->sz.width == bl->dt->w && bl->sz.height == bl->dt->h && bl->sz.depth == bl->dt->d &&
                rn_gpu_dependency_frame_blit(bl);
            note(bl->dt, !fullDestOverwrite, YES);
            if (!gpuBlit) {
                if (trackNonRenderWrites && bl->dt) {
                    RedNaviMTLTexture *dest = bl->dt;
                    while (dest->parent) dest = dest->parent;
                    if (dest->surf) {
                        if (!nonRenderWrites) nonRenderWrites = [NSMutableSet new];
                        [nonRenderWrites addObject:dest];
                    }
                }
                // CPU fallback blits read the host staging mirror; DMA upload would force a readback.
                if (trackCpuReads && bl->st) {
                    RedNaviMTLTexture *source = bl->st;
                    while (source->parent) source = source->parent;
                    if (source->surf) {
                        if (!cpuReads) cpuReads = [NSMutableSet new];
                        [cpuReads addObject:source];
                    }
                }
            }
        } else if ([rec isKindOfClass:[RNDispatch class]]) {
            RNDispatch *dp = rec;
            RedNaviMTLComputePipelineState *pipeline = dp->pso;
            if (!pipeline) continue;
            const BOOL batched = rn_dispatch_can_batch_direct(dp, env);
            rn_vk *vkShared = batched ? rn_vk_shared() : NULL;
            for (unsigned i = 0; i < pipeline->nbind; i++) {
                const unsigned index = pipeline->metalIndex[i], kind = pipeline->kind[i] & 0xff, cnt = pipeline->count[i];
                const BOOL storage = kind == RN_VK_STORAGE_IMAGE || kind == RN_VK_STORAGE_MIP_CHAIN;
                const unsigned span = kind == RN_VK_STORAGE_MIP_CHAIN ? 1 : (cnt ? cnt : 1);   // a mip chain's levels are views of the texture at its one Metal index
                for (unsigned e = 0; e < span; e++) {
                    if (index + e >= RN_MTL_MAX_TEXTURES || (kind != RN_VK_SAMPLED_IMAGE && !storage)) continue;
                    RedNaviMTLTexture *dpTex = dp->texs[index + e];
                    note(dpTex, YES, storage);
                    if (storage) disallowDirect(dpTex);
                    else checkSampledViewDirect(dpTex);
                    if (storage && dp->texs[index + e]) {
                        if (batched) {
                            rn_vk_image_prepare_store_proxy(vkShared, dp->texs[index + e]->img);
                        } else if (trackNonRenderWrites) {
                            RedNaviMTLTexture *dest = dp->texs[index + e];
                            while (dest->parent) dest = dest->parent;
                            if (dest->surf) {
                                if (!nonRenderWrites) nonRenderWrites = [NSMutableSet new];
                                [nonRenderWrites addObject:dest];
                            }
                        }
                    }
                }
            }
        } else {
            rn_tile_scan_textures(rec, ^(RedNaviMTLTexture *t, BOOL read, BOOL written) {
                note(t, read, written);
                disallowDirect(t);
            });
        }
    }
    if (splitter && splitter->usedResources.count) {
        for (id res in splitter->usedResources) {
            if (![res isKindOfClass:[RedNaviMTLTexture class]]) continue;
            RedNaviMTLTexture *t = (RedNaviMTLTexture *)res;
            const BOOL isWrite = splitter->usedWriteTextures && [splitter->usedWriteTextures containsObject:t];
            note(t, YES, isWrite);
            if (isWrite) disallowDirect(t);
        }
    }
    [outSurfaceReads removeAllObjects];
    if (!surfAll) return YES;
    if (outSurfaceReads) {
        for (RedNaviMTLTexture *texture in surfRead)
            if (texture->surf) [outSurfaceReads addObject:texture];
    }
    if (outDisallowSharedExport) {
        if (nonRenderWrites) [outDisallowSharedExport unionSet:nonRenderWrites];
        if (cpuReads) [outDisallowSharedExport unionSet:cpuReads];
    }
    rn_vk *vk = rn_vk_shared();
    const NSUInteger maxDma = (hostImportEnabled || gpuShare) ? surfRead.count : 0;
    RNDmaImport localDma;
    RNDmaImport *dma = canDefer ? deferred : &localDma;
    rn_reset_dma_import(dma);
    BOOL ok = YES;
    BOOL dmaHasWritten = NO;
    unsigned largeAuditsThisSeg = 0;
    const BOOL lockCache = rn_env_flags()->surfaceLockCache;
    const BOOL gpuWriteback = rn_env_flags()->gpuWriteback;
    const BOOL gpuExport = sharedSurface && rn_can_export_shared_surface();
    const BOOL rwImport = rn_env_flags()->iosurfaceRwImport;
    RNSurfaceImportAliases importAliases = {0};
    for (RedNaviMTLTexture *texture in surfAll) {
        texture->sharedReserveState = 0;
        texture->sharedReserveBuf = NULL;
        texture->sharedReserveFlags = 0;
        if ([surfRead containsObject:texture]) {
            if (!texture->surf) {
                if (![texture syncFromSurface]) { ok = NO; break; }
                [texture syncFromBuffer];
                continue;
            }
            const BOOL writtenInSeg = [surfWritten containsObject:texture];
            const BOOL cpuRead = [cpuReads containsObject:texture];
            const size_t surfaceBytes = (size_t)texture->w * texture->h * texture->texel;
            const BOOL alwaysHashDma = surfaceBytes <= RN_DMA_HASH_ALWAYS_BYTES;
            const BOOL needPixelCheck = rn_surface_requires_pixel_check((uint32_t)texture->w, (uint32_t)texture->h);
            const BOOL tryShared = gpuShare && !cpuRead && rn_texture_supports_shared_surface_query(texture);
            const BOOL allowSharedDirect = tryShared && rn_env_flags()->sharedDirectSample &&
                !writtenInSeg && ![disallowSharedDirect containsObject:texture];
            if (!allowSharedDirect) {
                uint64_t directGen = 0;
                rn_vk_buffer *directBuf = rn_vk_image_shared_direct_buf(texture->img, &directGen);
                if (activeFrame && directBuf)
                    rn_wait_other_frames_using_texture(activeFrame, texture);
                rn_vk_image_clear_shared_direct(texture->img);
                if (directBuf && directGen && !needPixelCheck) {
                    uint32_t lastSeed = 0;
                    int untrusted = 0;
                    unsigned clean = 0;
                    const int seedValid = rn_vk_image_surface_seed(texture->img, &lastSeed, &untrusted, &clean);
                    const uint32_t curSeed = IOSurfaceGetSeed(texture->surf);
                    if (seedValid && curSeed == lastSeed) {
                        uint64_t importStart = rn_profile_start();
                        const BOOL needCopy = !rn_vk_image_is_initialized(texture->img) ||
                            rn_vk_image_has_host_upload(texture->img) ||
                            rn_vk_image_shared_vram_gen(texture->img) != directGen;
                        if (!needCopy) {
                            texture->surfSeed = curSeed;
                            texture->surfSeedValid = YES;
                            rn_profile_end("import", "shared_vram_unchanged", importStart, 0, 0);
                            [texture syncFromBuffer];
                            continue;
                        }
                        if (cpuRead || writtenInSeg) {
                            const rn_vk_host_copy copy = {texture->img, directBuf, (size_t)texture->w * texture->texel, 0};
                            if (rn_vk_surfaces_copy_from_host(vk, &copy, 1) != 1) {
                                rn_profile_end("import", "shared_vram_demote_failed", importStart, 0, -1);
                                ok = NO;
                                break;
                            }
                            rn_vk_image_set_shared_vram_gen(texture->img, directGen);
                            rn_vk_image_clear_gpu_seed(texture->img);
                            rn_vk_image_set_host_imported(texture->img, 0);
                            rn_vk_image_set_mirror_valid(texture->img, 0);
                            texture->surfSeed = curSeed;
                            texture->surfSeedValid = YES;
                            rn_vk_image_set_surface_seed(texture->img, curSeed, 1, untrusted, clean);
                            rn_profile_end("import", "shared_vram_demote", importStart, surfaceBytes, 0);
                            [texture syncFromBuffer];
                            continue;
                        }
                        if (!rn_append_dma_import(dma, maxDma,
                            (RNDmaEntry){.texture = texture, .sharedGen = directGen, .seed = curSeed},
                            (rn_vk_host_copy){texture->img, directBuf, (size_t)texture->w * texture->texel, 0}, surfaceBytes)) {
                            ok = NO;
                            break;
                        }
                        rn_vk_image_clear_gpu_seed(texture->img);
                        rn_profile_end("import", "shared_vram_demote_dma", importStart, surfaceBytes, 0);
                        [texture syncFromBuffer];
                        continue;
                    }
                }
            }
            const BOOL useDMA = hostImportEnabled && !needPixelCheck && !cpuRead &&
                (!writtenInSeg || rwImport) && !rn_vk_image_host_import_refused(texture->img) &&
                (!writtenInSeg || !rn_import_has_alias(&importAliases, surfAll, texture));
            // Lock-free seed check: avoid an IOSurfaceLock/Unlock and kernel QUERY round-trip when
            // the GPU, previously-imported shared VRAM generation, content-verified host DMA, or
            // host mirror already matches the live IOSurface seed.
            BOOL forceAudit = NO;
            if (lockCache && !needPixelCheck) {
                const uint32_t quickSeed = IOSurfaceGetSeed(texture->surf);
                uint32_t lastSeed = 0;
                int untrusted = 0;
                unsigned clean = 0;
                const int seedValid = rn_vk_image_surface_seed(texture->img, &lastSeed, &untrusted, &clean);
                if (rn_vk_image_gpu_seed_matches(texture->img, quickSeed)) {
                    rn_vk_image_clear_shared_direct(texture->img);
                    uint64_t importStart = rn_profile_start();
                    texture->surfSeed = quickSeed;
                    texture->surfSeedValid = YES;
                    rn_vk_image_set_surface_seed(texture->img, quickSeed, 1, untrusted, clean);
                    rn_profile_end("import", "gpu_authoritative", importStart, 0, 0);
                    [texture syncFromBuffer];
                    continue;
                }
                if (tryShared && !rn_env_flags()->disableAssetReuse &&
                    ((rn_vk_image_is_initialized(texture->img) && !rn_vk_image_has_host_upload(texture->img) &&
                      rn_vk_image_shared_vram_gen(texture->img) != 0) ||
                     (allowSharedDirect && rn_vk_image_is_shared_direct(texture->img))) &&
                    seedValid && quickSeed == lastSeed) {
                    uint64_t importStart = rn_profile_start();
                    texture->surfSeed = quickSeed;
                    texture->surfSeedValid = YES;
                    rn_profile_end("import", "shared_vram_unchanged", importStart, 0, 0);
                    [texture syncFromBuffer];
                    continue;
                }
                // Planar video IOSurfaces (NV12/P010 from VideoToolbox/CoreVideo) always bump
                // IOSurfaceGetSeed() on write unlock. Skip redundant 100 Hz VBlank DMAs and CPU
                // hashes on repeated 24/30/60 FPS video frames while seed != 0 stays unchanged.
                if (useDMA && texture->surfPlanar && !rn_env_flags()->disableAssetReuse &&
                    rn_surface_seed_fast_path_enabled() && !untrusted && quickSeed != 0 &&
                    seedValid && quickSeed == lastSeed &&
                    rn_vk_image_host_imported(texture->img) && rn_vk_image_is_initialized(texture->img)) {
                    uint64_t importStart = rn_profile_start();
                    texture->surfSeed = quickSeed;
                    texture->surfSeedValid = YES;
                    rn_profile_end("import", "host_planar_seed_unchanged", importStart, 0, 0);
                    [texture syncFromBuffer];
                    continue;
                }
                const BOOL fastSeed = !untrusted && clean >= RN_SEED_WARMUP && rn_surface_seed_fast_path_enabled() &&
                    rn_surface_seed_wrapper_unchanged(texture->surfSeedValid, texture->surfSeed, seedValid, lastSeed, quickSeed);
                if (useDMA && !rn_env_flags()->disableAssetReuse && !alwaysHashDma &&
                    rn_vk_image_host_imported(texture->img) && rn_vk_image_is_initialized(texture->img) &&
                    rn_vk_image_host_digest(texture->img, NULL, NULL) && fastSeed) {
                    const BOOL dueAudit = (atomic_fetch_add(&g_seed_sample, 1) % RN_SEED_SAMPLE) == 0;
                    if (!dueAudit || largeAuditsThisSeg > 0) {
                        uint64_t importStart = rn_profile_start();
                        texture->surfSeed = quickSeed;
                        texture->surfSeedValid = YES;
                        rn_profile_end("import", "host_seed_unchanged", importStart, 0, 0);
                        [texture syncFromBuffer];
                        continue;
                    }
                    largeAuditsThisSeg++;
                    forceAudit = YES;
                } else if (!useDMA && !rn_env_flags()->disableAssetReuse && !alwaysHashDma && rn_vk_image_mirror_valid(texture->img) && fastSeed) {
                    const BOOL dueAudit = (atomic_fetch_add(&g_seed_sample, 1) % RN_SEED_SAMPLE) == 0;
                    if (!dueAudit || (!alwaysHashDma && largeAuditsThisSeg > 0)) {
                        uint64_t importStart = rn_profile_start();
                        texture->surfSeed = quickSeed;
                        texture->surfSeedValid = YES;
                        rn_profile_end("import", "seed_unchanged", importStart, 0, 0);
                        [texture syncFromBuffer];
                        continue;
                    }
                    if (!alwaysHashDma) largeAuditsThisSeg++;
                    forceAudit = YES;
                }
            }
            // If another in-flight GPU frame is still reading this IOSurface, wait for
            // it to retire before mutating texture->img or starting an upload/rebind.
            if (activeFrame) rn_wait_other_frames_using_texture(activeFrame, texture);
            // Acquire one read lock per surface across shared-VRAM, host-DMA, and staging import.
            uint64_t importStart = rn_profile_start();
            uint32_t seed = 0;
            const IOReturn lockStatus = IOSurfaceLock(texture->surf, kIOSurfaceLockReadOnly, &seed);
            if (lockStatus != kIOReturnSuccess) {
                const BOOL blank = texture->surfPlanar && rn_blank_unreadable_video(texture, vk,
                    rn_video_read_only_in_segment(texture, surfWritten, cpuRead), lockStatus);
                rn_report_surface_import(texture, blank ? "video-plane-blanked" : "read-lock", lockStatus);
                if (blank) continue;
                rn_profile_end("import", "lock_failed", importStart, 0, -1);
                ok = NO;
                break;
            }
            // 1. Cross-process GPU-to-GPU shared VRAM import (zero CPU copy, zero GART).
            if (tryShared && rn_vk_image_shared_query_try_probe(texture->img, seed,
                    rn_env_flags()->gpuSharedSurfaceEager || rn_vk_shared_surface_is_known(vk, texture->surfId))) {
                uint32_t boBytes = 0;
                uint64_t gen = 0;
                uint64_t tok = 0;
                const BOOL hit = rn_call_shared_surface(sharedSurface, RN_SHARED_SURF_QUERY, texture, seed, YES,
                                                        &boBytes, &gen, &tok, NULL);
                rn_vk_image_shared_query_note_result(texture->img, hit ? 1 : 0, seed);
                if (hit) {
                    const BOOL unlocked = IOSurfaceUnlock(texture->surf, kIOSurfaceLockReadOnly, NULL) == kIOReturnSuccess;
                    if (!unlocked || !boBytes || !gen || !tok) { ok = NO; break; }
                    int untrusted = 0;
                    unsigned clean = 0;
                    (void)rn_vk_image_surface_seed(texture->img, NULL, &untrusted, &clean);
                    if (!allowSharedDirect &&
                        rn_vk_image_is_initialized(texture->img) && !rn_vk_image_has_host_upload(texture->img) &&
                        rn_vk_image_shared_vram_gen(texture->img) == gen) {
                        texture->surfSeed = seed;
                        texture->surfSeedValid = YES;
                        rn_vk_image_set_surface_seed(texture->img, seed, 1, untrusted, clean);
                        continue;
                    }
                    rn_vk_buffer *vramBuf = rn_vk_image_shared_vram(vk, texture->img, tok, boBytes);
                    if (!vramBuf) {
                        // QUERY found the authoritative copy. The CPU mirror
                        // may predate it, so an import error must fail the work.
                        rn_profile_end("import", "shared_vram_import_failed", importStart, 0, -1);
                        ok = NO;
                        break;
                    }
                    if (allowSharedDirect &&
                        rn_vk_image_try_bind_shared_direct(vk, texture->img, vramBuf, gen)) {
                        texture->surfSeed = seed;
                        texture->surfSeedValid = YES;
                        rn_vk_image_set_surface_seed(texture->img, seed, 1, untrusted, clean);
                        rn_vk_image_clear_gpu_seed(texture->img);
                        rn_vk_image_set_host_imported(texture->img, 0);
                        rn_vk_image_set_mirror_valid(texture->img, 0);
                        rn_profile_end("import", "shared_vram_direct", importStart, 0, 0);
                        [texture syncFromBuffer];
                        continue;
                    }
                    rn_vk_image_clear_shared_direct(texture->img);
                    if (rn_vk_image_is_initialized(texture->img) && !rn_vk_image_has_host_upload(texture->img) &&
                        rn_vk_image_shared_vram_gen(texture->img) == gen) {
                        texture->surfSeed = seed;
                        texture->surfSeedValid = YES;
                        rn_vk_image_set_surface_seed(texture->img, seed, 1, untrusted, clean);
                        continue;
                    }
                    if (!rn_append_dma_import(dma, maxDma,
                        (RNDmaEntry){.texture = texture, .sharedGen = gen, .seed = seed},
                        (rn_vk_host_copy){texture->img, vramBuf, (size_t)texture->w * texture->texel, 0}, surfaceBytes)) {
                        ok = NO;
                        break;
                    }
                    rn_vk_image_clear_gpu_seed(texture->img);
                    continue;
                }
            }
            rn_vk_image_clear_shared_direct(texture->img);
            // 2. Host-memory DMA import with content-digest verification on same-seed reads.
            // Actively advancing seeds skip hashing completely; static surfaces verify pixel
            // digests during warmup and periodic audits before taking the lock-free skip.
            if (useDMA) {
                if (rn_vk_image_gpu_seed_matches(texture->img, seed)) {
                    if (![texture syncFromLockedSurfaceWithSeed:seed start:importStart forceAudit:NO]) { ok = NO; break; }
                    [texture syncFromBuffer];
                    continue;
                }
                uint32_t lastSeed = 0;
                int untrusted = 0;
                unsigned clean = 0;
                const int seedValid = rn_vk_image_surface_seed(texture->img, &lastSeed, &untrusted, &clean);
                uint64_t savedLo = 0, savedHi = 0;
                const int digestValid = rn_vk_image_host_digest(texture->img, &savedLo, &savedHi);
                const BOOL reuse = !rn_env_flags()->disableAssetReuse;
                const BOOL seedStayed = seedValid && seed == lastSeed;
                const BOOL wrapperStayed = rn_surface_seed_wrapper_unchanged(
                    texture->surfSeedValid, texture->surfSeed, seedValid, lastSeed, seed);
                const BOOL hostReady = reuse && rn_vk_image_host_imported(texture->img) &&
                    rn_vk_image_is_initialized(texture->img) && !untrusted && seedStayed && digestValid;
                if (texture->surfPlanar && reuse && rn_surface_seed_fast_path_enabled() &&
                    !untrusted && seed != 0 && seedStayed &&
                    rn_vk_image_host_imported(texture->img) && rn_vk_image_is_initialized(texture->img)) {
                    const BOOL unlocked = IOSurfaceUnlock(texture->surf, kIOSurfaceLockReadOnly, NULL) == kIOReturnSuccess;
                    if (!unlocked) { ok = NO; break; }
                    texture->surfSeed = seed;
                    texture->surfSeedValid = YES;
                    rn_profile_end("import", "host_planar_seed_unchanged", importStart, 0, 0);
                    [texture syncFromBuffer];
                    continue;
                }
                const BOOL hostFast = hostReady && !alwaysHashDma && !forceAudit &&
                    wrapperStayed && clean >= RN_SEED_WARMUP && rn_surface_seed_fast_path_enabled();
                if (hostFast && (((atomic_fetch_add(&g_seed_sample, 1) % RN_SEED_SAMPLE) != 0) || largeAuditsThisSeg > 0)) {
                    const BOOL unlocked = IOSurfaceUnlock(texture->surf, kIOSurfaceLockReadOnly, NULL) == kIOReturnSuccess;
                    if (!unlocked) { ok = NO; break; }
                    texture->surfSeed = seed;
                    texture->surfSeedValid = YES;
                    rn_profile_end("import", "host_seed_unchanged", importStart, 0, 0);
                    [texture syncFromBuffer];
                    continue;
                }
                if (hostFast) largeAuditsThisSeg++;
                const uint8_t *planeSrc = texture->surfPlanar
                    ? IOSurfaceGetBaseAddressOfPlane(texture->surf, texture->surfPlane)
                    : IOSurfaceGetBaseAddress(texture->surf);
                const size_t rowBytes = (size_t)texture->w * texture->texel;
                const BOOL hashable = planeSrc && texture->surfPitch >= rowBytes && texture->h > 0;
                rn_surface_digest curDigest = {0, 0};
                BOOL hasDigest = NO;
                if (hostReady && hashable) {
                    const uint64_t hashStart = rn_profile_start();
                    curDigest = rn_surface_content_hash(planeSrc, texture->surfPitch, rowBytes, texture->h);
                    hasDigest = YES;
                    const BOOL equal = rn_surface_digest_equal(curDigest, (rn_surface_digest){savedLo, savedHi});
                    rn_profile_end("import", equal ? "host_hash_unchanged" : "host_hash_changed",
                        hashStart, surfaceBytes, equal ? 0 : 1);
                    if (wrapperStayed) rn_seed_audit_count(0, !equal);
                    if (equal) {
                        if (wrapperStayed && clean < UINT32_MAX) clean++;
                        const BOOL unlocked = IOSurfaceUnlock(texture->surf, kIOSurfaceLockReadOnly, NULL) == kIOReturnSuccess;
                        if (!unlocked) { ok = NO; break; }
                        texture->surfSeed = seed;
                        texture->surfSeedValid = YES;
                        texture->seedUntrusted = NO;
                        texture->seedClean = clean;
                        rn_vk_image_set_surface_seed(texture->img, seed, 1, 0, clean);
                        rn_profile_end("import", "host_seed_verified", importStart, 0, 0);
                        [texture syncFromBuffer];
                        continue;
                    }
                    if (wrapperStayed) {
                        untrusted = 1;
                        clean = 0;
                        rn_log("seed audit: the content of host-DMA surface %u (%lux%lu) moved without the seed: refreshing on every read",
                            (unsigned)texture->surfId, (unsigned long)texture->w, (unsigned long)texture->h);
                        rn_vk_image_set_surface_seed(texture->img, seed, 1, 1, 0);
                        hasDigest = NO;
                    } else {
                        clean = 0;
                        rn_vk_image_set_surface_seed(texture->img, seed, 1, untrusted, 0);
                    }
                }
                rn_vk_buffer *buf = NULL;
                size_t pitch = 0, offset = 0, bytes = 0;
                if ([texture prepareHostImport:vk writable:NO buffer:&buf pitch:&pitch offset:&offset bytes:&bytes]) {
                    const BOOL skipPlanarHash = texture->surfPlanar && rn_surface_seed_fast_path_enabled() && seed != 0;
                    if (!skipPlanarHash && !hasDigest && !untrusted && reuse && hashable && (!seedValid || seedStayed)) {
                        curDigest = rn_surface_content_hash(planeSrc, texture->surfPitch, rowBytes, texture->h);
                        hasDigest = YES;
                    }
                    if (!rn_append_dma_import(dma, maxDma,
                        (RNDmaEntry){.texture = texture, .seed = seed, .digest = curDigest, .digestValid = hasDigest},
                        (rn_vk_host_copy){texture->img, buf, pitch, offset}, surfaceBytes)) {
                        // This read lock has not been transferred to the batch.
                        IOSurfaceUnlock(texture->surf, kIOSurfaceLockReadOnly, NULL);
                        ok = NO;
                        break;
                    }
                    rn_vk_image_clear_gpu_seed(texture->img);
                    // Only block DMA deferral when encodeHostExports could take an IOSurface
                    // write lock on this same surface while deferredDma still holds the read lock.
                    if (writtenInSeg && gpuWriteback && rn_surface_uses_gpu_writeback(texture, rn_env_flags()) &&
                        ![nonRenderWrites containsObject:texture] && ![cpuReads containsObject:texture])
                        dmaHasWritten = YES;
                    continue;
                }
            }
            if (texture->surfPlanar && !IOSurfaceGetBaseAddressOfPlane(texture->surf, texture->surfPlane) &&
                rn_video_read_only_in_segment(texture, surfWritten, cpuRead)) {
                const IOReturn unlock = IOSurfaceUnlock(texture->surf, kIOSurfaceLockReadOnly, NULL);
                const BOOL blank = unlock == kIOReturnSuccess && rn_blank_unreadable_video(texture, vk, YES, kIOReturnNotReadable);
                rn_report_surface_import(texture, blank ? "unmapped-video-plane-blanked" : "unmapped-plane", unlock);
                if (blank) continue;
                ok = NO;
                break;
            }
            if (![texture syncFromLockedSurfaceWithSeed:seed start:importStart forceAudit:forceAudit]) {
                rn_report_surface_import(texture, "locked-copy", -1);
                ok = NO; break;
            }
            [texture syncFromBuffer];
        } else if (texture->surf) {
            rn_vk_image_set_host_imported(texture->img, 0);
            rn_vk_image_set_shared_vram_gen(texture->img, 0);
            BOOL preparedGpuOnly = NO;
            if (gpuExport && ![nonRenderWrites containsObject:texture] && ![cpuReads containsObject:texture] &&
                rn_texture_supports_shared_surface(texture)) {
                const uint32_t curSeed = IOSurfaceGetSeed(texture->surf);
                if (!rn_vk_image_shared_export_try_probe(texture->img, curSeed)) {
                    texture->sharedReserveState = 2;
                } else {
                    uint32_t boBytes = 0;
                    uint64_t tok = 0;
                    uint32_t flags = 0;
                    const BOOL reserved = rn_call_shared_surface(sharedSurface, RN_SHARED_SURF_RESERVE, texture, 0, NO,
                                                                 &boBytes, NULL, &tok, &flags) && boBytes && tok;
                    rn_vk_image_shared_export_note_result(texture->img, reserved ? 1 : 0, curSeed);
                    if (reserved) {
                        rn_vk_buffer *vramBuf = rn_vk_image_shared_vram(vk, texture->img, tok, boBytes);
                        if (vramBuf) {
                            texture->sharedReserveBuf = vramBuf;
                            texture->sharedReserveFlags = flags;
                            texture->sharedReserveState = 1;
                            if (rn_shared_surface_allows_skip_writeback(texture, flags, rn_env_flags()->gpuSharedSurfaceEager))
                                preparedGpuOnly = rn_vk_image_prepare_gpu_target(vk, texture->img) != 0;
                        } else {
                            texture->sharedReserveState = 2;
                        }
                    } else {
                        texture->sharedReserveState = 2;
                    }
                }
            }
            if (!preparedGpuOnly && rn_surface_uses_gpu_writeback(texture, rn_env_flags()) &&
                ![nonRenderWrites containsObject:texture] && ![cpuReads containsObject:texture]) {
                preparedGpuOnly = rn_vk_image_prepare_gpu_target(vk, texture->img) != 0;
            }
            if (!preparedGpuOnly && !rn_vk_image_prepare_target(vk, texture->img)) {
                rn_report_surface_import(texture, "target-backing", -1);
                ok = NO; break;
            }
        }
    }
    if (!ok) {
        for (unsigned i = 0; i < dma->count; i++)
            if (!dma->entries[i].sharedGen)
                IOSurfaceUnlock(dma->entries[i].texture->surf, kIOSurfaceLockReadOnly, NULL);
        rn_free_dma_import(dma);
        return NO;
    }
    if (dma->count) {
        dma->started = rn_profile_start();
        // Do not defer read locks across a batch that will also take a write lock on the same IOSurface.
        if (canDefer && !dmaHasWritten) return YES;
        const int copied = rn_vk_surfaces_copy_from_host(vk, dma->copies, dma->count);
        if (copied == 0) return rn_fallback_dma_import(dma);
        const BOOL unlocked = rn_finish_dma_import(dma, copied == 1);
        return unlocked && copied == 1;
    }
    rn_free_dma_import(dma);
    return YES;
}

static BOOL rn_import_segment_dma(NSArray *records, NSUInteger first, NSMutableOrderedSet<RedNaviMTLTexture *> *surfWritten,
                                  RNDmaImport *deferred, NSMutableSet<RedNaviMTLTexture *> *outDisallowSharedExport,
                                  NSMutableSet<RedNaviMTLTexture *> *outSurfaceReads, RedNaviMTLCommandBuffer *splitter) {
    return rn_import_segment_dma_frame(records, first, surfWritten, deferred, outDisallowSharedExport, outSurfaceReads, splitter, nil);
}

static BOOL rn_import_segment(NSArray *records, NSUInteger first, NSMutableOrderedSet<RedNaviMTLTexture *> *surfWritten) {
    return rn_import_segment_dma_frame(records, first, surfWritten, NULL, nil, nil, nil, nil);
}

static BOOL rn_publish_shared_surface(RedNaviMTLTexture * _Nonnull texture, BOOL available) {
    rn_vk_image_set_shared_vram_gen(texture->img, 0);
    // Pre-publish the completed staging BO at expectedNextSeed before bumping the
    // IOSurface seed so consumers never hit an intermediate miss window between
    // seed advancement and kernel table publication. While the seed is still
    // beforeSeed, the kernel serves the previous published BO via prevSeed.
    if (available && texture->surf) {
        uint32_t beforeSeed = 0;
        uint32_t expectedNextSeed = 0;
        uint64_t preGen = 0;
        BOOL prePublished = NO;
        if (IOSurfaceLock(texture->surf, kIOSurfaceLockReadOnly, &beforeSeed) == kIOReturnSuccess) {
            expectedNextSeed = beforeSeed + 1u;
            prePublished = rn_call_shared_surface(
                available, RN_SHARED_SURF_PUBLISH, texture, expectedNextSeed, YES,
                NULL, &preGen, NULL, NULL) && preGen != 0;
            if (IOSurfaceUnlock(texture->surf, kIOSurfaceLockReadOnly, NULL) != kIOReturnSuccess)
                prePublished = NO;
        }
        if (![texture advanceSurfaceSeedOnly]) return NO;
        if (prePublished && texture->surfSeed == expectedNextSeed) {
            rn_vk_image_set_shared_vram_gen(texture->img, preGen);
            return YES;
        }
        uint64_t generation = 0;
        if (rn_call_shared_surface(available, RN_SHARED_SURF_PUBLISH, texture, texture->surfSeed, NO,
                                   NULL, &generation, NULL, NULL) && generation) {
            rn_vk_image_set_shared_vram_gen(texture->img, generation);
            return YES;
        }
        // The export skipped readback. Recover the CPU mirror before any event
        // or completion can tell another client that the surface is available.
        return [texture syncToSurface];
    }
    if (![texture advanceSurfaceSeedOnly]) return NO;
    return [texture syncToSurface];
}

// Publish a shared-VRAM export whose host CPU mirror was already written and
// seed-bumped by encodeHostExports or syncToSurface. Failure is non-fatal
// because the IOSurface host memory already contains the exact GPU pixels.
static void rn_publish_shared_surface_at_seed(RedNaviMTLTexture * _Nonnull texture, BOOL available) {
    rn_vk_image_set_shared_vram_gen(texture->img, 0);
    if (!available || !texture->surfSeedValid) return;
    uint64_t generation = 0;
    if (rn_call_shared_surface(available, RN_SHARED_SURF_PUBLISH, texture, texture->surfSeed, NO,
                               NULL, &generation, NULL, NULL) && generation) {
        rn_vk_image_set_shared_vram_gen(texture->img, generation);
    }
}

static BOOL rn_writeback_surfaces(NSOrderedSet<RedNaviMTLTexture *> *textures, NSSet<RedNaviMTLTexture *> *sharedExported,
                                  NSSet<RedNaviMTLTexture *> *scanoutSkipped, BOOL sharedSurface) {
    for (RedNaviMTLTexture *texture in textures) {
        if (!texture->surf) continue;
        if ([sharedExported containsObject:texture]) {
            if (!rn_publish_shared_surface(texture, sharedSurface)) return NO;
            continue;
        }
        if ([scanoutSkipped containsObject:texture]) {
            if (![texture advanceSurfaceSeedOnly]) return NO;
            continue;
        }
        if (![texture syncToSurface]) return NO;
    }
    return YES;
}
// Direct scanout (doc: the PCIe link carries about 6.4 GB/s each way, measured 2026-11-08, and a compositor pass with its surfaces in system memory took 3 to 5 ms): the render
// passes into CoreDisplay's scanout surfaces are redirected to an image over the display's own VRAM surface (display surface 0, mapped by the bridge), so the GPU writes locally,
// and the accelerator's display pipe, told by RN_PRESENT_FRAME_DONE, does not copy the IOSurface into the scanout. File /Users/Shared/rednavi-nodirectscan turns it off.
static const uint8_t *g_scan_cpu; static uint32_t g_scan_pitch;
static rn_vk_image *rn_scanout_image(rn_vk *vk, size_t w, size_t h) {
    static rn_vk_image *img; static dispatch_once_t once; static size_t sw, sh;
    dispatch_once(&once, ^{
        if (access("/Users/Shared/rednavi-nodirectscan", F_OK) == 0) { rn_log("direct scanout: turned off by /Users/Shared/rednavi-nodirectscan"); return; }
        int (*scan)(uint32_t, uint32_t *, uint32_t *, uint32_t *, void **, size_t *) = rn_vk_symbol(vk, "rn_bridge_scanout");
        if (!scan) { rn_log("direct scanout: rn_bridge_scanout not found in the Vulkan driver"); return; }
        uint32_t bw = 0, bh = 0, bp = 0; void *cpu = NULL; size_t len = 0;
        int r = scan(0, &bw, &bh, &bp, &cpu, &len);
        const int fmt = rn_vk_format_of(MTLPixelFormatBGRA8Unorm);
        if (r || !cpu || !fmt || bp != bw * 4) { rn_log("direct scanout: scanout surface 0 not available (%d, pitch %u, width %u)", r, bp, bw); return; }
        g_scan_cpu = cpu; g_scan_pitch = bp;
        img = rn_vk_image_from_host(vk, fmt, bw, bh, cpu, bp, len);
        if (img) { sw = bw; sh = bh; rn_log("direct scanout: rendering CoreDisplay's passes into the %ux%u scanout surface", bw, bh); }
        else rn_log("direct scanout: the scanout surface cannot be used as an image");
    });
    return img && w == sw && h == sh ? img : NULL;
}
// The card's own copy of a CoreDisplay scanout surface (device memory), one per IOSurface and not per texture: CoreDisplay makes a new MTLTexture over the same ring surface
// for each frame and draws only the changed part into it, so the contents have to outlive the texture object.
// Glitch locator (with /Users/Shared/rednavi-scandump): the last passes into display surfaces, one record per draw (shaders, the rectangle it covers, what it samples), kept in a ring.
// When the dump of a finished frame has a block of pure green (what a texture of zeros looks like through a YCbCr conversion, or what uninitialised memory often is), the draws of the
// ring that cover that point are written to the log: either the draw that produced it is named, or nothing recent drew there (the pixels were never redrawn).
typedef struct { uint64_t seq; char vs[48], fs[48]; int x0, y0, x1, y1; unsigned ntex; unsigned tw[3], th[3], tpf[3], tsurf[3]; unsigned instances, vertices; int blend; } RNDrawRec;
static RNDrawRec g_drawring[512]; static unsigned g_drawhead; static uint64_t g_passseq;
static BOOL rn_locator_on(void) { static int on = -1; if (on < 0) on = access("/Users/Shared/rednavi-scandump", F_OK) == 0; return on; }
static void rn_locator_note(RNRenderPass *rp, RedNaviMTLTexture *rt) {
    if (!rn_locator_on() || !rt) return;
    const uint64_t seq = ++g_passseq;
    for (uint32_t di = 0; di < rp->drawCount; di++) {
        const RNDraw *d = &rp->draws[di];
        RNDrawRec *r = &g_drawring[g_drawhead++ % 512];
        memset(r, 0, sizeof(*r));
        r->seq = seq;
        strlcpy(r->vs, d->pso && d->pso->names[0] ? d->pso->names[0].UTF8String : "-", sizeof(r->vs));
        strlcpy(r->fs, d->pso && d->pso->names[1] ? d->pso->names[1].UTF8String : "-", sizeof(r->fs));
        r->x0 = 0; r->y0 = 0; r->x1 = (int)rt->w; r->y1 = (int)rt->h;
        if (d->hasViewport) { r->x0 = (int)d->viewport[0]; r->y0 = (int)d->viewport[1]; r->x1 = (int)(d->viewport[0] + d->viewport[2]); r->y1 = (int)(d->viewport[1] + d->viewport[3]); }
        if (d->hasScissor) { int sx0 = (int)d->scissor[0], sy0 = (int)d->scissor[1], sx1 = sx0 + (int)d->scissor[2], sy1 = sy0 + (int)d->scissor[3]; if (sx0 > r->x0) r->x0 = sx0; if (sy0 > r->y0) r->y0 = sy0; if (sx1 < r->x1) r->x1 = sx1; if (sy1 < r->y1) r->y1 = sy1; }
        for (int i = 0; i < RN_MTL_SLOTS && r->ntex < 3; i++) { if (!((d->texMask[1] >> i) & 1ull)) continue; RedNaviMTLTexture *t = d->texs[1][i]; if (!t) continue; r->tw[r->ntex] = (unsigned)t->w; r->th[r->ntex] = (unsigned)t->h; r->tpf[r->ntex] = (unsigned)t->pf; r->tsurf[r->ntex] = t->surf ? (unsigned)IOSurfaceGetID(t->surf) : 0; r->ntex++; }
        r->instances = d->instanceCount; r->vertices = d->vertexCount; r->blend = d->pso ? d->pso->blend[0].enabled : 0;
    }
}
static void rn_locator_find(const uint8_t *px, size_t w, size_t h) {
    int found = 0;
    for (size_t y = 8; y + 8 < h && found < 3; y += 8)
        for (size_t x = 8; x + 8 < w && found < 3; x += 8) {
            int ok = 1;
            for (int dy = 0; dy < 8 && ok; dy += 7) for (int dx = 0; dx < 8 && ok; dx += 7) { const uint8_t *q = px + ((y + dy) * w + x + dx) * 4; ok = q[1] > 200 && q[2] < 90 && q[0] < 90; }
            if (!ok) continue;
            found++;
            rn_log("locator: green block at (%zu,%zu); draws covering it, newest first:", x, y);
            unsigned shown = 0;
            for (unsigned k = 0; k < 512 && shown < 6; k++) {
                RNDrawRec *r = &g_drawring[(g_drawhead - 1 - k) % 512];
                if (!r->seq) break;
                if ((int)x < r->x0 || (int)x >= r->x1 || (int)y < r->y0 || (int)y >= r->y1) continue;
                shown++;
                rn_log("locator:   pass %llu: %s + %s, rect (%d,%d)-(%d,%d), %u vertices x %u instances, blend %d, samples %u: %ux%u/%u surf %u, %ux%u/%u surf %u, %ux%u/%u surf %u", (unsigned long long)r->seq, r->vs, r->fs, r->x0, r->y0, r->x1, r->y1, r->vertices, r->instances, r->blend, r->ntex,
                       r->tw[0], r->th[0], r->tpf[0], r->tsurf[0], r->tw[1], r->th[1], r->tpf[1], r->tsurf[1], r->tw[2], r->th[2], r->tpf[2], r->tsurf[2]);
            }
            if (!shown) rn_log("locator:   no draw of the last %u covers it (never redrawn)", MIN(g_drawhead, 512u));
        }
}
// Trace aid (only with /Users/Shared/rednavi-scandump): the finished frame as the card rendered it (the card copy of the surface, read back with a GPU transfer into host memory;
// reading the display's own VRAM surface through the BAR takes seconds) as /private/var/tmp/rednavi-scan-<n>.png, one every two seconds, eight files in rotation.
static void rn_scan_dump(rn_vk_image *src, size_t w, size_t h) {
    static uint64_t last; static unsigned seq; static int on = -1;
    if (on < 0) on = access("/Users/Shared/rednavi-scandump", F_OK) == 0;
    if (!on || !src) return;
    static mach_timebase_info_data_t tb; if (!tb.denom) mach_timebase_info(&tb);
    const uint64_t now = mach_absolute_time();
    if (last && (now - last) * tb.numer / tb.denom < 2000000000ull) return;
    last = now;
    const size_t pitch = w * 4;
    uint8_t *copy = malloc(pitch * h);
    if (!copy) return;
    memcpy(copy, rn_vk_image_staging(src), pitch * h);
    rn_locator_find(copy, w, h);
    CGColorSpaceRef cs = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
    CGContextRef cg = CGBitmapContextCreate(copy, w, h, 8, pitch, cs, kCGImageAlphaNoneSkipFirst | kCGBitmapByteOrder32Little);
    CGImageRef img = cg ? CGBitmapContextCreateImage(cg) : NULL;
    if (img) {
        char path[128]; snprintf(path, sizeof(path), "/private/var/tmp/rednavi-scan-%u.png", seq++ % 8);
        CFURLRef url = CFURLCreateFromFileSystemRepresentation(NULL, (const UInt8 *)path, strlen(path), false);
        CGImageDestinationRef dst = CGImageDestinationCreateWithURL(url, CFSTR("public.png"), 1, NULL);
        if (dst) { CGImageDestinationAddImage(dst, img, NULL); CGImageDestinationFinalize(dst); CFRelease(dst); chmod(path, 0644); }
        CFRelease(url); CGImageRelease(img);
    }
    if (cg) CGContextRelease(cg);
    CGColorSpaceRelease(cs);
    free(copy);
}
// A texture view of a scanout surface with another pixel format of the same texel size (an sRGB view of a BGRA8 surface is what colour managed drawing samples and renders through) is a view of the
// card's copy, not of the texture's own image, whose pixels are old. One view per (card copy, format), dropped with the copy.
typedef struct { rn_vk_image *base, *view; MTLPixelFormat pf; } RNVramView;
static RNVramView g_vviews[64]; static unsigned g_vviewn;
static void rn_vram_views_drop(rn_vk *vk, rn_vk_image *base) {
    for (unsigned i = 0; i < g_vviewn;) if (g_vviews[i].base == base) { rn_vk_image_destroy(vk, g_vviews[i].view); g_vviews[i] = g_vviews[--g_vviewn]; } else i++;
}
static rn_vk_image *rn_vram_as(rn_vk *vk, rn_vk_image *base, MTLPixelFormat pf) {
    for (unsigned i = 0; i < g_vviewn; i++) if (g_vviews[i].base == base && g_vviews[i].pf == pf) return g_vviews[i].view;
    const int f = rn_vk_format_of(pf);
    if (!f || g_vviewn >= 64) return NULL;
    rn_vk_image *v = rn_vk_image_view_range(vk, base, f, NULL, 0, rn_vk_image_levels(base), 0, rn_vk_image_layers(base), RN_IMAGE_2D);
    if (!v) return NULL;
    g_vviews[g_vviewn++] = (RNVramView){base, v, pf};
    return v;
}
static rn_vk_image *rn_display_vram_get(rn_vk *vk, RedNaviMTLTexture *rt, BOOL create) {
    static NSMutableDictionary<NSNumber *, NSValue *> *cache; static NSMutableArray<NSNumber *> *order;
    if (!rt->surf) return NULL;
    @synchronized ([RedNaviMTLTexture class]) {
        if (!cache) { cache = [NSMutableDictionary new]; order = [NSMutableArray new]; }
        NSNumber *key = @(((unsigned long long)IOSurfaceGetID(rt->surf) << 32) | ((rt->w & 0xFFFF) << 16) | (rt->h & 0xFFFF));
        NSValue *v = cache[key];
        if (v) {        // least recently used goes first: the ring surfaces in use stay at the end, and the copy dropped for a new surface is one nothing has touched for longest
            if (order.lastObject != key && ![order.lastObject isEqual:key]) { [order removeObject:key]; [order addObject:key]; }
            return (rn_vk_image *)v.pointerValue;
        }
        if (!create) return NULL;
        rn_vk_image *img = rn_vk_image_create(vk, rn_vk_format_of(rt->pf), (uint32_t)rt->w, (uint32_t)rt->h);
        if (!img) return NULL;
        if (order.count >= 16) { rn_vram_views_drop(vk, (rn_vk_image *)cache[order[0]].pointerValue); rn_vk_image_destroy(vk, (rn_vk_image *)cache[order[0]].pointerValue); [cache removeObjectForKey:order[0]]; [order removeObjectAtIndex:0]; }
        cache[key] = [NSValue valueWithPointer:img]; [order addObject:key];
        // A new ring surface starts with whatever the card's memory held, and CoreDisplay draws only what changed into it: the picture on the screen is its best starting point.
        rn_vk_image *shown = rn_scanout_image(vk, rt->w, rt->h);
        if (shown && rn_vk_image_copy(vk, shown, img) != 0) rn_log("direct scanout: the card copy for IOSurface %u could not be filled from the scanout", (unsigned)IOSurfaceGetID(rt->surf));
        {   // Experiment switch /Users/Shared/rednavi-magenta: a new ring surface starts as bright magenta instead of the picture on the screen, so that tiles CoreDisplay never draws show up.
            static int mag = -1;
            if (mag < 0) mag = access("/Users/Shared/rednavi-magenta", F_OK) == 0;
            if (mag) {
                rn_vk_target t = {.image = img, .clear = 1, .color = {1.f, 0.f, 1.f, 1.f}};
                rn_vk_render_batch *mb = rn_vk_render_batch_begin(vk);
                if (mb) { rn_vk_render_pass(mb, &t, 1, NULL, 0); rn_vk_render_batch_finish(mb); }
            }
        }
        rn_log("direct scanout: card copy for IOSurface %u (%lux%lu)", (unsigned)IOSurfaceGetID(rt->surf), (unsigned long)rt->w, (unsigned long)rt->h);
        return img;
    }
}
static rn_vk_image *rn_display_vram(rn_vk *vk, RedNaviMTLTexture *rt) { return rn_display_vram_get(vk, rt, YES); }
// A scanout surface that is sampled (CoreDisplay reads one ring surface while it draws into another) is read from the card's copy, which is where its pixels are now.
static rn_vk_image *rn_display_vram_peek(void *tp) {
    RedNaviMTLTexture *t = (__bridge RedNaviMTLTexture *)tp, *rt = t->parent ? t->parent : t;
    if (!rt->displayScan) return NULL;
    rn_vk *vk = rn_vk_shared();
    // With direct scanout a scanout surface's pixels are only ever on the card: its own image is never drawn into. A surface whose copy is not there (never drawn yet, or dropped
    // from the cache) is given one, filled from the picture on the screen; the texture's own image would be read as old pixels in exactly the rectangles a frame carries over.
    rn_vk_image *vr = rn_display_vram_get(vk, rt, rn_scanout_image(vk, rt->w, rt->h) != NULL);
    if (!vr || t->pf == rt->pf) return vr;
    if (t->texel != rt->texel || t->swz.red != MTLTextureSwizzleRed || t->swz.green != MTLTextureSwizzleGreen || t->swz.blue != MTLTextureSwizzleBlue || t->swz.alpha != MTLTextureSwizzleAlpha) return NULL;
    @synchronized ([RedNaviMTLTexture class]) { return rn_vram_as(vk, vr, t->pf); }
}
// A host write into a scanout surface (replaceRegion, a blit from a buffer, a blit between different pixel formats) lands in the texture's own image, which direct scanout never shows:
// the card copy keeps its old pixels there. Not handled; the log says whether a client ever does it, and how.
static void rn_display_host_write_note(void *tp, const char *how) {
    RedNaviMTLTexture *t = (__bridge RedNaviMTLTexture *)tp, *rt = t->parent ? t->parent : t;
    if (!rt->displayScan || !rn_scanout_image(rn_vk_shared(), rt->w, rt->h)) return;
    static atomic_uint said; const unsigned n = atomic_fetch_add(&said, 1);
    if (n < 20 || n % 1000 == 0) rn_log("direct scanout: %s writes the host image of scanout IOSurface %u, the card copy does not get it (%u such writes so far)", how, rt->surf ? (unsigned)IOSurfaceGetID(rt->surf) : 0u, n + 1);
}
static BOOL rn_present_legacy_frame(rn_vk *vk, RedNaviMTLTexture *texture) {
    static int (*present)(uint32_t, int);
    static dispatch_once_t once;
    dispatch_once(&once, ^{ present = rn_vk_symbol(vk, "rn_bridge_present"); });
    rn_vk_image *scan = rn_scanout_image(vk, texture->w, texture->h);
    if (!present || !scan) return NO;
    rn_vk_render_batch *batch = rn_vk_render_batch_begin(vk);
    if (!batch) return NO;
    @synchronized ([RedNaviMTLTexture class]) {
        rn_vk_image *src = rn_display_vram_get(vk, texture, NO);
        if (!rn_vk_render_batch_copy_image(batch, src, scan)) {
            rn_vk_render_batch_abort(batch);
            return NO;
        }
        if (rn_vk_render_batch_finish(batch) != 0 || present(RN_PRESENT_FRAME_DONE, 0) != 0) return NO;
        rn_frame_note(src);
        rn_scan_dump(src, texture->w, texture->h);
    }
    return YES;
}

static CFTimeInterval rn_now_sec(void) {
    return (double)clock_gettime_nsec_np(CLOCK_UPTIME_RAW) * 1e-9;
}

static void rn_encode_pass_counter_sample(NSMutableArray *dst, id<MTLCounterSampleBuffer> buf, NSUInteger sampleIndex, BOOL bottomOfPipe) {
    if (!dst || sampleIndex == MTLCounterDontSample || ![buf isKindOfClass:[RedNaviMTLCounterSampleBuffer class]]) return;
    RNCounterOp *op = [RNCounterOp new];
    op->kind = 0; op->csb = (RedNaviMTLCounterSampleBuffer *)buf;
    op->index = (uint32_t)sampleIndex; op->bottomOfPipe = bottomOfPipe;
    [dst addObject:op];
}

// One plane of a split depth/stencil attachment between a separate texture and the combined scratch image, every layer: the plane is staged through one layer-sized buffer
// (image to buffer, then buffer to image, in order) and each copy must succeed. Both sides are single-sampled and the same size; a depth plane is copied byte for byte only
// between D32Float-compatible formats (no conversion from D16 or D24). `why` receives the reason on failure.
static BOOL rn_copy_split_plane(rn_vk *vk, rn_vk_render_batch *batch, NSMutableArray<NSValue *> *temps, RedNaviMTLTexture *src, RedNaviMTLTexture *dst, uint32_t aspect, NSString **why) {
    const BOOL depth = aspect == RN_VK_BLIT_ASPECT_DEPTH;
    BOOL (^holds)(MTLPixelFormat) = ^BOOL(MTLPixelFormat pf) {
        if (depth) return pf == MTLPixelFormatDepth32Float || pf == MTLPixelFormatDepth32Float_Stencil8;
        return pf == MTLPixelFormatStencil8 || pf == MTLPixelFormatDepth32Float_Stencil8 || pf == MTLPixelFormatDepth24Unorm_Stencil8 ||
               pf == MTLPixelFormatX32_Stencil8 || pf == MTLPixelFormatX24_Stencil8;
    };
    if (!src || !dst || !src->img || !dst->img) { *why = @"a split depth/stencil attachment has no image"; return NO; }
    if (src->samples > 1 || dst->samples > 1) { *why = @"a split depth/stencil attachment cannot be loaded or stored through a raw copy when it is multisampled"; return NO; }
    if (!holds(src->pf) || !holds(dst->pf)) { *why = depth ? @"a split depth attachment needs a D32Float-compatible format on both sides (no conversion)" : @"a split stencil attachment needs a stencil format on both sides"; return NO; }
    const uint32_t layers = rn_vk_image_layers(src->img);
    if (!layers || layers != rn_vk_image_layers(dst->img) || src->w != dst->w || src->h != dst->h || !src->w || !src->h || src->w > UINT32_MAX || src->h > UINT32_MAX) {
        *why = @"the split depth/stencil textures differ in size or layer count";
        return NO;
    }
    const uint32_t w = (uint32_t)src->w, h = (uint32_t)src->h;
    uint64_t rowBytes = 0, plane = 0;
    if (__builtin_mul_overflow((uint64_t)w, depth ? 4u : 1u, &rowBytes) || __builtin_mul_overflow(rowBytes, (uint64_t)h, &plane) || plane > SIZE_MAX) { *why = @"the split depth/stencil plane is too large"; return NO; }
    rn_vk_buffer *tmp = rn_vk_upload_acquire(vk, (size_t)plane);
    if (!tmp) { *why = @"no staging memory for a split depth/stencil plane"; return NO; }
    [temps addObject:[NSValue valueWithPointer:tmp]];
    for (uint32_t layer = 0; layer < layers; layer++) {
        if (rn_vk_render_batch_copy_image_to_buffer_aspect(batch, src->img, 0, layer, 0, 0, 0, w, h, 1, tmp, 0, rowBytes, plane, aspect) != 1 ||
            rn_vk_render_batch_copy_buffer_to_image_aspect(batch, tmp, 0, rowBytes, plane, dst->img, 0, layer, 0, 0, 0, w, h, 1, aspect) != 1) {
            *why = [NSString stringWithFormat:@"a split depth/stencil copy failed at layer %u", layer];
            return NO;
        }
    }
    return YES;
}

@implementation RedNaviMTLCommandBuffer
+ (void)load { class_addProtocol(self, @protocol(MTLCommandBuffer)); }
- (NSMutableDictionary *)userDictionary { @synchronized (self) { if (!userDict_) userDict_ = [NSMutableDictionary new]; return userDict_; } }
- (instancetype)initWithQueue:(id<MTLCommandQueue>)q device:(id<MTLDevice>)d executionQueue:(dispatch_queue_t)worker handlers:(dispatch_queue_t)handlers {
    if ((self = [super init])) {
        queue = q; dev = d; records = [NSMutableArray new];
        st = MTLCommandBufferStatusNotEnqueued;
        failPhase = -1;
        execIndex = batchFirst = failIndex = failBatchFirst = tailFirst = NSNotFound;
        executionQueue = worker;
        completionHandlers = handlers;
        stateLock = OS_UNFAIR_LOCK_INIT;
    }
    return self;
}
- (id<MTLDevice>)device { return dev; }
- (id<MTLCommandQueue>)commandQueue { return queue; }
- (BOOL)retainedReferences { return YES; }
- (NSString *)label { return label_; }
- (void)setLabel:(NSString *)l { label_ = [l copy]; }
- (uint64_t)globalTraceObjectID { return (uint64_t)(uintptr_t)self; }
- (MTLCommandBufferStatus)status { return st; }
// With the encoder execution status option the error carries the state of every encoder, told from where the command buffer was when it first failed.
- (NSError *)error {
    if (st != MTLCommandBufferStatusError) return nil;
    NSError *e;
    @synchronized (self) { e = err; }
    if (!e || !(errorOptions_ & MTLCommandBufferErrorOptionEncoderExecutionStatus)) return e;
    NSMutableDictionary *userInfo = e.userInfo ? [e.userInfo mutableCopy] : [NSMutableDictionary new];
    userInfo[MTLCommandBufferEncoderInfoErrorKey] = [self encoderInfoStates];
    return [NSError errorWithDomain:e.domain code:e.code userInfo:userInfo];
}
- (MTLCommandBufferErrorOption)errorOptions { return errorOptions_; }
- (id<MTLLogContainer>)logs { return (id)[RNLogContainer new]; }
- (RNEncoderInfo *)beginEncoderInfo {
    if (!(errorOptions_ & MTLCommandBufferErrorOptionEncoderExecutionStatus)) return nil;
    RNEncoderInfo *info = [RNEncoderInfo new];
    @synchronized (self) {
        info->first = info->end = records.count;
        if (!encoderInfos) encoderInfos = [NSMutableArray new];
        [encoderInfos addObject:info];
        openInfo = info;
    }
    return info;
}
- (void)endEncoderInfo:(RNEncoderInfo *)info label:(NSString *)label {
    if (!info) return;
    @synchronized (self) {
        if (label) info->label_ = [label copy];
        info->end = records.count;
        info->ended = YES;
        if (openInfo == info) openInfo = nil;
    }
}
// The state of each encoder, in the order they were made. A command buffer refused while it was encoded ran nothing: the encoder that was open is at fault and the rest are
// pending. One that failed at a record: the encoder of that record is at fault, the ones before it completed (or are affected, when their work sat in the same render
// submission that was still open), the ones after it are pending. One that failed after its last record: completed, or affected for the work that was not yet confirmed.
- (NSArray<RNEncoderInfo *> *)encoderInfoStates {
    @synchronized (self) {
        for (RNEncoderInfo *info in encoderInfos) {
            const NSUInteger end = info->ended ? info->end : records.count;     // an encoder that never ended owns what follows its start
            MTLCommandEncoderErrorState state = MTLCommandEncoderErrorStateUnknown;
            switch (failPhase) {
            case 0: state = info == failInfo ? MTLCommandEncoderErrorStateFaulted : MTLCommandEncoderErrorStatePending; break;
            case 1: state = MTLCommandEncoderErrorStatePending; break;
            case 2:
                if (info->first <= failIndex && failIndex < end) state = MTLCommandEncoderErrorStateFaulted;
                else if (end <= failIndex) state = failBatchFirst != NSNotFound && end > failBatchFirst ? MTLCommandEncoderErrorStateAffected : MTLCommandEncoderErrorStateCompleted;
                else state = MTLCommandEncoderErrorStatePending;
                break;
            case 3: state = tailFirst != NSNotFound && end > tailFirst ? MTLCommandEncoderErrorStateAffected : MTLCommandEncoderErrorStateCompleted; break;
            default: break;
            }
            info->state = state;
        }
        return encoderInfos ? [encoderInfos copy] : @[];
    }
}
- (CFTimeInterval)GPUStartTime { return gpuStartTime_; }
- (CFTimeInterval)GPUEndTime { return gpuEndTime_; }
- (CFTimeInterval)kernelStartTime { return kernelStartTime_; }
- (CFTimeInterval)kernelEndTime { return kernelEndTime_; }
- (void)enqueue { if (st == MTLCommandBufferStatusNotEnqueued) st = MTLCommandBufferStatusEnqueued; }
- (void)addScheduledHandler:(MTLCommandBufferHandler)block {
    os_unfair_lock_lock(&stateLock);
    if (!submitted) {
        if (!scheduled) scheduled = [NSMutableArray new];
        [scheduled addObject:[block copy]];
    }
    os_unfair_lock_unlock(&stateLock);
}
- (void)addCompletedHandler:(MTLCommandBufferHandler)block {
    os_unfair_lock_lock(&stateLock);
    if (!submitted) {
        if (!completed) completed = [NSMutableArray new];
        [completed addObject:[block copy]];
    }
    os_unfair_lock_unlock(&stateLock);
}
- (void)waitUntilScheduled {
    if (!(atomic_load_explicit(&stateBits, memory_order_acquire) & 2u)) {
        dispatch_group_t g = nil;
        os_unfair_lock_lock(&stateLock);
        if (submitted && !(atomic_load_explicit(&stateBits, memory_order_relaxed) & 2u)) {
            if (!scheduling) {
                scheduling = dispatch_group_create();
                dispatch_group_enter(scheduling);
            }
            g = scheduling;
        }
        os_unfair_lock_unlock(&stateLock);
        if (g) dispatch_group_wait(g, DISPATCH_TIME_FOREVER);
    }
    if (!inCommandHandler && scheduledHandlersDone) dispatch_group_wait(scheduledHandlersDone, DISPATCH_TIME_FOREVER);
    // ADA-007: QuartzCore CA::CG::AccelQueue::flush_renderer (Terminal, Finder,
    // etc.) calls waitUntilScheduled before CABackingStore swaps and hands the
    // front IOSurface to WindowServer. Because shared-VRAM publication, host
    // writeback, and IOSurface seed advancement run during retirement after GPU
    // fence completion, non-DCN external handoffs must finish retiring first.
    const uint32_t bits = atomic_load_explicit(&stateBits, memory_order_acquire);
    if (!inCommandHandler && (bits & 9u) == 9u &&
        !atomic_load_explicit(&asyncScanoutHandedOff, memory_order_acquire)) {
        [self waitUntilCompleted];
    }
}
static BOOL rn_texture_has_external_surface(RedNaviMTLTexture *t) {
    while (t && t->parent) t = t->parent;
    return t && (t->surf != NULL || t->displayScan);
}
- (BOOL)hasExternalHandoff {
    if (legacyFrame || presents.count) return YES;
    for (RedNaviMTLTexture *t in usedWriteTextures)
        if (rn_texture_has_external_surface(t)) return YES;
    for (id rec in records) {
        if ([rec isKindOfClass:[RNRenderPass class]]) {
            RNRenderPass *rp = rec;
            for (unsigned i = 0; i < rp->nt; i++) {
                if (rp->store[i] && rn_texture_has_external_surface(rp->tex[i])) return YES;
                if (rn_texture_has_external_surface(rp->resolve[i])) return YES;
            }
        } else if ([rec isKindOfClass:[RNBlit class]]) {
            RNBlit *bl = rec;
            if (bl->kind != 1 && rn_texture_has_external_surface(bl->dt)) return YES;
        } else if ([rec isKindOfClass:[RNDispatch class]]) {
            RNDispatch *d = rec;
            if (d->hasMasks && !d->texMask) continue;
            RedNaviMTLComputePipelineState *pipeline = d->pso;
            if (!pipeline) continue;
            for (unsigned i = 0; i < pipeline->nbind; i++) {
                const unsigned kind = pipeline->kind[i] & 0xff;
                if (kind != RN_VK_STORAGE_IMAGE && kind != RN_VK_STORAGE_MIP_CHAIN) continue;
                const unsigned start = pipeline->metalIndex[i];
                const unsigned span = kind == RN_VK_STORAGE_MIP_CHAIN ? 1u : MAX(pipeline->count[i], 1u);
                for (unsigned e = 0; e < span && start + e < RN_MTL_MAX_TEXTURES; e++) {
                    if ((!d->hasMasks || ((d->texMask >> (start + e)) & 1ull)) && rn_texture_has_external_surface(d->texs[start + e]))
                        return YES;
                }
            }
        }
    }
    return NO;
}
// SkyLight calls these before handing a composed surface to CoreDisplay.
- (void)commitAndWaitUntilSubmitted {
    const BOOL externalHandoff = [self hasExternalHandoff];
    // Allow surface recording/submission inline on the calling thread to avoid a GCD thread hop.
    [self commitAllowSurfaceInline:externalHandoff];
    // Any command buffer producing an external IOSurface, scanout frame or
    // drawable handoff must complete before the external consumer reads it (ADA-007),
    // except when the sole output is a fence-aware DCN direct-scanout lease
    // (RN_DCN_FINISH_PENDING_GPU) whose flip the kernel arms on GPU EOP IRQ.
    if (!executionQueue) {
        [self waitUntilCompleted];
    } else if (externalHandoff) {
        [self waitUntilScheduled];
        if (!atomic_load_explicit(&asyncScanoutHandedOff, memory_order_acquire))
            [self waitUntilCompleted];
    } else {
        [self waitUntilScheduled];
    }
}
- (void)commitAndWaitUntilScheduled {
    [self commitAllowSurfaceInline:[self hasExternalHandoff]];
    [self waitUntilScheduled];
}
- (void)commitAndWaitUntilCompleted { [self commitAllowSurfaceInline:YES]; [self waitUntilCompleted]; }
// The first version runs everything at commit, so a drawable is presented at the end of commit.
- (void)encodeSignalEvent:(id<MTLEvent>)event value:(uint64_t)value {
    RNEventOp *o = [RNEventOp new]; o->event = (RedNaviMTLSharedEvent *)event; o->value = value; [records addObject:o];
}
- (void)encodeWaitForEvent:(id<MTLEvent>)event value:(uint64_t)value {
    RNEventOp *o = [RNEventOp new]; o->event = (RedNaviMTLSharedEvent *)event; o->value = value; o->wait = YES; [records addObject:o];
}
- (void)presentDrawable:(id<MTLDrawable>)drawable {
    if (!drawable) return;
    if (!presents) presents = [NSMutableArray new];
    [presents addObject:[^{ [drawable present]; } copy]];
}
- (void)presentDrawable:(id<MTLDrawable>)drawable atTime:(CFTimeInterval)presentationTime {
    if (!drawable) return;
    if (!presents) presents = [NSMutableArray new];
    [presents addObject:[^{ [drawable presentAtTime:presentationTime]; } copy]];
}
- (void)presentDrawable:(id<MTLDrawable>)drawable afterMinimumDuration:(CFTimeInterval)duration {
    if (!drawable) return;
    if (![drawable respondsToSelector:@selector(presentAfterMinimumDuration:)]) { [self fail:@"drawable does not support presentAfterMinimumDuration:"]; return; }
    if (!presents) presents = [NSMutableArray new];
    [presents addObject:[^{ [drawable presentAfterMinimumDuration:duration]; } copy]];
}
- (void)presentQueuedDrawables {
    if (!presents.count) return;
    NSArray *queued = presents;
    presents = nil;
    if (self->st == MTLCommandBufferStatusError) return;
    for (void (^present)(void) in queued) present();
}
- (void)pushDebugGroup:(NSString *)string {}
- (void)popDebugGroup {}
#if __has_include(<Metal/MTLResidencySet.h>)
- (void)useResidencySet:(id<MTLResidencySet>)residencySet API_AVAILABLE(macos(15.0)) {
    [self useResidencySets:&residencySet count:1];
}
- (void)useResidencySets:(const id<MTLResidencySet> _Nonnull [_Nonnull])residencySets count:(NSUInteger)count API_AVAILABLE(macos(15.0)) {
    if (!count) return;
    @synchronized (self) {
        if (submitted) return;
        NSMutableSet *combined = residencySets_ ? [residencySets_ mutableCopy] : [NSMutableSet new];
        for (NSUInteger i = 0; i < count; i++)
            [combined addObject:rn_mtl3_check_residency_set(dev, residencySets[i])];
        rn_mtl3_require(combined.count <= 32, @"Command buffer supports at most 32 residency sets");
        residencySets_ = combined;
    }
}
#endif
- (id<MTLComputeCommandEncoder>)computeCommandEncoder {
    RedNaviMTLComputeCommandEncoder *enc = [[RedNaviMTLComputeCommandEncoder alloc] initWithCommandBuffer:self];
    enc->info = [self beginEncoderInfo];
    return (id)enc;
}
// A concurrent encoder lets the implementation run its dispatches in any order; running them in the order they were encoded is one of the orders it allows.
- (id<MTLComputeCommandEncoder>)computeCommandEncoderWithDispatchType:(MTLDispatchType)t {
    RedNaviMTLComputeCommandEncoder *enc = (id)[self computeCommandEncoder];
    if (enc && t == MTLDispatchTypeConcurrent) enc->dispatchType_ = MTLDispatchTypeConcurrent;
    return (id)enc;
}
- (id<MTLComputeCommandEncoder>)computeCommandEncoderWithDescriptor:(MTLComputePassDescriptor *)d {
    RedNaviMTLComputeCommandEncoder *enc = [[RedNaviMTLComputeCommandEncoder alloc] initWithCommandBuffer:self];
    enc->info = [self beginEncoderInfo];
    if (d && d.dispatchType == MTLDispatchTypeConcurrent) enc->dispatchType_ = MTLDispatchTypeConcurrent;
    if (d && [d respondsToSelector:@selector(sampleBufferAttachments)]) {
        for (NSUInteger i = 0; i < 4; i++) {
            MTLComputePassSampleBufferAttachmentDescriptor *sa = d.sampleBufferAttachments[i];
            if (!sa || !sa.sampleBuffer) continue;
            rn_encode_pass_counter_sample(records, sa.sampleBuffer, sa.startOfEncoderSampleIndex, NO);
            if (sa.endOfEncoderSampleIndex != MTLCounterDontSample) {
                if (!enc->postCounterOps) enc->postCounterOps = [NSMutableArray new];
                rn_encode_pass_counter_sample(enc->postCounterOps, sa.sampleBuffer, sa.endOfEncoderSampleIndex, YES);
            }
        }
    }
    return (id)enc;
}
- (id<MTLBlitCommandEncoder>)blitCommandEncoder {
    RedNaviMTLBlitCommandEncoder *enc = [[RedNaviMTLBlitCommandEncoder alloc] initWithCommandBuffer:self];
    enc->info = [self beginEncoderInfo];
    return (id)enc;
}
- (id<MTLBlitCommandEncoder>)blitCommandEncoderWithDescriptor:(MTLBlitPassDescriptor *)d {
    RedNaviMTLBlitCommandEncoder *enc = [[RedNaviMTLBlitCommandEncoder alloc] initWithCommandBuffer:self];
    enc->info = [self beginEncoderInfo];
    if (d && [d respondsToSelector:@selector(sampleBufferAttachments)]) {
        for (NSUInteger i = 0; i < 4; i++) {
            MTLBlitPassSampleBufferAttachmentDescriptor *sa = d.sampleBufferAttachments[i];
            if (!sa || !sa.sampleBuffer) continue;
            rn_encode_pass_counter_sample(records, sa.sampleBuffer, sa.startOfEncoderSampleIndex, NO);
            if (sa.endOfEncoderSampleIndex != MTLCounterDontSample) {
                if (!enc->postCounterOps) enc->postCounterOps = [NSMutableArray new];
                rn_encode_pass_counter_sample(enc->postCounterOps, sa.sampleBuffer, sa.endOfEncoderSampleIndex, YES);
            }
        }
    }
    return (id)enc;
}
- (id<MTLAccelerationStructureCommandEncoder>)accelerationStructureCommandEncoder {
    RedNaviMTLAccelerationStructureCommandEncoder *enc = [[RedNaviMTLAccelerationStructureCommandEncoder alloc] initWithCommandBuffer:self];
    enc->info = [self beginEncoderInfo];
    return (id)enc;
}
- (id<MTLAccelerationStructureCommandEncoder>)accelerationStructureCommandEncoderWithDescriptor:(MTLAccelerationStructurePassDescriptor *)d {
    RedNaviMTLAccelerationStructureCommandEncoder *enc = [[RedNaviMTLAccelerationStructureCommandEncoder alloc] initWithCommandBuffer:self];
    enc->info = [self beginEncoderInfo];
    if (d && [d respondsToSelector:@selector(sampleBufferAttachments)]) {
        for (NSUInteger i = 0; i < 4; i++) {
            MTLAccelerationStructurePassSampleBufferAttachmentDescriptor *sa = d.sampleBufferAttachments[i];
            if (!sa || !sa.sampleBuffer) continue;
            rn_encode_pass_counter_sample(records, sa.sampleBuffer, sa.startOfEncoderSampleIndex, NO);
            if (sa.endOfEncoderSampleIndex != MTLCounterDontSample) {
                if (!enc->postCounterOps) enc->postCounterOps = [NSMutableArray new];
                rn_encode_pass_counter_sample(enc->postCounterOps, sa.sampleBuffer, sa.endOfEncoderSampleIndex, YES);
            }
        }
    }
    return (id)enc;
}
- (id<MTLResourceStateCommandEncoder>)resourceStateCommandEncoder {
    RedNaviMTLResourceStateCommandEncoder *enc = [[RedNaviMTLResourceStateCommandEncoder alloc] initWithCommandBuffer:self];
    enc->info = [self beginEncoderInfo];
    return (id)enc;
}
- (id<MTLResourceStateCommandEncoder>)resourceStateCommandEncoderWithDescriptor:(MTLResourceStatePassDescriptor *)d {
    RedNaviMTLResourceStateCommandEncoder *enc = [[RedNaviMTLResourceStateCommandEncoder alloc] initWithCommandBuffer:self];
    enc->info = [self beginEncoderInfo];
    if (d && [d respondsToSelector:@selector(sampleBufferAttachments)]) {
        for (NSUInteger i = 0; i < 4; i++) {
            MTLResourceStatePassSampleBufferAttachmentDescriptor *sa = d.sampleBufferAttachments[i];
            if (!sa || !sa.sampleBuffer) continue;
            rn_encode_pass_counter_sample(records, sa.sampleBuffer, sa.startOfEncoderSampleIndex, NO);
            if (sa.endOfEncoderSampleIndex != MTLCounterDontSample) {
                if (!enc->postCounterOps) enc->postCounterOps = [NSMutableArray new];
                rn_encode_pass_counter_sample(enc->postCounterOps, sa.sampleBuffer, sa.endOfEncoderSampleIndex, YES);
            }
        }
    }
    return (id)enc;
}

static RedNaviMTLTexture *rn_attachment_view(id<MTLTexture> texture, NSUInteger level, NSUInteger slice, NSUInteger plane, NSUInteger layers) {
    if (![texture isKindOfClass:[RedNaviMTLTexture class]]) return nil;
    RedNaviMTLTexture *source = (RedNaviMTLTexture *)texture;
    if (source->isTexBuffer) return nil;
    if (source->ttype == MTLTextureType3D) {
        if (slice) return nil;
        const MTLTextureType type = layers > 1 ? MTLTextureType2DArray : MTLTextureType2D;
        return [source viewWithPixelFormat:source->pf type:type levels:NSMakeRange(level, 1) slices:NSMakeRange(plane, layers) swizzle:NULL];
    }
    if (plane) return nil;
    if (!level && !slice && layers == 1 && source->levels == 1 &&
        (rn_image_type(source->ttype) == RN_IMAGE_2D || source->ttype == MTLTextureType1D)) return source;
    const MTLTextureType type = rn_texture_1d_type(source->ttype)
        ? (layers > 1 ? MTLTextureType1DArray : MTLTextureType1D)
        : (layers > 1
            ? (source->samples > 1 ? MTLTextureType2DMultisampleArray : MTLTextureType2DArray)
            : (source->samples > 1 ? MTLTextureType2DMultisample : MTLTextureType2D));
    return [source viewWithPixelFormat:source->pf type:type levels:NSMakeRange(level, 1) slices:NSMakeRange(slice, layers) swizzle:NULL];
}

static uint32_t rn_depth_resolve_mode(MTLMultisampleDepthResolveFilter f) {
    switch (f) {
    case MTLMultisampleDepthResolveFilterMin: return 1;
    case MTLMultisampleDepthResolveFilterMax: return 2;
    default: return 0;
    }
}

// The depth and stencil store actions as they stand, turned into the pass's discard flags, resolve target and per-plane resolve modes. Whatever cannot be honoured is recorded in
// `finalProblem` (reported when the encoder ends), never replaced by something near it.
static void rn_apply_depth_store(RNRenderPass *pass) {
    if (!pass || !pass->depthTexture) return;
    pass->finalProblem = nil;
    const MTLStoreAction da = pass->depthStoreAction, sa = pass->stencilStoreAction;
    BOOL (^known)(MTLStoreAction) = ^BOOL(MTLStoreAction a) {
        return a == MTLStoreActionDontCare || a == MTLStoreActionStore || a == MTLStoreActionMultisampleResolve || a == MTLStoreActionStoreAndMultisampleResolve;
    };
    BOOL (^resolves)(MTLStoreAction) = ^BOOL(MTLStoreAction a) { return a == MTLStoreActionMultisampleResolve || a == MTLStoreActionStoreAndMultisampleResolve; };
    const BOOL dStore = pass->hasDepthAttachment && da != MTLStoreActionDontCare && da != MTLStoreActionMultisampleResolve;
    const BOOL sStore = pass->hasStencilAttachment && sa != MTLStoreActionDontCare && sa != MTLStoreActionMultisampleResolve;
    const BOOL dResolve = pass->hasDepthAttachment && resolves(da);
    const BOOL sResolve = pass->hasStencilAttachment && resolves(sa);
    pass->depth.discard = (!dStore && !sStore) ? 1 : 0;
    pass->depth.discard_depth = !dStore ? 1 : 0;
    pass->depth.discard_stencil = !sStore ? 1 : 0;
    pass->splitDepthStore = dStore;
    pass->splitStencilStore = sStore;
    pass->depthResolveTexture = nil;
    pass->depth.resolve = NULL;
    pass->depth.depth_resolve_mode = RN_VK_RESOLVE_NONE;
    pass->depth.stencil_resolve_mode = RN_VK_RESOLVE_NONE;
    if ((pass->hasDepthAttachment && !known(da)) || (pass->hasStencilAttachment && !known(sa))) {
        pass->finalProblem = @"a depth or stencil store action is unknown (not set) or a custom one this plug-in does not implement";
        return;
    }
    const BOOL split = pass->splitDepthTex || pass->splitStencilTex;
    if (split) {
        if (dResolve || sResolve) pass->finalProblem = @"a depth/stencil resolve with separate depth and stencil attachments is not supported";
        else if (pass->depthTexture->samples > 1 && (pass->splitDepthLoad || pass->splitStencilLoad || dStore || sStore))
            pass->finalProblem = @"separate multisampled depth and stencil attachments cannot be loaded or stored through raw copies";
        return;
    }
    if (!dResolve && !sResolve) return;
    if (pass->depthTexture->samples <= 1) { pass->finalProblem = @"a depth/stencil resolve needs a multisampled attachment"; return; }
    if ((dResolve && !pass->depthResolveCandidate) || (sResolve && !pass->stencilResolveCandidate)) {
        pass->finalProblem = @"a depth/stencil plane asks for a resolve and has no resolve texture of its own";
        return;
    }
    if (dResolve && sResolve && !pass->resolveSameTarget) {
        pass->finalProblem = @"resolving depth and stencil into different textures in one pass is not supported";
        return;
    }
    if (dResolve && pass->depthFilter != MTLMultisampleDepthResolveFilterSample0 && pass->depthFilter != MTLMultisampleDepthResolveFilterMin && pass->depthFilter != MTLMultisampleDepthResolveFilterMax) {
        pass->finalProblem = @"an unknown depth resolve filter";
        return;
    }
    if (sResolve) {
        if (pass->stencilFilter == MTLMultisampleStencilResolveFilterDepthResolvedSample) {
            if (pass->hasDepthAttachment && pass->depthFilter != MTLMultisampleDepthResolveFilterSample0) {
                pass->finalProblem = @"the stencil resolve filter DepthResolvedSample needs the depth filter Sample0 (a coupled resolve is not a Vulkan min/max resolve)";
                return;
            }
        } else if (pass->stencilFilter != MTLMultisampleStencilResolveFilterSample0) {
            pass->finalProblem = @"an unknown stencil resolve filter";
            return;
        }
    }
    if (!rn_vk_supports_depth_stencil_resolve(rn_vk_shared())) { pass->finalProblem = @"this device has no depth/stencil resolve"; return; }
    pass->depthResolveTexture = dResolve ? pass->depthResolveCandidate : pass->stencilResolveCandidate;
    pass->depth.resolve = pass->depthResolveTexture->img;
    pass->depth.depth_resolve_mode = dResolve ? rn_depth_resolve_mode(pass->depthFilter) : RN_VK_RESOLVE_NONE;
    pass->depth.stencil_resolve_mode = sResolve ? 0u : RN_VK_RESOLVE_NONE;
}

// Everything wrong with the final state of the attachments, judged once when the encoder ends: unknown or custom store actions of the active colour and depth/stencil
// attachments, resolves without a compatible single-sample target, store action options of an active attachment, and a custom sample position array.
static NSString *rn_final_store_problem(RNRenderPass *pass) {
    const BOOL supportsCustomSamples = rn_vk_supports_sample_locations(rn_vk_shared()) != 0;
    if (pass->hasCustomPositions && !supportsCustomSamples)
        return @"a custom sample position array is not supported";
    for (unsigned i = 0; i < pass->nt && i < 8; i++) {
        RedNaviMTLTexture *t = pass->tex[i];
        if (!t) continue;
        const MTLStoreAction a = pass->colorStoreAction[i];
        if (a != MTLStoreActionDontCare && a != MTLStoreActionStore && a != MTLStoreActionMultisampleResolve && a != MTLStoreActionStoreAndMultisampleResolve)
            return [NSString stringWithFormat:@"colour attachment %u has an unknown or unsupported store action", i];
        const BOOL allowedOpt = (pass->colorOptions[i] == MTLStoreActionOptionNone) ||
            (supportsCustomSamples && pass->colorOptions[i] == MTLStoreActionOptionCustomSamplePositions);
        if (!allowedOpt) return [NSString stringWithFormat:@"colour attachment %u has store action options (custom sample positions are not supported)", i];
        if (a == MTLStoreActionMultisampleResolve || a == MTLStoreActionStoreAndMultisampleResolve) {
            RedNaviMTLTexture *r = pass->resolveCandidate[i];
            if (t->samples <= 1 || !r || r->samples != 1 || r->pf != t->pf || r->w != t->w || r->h != t->h || !t->img || !r->img || rn_vk_image_layers(t->img) != rn_vk_image_layers(r->img))
                return [NSString stringWithFormat:@"colour attachment %u asks for a resolve without a compatible single-sample target", i];
        }
    }
    const BOOL depthOptOk = !pass->hasDepthAttachment || pass->depthOptions == MTLStoreActionOptionNone ||
        (supportsCustomSamples && pass->depthOptions == MTLStoreActionOptionCustomSamplePositions);
    const BOOL stencilOptOk = !pass->hasStencilAttachment || pass->stencilOptions == MTLStoreActionOptionNone ||
        (supportsCustomSamples && pass->stencilOptions == MTLStoreActionOptionCustomSamplePositions);
    if (!depthOptOk || !stencilOptOk)
        return @"depth or stencil store action options (custom sample positions) are not supported";
    return pass->finalProblem;
}

- (id<MTLRenderCommandEncoder>)renderCommandEncoderWithDescriptor:(MTLRenderPassDescriptor *)d {
    if (rn_env_flags()->logBuffers) rn_log("render pass encoder on command buffer %p, thread %p", self, (void *)pthread_self());
    const NSUInteger layers = MAX(1, d.renderTargetArrayLength);
    RNRenderPass *rp = [RNRenderPass new];
    if ([d.visibilityResultBuffer isKindOfClass:[RedNaviMTLBuffer class]])
        rp->visibilityBuffer = (RedNaviMTLBuffer *)d.visibilityResultBuffer;
    for (NSUInteger i = 0; i < 8; i++) {
        MTLRenderPassColorAttachmentDescriptor *ca = d.colorAttachments[i];
        if (!ca.texture) continue;
        rp->tex[i] = rn_attachment_view(ca.texture, ca.level, ca.slice, ca.depthPlane, layers);
        if (!rp->tex[i]) return nil;
        rp->clear[i] = ca.loadAction == MTLLoadActionClear;
        rp->dontCare[i] = ca.loadAction == MTLLoadActionDontCare;
        rp->colorStoreAction[i] = ca.storeAction;
        rp->colorOptions[i] = ca.storeActionOptions;
        rp->store[i] = ca.storeAction != MTLStoreActionDontCare && ca.storeAction != MTLStoreActionMultisampleResolve;
        if (ca.resolveTexture) {
            rp->resolveCandidate[i] = rn_attachment_view(ca.resolveTexture, ca.resolveLevel, ca.resolveSlice, ca.resolveDepthPlane, layers);
            if (!rp->resolveCandidate[i]) return nil;
        }
        if (ca.storeAction == MTLStoreActionMultisampleResolve || ca.storeAction == MTLStoreActionStoreAndMultisampleResolve) {
            rp->resolve[i] = rp->resolveCandidate[i];
            if (!rp->resolve[i]) return nil;
        }
        rp->clearColor[i][0] = (float)ca.clearColor.red; rp->clearColor[i][1] = (float)ca.clearColor.green; rp->clearColor[i][2] = (float)ca.clearColor.blue; rp->clearColor[i][3] = (float)ca.clearColor.alpha;
        rp->nt = (unsigned)i + 1;
    }
    MTLRenderPassDepthAttachmentDescriptor *za = d.depthAttachment;
    MTLRenderPassStencilAttachmentDescriptor *sa = d.stencilAttachment;
    id<MTLTexture> depthTexture = za.texture ?: sa.texture;
    if (!rp->nt && !depthTexture) {
        if (d.renderTargetWidth > 0 && d.renderTargetHeight > 0) {
            if (d.renderTargetWidth > UINT32_MAX || d.renderTargetHeight > UINT32_MAX || d.defaultRasterSampleCount > UINT32_MAX) {
                rn_log("renderCommandEncoder: attachmentless render target size or sample count is too large");
                return nil;
            }
            rp->attachmentlessW = (uint32_t)d.renderTargetWidth;
            rp->attachmentlessH = (uint32_t)d.renderTargetHeight;
            rp->attachmentlessSamples = (uint32_t)MAX(1, d.defaultRasterSampleCount);
        } else {
            rn_log("renderCommandEncoder: no colour, depth, or attachmentless render target size");
            return nil;
        }
    }
    if (depthTexture) {
        rp->hasDepthAttachment = za.texture != nil;
        rp->hasStencilAttachment = sa.texture != nil;
        rp->depthStoreAction = za.storeAction;
        rp->stencilStoreAction = sa.storeAction;
        const BOOL split = za.texture && sa.texture && (za.texture != sa.texture || za.level != sa.level || za.slice != sa.slice || za.depthPlane != sa.depthPlane);
        if (split) {
            RedNaviMTLTexture *zView = rn_attachment_view(za.texture, za.level, za.slice, za.depthPlane, layers);
            RedNaviMTLTexture *sView = rn_attachment_view(sa.texture, sa.level, sa.slice, sa.depthPlane, layers);
            if (!zView || !sView || zView->w != sView->w || zView->h != sView->h || zView->samples != sView->samples) return nil;
            MTLTextureDescriptor *cd = [MTLTextureDescriptor new];
            cd.pixelFormat = MTLPixelFormatDepth32Float_Stencil8;
            cd.width = zView->w; cd.height = zView->h; cd.depth = 1;
            cd.sampleCount = zView->samples;
            cd.arrayLength = layers;
            cd.textureType = layers > 1 ? (zView->samples > 1 ? MTLTextureType2DMultisampleArray : MTLTextureType2DArray)
                                        : (zView->samples > 1 ? MTLTextureType2DMultisample : MTLTextureType2D);
            cd.usage = MTLTextureUsageRenderTarget;
            cd.storageMode = MTLStorageModePrivate;
            rp->depthTexture = [[RedNaviMTLTexture alloc] initWithDevice:dev descriptor:cd];
            if (!rp->depthTexture) return nil;
            rp->splitDepthTex = zView;
            rp->splitStencilTex = sView;
            rp->splitDepthLoad = za.loadAction == MTLLoadActionLoad;
            rp->splitStencilLoad = sa.loadAction == MTLLoadActionLoad;
            rp->splitDepthStore = za.storeAction != MTLStoreActionDontCare;
            rp->splitStencilStore = sa.storeAction != MTLStoreActionDontCare;
            rp->depthLoad = rp->splitDepthLoad || rp->splitStencilLoad;
            rp->depth = (rn_vk_depth_target){
                .image = rp->depthTexture->img,
                .clear_depth = za.loadAction == MTLLoadActionClear,
                .clear_stencil = sa.loadAction == MTLLoadActionClear,
                .depth = (float)za.clearDepth, .stencil = sa.clearStencil,
                .discard = (!rp->splitDepthStore && !rp->splitStencilStore) ? 1 : 0,
                .load_dont_care_depth = za.loadAction == MTLLoadActionDontCare,
                .load_dont_care_stencil = sa.loadAction == MTLLoadActionDontCare,
                .discard_depth = !rp->splitDepthStore ? 1 : 0,
                .discard_stencil = !rp->splitStencilStore ? 1 : 0,
            };
        } else {
            MTLRenderPassAttachmentDescriptor *anchor = za.texture ? (MTLRenderPassAttachmentDescriptor *)za : sa;
            rp->depthTexture = rn_attachment_view(depthTexture, anchor.level, anchor.slice, anchor.depthPlane, layers);
            if (!rp->depthTexture) return nil;
            if (za.texture && za.resolveTexture) {
                rp->depthResolveCandidate = rn_attachment_view(za.resolveTexture, za.resolveLevel, za.resolveSlice, za.resolveDepthPlane, layers);
                if (!rp->depthResolveCandidate) return nil;
            }
            if (sa.texture && sa.resolveTexture) {
                rp->stencilResolveCandidate = rn_attachment_view(sa.resolveTexture, sa.resolveLevel, sa.resolveSlice, sa.resolveDepthPlane, layers);
                if (!rp->stencilResolveCandidate) return nil;
            }
            rp->resolveSameTarget = za.texture && sa.texture && za.resolveTexture && za.resolveTexture == sa.resolveTexture &&
                za.resolveLevel == sa.resolveLevel && za.resolveSlice == sa.resolveSlice && za.resolveDepthPlane == sa.resolveDepthPlane;
            rp->depthLoad = (za.texture && za.loadAction == MTLLoadActionLoad) ||
                            (sa.texture && sa.loadAction == MTLLoadActionLoad);
            const BOOL dStore = za.texture && za.storeAction != MTLStoreActionDontCare && za.storeAction != MTLStoreActionMultisampleResolve;
            const BOOL sStore = sa.texture && sa.storeAction != MTLStoreActionDontCare && sa.storeAction != MTLStoreActionMultisampleResolve;
            rp->depth = (rn_vk_depth_target){
                .image = rp->depthTexture->img,
                .clear_depth = za.texture && za.loadAction == MTLLoadActionClear,
                .clear_stencil = sa.texture && sa.loadAction == MTLLoadActionClear,
                .depth = (float)za.clearDepth, .stencil = sa.clearStencil,
                .discard = (!dStore && !sStore) ? 1 : 0,
                .load_dont_care_depth = !za.texture || za.loadAction == MTLLoadActionDontCare,
                .load_dont_care_stencil = !sa.texture || sa.loadAction == MTLLoadActionDontCare,
                .discard_depth = !dStore ? 1 : 0,
                .discard_stencil = !sStore ? 1 : 0,
                .resolve = rp->depthResolveTexture ? rp->depthResolveTexture->img : NULL,
                .depth_resolve_mode = RN_VK_RESOLVE_NONE,
                .stencil_resolve_mode = RN_VK_RESOLVE_NONE,
            };
        }
        rp->depthFilter = za.depthResolveFilter;
        rp->stencilFilter = sa.stencilResolveFilter;
        rp->depthOptions = za.texture ? za.storeActionOptions : MTLStoreActionOptionNone;
        rp->stencilOptions = sa.texture ? sa.storeActionOptions : MTLStoreActionOptionNone;
        rn_apply_depth_store(rp);
        rp->depthTex = rp->depthTexture;
        rp->clearDepth = rp->depth.clear_depth;
        rp->clearStencil = rp->depth.clear_stencil;
        rp->depthValue = rp->depth.depth;
        rp->stencilValue = rp->depth.stencil;
    }
    if ((rp->nt || rp->depthTexture) && (d.renderTargetWidth > 0 || d.renderTargetHeight > 0)) {
        RedNaviMTLTexture *anchor = nil;
        for (unsigned i = 0; i < rp->nt && !anchor; i++) anchor = rp->tex[i];
        if (!anchor) anchor = rp->depthTexture;
        if (anchor) {
            if (d.renderTargetWidth > 0 && d.renderTargetWidth < anchor->w)
                rp->areaW = (uint32_t)d.renderTargetWidth;
            if (d.renderTargetHeight > 0 && d.renderTargetHeight < anchor->h)
                rp->areaH = (uint32_t)d.renderTargetHeight;
        }
    }
    NSUInteger npos = [d respondsToSelector:@selector(getSamplePositions:count:)] ? [d getSamplePositions:NULL count:0] : 0;
    rp->hasCustomPositions = (npos != 0);
    if (npos > 0 && npos <= 16) {
        MTLSamplePosition pos[16];
        [d getSamplePositions:pos count:npos];
        rp->samplePositionCount = (uint32_t)npos;
        for (NSUInteger si = 0; si < npos; si++) {
            rp->samplePositions[si][0] = pos[si].x;
            rp->samplePositions[si][1] = pos[si].y;
        }
    }
    if ([d respondsToSelector:@selector(rasterizationRateMap)] &&
        [d.rasterizationRateMap isKindOfClass:[RedNaviMTLRasterizationRateMap class]]) {
        rp->vrsRateMap = (RedNaviMTLRasterizationRateMap *)d.rasterizationRateMap;
    }
    if ([d respondsToSelector:@selector(sampleBufferAttachments)]) {
        for (NSUInteger i = 0; i < 4; i++) {
            MTLRenderPassSampleBufferAttachmentDescriptor *sa = d.sampleBufferAttachments[i];
            if (!sa || !sa.sampleBuffer) continue;
            rn_encode_pass_counter_sample(records, sa.sampleBuffer, sa.startOfVertexSampleIndex, NO);
            rn_encode_pass_counter_sample(records, sa.sampleBuffer, sa.startOfFragmentSampleIndex, NO);
            if (sa.endOfVertexSampleIndex != MTLCounterDontSample || sa.endOfFragmentSampleIndex != MTLCounterDontSample) {
                if (!rp->postCounterOps) rp->postCounterOps = [NSMutableArray new];
                rn_encode_pass_counter_sample(rp->postCounterOps, sa.sampleBuffer, sa.endOfVertexSampleIndex, YES);
                rn_encode_pass_counter_sample(rp->postCounterOps, sa.sampleBuffer, sa.endOfFragmentSampleIndex, YES);
            }
        }
    }
    RedNaviMTLRenderCommandEncoder *renderEncoder = [[RedNaviMTLRenderCommandEncoder alloc] initWithCommandBuffer:self pass:rp];
    renderEncoder->info = [self beginEncoderInfo];
    return (id)renderEncoder;
}
- (id<MTLParallelRenderCommandEncoder>)parallelRenderCommandEncoderWithDescriptor:(MTLRenderPassDescriptor *)d {
    RedNaviMTLRenderCommandEncoder *master = (id)[self renderCommandEncoderWithDescriptor:d];
    return master ? (id)[[RedNaviMTLParallelRenderCommandEncoder alloc] initWithMaster:master] : nil;
}
typedef struct {
    rn_vk_draw *dr;
    rn_vk_arg *argArena;
    rn_vk_vbuf (*vbs)[RN_VK_MAX_VERTEX_BINDINGS];
    NSUInteger cap;
    NSUInteger argCap;
} RNPassScratch;

static pthread_key_t rn_pass_scratch_key;
static dispatch_once_t rn_pass_scratch_once;
static void rn_pass_scratch_free(void *ptr) {
    RNPassScratch *s = ptr;
    if (!s) return;
    free(s->dr); free(s->argArena); free(s->vbs);
    free(s);
}
static RNPassScratch *rn_pass_scratch_for(NSUInteger need, NSUInteger needArgs) {
    dispatch_once(&rn_pass_scratch_once, ^{ pthread_key_create(&rn_pass_scratch_key, rn_pass_scratch_free); });
    RNPassScratch *s = pthread_getspecific(rn_pass_scratch_key);
    if (!s) {
        s = calloc(1, sizeof(*s));
        if (!s) return NULL;
        pthread_setspecific(rn_pass_scratch_key, s);
    }
    if (need > s->cap) {
        NSUInteger next = s->cap ? s->cap : 32;
        while (next < need) next *= 2;
        rn_vk_draw *dr = realloc(s->dr, next * sizeof(*dr));
        if (!dr) return NULL;
        s->dr = dr;
        rn_vk_vbuf (*vbs)[RN_VK_MAX_VERTEX_BINDINGS] = realloc(s->vbs, next * sizeof(*vbs));
        if (!vbs) return NULL;
        s->vbs = vbs;
        s->cap = next;
    }
    if (needArgs > s->argCap) {
        NSUInteger nextArgs = s->argCap ? s->argCap : 256;
        while (nextArgs < needArgs) nextArgs *= 2;
        rn_vk_arg *arena = realloc(s->argArena, nextArgs * sizeof(*arena));
        if (!arena) return NULL;
        s->argArena = arena;
        s->argCap = nextArgs;
    }
    return s;
}

static NSString *rn_bind_unified_set0(rn_vk *vk, rn_vk_render_batch *batch,
        RedNaviMTLRenderPipelineState *p, const RNDraw *d,
        const rn_vk_target tg[8], unsigned nt,
        rn_vk_arg outArgs[RN_VK_MAX_BINDINGS], NSMutableArray<NSValue *> *temps);

- (void)runRenderPass:(RNRenderPass *)rp batch:(rn_vk_render_batch *)batch uploads:(NSMutableArray<NSValue *> *)temps legacyScanout:(BOOL)legacyScanout {
    rn_vk *vk = rn_vk_shared();
    const RNEnvFlags *env = rn_env_flags();
    NSUInteger nd = rp->drawCount;
    if (nd > env->maxDraws) nd = env->maxDraws;   // debugging: only the first n draws of every pass
    rn_vk_target tg[8];
    BOOL direct = NO;
    RedNaviMTLTexture *legacyTarget = nil;
    for (unsigned i = 0; i < rp->nt; i++) {
        if (!rp->tex[i]) { tg[i] = (rn_vk_target){0}; continue; }
        tg[i] = (rn_vk_target){rp->tex[i]->img, rp->clear[i], {rp->clearColor[i][0], rp->clearColor[i][1], rp->clearColor[i][2], rp->clearColor[i][3]},
            !rp->store[i], rp->resolve[i] ? rp->resolve[i]->img : NULL, rp->dontCare[i]};
        RedNaviMTLTexture *rt = rp->tex[i]->parent ? rp->tex[i]->parent : rp->tex[i];
        if (legacyScanout && i == 0 && rp->store[i] && rt->displayScan &&
            rp->tex[i]->texel == rt->texel && rn_scanout_image(vk, rt->w, rt->h)) {
            rn_vk_image *vr = rn_display_vram(vk, rt);
            if (vr && rp->tex[i]->pf != rt->pf) { @synchronized ([RedNaviMTLTexture class]) { vr = rn_vram_as(vk, vr, rp->tex[i]->pf); } }
            if (vr) { tg[i].image = vr; direct = YES; legacyTarget = rt; }
        }
    }
    if (env->logDraws)
        for (unsigned i = 0; i < rp->nt; i++) if (rp->tex[i]) rn_log("pass: target %u %lux%lu/%lu %s %s clear (%.2f %.2f %.2f %.2f), %lu draws", i, (unsigned long)rp->tex[i]->w, (unsigned long)rp->tex[i]->h, (unsigned long)rp->tex[i]->pf, rp->tex[i]->parent ? "view" : "texture", rp->clear[i] ? "with" : "no", rp->clearColor[i][0], rp->clearColor[i][1], rp->clearColor[i][2], rp->clearColor[i][3], (unsigned long)nd);
    const NSUInteger na = nd ? nd : 1;               // a pass without draws still runs: its clears are done
    // Tightly pack per-draw descriptor args into one contiguous arena so high-draw passes stay in L1/L2 cache.
    NSUInteger needArgs = 1;
    if (rp->singlePsoValid && rp->singlePso && nd) {
        RedNaviMTLRenderPipelineState *__unsafe_unretained p = rp->singlePso;
        unsigned cntPerDraw = 0;
        for (int s = 0; s < 2; s++)
            for (unsigned i = 0; i < p->n[s]; i++)
                cntPerDraw += p->count[s][i] ? p->count[s][i] : 1u;
        needArgs += (NSUInteger)cntPerDraw * nd;
    } else {
        RedNaviMTLRenderPipelineState *__unsafe_unretained cntPso = nil;
        unsigned cntPerDraw = 0;
        for (NSUInteger k = 0; k < nd; k++) {
            RedNaviMTLRenderPipelineState *__unsafe_unretained p = rp->draws[k].pso;
            if (!p) continue;
            if (p != cntPso) {
                cntPso = p;
                cntPerDraw = 0;
                for (int s = 0; s < 2; s++)
                    for (unsigned i = 0; i < p->n[s]; i++)
                        cntPerDraw += p->count[s][i] ? p->count[s][i] : 1u;
            }
            needArgs += cntPerDraw;
        }
    }
    RNPassScratch *scratch = rn_pass_scratch_for(na, needArgs);
    rn_vk_draw *dr = scratch ? scratch->dr : NULL;
    rn_vk_arg *argArena = scratch ? scratch->argArena : NULL;
    rn_vk_vbuf (*vbs)[RN_VK_MAX_VERTEX_BINDINGS] = scratch ? scratch->vbs : NULL;
    {   // /Users/Shared/rednavi-probe-display: what the render passes into display-sized surfaces are (which one CoreDisplay's final pass is), the first few of each kind
        static unsigned said; struct stat pst;
        if (said < 14 && rp->tex[0] && rp->tex[0]->surf && rp->tex[0]->w == 1920 && rp->tex[0]->h == 1080 && rn_diag && stat("/Users/Shared/rednavi-probe-display", &pst) == 0) {
            said++;
            CFDictionaryRef props = IOSurfaceCopyAllValues(rp->tex[0]->surf);
            NSString *pd = props ? [(__bridge NSDictionary *)props description] : @"-";
            rn_log("display-sized pass: IOSurface %u, %lu targets, %lu draws, first draw %s / %s, properties %s", (unsigned)IOSurfaceGetID(rp->tex[0]->surf), (unsigned long)rp->nt, (unsigned long)nd,
                   nd && rp->draws[0].pso ? rp->draws[0].pso->names[0].UTF8String : "-", nd && rp->draws[0].pso ? rp->draws[0].pso->names[1].UTF8String : "-", [[pd stringByReplacingOccurrencesOfString:@"\n" withString:@" "] UTF8String]);
            if (props) CFRelease(props);
        }
    }
    // /Users/Shared/rednavi-logdraws (looked at on every pass, so it can be made and removed while the client runs): the draws of the passes into display surfaces, with their buffers
    BOOL logPass = NO;
    if (direct) { static _Atomic unsigned budget; struct stat lst; if (rn_diag && stat("/Users/Shared/rednavi-logdraws", &lst) == 0) { if (atomic_fetch_add(&budget, 1) < 400) { logPass = YES; rn_log("logdraws: pass into IOSurface %u, %lu draws, clear %d", rp->tex[0]->surf ? (unsigned)IOSurfaceGetID(rp->tex[0]->surf) : (rp->tex[0]->parent && rp->tex[0]->parent->surf ? (unsigned)IOSurfaceGetID(rp->tex[0]->parent->surf) : 0u), (unsigned long)nd, rp->clear[0]); } } else atomic_store(&budget, 0); }
    NSString *bad = (dr && argArena && vbs) ? nil : @"out of memory";
    const NSUInteger timestampCount = rp->timestamps.count;
    rn_vk_render_timestamp *timestamps = timestampCount && timestampCount <= UINT32_MAX
        ? calloc(timestampCount, sizeof(*timestamps)) : NULL;
    if (timestampCount && !timestamps) bad = @"out of memory for render timestamps";
    for (NSUInteger i = 0; timestamps && i < timestampCount; i++) {
        RNRenderTimestamp *ts = rp->timestamps[i];
        timestamps[i] = (rn_vk_render_timestamp){
            .buffer = ts->buffer->b, .offset = ts->offset, .after_draws = ts->afterDraws, .stage = ts->stage,
        };
    }
    NSUInteger nextTimestamp = 0;
    NSUInteger ndr = 0;                                  // the draws that are run: a draw that cannot be run is skipped and the rest of the pass is run
    BOOL barrierBefore = NO;
    const BOOL dynRenderState = vk && rn_vk_supports_dynamic_render_state(vk);
    const RNDraw *prevPipeDraw = NULL;
    rn_vk_render *prevPipeR = NULL;
    RedNaviMTLRenderPipelineState *__unsafe_unretained argCountPso = nil;
    unsigned vArgCount = 0, fArgCount = 0;
    BOOL pHasAttachInput = NO;
    RedNaviMTLRenderPipelineState *__unsafe_unretained prevStagePso[2] = {nil, nil};
    uint32_t prevStageGen[2] = {0, 0};
    rn_vk_arg *prevStageArgs[2] = {NULL, NULL};
    NSUInteger argPos = 0;
    RNUploadCache uploadCache = {0};
    for (NSUInteger k = 0; k < nd && !bad; k++) {
        while (nextTimestamp < timestampCount && timestamps[nextTimestamp].after_draws == k)
            timestamps[nextTimestamp++].after_draws = (uint32_t)ndr;
        const RNDraw *d = &rp->draws[k];
        barrierBefore |= d->barrierBefore;
        RedNaviMTLRenderPipelineState *__unsafe_unretained p = d->pso;
        if (!p) continue; // an empty ICB slot still advances the timestamp position
        if (env->logDraws) {
            char tb[400] = ""; int o = 0;
            RedNaviMTLTexture *target = rp->tex[0];
            for (int st = 0; st < 2; st++) for (int i = 0; i < RN_MTL_MAX_TEXTURES; i++) if (((d->texMask[st] >> i) & 1ull) && d->texs[st][i] && o < 380) {
                RedNaviMTLTexture *texture = d->texs[st][i];
                BOOL matches = target && (texture == target || texture->parent == target || target->parent == texture);
                o += snprintf(tb + o, sizeof(tb) - o, " %c%d=%lux%lu/%lu%s", st ? 'f' : 'v', i, (unsigned long)texture->w, (unsigned long)texture->h, (unsigned long)texture->pf, matches ? "(=target)" : "");
            }
            rn_log("draw %lu: %s + %s, prim %u, %u vertices%s, blend %d, viewport %d (%g %g %g %g) scissor %d (%u %u %u %u) cull %d, textures:%s", (unsigned long)k, p->names[0].UTF8String, p->names[1].UTF8String, d->prim, d->vertexCount, d->indexBuf ? " (indexed)" : "", p->blend[0].enabled, d->hasViewport, d->viewport[0], d->viewport[1], d->viewport[2], d->viewport[3], d->hasScissor, (unsigned)d->scissor[0], (unsigned)d->scissor[1], (unsigned)d->scissor[2], (unsigned)d->scissor[3], (int)d->cull, tb);
        }
        if (env->logBuffers && k < RN_LOG_DRAWS_MAX) { // debugging: what is bound at every buffer index, with the first bytes (the first draws of the pass: the dump of one draw is a kilobyte)
            for (int st = 0; st < 2; st++) for (int i = 0; i < RN_MTL_MAX_BUFFERS; i++) {
                const uint8_t *bp = NULL; NSUInteger len = 0;
                if (((d->bufMask[st] >> i) & 1u) && d->bufs[st][i]) { const uint8_t *raw = rn_vk_buffer_contents(d->bufs[st][i]->b); if (raw) { bp = raw + d->offs[st][i]; len = d->bufs[st][i]->len - d->offs[st][i]; } }
                else if (((d->bytesMask[st] >> i) & 1u) && d->bytesPtr[st][i]) { bp = d->bytesPtr[st][i]; len = d->bytesLen[st][i]; }
                if (!bp) continue;
                char hx[400] = ""; for (NSUInteger j = 0; j < len && j < 96; j++) snprintf(hx + 2 * j + j / 4, 4, "%02x ", bp[j]);
                char *sp; while ((sp = strchr(hx, ' '))) *sp = '_';
                rn_log("  %c buffer %d (offset %lu, %lu bytes left, %s): %s", st ? 'f' : 'v', i, (unsigned long)d->offs[st][i], (unsigned long)len, ((d->bufMask[st] >> i) & 1u) && d->bufs[st][i] ? "buffer" : "setBytes", hx);
            }
        }
        if (logPass || (rn_diag && env->logDraws)) {
            char tb[400] = ""; int o = 0;
            RedNaviMTLTexture *target = rp->tex[0];
            for (int st = 0; st < 2; st++) for (int i = 0; i < RN_MTL_SLOTS; i++) if (((d->texMask[st] >> i) & 1ull) && d->texs[st][i] && o < 380) {
                RedNaviMTLTexture *t = d->texs[st][i];
                const BOOL matches = target && (t == target || t->parent == target || t == target->parent);
                o += snprintf(tb + o, sizeof(tb) - o, " %c%d=%lux%lu/%lu%s", st ? 'f' : 'v', i, (unsigned long)t->w, (unsigned long)t->h, (unsigned long)t->pf, matches ? "(=target)" : "");
            }
            char vl[200] = ""; int vo = 0;
            for (unsigned q = 0; q < p->nvattr && vo < 180; q++) vo += snprintf(vl + vo, sizeof(vl) - vo, " a%u=b%u+%u/f%u", p->vattr[q].location, p->vattr[q].binding, p->vattr[q].offset, p->vattr[q].format);
            for (unsigned q = 0; q < p->nvlayout && vo < 180; q++) vo += snprintf(vl + vo, sizeof(vl) - vo, " b%u:%u%s", p->vlayout[q].binding, p->vlayout[q].stride, p->vlayout[q].per_instance ? "i" : "v");
            rn_log("draw %lu: base instance %u, vertex input:%s", (unsigned long)k, d->baseInstance, vl);
            if (env->logArrays && (d->texMask[0] & 1ull) && d->texs[0][0] && d->texs[0][0]->texel == 4) {      // debugging: the first texels of vertex texture 0
                const uint32_t *tv = (const uint32_t *)rn_vk_image_staging(d->texs[0][0]->img); char tx[300] = ""; int to = 0;
                for (unsigned q = 0; q < 24 && q < d->texs[0][0]->w * d->texs[0][0]->h && to < 280; q++) to += snprintf(tx + to, sizeof(tx) - to, " %x", tv[q]);
                rn_log("draw %lu: vertex texture 0 (%lux%lu type %ld):%s", (unsigned long)k, (unsigned long)d->texs[0][0]->w, (unsigned long)d->texs[0][0]->h, (long)d->texs[0][0]->ttype, tx);
            }
            rn_log("draw %lu: pso %p %s + %s, prim %u, %u vertices from %u x %u instances%s, blend %d, viewport %d (%g %g %g %g) scissor %d (%u %u %u %u) cull %d, textures:%s", (unsigned long)k, p, p->names[0].UTF8String, p->names[1].UTF8String, d->prim, d->vertexCount, d->vertexStart, d->instanceCount, d->indexBuf ? " (indexed)" : "", p->blend[0].enabled, d->hasViewport, d->viewport[0], d->viewport[1], d->viewport[2], d->viewport[3], d->hasScissor, (unsigned)d->scissor[0], (unsigned)d->scissor[1], (unsigned)d->scissor[2], (unsigned)d->scissor[3], (int)d->cull, tb);
        }
        if (logPass && d->indexBuf && rn_vk_buffer_contents(d->indexBuf->b)) {                                    // the indices of the draw, as the card will read them
            const uint8_t *ip = (const uint8_t *)rn_vk_buffer_contents(d->indexBuf->b) + d->indexOffset;
            const unsigned isz = d->index32 ? 4 : 2;
            char ix[200] = ""; int io = 0;
            for (unsigned j = 0; j < d->vertexCount && j < 12 && io < 180; j++) { unsigned v = isz == 4 ? ((const uint32_t *)ip)[j] : ((const uint16_t *)ip)[j]; io += snprintf(ix + io, sizeof(ix) - io, " %u", v); }
            rn_log("  indices (%s, offset %llu, buffer %lu bytes):%s", d->index32 ? "uint32" : "uint16", (unsigned long long)d->indexOffset, (unsigned long)d->indexBuf->len, ix);
        }
        if (logPass || (rn_diag && env->logBuffers)) {                       // debugging: what is bound at every buffer index, with the first bytes
            for (int st = 0; st < 2; st++) for (int i = 0; i < RN_MTL_SLOTS; i++) {
                const uint8_t *bp = NULL; NSUInteger len = 0;
                if (((d->bufMask[st] >> i) & 1u) && d->bufs[st][i]) { const uint8_t *raw = rn_vk_buffer_contents(d->bufs[st][i]->b); if (raw) { bp = raw + d->offs[st][i]; len = d->bufs[st][i]->len - d->offs[st][i]; } }
                else if (((d->bytesMask[st] >> i) & 1u) && d->bytesPtr[st][i]) { bp = d->bytesPtr[st][i]; len = d->bytesLen[st][i]; }
                if (!bp) continue;
                char hx[400] = ""; for (NSUInteger j = 0; j < len && j < 96; j++) snprintf(hx + 2 * j + j / 4, 4, "%02x ", bp[j]);
                char *sp; while ((sp = strchr(hx, ' '))) *sp = '_';
                rn_log("  %c buffer %d (offset %lu, %lu bytes left, %s): %s", st ? 'f' : 'v', i, (unsigned long)d->offs[st][i], (unsigned long)len, ((d->bufMask[st] >> i) & 1u) && d->bufs[st][i] ? "buffer" : "setBytes", hx);
            }
        }
        // A draw that cannot be run is skipped and the rest of the pass is run: a draw of the compositor that this plug-in cannot do is not a
        // reason to throw the whole frame away.
        rn_vk_render *r = d->resolvedPipe;
        if (!r) {
            if (prevPipeDraw && prevPipeR && d->pso == prevPipeDraw->pso && d->prim == prevPipeDraw->prim &&
                d->isMesh == prevPipeDraw->isMesh &&
                (!d->pso->isMesh || (memcmp(d->objLocal, prevPipeDraw->objLocal, sizeof(d->objLocal)) == 0 &&
                                     memcmp(d->meshLocal, prevPipeDraw->meshLocal, sizeof(d->meshLocal)) == 0)) &&
                d->depthClamp == prevPipeDraw->depthClamp && d->polygonLine == prevPipeDraw->polygonLine &&
                d->provokingLast == prevPipeDraw->provokingLast && d->vstrideMask == prevPipeDraw->vstrideMask &&
                d->hasDepthBounds == prevPipeDraw->hasDepthBounds &&
                (!d->hasDepthBounds || (d->depthBounds[0] == prevPipeDraw->depthBounds[0] && d->depthBounds[1] == prevPipeDraw->depthBounds[1])) &&
                d->colorAttachmentMapping == prevPipeDraw->colorAttachmentMapping &&
                (d->nviewports > 1 || d->nscissors > 1) == (prevPipeDraw->nviewports > 1 || prevPipeDraw->nscissors > 1) &&
                (dynRenderState || (d->cull == prevPipeDraw->cull && d->clockwise == prevPipeDraw->clockwise &&
                    memcmp(&d->depth, &prevPipeDraw->depth, sizeof(d->depth)) == 0))) {
                r = prevPipeR;
            } else {
                r = rn_render_pipeline_for_draw(rp, d);
                prevPipeDraw = d;
                prevPipeR = r;
            }
        }
        if (!r) {
            if (d->colorAttachmentMapping & RN_DRAW_MAPPED_COLORS) {
                const char *detail = rn_vk_last_error(vk);
                bad = [NSString stringWithFormat:@"mapped render pipeline rejected draw %lu%s%s",
                    (unsigned long)k, detail && *detail ? ". " : "", detail ?: ""];
                break;
            }
            rn_log("draw %lu is skipped: %s", (unsigned long)k, (p->dead ? @"the pipeline could not be built" : [NSString stringWithFormat:@"RADV has no pipeline for primitive type %u", d->prim]).UTF8String);
            continue;
        }
        if (p != argCountPso) {
            argCountPso = p;
            vArgCount = 0;
            fArgCount = 0;
            pHasAttachInput = NO;
            for (unsigned i = 0; i < p->n[0]; i++) vArgCount += p->count[0][i] ? p->count[0][i] : 1u;
            for (unsigned i = 0; i < p->n[1]; i++) {
                fArgCount += p->count[1][i] ? p->count[1][i] : 1u;
                const unsigned fk = p->kind[1][i] & 0xff;
                if (fk == RN_AIR_COLOR_INPUT || fk == RN_VK_TILE_ATTACHMENT) pHasAttachInput = YES;
            }
        }
        const BOOL reuseV = !p->isTess && !p->isMesh && d->stageBindGen[0] != 0u &&
            p == prevStagePso[0] && d->stageBindGen[0] == prevStageGen[0] && prevStageArgs[0] != NULL;
        const BOOL reuseF = !p->isTess && !p->isMesh && !pHasAttachInput && d->stageBindGen[1] != 0u &&
            p == prevStagePso[1] && d->stageBindGen[1] == prevStageGen[1] && prevStageArgs[1] != NULL;
        const unsigned vAlloc = reuseV ? 0u : vArgCount;
        const unsigned fAlloc = reuseF ? 0u : fArgCount;
        rn_vk_arg *vArgs = reuseV ? prevStageArgs[0] : (argArena + argPos);
        rn_vk_arg *fArgs = reuseF ? prevStageArgs[1] : (argArena + argPos + vAlloc);
        NSString *why = nil;
        if (p->isTess || p->isMesh) {
            why = rn_bind_unified_set0(vk, batch, p, d, tg, rp->nt, vArgs, temps);
        } else {
            if (!reuseV) {
                why = rn_bind_args(vk, batch, p->n[0], p->kind[0], p->mi[0], p->count[0],
                    d->bufMask[0], d->bytesMask[0], d->texMask[0], d->sampMask[0], d->accelMask[0],
                    d->bufs[0], d->offs[0], d->bytesPtr[0], d->bytesLen[0], d->texs[0], d->samps[0],
                    (id __unsafe_unretained const *)d->accels[0],
                    d->hasSampLod[0], d->sampLodMin[0], d->sampLodMax[0], vArgs, temps, NULL, &uploadCache);
            }
            if (!why && !reuseF) {
                why = rn_bind_args(vk, batch, p->n[1], p->kind[1], p->mi[1], p->count[1],
                    d->bufMask[1], d->bytesMask[1], d->texMask[1], d->sampMask[1], d->accelMask[1],
                    d->bufs[1], d->offs[1], d->bytesPtr[1], d->bytesLen[1], d->texs[1], d->samps[1],
                    (id __unsafe_unretained const *)d->accels[1],
                    d->hasSampLod[1], d->sampLodMin[1], d->sampLodMax[1], fArgs, temps, NULL, &uploadCache);
            }
        }
        if (pHasAttachInput) for (unsigned i = 0, aip = 0; !why && i < p->n[1]; aip += p->count[1][i] ? p->count[1][i] : 1, i++) { // [[color(n)]] inputs read the pass's render target n; `fArgs` is per element
            const unsigned fk = p->kind[1][i] & 0xff;
            if (fk == RN_AIR_COLOR_INPUT) {
                const unsigned m = p->mi[1][i];
                if (!env->framebufferFetch)
                    why = [NSString stringWithFormat:@"the fragment function reads colour attachment %u (set RN_MTL_FRAMEBUFFER_FETCH=1 to enable)", m];
                else if (!rn_vk_supports_ordered_fetch(vk))
                    why = [NSString stringWithFormat:@"the fragment function reads colour attachment %u, and this device cannot order framebuffer fetch inside a draw", m];
                else if (m >= rp->nt || !tg[m].image)
                    bad = [NSString stringWithFormat:@"the fragment function reads colour attachment %u, the pass has %u", m, rp->nt];
                else fArgs[aip].image = tg[m].image;
            } else if (fk == RN_VK_TILE_ATTACHMENT) {
                const unsigned m = p->mi[1][i];
                if (m >= rp->nt || !tg[m].image)
                    why = [NSString stringWithFormat:@"the fragment function reads tile colour attachment %u, the pass has %u", m, rp->nt];
                else fArgs[aip].image = tg[m].image;
            }
        }
        if (!why && d->indexBuf) {                                          // an index buffer whose offset is beyond it cannot be bound
            const uint64_t ilen = d->indexBuf->b ? rn_vk_buffer_length(d->indexBuf->b) : 0;
            if (!d->indexBuf->b) why = @"the index buffer has no memory of its own";
            else if (d->indexOffset >= ilen) why = [NSString stringWithFormat:@"the index buffer has the offset %lu, which is beyond its %lu bytes", (unsigned long)d->indexOffset, (unsigned long)ilen];
        }
        for (unsigned i = 0; !why && i < p->nvlayout; i++) {              // vertex buffers of the vertex descriptor, by buffer index
            const unsigned bi = p->vlayout[i].binding;
            if (bi < RN_MTL_MAX_BUFFERS && ((d->bufMask[0] >> bi) & 1u) && d->bufs[0][bi]) { vbs[ndr][bi] = (rn_vk_vbuf){d->bufs[0][bi]->b, d->offs[0][bi]}; continue; }
            if (bi < RN_MTL_MAX_BUFFERS && ((d->bytesMask[0] >> bi) & 1u) && d->bytesPtr[0][bi]) {
                rn_vk_buffer *buffer = NULL;
                uint64_t offset = 0;
                if (batch) {
                    if (!rn_vk_render_batch_upload(batch, d->bytesPtr[0][bi], d->bytesLen[0][bi], 16, &buffer, &offset)) {
                        why = @"no memory for vertex data";
                        break;
                    }
                } else {
                    buffer = rn_upload_bytes_raw(vk, d->bytesPtr[0][bi], d->bytesLen[0][bi], temps);
                    if (!buffer) { why = @"no memory for vertex data"; break; }
                }
                vbs[ndr][bi] = (rn_vk_vbuf){buffer, offset};
                continue;
            }
            why = [NSString stringWithFormat:@"no vertex buffer bound at index %u", bi];
        }
        if (why) {
            rn_log("draw %lu is skipped: %s", (unsigned long)k, why.UTF8String);
            continue;
        }
        rn_vk_draw *out = &dr[ndr];
        out->pipe = r;
        out->vbufs = vbs[ndr];
        out->vargs = vArgs;
        out->fargs = fArgs;
        argPos += (NSUInteger)vAlloc + fAlloc;
        if (!p->isTess && !p->isMesh) {
            if (d->stageBindGen[0]) { prevStagePso[0] = p; prevStageGen[0] = d->stageBindGen[0]; prevStageArgs[0] = vArgs; }
            if (d->stageBindGen[1] && !pHasAttachInput) { prevStagePso[1] = p; prevStageGen[1] = d->stageBindGen[1]; prevStageArgs[1] = fArgs; }
        } else {
            prevStagePso[0] = prevStagePso[1] = nil;
            prevStageGen[0] = prevStageGen[1] = 0;
            prevStageArgs[0] = prevStageArgs[1] = NULL;
        }
        out->has_blend_color = d->hasBlendColor;
        out->has_viewport = d->hasViewport;
        out->has_scissor = d->hasScissor;
        out->nviewports = d->nviewports;
        out->nscissors = d->nscissors;
        out->first_vertex = d->vertexStart;
        out->vertex_count = d->vertexCount;
        out->instance_count = d->instanceCount;
        out->first_instance = d->baseInstance;
        out->has_depth_bounds = d->hasDepthBounds ? 1 : 0;
        out->depth_bounds[0] = d->depthBounds[0];
        out->depth_bounds[1] = d->depthBounds[1];
        out->visibility_mode = d->visibilityMode;
        out->visibility_offset = d->visibilityOffset;
        out->has_dyn_state = 1;
        out->dyn_topology = (uint8_t)d->prim;
        out->dyn_cull_mode = (uint8_t)d->cull;
        out->dyn_front_cw = d->clockwise ? 1 : 0;
        out->dyn_depth_clamp = d->depthClamp ? 1 : 0;
        out->dyn_polygon_line = d->polygonLine ? 1 : 0;
        out->dyn_provoking_last = d->provokingLast ? 1 : 0;
        // Metal tessellation shaders translated by rn-air2spirv always compile TCS with
        // Vulkan IA patch_control_points = 1 (one dummy vertex per patch matching
        // vkCmdDraw(patchCount)), while Metal's numberOfPatchControlPoints travels in the
        // tessellation push constant. Keep dyn_patch_control_points = 0 so Vulkan IA stays
        // at pipe->patchControlPoints instead of dividing patchCount by numberOfPatchControlPoints.
        out->dyn_patch_control_points = 0;
        out->dyn_depth = d->depth;
        out->is_mesh = (p->isMesh || d->isMesh) ? 1 : 0;
        out->mesh_groups[0] = d->meshGroups[0];
        out->mesh_groups[1] = d->meshGroups[1];
        out->mesh_groups[2] = d->meshGroups[2];
        out->is_tess = (p->isTess || d->isTess) ? 1 : 0;
        out->tess_factor_offset = (uint32_t)d->tessFactorOff;
        out->tess_factor_stride = d->tessFactorStride;
        out->tess_factor_scale = d->tessFactorScale;
        out->patch_index_offset = (uint32_t)d->patchIndexOff;
        out->patch_index_bound = d->patchIndexBound;
        out->ctrl_pt_index_offset = (uint32_t)d->ctrlPtIndexOff;
        if (d->indexBuf) {
            out->index_buffer = d->indexBuf->b;
            out->index_offset = d->indexOffset;
            out->index32 = d->index32;
            out->base_vertex = d->baseVertex;
            out->index_length = d->indirect ? d->indexLength : 0;
        } else {
            out->index_buffer = NULL;
            out->index_offset = 0;
            out->index32 = 0;
            out->base_vertex = 0;
            out->index_length = 0;
        }
        if (d->indirect) {
            out->indirect_buffer = d->indirect->b;
            out->indirect_offset = d->indirectOffset;
            out->index_length = d->indexLength;
            out->requires_indirect_first_instance = d->requiresIndirectFirstInstance;
        } else {
            out->indirect_buffer = NULL;
            out->indirect_offset = 0;
            out->requires_indirect_first_instance = 0;
        }
        if (d->hasBlendColor) memcpy(out->blend_color, d->blendColor, sizeof(out->blend_color));
        if (d->hasViewport) memcpy(out->viewport, d->viewport, sizeof(out->viewport));
        if (d->hasScissor) memcpy(out->scissor, d->scissor, sizeof(out->scissor));
        if (d->nviewports > 1 && d->extraViewports) {
            const uint32_t nv = MIN(d->nviewports, (uint32_t)RN_VK_MAX_VIEWPORTS);
            memcpy(out->viewports, d->extraViewports, nv * sizeof(out->viewports[0]));
        } else if (d->nviewports == 1) {
            memcpy(out->viewports[0], d->viewport, sizeof(out->viewports[0]));
        }
        if (d->nscissors > 1 && d->extraScissors) {
            const uint32_t ns = MIN(d->nscissors, (uint32_t)RN_VK_MAX_VIEWPORTS);
            memcpy(out->scissors, d->extraScissors, ns * sizeof(out->scissors[0]));
        } else if (d->nscissors == 1) {
            memcpy(out->scissors[0], d->scissor, sizeof(out->scissors[0]));
        }
        if (d->vstrideMask || p->dynamicVstride) {
            memset(out->has_vstride, 0, sizeof(out->has_vstride));
            for (uint32_t m = d->vstrideMask; m; m &= m - 1) {
                const unsigned bi = (unsigned)__builtin_ctz(m);
                if (bi < RN_VK_MAX_VERTEX_BINDINGS && bi < RN_MTL_MAX_BUFFERS) {
                    out->has_vstride[bi] = 1;
                    out->vstrides[bi] = d->vstrides[bi];
                }
            }
        }
        memcpy(out->stencil_ref, d->stencilRef, sizeof(out->stencil_ref));
        memcpy(out->depth_bias, d->depthBias, sizeof(out->depth_bias));
        out->barrier_before = barrierBefore;
        barrierBefore = NO;
        ndr++;
    }
    // The render backend sees only the draws that survived pipeline/binding
    // validation. Markers after the final draw (including clipped draws) use
    // the final encoded draw count.
    while (timestamps && nextTimestamp < timestampCount)
        timestamps[nextTimestamp++].after_draws = (uint32_t)ndr;
    // Split depth/stencil pre-copy: load separate depth & stencil textures into the combined D32S8 scratch image before the pass, every layer; a failed copy fails the pass.
    if (!bad && rp->depthTexture && (rp->splitDepthTex || rp->splitStencilTex)) {
        NSString *copyWhy = nil;
        if (rp->splitDepthTex && rp->splitDepthLoad && !rn_copy_split_plane(vk, batch, temps, rp->splitDepthTex, rp->depthTexture, RN_VK_BLIT_ASPECT_DEPTH, &copyWhy)) bad = copyWhy;
        if (!bad && rp->splitStencilTex && rp->splitStencilLoad && !rn_copy_split_plane(vk, batch, temps, rp->splitStencilTex, rp->depthTexture, RN_VK_BLIT_ASPECT_STENCIL, &copyWhy)) bad = copyWhy;
    }
    rn_vk_pass_extra extra = {
        .visibility_buffer = rp->visibilityBuffer ? rp->visibilityBuffer->b : NULL,
        .visibility_policy = rp->visibilityPolicy,
        .attachmentless_w = rp->attachmentlessW,
        .attachmentless_h = rp->attachmentlessH,
        .attachmentless_samples = rp->attachmentlessSamples,
        .timestamps = timestamps,
        .timestamp_count = (uint32_t)timestampCount,
        .sample_position_count = rp->samplePositionCount,
        .shading_rate_size = {
            rp->vrsRateMap ? rp->vrsRateMap->coarseRate[0] : 1u,
            rp->vrsRateMap ? rp->vrsRateMap->coarseRate[1] : 1u,
        },
        .shading_rate_image = rp->vrsRateMap ? rp->vrsRateMap->vrsImage : NULL,
        .render_area_w = rp->areaW,
        .render_area_h = rp->areaH,
    };
    if (rp->areaW || rp->areaH) {
        for (unsigned i = 0; i < rp->nt; i++) {
            tg[i].area_w = rp->areaW;
            tg[i].area_h = rp->areaH;
        }
    }
    if (rp->samplePositionCount)
        memcpy(extra.sample_positions, rp->samplePositions, sizeof(extra.sample_positions));
    int rc = bad ? -1 : rn_vk_render_pass_ex(batch, tg, rp->nt, rp->depthTexture ? &rp->depth : NULL, &extra, dr, (unsigned)ndr);
    free(timestamps);
    // Split depth/stencil post-copy: write the combined D32S8 planes back to the separate depth and stencil textures, every layer.
    if (!rc && !bad && rp->depthTexture && (rp->splitDepthTex || rp->splitStencilTex)) {
        NSString *copyWhy = nil;
        if (rp->splitDepthTex && rp->splitDepthStore && !rn_copy_split_plane(vk, batch, temps, rp->depthTexture, rp->splitDepthTex, RN_VK_BLIT_ASPECT_DEPTH, &copyWhy)) bad = copyWhy;
        if (!bad && rp->splitStencilTex && rp->splitStencilStore && !rn_copy_split_plane(vk, batch, temps, rp->depthTexture, rp->splitStencilTex, RN_VK_BLIT_ASPECT_STENCIL, &copyWhy)) bad = copyWhy;
    }
    if (!rc && legacyTarget) legacyFrame = legacyTarget;
    if (rc && !bad) rn_log("the render pass was refused: %s", rn_vk_last_error(vk));
    if (bad) [self fail:bad];
    else if (rc == 4) [self fail:@"a buffer offset is not a multiple of the storage buffer offset alignment, or beyond the buffer"];
    else if (rc == 5) {
        const char *detail = rn_vk_last_error(vk);
        [self fail:detail && *detail ? [NSString stringWithFormat:@"render pass refused: %s", detail] : @"the render pipeline does not match the pass"];
    }
    else if (rc == 6) [self fail:@"a resource of the render pipeline is missing or cannot be used as bound"];
    else if (rc) [self fail:[NSString stringWithFormat:@"render pass failed (%d)", rc]];
}
- (void)finishRenderBatch:(rn_vk_render_batch *)batch uploads:(NSMutableArray<NSValue *> *)uploads {
    const int rc = rn_vk_render_batch_finish(batch);
    rn_finish_uploads(rn_vk_shared(), uploads, rc == 0);
    [uploads removeAllObjects];
    if (rc && st != MTLCommandBufferStatusError) [self fail:[NSString stringWithFormat:@"render submission failed (%d)", rc]];
}
- (void)dumpRenderTarget:(RNRenderPass *)rp directory:(const char *)dir {
    if (rp->nt && rp->tex[0] && rp->tex[0]->texel == 4 && rp->store[0]) {
        static unsigned seq;
        RedNaviMTLTexture *t = rp->tex[0];
        if (!rn_vk_image_sync_to_host(rn_vk_shared(), t->img)) return;
        const uint8_t *src = rn_vk_image_staging(t->img);
        if (!src) return;
        const size_t n = t->w * t->h;
        uint8_t *px = malloc(n * 4);
        for (size_t i = 0; i < n; i++) {                                // to RGBA; BGRA8 formats (80, 81) are swapped
            const BOOL bgra = t->pf == MTLPixelFormatBGRA8Unorm || t->pf == MTLPixelFormatBGRA8Unorm_sRGB;
            px[4 * i] = src[4 * i + (bgra ? 2 : 0)]; px[4 * i + 1] = src[4 * i + 1]; px[4 * i + 2] = src[4 * i + (bgra ? 0 : 2)]; px[4 * i + 3] = src[4 * i + 3];
        }
        CGColorSpaceRef cs = CGColorSpaceCreateDeviceRGB();
        CGDataProviderRef dp = CGDataProviderCreateWithData(NULL, px, n * 4, NULL);
        CGImageRef im = CGImageCreate(t->w, t->h, 8, 32, t->w * 4, cs, kCGImageAlphaLast | kCGBitmapByteOrderDefault, dp, NULL, false, kCGRenderingIntentDefault);
        NSString *path = [NSString stringWithFormat:@"%s/pass%02u_%lux%lu.png", dir, seq++, (unsigned long)t->w, (unsigned long)t->h];
        CGImageDestinationRef dst = CGImageDestinationCreateWithURL((__bridge CFURLRef)[NSURL fileURLWithPath:path], CFSTR("public.png"), 1, NULL);
        if (dst) { CGImageDestinationAddImage(dst, im, NULL); CGImageDestinationFinalize(dst); CFRelease(dst); }
        CGImageRelease(im); CGDataProviderRelease(dp); CGColorSpaceRelease(cs); free(px);
    }
}
- (void)dealloc {
    rn_slab_free(computeByteSlabs);
    computeByteSlabs = NULL;
    static unsigned said;
    if (st < MTLCommandBufferStatusCommitted && records.count && said < 40) { said++; rn_log("command buffer released without commit: %lu records, status %ld, label %s", (unsigned long)records.count, (long)st, label_ ? label_.UTF8String : "-"); }
}
- (void)fail:(NSString *)why {
    rn_log("command buffer failed: %s", why.UTF8String);
    NSError *error = [NSError errorWithDomain:MTLCommandBufferErrorDomain code:MTLCommandBufferErrorInternal userInfo:@{NSLocalizedDescriptionKey: why}];
    @synchronized(self) {
        if (failPhase < 0) {
            err = error;
            failPhase = execPhase;
            failIndex = execIndex;
            failBatchFirst = batchFirst;
            failInfo = openInfo;
        }
        st = MTLCommandBufferStatusError;
    }
}
// A segment boundary before the record at an index (rn_import_segment_dma). The records from there on move up by one, and with them the ranges of the
// encoders that made them: the boundary joins the encoder of the record it stands before.
- (void)insertSurfaceSyncAtIndex:(NSUInteger)index {
    @synchronized (self) {
        [records insertObject:[RNSurfaceSync new] atIndex:index];
        for (RNEncoderInfo *info in encoderInfos) {
            if (info->first > index) info->first++;
            if (info->end > index) info->end++;
        }
    }
}
// The buffers over the caller's memory that this command buffer uses: the ones bound in the dispatches and in the draws, and the ones a blit copies. A buffer that is not in
// this set is not copied at all: the copy of a buffer of another command buffer may be the copy of memory that is gone.
- (NSSet *)noCopyBuffersUsedFrom:(NSUInteger)index {
    NSMutableSet *out = [NSMutableSet set];
    for (; index < records.count; index++) {
        id rec = records[index];
        if (rn_sync_record(rec)) break;
        if ([rec isKindOfClass:[RNRenderPass class]]) {
            RNRenderPass *rp = rec;
            if (rp->visibilityBuffer) [out addObject:rp->visibilityBuffer];
            for (uint32_t di = 0; di < rp->drawCount; di++) {
                const RNDraw *dw = &rp->draws[di];
                if (dw->hasMasks) {
                    for (int s = 0; s < 2; s++) {
                        for (uint32_t m = dw->bufMask[s]; m; m &= m - 1) [out addObject:dw->bufs[s][(unsigned)__builtin_ctz(m)]];
                        for (rn_tex_mask m = dw->texMask[s]; m; ) rn_note_texel_backing(out, dw->texs[s][rn_tm_pop(&m)]);
                    }
                } else {
                    for (int s = 0; s < 2; s++) for (int i = 0; i < RN_MTL_MAX_BUFFERS; i++) if (dw->bufs[s][i]) [out addObject:dw->bufs[s][i]];
                    for (int s = 0; s < 2; s++) for (int i = 0; i < RN_MTL_MAX_TEXTURES; i++) rn_note_texel_backing(out, dw->texs[s][i]);
                }
                if (dw->indexBuf) [out addObject:dw->indexBuf];
                if (dw->indirect) [out addObject:dw->indirect];
                if (dw->tessFactorBuf) [out addObject:dw->tessFactorBuf];
                if (dw->patchIndexBuf) [out addObject:dw->patchIndexBuf];
                if (dw->ctrlPtIndexBuf) [out addObject:dw->ctrlPtIndexBuf];
                if (dw->meshState) rn_mesh_scan_nocopy(dw->meshState, out);
            }
        } else if ([rec isKindOfClass:[RNBlit class]]) {
            RNBlit *bl = rec;
            if (bl->sb) [out addObject:bl->sb];
            if (bl->db) [out addObject:bl->db];
            rn_note_texel_backing(out, bl->st);
            rn_note_texel_backing(out, bl->dt);
        } else if ([rec isKindOfClass:[RNDispatch class]]) {
            RNDispatch *d = rec;
            if (d->hasMasks) {
                for (uint32_t m = d->bufMask; m; m &= m - 1) [out addObject:d->bufs[(unsigned)__builtin_ctz(m)]];
                for (rn_tex_mask m = d->texMask; m; ) rn_note_texel_backing(out, d->texs[rn_tm_pop(&m)]);
            } else {
                for (int i = 0; i < RN_MTL_MAX_BUFFERS; i++) if (d->bufs[i]) [out addObject:d->bufs[i]];
                for (int i = 0; i < RN_MTL_MAX_TEXTURES; i++) rn_note_texel_backing(out, d->texs[i]);
            }
            if (d->indirect) [out addObject:d->indirect];
        } else if ([rec isKindOfClass:[RNCounterOp class]]) {
            RNCounterOp *op = rec;
            if (op->kind == 1 && op->dst) [out addObject:op->dst];
        } else if ([rec isKindOfClass:[RNAccelOp class]]) {
            RNAccelOp *op = rec;
            if (op->scratch) [out addObject:op->scratch];
            if (op->sizeBuf) [out addObject:op->sizeBuf];
        } else if ([rec isKindOfClass:[RNSparseOp class]]) {
            RNSparseOp *op = rec;
            if (op->indirectBuf) [out addObject:op->indirectBuf];
        } else {
            rn_tile_scan_nocopy(rec, out);
        }
    }
    return out;
}
- (void)publishScheduled {
    if (scheduledPublished || st == MTLCommandBufferStatusError) return;
    scheduledPublished = YES;
    st = MTLCommandBufferStatusScheduled;
    os_unfair_lock_lock(&stateLock);
    atomic_fetch_or_explicit(&stateBits, 2u, memory_order_release);
    dispatch_group_t sg = scheduling;
    scheduling = nil;
    os_unfair_lock_unlock(&stateLock);
    if (sg) dispatch_group_leave(sg);
    NSArray *handlers = scheduled;
    scheduled = nil;
    if (scheduledHandlersDone) {
        if (!handlers.count) dispatch_group_leave(scheduledHandlersDone);
        else dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
            rn_call_command_handlers(handlers, (id)self);
            dispatch_group_leave(self->scheduledHandlersDone);
        });
    }
}
- (void)publishCompletion {
    if (st != MTLCommandBufferStatusError) {
        if (usedWriteTextures.count) {
            rn_vk *wvk = rn_vk_shared();
            for (RedNaviMTLTexture *wt in usedWriteTextures) {
                if (wt->img) rn_vk_image_mark_gpu_wrote(wvk, wt->img);
                if (wt->surf) [wt syncToSurface];
            }
        }
        [self publishScheduled]; // empty buffers and CPU-only records
        st = MTLCommandBufferStatusCompleted;
    }
    usedWriteTextures = nil;
    if (!rn_vk_device_quarantined(rn_vk_shared())) {
        usedResources = nil;
        residencySnapshots = nil;
    }
    dispatch_group_t sg = nil, cg = nil;
    const BOOL needSchedLeave = !scheduledPublished;
    if (needSchedLeave) scheduled = nil;
    os_unfair_lock_lock(&stateLock);
    atomic_fetch_or_explicit(&stateBits, needSchedLeave ? 6u : 4u, memory_order_release);
    if (needSchedLeave) { sg = scheduling; scheduling = nil; }
    cg = completion;
    completion = nil;
    os_unfair_lock_unlock(&stateLock);
    if (sg) dispatch_group_leave(sg);
    if (needSchedLeave && scheduledHandlersDone) dispatch_group_leave(scheduledHandlersDone);
    rn_profile_end("commit_age", "metal", commitStart, 0, st == MTLCommandBufferStatusError ? -1 : 0);
    NSArray *handlers = completed;
    completed = nil;
    if (cg) dispatch_group_leave(cg);
    if (!completedHandlersDone) return;
    if (!handlers.count) {
        if (!scheduledHandlersDone || !dispatch_group_wait(scheduledHandlersDone, DISPATCH_TIME_NOW))
            dispatch_group_leave(completedHandlersDone);
        else dispatch_group_notify(scheduledHandlersDone, completionHandlers, ^{
            dispatch_group_leave(self->completedHandlersDone);
        });
        return;
    }
    dispatch_async(completionHandlers, ^{
        if (self->scheduledHandlersDone) dispatch_group_wait(self->scheduledHandlersDone, DISPATCH_TIME_FOREVER);
        rn_call_command_handlers(handlers, (id)self);
        dispatch_group_leave(self->completedHandlersDone);
    });
}
// Private: AppleMetalOpenGLRenderer commits with it (it also keeps the buffer for the renderer's own bookkeeping, which needs nothing here).
- (void)commitAndHold { [self commit]; }
- (void)commit {
    // SkyLight hands composed IOSurfaces to CoreDisplay immediately after commit
    // (ADA-006). Ensure external-handoff commits on a display-role process have
    // either completed an EOP-fenced DCN async scanout handoff or retired before
    // returning, so RedNaviAccel2 never observes an unfinished scanout lease.
    if (executionQueue && rn_is_display_role_process() && [self hasExternalHandoff]) {
        [self commitAndWaitUntilSubmitted];
        return;
    }
    [self commitAllowSurfaceInline:NO];
}
- (void)commitAllowSurfaceInline:(BOOL)allowSurfaceInline {
    os_unfair_lock_lock(&stateLock);
    if (submitted) {
        os_unfair_lock_unlock(&stateLock);
        return;
    }
    if (scheduled.count) {
        scheduledHandlersDone = dispatch_group_create();
        dispatch_group_enter(scheduledHandlersDone);
    }
    if (completed.count || scheduledHandlersDone) {
        completedHandlersDone = dispatch_group_create();
        dispatch_group_enter(completedHandlersDone);
    }
    const BOOL extHandoff = [self hasExternalHandoff];
    submitted = YES;
    atomic_fetch_or_explicit(&stateBits, extHandoff ? 9u : 1u, memory_order_release);
    if (st != MTLCommandBufferStatusError) st = MTLCommandBufferStatusCommitted;
    os_unfair_lock_unlock(&stateLock);
#if __has_include(<Metal/MTLResidencySet.h>)
    if (!residencySnapshots) {
        NSArray *base = [queue respondsToSelector:@selector(committedResidencySnapshots)]
            ? [(id<RNResidencyQueue>)queue committedResidencySnapshots] : nil;
        residencySnapshots = rn_residency_snapshots(base, residencySets_);
        residencySets_ = nil;
    }
#endif
    commitStart = rn_profile_start();
    // Non-blocking inline fast-path: when the command queue has no backlog on executionQueue and
    // a GPU frame slot is available, record and submit inline on the calling thread while the
    // encoded commands are still hot in L1/L2 cache; once all 8 slots are saturated on the GPU,
    // spill cleanly to executionQueue so encoding and recording overlap in parallel.
    if (executionQueue && inlineQueueLock && inlineQueuePending && st != MTLCommandBufferStatusError &&
        !(errorOptions_ & MTLCommandBufferErrorOptionEncoderExecutionStatus) &&
        !atomic_load_explicit(&usesIndirectCommands, memory_order_relaxed) &&
        !presents.count &&
        atomic_load_explicit(inlineQueuePending, memory_order_acquire) == 0 &&
        os_unfair_lock_trylock(inlineQueueLock)) {
        RNFrameResources *preFrame = nil;
        BOOL preFrameComputed = NO;
        if (atomic_load_explicit(inlineQueuePending, memory_order_acquire) == 0) {
            const uint64_t t0 = mach_absolute_time();
            preFrameComputed = YES;
            RNFrameResources *frame = rn_frame_resources(self->records);
            if (frame) {
                frame->dependencyDevice = self->dev;
                frame->commandQueue = self->queue;
                frame->gpuDependencySafe = rn_gpu_dependency_frame(frame, self);
                frame->allBlitsDeviceSafe = rn_frame_all_blits_device_safe(frame, self);
                if (frame->hasFence && !frame->gpuDependencySafe) frame = nil;
            }
            preFrame = frame;
            if (frame && !frame->leadingWaits.count && (allowSurfaceInline || !frame->hasSurface) && [frameRecording tryLock]) {
                RNFrameResources *entered = rn_frame_try_enter(frame);
                if (entered) {
                    if (rn_frame_dependency_failed(entered)) [self fail:@"a GPU dependency's producer failed"];
                    BOOL deferred = self->st != MTLCommandBufferStatusError && [self commitBodyWithFrame:entered];
                    if (!deferred) {
                        [self publishCompletion];
                        rn_frame_leave(entered);
                    }
                    [frameRecording unlock];
                    os_unfair_lock_unlock(inlineQueueLock);
                    rn_commit_stats(mach_absolute_time() - t0);
                    return;
                }
                [frameRecording unlock];
            }
        }
        atomic_fetch_add_explicit(inlineQueuePending, 1, memory_order_release);
        os_unfair_lock_unlock(inlineQueueLock);
        dispatch_async(executionQueue, ^{
            @autoreleasepool {
                // Barrier against any concurrent inline submit completing before this queued block.
                os_unfair_lock_lock(self->inlineQueueLock);
                os_unfair_lock_unlock(self->inlineQueueLock);
                const uint64_t t0 = mach_absolute_time();
                RNFrameResources *frame = preFrameComputed ? preFrame : rn_frame_resources(self->records);
                if (!preFrameComputed && frame) {
                    frame->dependencyDevice = self->dev;
                    frame->commandQueue = self->queue;
                    frame->gpuDependencySafe = rn_gpu_dependency_frame(frame, self);
                    frame->allBlitsDeviceSafe = rn_frame_all_blits_device_safe(frame, self);
                    if (frame->hasFence && !frame->gpuDependencySafe) frame = nil;
                }
                if (frame && frame->leadingWaits.count && self->st != MTLCommandBufferStatusError) {
                    for (id record in frame->leadingWaits) {
                        NSString *error = rn_frame_wait(frame, self, record);
                        if (error) { [self fail:error]; break; }
                    }
                    if (self->st == MTLCommandBufferStatusError) {
                        [self publishCompletion];
                        rn_commit_stats(mach_absolute_time() - t0);
                        os_unfair_lock_lock(self->inlineQueueLock);
                        atomic_fetch_sub_explicit(self->inlineQueuePending, 1, memory_order_release);
                        os_unfair_lock_unlock(self->inlineQueueLock);
                        return;
                    }
                }
                RNFrameResources *resolvedFrame = frame;
                frame = rn_frame_enter(frame);
                const BOOL recording = frame != nil;
                if (recording) [frameRecording lock];
                if (rn_frame_dependency_failed(resolvedFrame)) [self fail:@"a GPU dependency's producer failed"];
                BOOL deferred = self->st != MTLCommandBufferStatusError && [self commitBodyWithFrame:frame];
                if (!deferred) {
                    [self publishCompletion];
                    rn_frame_leave(frame);
                }
                if (recording) [frameRecording unlock];
                rn_commit_stats(mach_absolute_time() - t0);
                os_unfair_lock_lock(self->inlineQueueLock);
                atomic_fetch_sub_explicit(self->inlineQueuePending, 1, memory_order_release);
                os_unfair_lock_unlock(self->inlineQueueLock);
            }
        });
        return;
    }
    const BOOL trackPending = executionQueue && inlineQueueLock && inlineQueuePending;
    if (trackPending) atomic_fetch_add_explicit(inlineQueuePending, 1, memory_order_release);
    void (^execute)(void) = ^{
        @autoreleasepool {
            if (trackPending) {
                os_unfair_lock_lock(self->inlineQueueLock);
                os_unfair_lock_unlock(self->inlineQueueLock);
            }
            const uint64_t t0 = mach_absolute_time();
            BOOL canAsync = self->executionQueue != nil &&
                !(self->errorOptions_ & MTLCommandBufferErrorOptionEncoderExecutionStatus);
            if (canAsync && atomic_load_explicit(&self->usesIndirectCommands, memory_order_relaxed)) {
                BOOL staticOnly = YES;
                for (id rec in self->records) {
                    if (rn_sync_record(rec) || [rec isKindOfClass:[RNICBBlit class]] || [rec isKindOfClass:[RNICBRangeRead class]]) {
                        staticOnly = NO;
                        break;
                    }
                }
                if (staticOnly) {
                    canAsync = rn_icb_prepare_segment(self, 0);
                } else {
                    canAsync = NO;
                }
            }
            RNFrameResources *frame = canAsync && self->st != MTLCommandBufferStatusError ? rn_frame_resources(self->records) : nil;
            if (frame) {
                frame->dependencyDevice = self->dev;
                frame->commandQueue = self->queue;
                frame->gpuDependencySafe = rn_gpu_dependency_frame(frame, self);
                frame->allBlitsDeviceSafe = rn_frame_all_blits_device_safe(frame, self);
                if (frame->hasFence && !frame->gpuDependencySafe) frame = nil;
            }
            if (frame && frame->leadingWaits.count && self->st != MTLCommandBufferStatusError) {
                for (id record in frame->leadingWaits) {
                    NSString *error = rn_frame_wait(frame, self, record);
                    if (error) {
                        [self fail:error];
                        break;
                    }
                }
                if (self->st == MTLCommandBufferStatusError) {
                    [self publishCompletion];
                    rn_commit_stats(mach_absolute_time() - t0);
                    if (trackPending) {
                        os_unfair_lock_lock(self->inlineQueueLock);
                        atomic_fetch_sub_explicit(self->inlineQueuePending, 1, memory_order_release);
                        os_unfair_lock_unlock(self->inlineQueueLock);
                    }
                    return;
                }
            }
            RNFrameResources *resolvedFrame = frame;
            if (self->executionQueue) frame = rn_frame_enter(frame);
            const BOOL recording = frame != nil;
            if (recording) [frameRecording lock];
            if (rn_frame_dependency_failed(resolvedFrame)) [self fail:@"a GPU dependency's producer failed"];
            BOOL deferred = self->st != MTLCommandBufferStatusError && [self commitBodyWithFrame:frame];
            if (!deferred) {
                [self publishCompletion];
                if (self->executionQueue) rn_frame_leave(frame);
            }
            if (recording) [frameRecording unlock];
            rn_commit_stats(mach_absolute_time() - t0);
            if (trackPending) {
                os_unfair_lock_lock(self->inlineQueueLock);
                atomic_fetch_sub_explicit(self->inlineQueuePending, 1, memory_order_release);
                os_unfair_lock_unlock(self->inlineQueueLock);
            }
        }
    };
    if (executionQueue) dispatch_async(executionQueue, execute);
    else {
        execute();
        [self waitUntilCompleted];
    }
}
- (BOOL)commitBodyWithFrame:(RNFrameResources *)frame {
    kernelStartTime_ = rn_now_sec();
    gpuStartTime_ = kernelStartTime_;
    // The recorder holds the records of the command buffer that is in flight: they are alive while the commit waits for the GPU, so the
    // description of the command buffer that hung can be written at the moment the wait gives up.
    rn_hang_set_current(g_hang, (__bridge void *)self->records);
    // The digest of the command buffer is written before the body runs: the body is where the wait for the GPU happens, and the file of the
    // hang is written while that wait gives up. A digest written after the body came back would be missing from the file.
    char digest[RN_HANG_TEXT];
    if (frame && !frame->hasRenderPass) digest[0] = 0;
    else rn_digest_records(self->records, digest, sizeof(digest));
    rn_hang_submit(g_hang, digest);
    const BOOL ok = [self rn_commit_body:frame];
    if (!ok) {
        kernelEndTime_ = rn_now_sec();
        gpuEndTime_ = kernelEndTime_;
        const uint64_t gpuNs = rn_vk_last_gpu_duration_ns(rn_vk_shared());
        if (gpuNs > 0) {
            const CFTimeInterval gpuDur = (CFTimeInterval)gpuNs * 1e-9;
            gpuStartTime_ = (gpuEndTime_ - gpuDur >= kernelStartTime_) ? (gpuEndTime_ - gpuDur) : kernelStartTime_;
        }
    }
    rn_hang_clear_current(g_hang);
    return ok;
}
- (BOOL)rn_commit_body:(RNFrameResources *)frame {
    const RNEnvFlags *env = rn_env_flags();
    const BOOL profile = env->profileCompositor;
    const uint64_t start = profile ? clock_gettime_nsec_np(CLOCK_UPTIME_RAW) : 0;
    if (env->logBuffers) rn_log("commit: command buffer %p, %lu records, thread %p", self, (unsigned long)records.count, (void *)pthread_self());
    rn_vk *vk = rn_vk_shared();
    execPhase = 1;
    if (vk && (rn_vk_device_failed(vk) || rn_vk_device_quarantined(vk))) {
        (void)rn_vk_try_recover(vk);
    }
    if (!vk || rn_vk_device_failed(vk) || rn_vk_device_quarantined(vk)) {
        [self fail:vk && rn_vk_device_quarantined(vk) ? @"RADV device is quarantined" : @"RADV is not available"];
        return NO;
    }
    const BOOL skipSurfaceScan = frame && !frame->hasSurface;
    NSMutableOrderedSet<RedNaviMTLTexture *> *surfWritten = skipSurfaceScan ? nil : [NSMutableOrderedSet orderedSet];
    NSMutableSet<RedNaviMTLTexture *> *disallowSharedExport = skipSurfaceScan ? nil : [NSMutableSet new];
    __block NSMutableSet<RedNaviMTLTexture *> *sharedExported = nil;
    __block NSMutableSet<RedNaviMTLTexture *> *sharedMirrorExported = nil;
    __block NSMutableSet<RedNaviMTLTexture *> *scanoutSourceSkipped = nil;
    NSMutableSet<RedNaviMTLTexture *> *surfaceReads = skipSurfaceScan ? nil : [NSMutableSet new];
    __block NSMutableSet<RedNaviMTLTexture *> *hostExported = nil;
    const BOOL sharedSurface = skipSurfaceScan ? NO : rn_shared_surface_available();
    const NSUInteger startIndex = frame ? frame->firstWorkIndex : 0;
    RNDmaImport deferredDma = {0};
    if (!rn_icb_prepare_segment(self, startIndex)) return NO;
    if (!skipSurfaceScan && !rn_import_segment_dma_frame(records, startIndex, surfWritten, &deferredDma, disallowSharedExport, surfaceReads, frame ? nil : self, frame)) {
        [self fail:@"the IOSurface could not be prepared for GPU use"];
        return NO;
    }
    // Another read may overlap the GPU's sampling. A staging upload is
    // different: the next import or host write could overwrite its CPU-visible source.
    if (frame && frame->hasHostTexture) for (id resource in frame->reads) {
        if ([resource isKindOfClass:[RedNaviMTLTexture class]]) {
            RedNaviMTLTexture *texture = resource;
            if (rn_vk_image_has_host_upload(texture->img)) {
                if (!frame->stagingUploads) frame->stagingUploads = [NSMutableSet new];
                [frame->stagingUploads addObject:texture];
            }
        }
    }
    const uint64_t imported = profile ? clock_gettime_nsec_np(CLOCK_UPTIME_RAW) : 0;
    // Trace dumps can allocate staging and read the target on the CPU.
    const BOOL allowTrace = !(frame && ((frame->hasRenderPass && frame->gpuDependencySafe) || !frame->hasRenderPass));
    {   // /Users/Shared/rednavi-trace: what each command buffer draws (a client such as WindowServer has no environment to set)
        if (allowTrace && rn_trace_file_present())
            for (id rec in records) {
                if ([rec isKindOfClass:[RNRenderPass class]]) {
                    RNRenderPass *rp = rec;
                    for (unsigned i = 0; i < rp->nt; i++) {
                        RedNaviMTLTexture *t = rp->tex[i];
                        if (!t) continue;
                        rn_log("trace: pass target %u: %lux%lu format %lu%s, %u draws, %s%s, clear %.2f %.2f %.2f %.2f", i, (unsigned long)t->w, (unsigned long)t->h, (unsigned long)t->pf, t->surf ? " (IOSurface)" : "",
                               (unsigned)rp->drawCount, rp->clear[i] ? "cleared" : "loaded", rp->store[i] ? ", stored" : "", rp->clearColor[i][0], rp->clearColor[i][1], rp->clearColor[i][2], rp->clearColor[i][3]);
                    }
                    static unsigned said;
                    if (said < 120) {   // what the draws sample: size, format, and how many of 4096 sampled texels of the host copy are not zero
                        said++;
                        for (uint32_t di = 0; di < rp->drawCount; di++) {
                            const RNDraw *dw = &rp->draws[di];
                            rn_log("trace:   draw %s / %s: %u vertices x %u instances", dw->pso && dw->pso->names[0] ? [dw->pso->names[0] UTF8String] : "-", dw->pso && dw->pso->names[1] ? [dw->pso->names[1] UTF8String] : "-", dw->vertexCount, dw->instanceCount);
                        }
                        for (uint32_t di = 0; di < rp->drawCount; di++) {
                            const RNDraw *dw = &rp->draws[di];
                            for (int st = 0; st < 2; st++) for (int ti = 0; ti < RN_MTL_SLOTS; ti++) {
                                if (!((dw->texMask[st] >> ti) & 1ull)) continue;
                                RedNaviMTLTexture *t = dw->texs[st][ti];
                                if (!t) continue;
                                unsigned nz = 0; uint32_t v0 = 0;
                                const uint8_t *sp = t->img ? rn_vk_image_staging(t->img) : NULL;
                                if (sp && t->texel == 4 && t->w && t->h) for (unsigned i = 0; i < 4096; i++) { size_t yy = ((size_t)i * 2654435761u) % t->h, xx = ((size_t)i * 40503u) % t->w; uint32_t px = *(const uint32_t *)(sp + (yy * t->w + xx) * 4); if (px) nz++; if (i == 0) v0 = px; }
                                rn_log("trace:   draw samples %c%d: %lux%lu fmt %lu type %ld%s, %u of 4096 nonzero (first %08x)", st ? 'f' : 'v', ti, (unsigned long)t->w, (unsigned long)t->h, (unsigned long)t->pf, (long)t->ttype, t->surf ? " IOSurface" : "", nz, v0);
                            }
                        }
                    }
                } else if ([rec isKindOfClass:[RNBlit class]]) rn_log("trace: blit");
                else if ([rec isKindOfClass:[RNDispatch class]]) rn_log("trace: compute dispatch");
            }
    }
    if (env->logBuffers) {
        unsigned dumped = 0;
        for (id rec in records) if ([rec isKindOfClass:[RNRenderPass class]]) {
            RNRenderPass *rp = rec;
            for (uint32_t di = 0; di < rp->drawCount; di++) {
                const RNDraw *dw = &rp->draws[di];
                if (((dw->bufMask[0] >> 1) & 1u) && dw->bufs[0][1] && dw->bufs[0][1]->b && dw->offs[0][1] < dw->bufs[0][1]->len && dumped < RN_LOG_DRAWS_MAX && rn_vk_buffer_contents(dw->bufs[0][1]->b)) {      // a bounded number of draws: the dump of one draw is a line, but there are thousands of draws in a frame
                    const uint8_t *bp = (const uint8_t *)rn_vk_buffer_contents(dw->bufs[0][1]->b) + dw->offs[0][1];
                    const NSUInteger dumpLen = MIN((NSUInteger)32, dw->bufs[0][1]->len - dw->offs[0][1]);
                    char hx[100] = ""; for (NSUInteger j = 0; j < dumpLen; j++) snprintf(hx + 2 * j, 4, "%02x", bp[j]);
                    rn_log("  commit start: buffer %p offset %lu: %s", dw->bufs[0][1], (unsigned long)dw->offs[0][1], hx);
                    dumped++;
                }
            }
        }
    }
    NSSet *noCopy = atomic_load_explicit(&g_nocopy_active, memory_order_acquire) ? [self noCopyBuffersUsedFrom:startIndex] : nil;
    if (noCopy) [RedNaviMTLBuffer syncNoCopyIn:YES forBuffers:noCopy];
    rn_vk_render_batch *renderBatch = NULL;
    NSMutableArray<NSValue *> *renderUploads = nil;
    unsigned passCount = 0, batchOps = 0;
    io_connect_t direct = surfWritten.count ? rn_direct_scanout_connection() : 0;
    struct { RNScanoutCopy copies[2]; } scanout = {0};
    NSMutableSet<RedNaviMTLTexture *> *unobserved = direct ? [NSMutableSet new] : nil;
    unsigned scanoutCount = 0;
    id lastRecord = frame ? records[frame->lastWorkIndex] : records.lastObject;
    const char *dumpPasses = env->dumpPasses;
    const unsigned batchLimit = dumpPasses || env->disableRenderBatch ? 1 : RN_VK_RENDER_BATCH_LIMIT;
    NSMutableArray<RedNaviMTLTexture *> *asyncExportTex = nil;
    uint64_t asyncExportStart = 0;
    NSMutableArray<RedNaviMTLTexture *> *(^encodeHostExports)(rn_vk_render_batch *, uint64_t *) =
        ^NSMutableArray<RedNaviMTLTexture *> *(rn_vk_render_batch *batch, uint64_t *outStart) {
        if (!env->gpuWriteback || dumpPasses || !batch || !surfWritten.count) return nil;
        NSMutableArray<RedNaviMTLTexture *> *lockedList = nil;
        uint64_t started = 0;
        for (RedNaviMTLTexture *target in surfWritten) {
            if (!rn_surface_uses_gpu_writeback(target, env) ||
                [sharedExported containsObject:target] || [scanoutSourceSkipped containsObject:target] ||
                [disallowSharedExport containsObject:target] ||
                !rn_vk_render_batch_writes_image(batch, target->img)) continue;
            BOOL skip = NO;
            for (unsigned i = 0; i < scanoutCount; i++)
                if (scanout.copies[i].texture == target && scanout.copies[i].skipWriteback) { skip = YES; break; }
            if (skip) continue;
            BOOL alias = NO;
            for (RedNaviMTLTexture *read in surfaceReads)
                if (read != target && read->surfId == target->surfId) { alias = YES; break; }
            if (!alias && lockedList) {
                for (RedNaviMTLTexture *prev in lockedList)
                    if (prev->surfId == target->surfId) { alias = YES; break; }
            }
            if (alias) continue;
            // Lock the IOSurface before querying IOSurfaceGetBaseAddress so the backing pointer is stable.
            if (IOSurfaceLock(target->surf, 0, NULL) != kIOReturnSuccess) continue;
            rn_vk_buffer *dest = NULL;
            size_t pitch = 0, offset = 0, bytes = 0;
            if (![target prepareHostImport:vk writable:YES buffer:&dest pitch:&pitch offset:&offset bytes:&bytes]) {
                if (IOSurfaceUnlock(target->surf, 0, NULL) != kIOReturnSuccess) {
                    [self fail:@"IOSurface write unlock failed"];
                    break;
                }
                continue;
            }
            if (!started) started = rn_profile_start();
            if (rn_vk_render_batch_export_host(batch, target->img, dest, pitch, offset)) {
                if (!lockedList) lockedList = [NSMutableArray arrayWithCapacity:surfWritten.count];
                [lockedList addObject:target];
            } else if (IOSurfaceUnlock(target->surf, 0, NULL) != kIOReturnSuccess) {
                [self fail:@"IOSurface write unlock failed"];
                break;
            }
        }
        if (outStart) *outStart = started;
        return lockedList;
    };
    void (^finishHostExports)(NSArray<RedNaviMTLTexture *> *, uint64_t, BOOL) =
        ^(NSArray<RedNaviMTLTexture *> *lockedList, uint64_t exportStart, BOOL succeeded) {
        if (!lockedList.count) return;
        if (rn_vk_device_quarantined(vk)) {
            for (RedNaviMTLTexture *target in lockedList)
                rn_quarantine_retain_object(target, YES, (size_t)target->w * target->h * target->texel);
            return;
        }
        for (RedNaviMTLTexture *target in lockedList) {
            int untrusted = 0;
            unsigned clean = 0;
            rn_vk_image_surface_seed(target->img, NULL, &untrusted, &clean);
            uint64_t publishStart = rn_profile_start();
            BOOL unlocked = IOSurfaceUnlock(target->surf, 0, &target->surfSeed) == kIOReturnSuccess;
            target->surfSeedValid = unlocked && succeeded && self->st != MTLCommandBufferStatusError;
            rn_vk_image_set_surface_seed(target->img, target->surfSeed, target->surfSeedValid, untrusted, clean);
            rn_vk_image_set_mirror_valid(target->img, 0);
            rn_vk_image_set_host_imported(target->img, 0);
            if (target->surfSeedValid && !untrusted && !rn_surface_requires_pixel_check((uint32_t)target->w, (uint32_t)target->h))
                rn_vk_image_set_gpu_seed(target->img, target->surfSeed);
            else
                rn_vk_image_clear_gpu_seed(target->img);
            rn_vk_invalidate_cached_surface(vk, target->surfId, (uint32_t)target->surfPlane);
            rn_profile_end("export", "gpu_writeback", publishStart, 0, unlocked ? 0 : -1);
            if (exportStart)
                rn_profile_end("gpu_export_latency", "iosurface", exportStart, target->w * target->h * target->texel, unlocked ? 0 : -1);
            if (!unlocked) [self fail:@"IOSurface write unlock failed"];
            if (target->surfSeedValid) {
                if (!hostExported) hostExported = [NSMutableSet new];
                [hostExported addObject:target];
            }
        }
    };
    __block RNFenceOp *foldedFenceUpdate = nil;
    id pairedSignal = nil;
    void (^finishSegmentBatch)(rn_vk_render_batch *, NSMutableArray *, BOOL, id) =
        ^(rn_vk_render_batch *batch, NSMutableArray *uploads, BOOL exportHost, id following) {
        RNFenceOp *update = env->gpuSync && self->st != MTLCommandBufferStatusError ? rn_fence_update(following) : nil;
        if (update) {
            rn_vk_render_batch_resource_barrier(batch);
            foldedFenceUpdate = update;
        }
        uint64_t exportStart = 0;
        NSMutableArray<RedNaviMTLTexture *> *lockedList = exportHost ? encodeHostExports(batch, &exportStart) : nil;
        [self finishRenderBatch:batch uploads:uploads];
        finishHostExports(lockedList, exportStart, self->st != MTLCommandBufferStatusError);
    };
    BOOL importSegment = NO;
    RNUploadCache computeUploadCache = {0};
    for (NSUInteger index = startIndex; index < records.count; index++) {
        id rec = records[index];
        // for the encoder states of a failure: the record being run, and the first record of a render submission left open by the records before it
        execPhase = 2; execIndex = index;
        if (!renderBatch) batchFirst = NSNotFound; else if (batchFirst == NSNotFound) batchFirst = index ? index - 1 : 0;
        const BOOL syncRecord = rn_sync_record(rec);
        const BOOL canPairGpuWait = env->gpuSync && !frame && !dumpPasses && !env->disableRenderBatch &&
            !pairedSignal && !deferredDma.count && st != MTLCommandBufferStatusError &&
            !atomic_load_explicit(&usesIndirectCommands, memory_order_relaxed);
        if (syncRecord && renderBatch && canPairGpuWait && !noCopy.count && !surfWritten.count && !surfaceReads.count &&
            rn_gpu_wait_pair(records, index, dev)) {
            // The producer is earlier in this command buffer. A Vulkan
            // barrier is sufficient and cannot park our single queue.
            rn_vk_render_batch_resource_barrier(renderBatch);
            pairedSignal = rec;
            index++;  // the wait at index + 1 is represented by the barrier
            continue;
        }
        if (importSegment && !syncRecord) {
            if (st == MTLCommandBufferStatusError || !rn_icb_prepare_segment(self, index)) break;
            lastRecord = frame ? records[frame->lastWorkIndex] : records.lastObject;
            if (index >= records.count) break;
            rec = records[index];
            if (rn_sync_record(rec)) {
                index--;
                continue;
            }
            if (!rn_import_segment_dma_frame(records, index, surfWritten, &deferredDma, disallowSharedExport, surfaceReads, frame ? nil : self, frame)) {
                [self fail:@"the IOSurface could not be prepared after the dependency"];
                break;
            }
            noCopy = atomic_load_explicit(&g_nocopy_active, memory_order_acquire) ? [self noCopyBuffersUsedFrom:index] : nil;
            if (noCopy) [RedNaviMTLBuffer syncNoCopyIn:YES forBuffers:noCopy];
            direct = surfWritten.count ? rn_direct_scanout_connection() : 0;
            unobserved = direct ? [NSMutableSet new] : nil;
            [sharedExported removeAllObjects];
            [sharedMirrorExported removeAllObjects];
            [scanoutSourceSkipped removeAllObjects];
            importSegment = NO;
        }
        if ([rec isKindOfClass:[RNComputeBarrier class]]) {
            if (renderBatch) {
                rn_vk_render_batch_compute_barrier(renderBatch);
                id next = index + 1 < records.count ? records[index + 1] : nil;
                const BOOL endOfSeg = !frame && (rec == lastRecord || rn_sync_record(next));
                if (endOfSeg) {
                    if (st != MTLCommandBufferStatusError)
                        rn_encode_shared_surface_exports(renderBatch, sharedSurface, surfWritten, scanout.copies, scanoutCount, disallowSharedExport, &sharedExported, &sharedMirrorExported);
                    finishSegmentBatch(renderBatch, renderUploads, st != MTLCommandBufferStatusError, next);
                    renderBatch = NULL;
                    if (deferredDma.count && !rn_finish_dma_import(&deferredDma, st != MTLCommandBufferStatusError))
                        [self fail:@"the IOSurface read lock could not be released"];
                }
            }
            continue;
        }
        const BOOL render = [rec isKindOfClass:[RNRenderPass class]];
        const BOOL gpuBlit = [rec isKindOfClass:[RNBlit class]] && rn_blit_can_run_on_gpu(rec);
        const BOOL counterOp = [rec isKindOfClass:[RNCounterOp class]];
        const BOOL barrierOnlyOp = [rec isKindOfClass:[RNFenceOp class]] && ((RNFenceOp *)rec)->barrierOnly;
        RNDispatch *dispatch = !render && !gpuBlit && !counterOp && !barrierOnlyOp && !syncRecord &&
            [rec isKindOfClass:[RNDispatch class]] ? rec : nil;
        const BOOL batchDirect = dispatch && ((frame && frame->hasCompute) ||
            (!frame && rn_dispatch_can_batch_direct(dispatch, env)));
        // A buffer-only kernel can join the producer's batch. Texture
        // binding may allocate stand-ins and has to run outside submitLock.
        const BOOL batchIndirect = renderBatch && dispatch && dispatch->indirect && dispatch->pso->c &&
            !dispatch->pso->tgMask && !deferredDma.count && rn_vk_compute_can_batch_indirect(dispatch->pso->c);
        if (renderBatch && !render && !gpuBlit && !counterOp && !barrierOnlyOp && !batchIndirect && !batchDirect) {
            if (syncRecord && st != MTLCommandBufferStatusError)
                rn_encode_shared_surface_exports(renderBatch, sharedSurface, surfWritten, scanout.copies, scanoutCount, disallowSharedExport, &sharedExported, &sharedMirrorExported);
            finishSegmentBatch(renderBatch, renderUploads, syncRecord && st != MTLCommandBufferStatusError, syncRecord ? rec : nil);
            renderBatch = NULL;
            if (deferredDma.count && !rn_finish_dma_import(&deferredDma, st != MTLCommandBufferStatusError))
                [self fail:@"the IOSurface read lock could not be released"];
            if (st != MTLCommandBufferStatusError) batchFirst = NSNotFound;
        }
        if (st == MTLCommandBufferStatusError) break;
        if (syncRecord) {
            for (RedNaviMTLTexture *published in hostExported) {
                if ([sharedMirrorExported containsObject:published])
                    rn_publish_shared_surface_at_seed(published, sharedSurface);
                [surfWritten removeObject:published];
            }
            [hostExported removeAllObjects];
            if (!rn_writeback_surfaces(surfWritten, sharedExported, scanoutSourceSkipped, sharedSurface)) {
                [self fail:@"IOSurface writeback failed before the dependency"];
                break;
            }
            for (RedNaviMTLTexture *mirrored in surfWritten) {
                if ([sharedMirrorExported containsObject:mirrored] && ![sharedExported containsObject:mirrored])
                    rn_publish_shared_surface_at_seed(mirrored, sharedSurface);
            }
            [surfWritten removeAllObjects];
            [sharedExported removeAllObjects];
            [sharedMirrorExported removeAllObjects];
            [scanoutSourceSkipped removeAllObjects];
            if (noCopy) [RedNaviMTLBuffer syncNoCopyIn:NO forBuffers:noCopy];
            noCopy = nil;
            importSegment = YES;
        }
        if (render || gpuBlit || counterOp || barrierOnlyOp || batchDirect) {
            if (!renderBatch) {
                // Pre-warm render pipelines, compute threadgroup variants, and storage stand-ins outside submitLock.
                unsigned lookaheadSlots = 0, lookaheadRecords = 0;
                for (NSUInteger j = index; j < records.count && lookaheadSlots < batchLimit && lookaheadRecords < 4096; j++, lookaheadRecords++) {
                    id ahead = records[j];
                    if (rn_sync_record(ahead)) break;
                    if ([ahead isKindOfClass:[RNComputeBarrier class]] ||
                        ([ahead isKindOfClass:[RNFenceOp class]] && ((RNFenceOp *)ahead)->barrierOnly)) continue;
                    if ([ahead isKindOfClass:[RNRenderPass class]]) {
                        RNRenderPass *rp = ahead;
                        const NSUInteger cap = MIN((NSUInteger)rp->drawCount, env->maxDraws);
                        const BOOL dynState = vk && rn_vk_supports_dynamic_render_state(vk);
                        const RNDraw *prevDw = NULL;
                        rn_vk_render *prevPipe = NULL;
                        for (NSUInteger k = 0; k < cap; k++) {
                            RNDraw *dw = &rp->draws[k];
                            if (!dw->pso) continue;
                            if (prevDw && dw->pso == prevDw->pso && dw->prim == prevDw->prim &&
                                dw->isMesh == prevDw->isMesh &&
                                (!dw->pso->isMesh || (memcmp(dw->objLocal, prevDw->objLocal, sizeof(dw->objLocal)) == 0 &&
                                                      memcmp(dw->meshLocal, prevDw->meshLocal, sizeof(dw->meshLocal)) == 0)) &&
                                dw->depthClamp == prevDw->depthClamp && dw->polygonLine == prevDw->polygonLine &&
                                dw->provokingLast == prevDw->provokingLast &&
                                (dw->nviewports > 1 || dw->nscissors > 1) == (prevDw->nviewports > 1 || prevDw->nscissors > 1) &&
                                dw->vstrideMask == prevDw->vstrideMask &&
                                dw->hasDepthBounds == prevDw->hasDepthBounds &&
                                (!dw->hasDepthBounds || (dw->depthBounds[0] == prevDw->depthBounds[0] && dw->depthBounds[1] == prevDw->depthBounds[1])) &&
                                dw->colorAttachmentMapping == prevDw->colorAttachmentMapping &&
                                (dynState || (dw->cull == prevDw->cull && dw->clockwise == prevDw->clockwise &&
                                              memcmp(&dw->depth, &prevDw->depth, sizeof(dw->depth)) == 0))) {
                                dw->resolvedPipe = prevPipe;
                            } else {
                                dw->resolvedPipe = rn_render_pipeline_for_draw(rp, dw);
                                prevDw = dw;
                                prevPipe = dw->resolvedPipe;
                            }
                        }
                        lookaheadSlots++;
                    } else if ([ahead isKindOfClass:[RNDispatch class]] && rn_dispatch_can_batch_direct(ahead, env)) {
                        RNDispatch *dp = ahead;
                        rn_vk_compute *vc = NULL;
                        unsigned vnb = 0;
                        const unsigned *vkd = NULL, *vmi = NULL, *vcnt = NULL;
                        NSString *ignored = nil;
                        if (rn_resolve_dispatch_pipeline(vk, dp, &vc, &vnb, &vkd, &vmi, &vcnt, &ignored) && (!dp->hasMasks || dp->texMask)) {
                            for (unsigned b = 0; b < vnb; b++) {
                                const unsigned knd = vkd[b] & 0xff;
                                if (knd != RN_VK_STORAGE_IMAGE && knd != RN_VK_STORAGE_MIP_CHAIN) continue;
                                const unsigned span = knd == RN_VK_STORAGE_MIP_CHAIN ? 1 : (vcnt[b] ? vcnt[b] : 1);
                                for (unsigned e = 0; e < span; e++) {
                                    const unsigned slot = vmi[b] + e;
                                    if (slot < RN_MTL_MAX_TEXTURES && (!dp->hasMasks || ((dp->texMask >> slot) & 1ull)) && dp->texs[slot])
                                        rn_vk_image_prepare_store_proxy(vk, dp->texs[slot]->img);
                                }
                            }
                        }
                    } else if (!([ahead isKindOfClass:[RNBlit class]] && rn_blit_can_run_on_gpu(ahead)) &&
                               ![ahead isKindOfClass:[RNCounterOp class]]) {
                        break;
                    }
                }
                renderBatch = frame ? rn_vk_render_batch_begin_async(vk) : rn_vk_render_batch_begin(vk);
                if (!renderBatch) {
                    if (frame) frameOverlapDisabled = true;
                    [self fail:@"could not begin the render submission"];
                    break;
                }
                [RedNaviMTLBuffer flushDirtyManagedInBatch:renderBatch];
                if (frame && frame->gpuPredecessors.count) {
                    // The matching signal was accepted on this same queue.
                    // Use compute-only barrier when both predecessor(s) and consumer are pure compute.
                    const uint64_t trace = rn_profile_start();
                    BOOL computeOnly = frame->hasCompute && !frame->hasRenderPass && !frame->hasBlit;
                    if (computeOnly) {
                        for (RNFrameResources *pred in frame->gpuPredecessors) {
                            if (!pred->hasCompute || pred->hasRenderPass || pred->hasBlit) { computeOnly = NO; break; }
                        }
                    }
                    if (computeOnly) rn_vk_render_batch_compute_barrier_gpu(renderBatch);
                    else rn_vk_render_batch_resource_barrier_gpu(renderBatch);
                    if (trace && frame->gpuEventWaits)
                        rn_profile_end("dependency_wait", "gpu_event", trace, frame->gpuEventWaits, 0);
                    if (trace && frame->gpuFenceWaits)
                        rn_profile_end("dependency_wait", "gpu_fence", trace, frame->gpuFenceWaits, 0);
                }
                if (deferredDma.count) {
                    const int enc = rn_vk_render_batch_import_host(renderBatch, deferredDma.copies, deferredDma.count);
                    if (enc == 0) {
                        rn_vk_render_batch_abort(renderBatch);
                        renderBatch = NULL;
                        if (!rn_fallback_dma_import(&deferredDma)) {
                            [self fail:@"the IOSurface could not be prepared for GPU use"];
                            break;
                        }
                        if (frame) for (id resource in frame->reads) {
                            if ([resource isKindOfClass:[RedNaviMTLTexture class]]) {
                                RedNaviMTLTexture *texture = resource;
                                if (rn_vk_image_has_host_upload(texture->img)) {
                                    if (!frame->stagingUploads) frame->stagingUploads = [NSMutableSet new];
                                    [frame->stagingUploads addObject:texture];
                                }
                            }
                        }
                        renderBatch = frame ? rn_vk_render_batch_begin_async(vk) : rn_vk_render_batch_begin(vk);
                        if (!renderBatch) {
                            if (frame) frameOverlapDisabled = true;
                            [self fail:@"could not begin the render submission"];
                            break;
                        }
                        if (frame && frame->gpuPredecessors.count)
                            rn_vk_render_batch_resource_barrier_gpu(renderBatch);
                    } else if (enc < 0) {
                        rn_vk_render_batch_abort(renderBatch);
                        renderBatch = NULL;
                        rn_finish_dma_import(&deferredDma, NO);
                        [self fail:@"the IOSurface host copy could not be encoded"];
                        break;
                    }
                }
                passCount = 0;
                batchOps = 0;
                computeUploadCache.count = 0;
                computeUploadCache.next = 0;
            }
            if (batchDirect) {
                RedNaviMTLComputePipelineState *__unsafe_unretained pipeline = dispatch->pso;
                rn_vk_compute *compute = NULL;
                unsigned nbind = 0;
                const unsigned *kind = NULL, *metalIndex = NULL, *counts = NULL;
                NSString *error = nil;
                rn_vk_arg args[RN_VK_MAX_BINDINGS];
                if (!rn_resolve_dispatch_pipeline(vk, dispatch, &compute, &nbind, &kind, &metalIndex, &counts, &error)) {
                    if (!error) error = @"compute pipeline variant for threadgroup memory failed";
                } else {
                    error = rn_bind_dispatch_args(vk, renderBatch, dispatch, compute,
                        nbind, kind, metalIndex, counts, args, renderUploads, &computeUploadCache);
                }
                int rc = 0;
                if (!error) {
                    const uint32_t groups[] = {(uint32_t)dispatch->groups.width, (uint32_t)dispatch->groups.height, (uint32_t)dispatch->groups.depth};
                    const uint32_t grid[] = {(uint32_t)dispatch->threads.width, (uint32_t)dispatch->threads.height, (uint32_t)dispatch->threads.depth};
                    const uint32_t local[] = {(uint32_t)dispatch->tpt.width, (uint32_t)dispatch->tpt.height, (uint32_t)dispatch->tpt.depth};
                    rc = rn_vk_render_batch_dispatch_direct_ex(renderBatch, compute, args,
                        dispatch->pushLen ? dispatch->push : NULL, groups, grid, local, dispatch->concurrent ? 1 : 0);
                    if (rc) {
                        rn_log("the dispatch of %s was refused (%d): %s", pipeline->kernelName ? pipeline->kernelName.UTF8String : "?", rc, rn_vk_last_error(vk));
                        if (frame) error = [NSString stringWithFormat:@"batched compute dispatch failed (%d)", rc];
                        else if (rc == 4) error = @"a buffer offset is not a multiple of the storage buffer offset alignment, or beyond the buffer";
                        else if (rc == 6) error = @"a resource of the pipeline is missing or cannot be used as bound (a texture whose format cannot be a storage image?)";
                        else error = [NSString stringWithFormat:@"dispatch failed (%d)", rc];
                    }
                }
                if (error) {
                    if (!frame) {
                        const BOOL intactProducer = (passCount > 0 || batchOps > 0) && (rc == 0 || rc == 4 || rc == 5 || rc == 6);
                        if (intactProducer) {
                            finishSegmentBatch(renderBatch, renderUploads, NO, nil);
                            renderBatch = NULL;
                            if (deferredDma.count && !rn_finish_dma_import(&deferredDma, st != MTLCommandBufferStatusError))
                                [self fail:@"the IOSurface read lock could not be released"];
                            if (st != MTLCommandBufferStatusError) batchFirst = NSNotFound;
                        } else {
                            rn_vk_render_batch_abort(renderBatch);
                            renderBatch = NULL;
                            rn_finish_uploads(vk, renderUploads, YES);
                            [renderUploads removeAllObjects];
                            if (deferredDma.count) rn_finish_dma_import(&deferredDma, NO);
                        }
                    }
                    [self fail:error];
                    break;
                }
                batchOps++;
                id next = index + 1 < records.count ? records[index + 1] : nil;
                const BOOL endOfSeg = rec == lastRecord || rn_sync_record(next);
                if (endOfSeg) {
                    if (st != MTLCommandBufferStatusError)
                        rn_encode_shared_surface_exports(renderBatch, sharedSurface, surfWritten, scanout.copies, scanoutCount, disallowSharedExport, &sharedExported, &sharedMirrorExported);
                    if (frame && (rec == lastRecord || st == MTLCommandBufferStatusError)) {
                        if (rec == lastRecord && st != MTLCommandBufferStatusError)
                            asyncExportTex = encodeHostExports(renderBatch, &asyncExportStart);
                        break;
                    }
                    finishSegmentBatch(renderBatch, renderUploads, st != MTLCommandBufferStatusError, next);
                    renderBatch = NULL;
                    if (deferredDma.count && !rn_finish_dma_import(&deferredDma, st != MTLCommandBufferStatusError))
                        [self fail:@"the IOSurface read lock could not be released"];
                }
                continue;
            }
            if (barrierOnlyOp) {
                rn_vk_render_batch_resource_barrier_gpu(renderBatch);
                id next = index + 1 < records.count ? records[index + 1] : nil;
                const BOOL endOfSeg = rec == lastRecord || rn_sync_record(next);
                if (frame && (rec == lastRecord || st == MTLCommandBufferStatusError)) {
                    if (rec == lastRecord && st != MTLCommandBufferStatusError)
                        asyncExportTex = encodeHostExports(renderBatch, &asyncExportStart);
                    break;
                }
                if (endOfSeg) {
                    finishSegmentBatch(renderBatch, renderUploads, st != MTLCommandBufferStatusError, next);
                    renderBatch = NULL;
                    if (deferredDma.count && !rn_finish_dma_import(&deferredDma, st != MTLCommandBufferStatusError))
                        [self fail:@"the IOSurface read lock could not be released"];
                }
                continue;
            }
            if (counterOp) {
                RNCounterOp *op = rec;
                int cok = 1;
                if (op->kind == 0) cok = rn_vk_render_batch_write_timestamp(renderBatch, op->csb->pool, op->index, op->bottomOfPipe ? 1 : 0);
                else if (op->kind == 1) cok = rn_vk_render_batch_resolve_counters(renderBatch, op->csb->pool, op->index, op->count, op->dst->b, op->dstOffset);
                if (!cok) [self fail:@"GPU counter sample operation failed"];
                id next = index + 1 < records.count ? records[index + 1] : nil;
                const BOOL endOfSeg = rec == lastRecord || rn_sync_record(next);
                if (endOfSeg) {
                    finishSegmentBatch(renderBatch, renderUploads, st != MTLCommandBufferStatusError, next);
                    renderBatch = NULL;
                    if (deferredDma.count && !rn_finish_dma_import(&deferredDma, st != MTLCommandBufferStatusError))
                        [self fail:@"the IOSurface read lock could not be released"];
                }
                continue;
            }
            if (gpuBlit) {
                if (!renderUploads) renderUploads = [NSMutableArray new];
                NSString *blitErr = nil;
                const int brc = rn_encode_gpu_blit(renderBatch, (RNBlit *)rec, renderUploads, &blitErr);
                if (brc == 1) {
                    id next = index + 1 < records.count ? records[index + 1] : nil;
                    const BOOL nextIsSync = rn_sync_record(next);
                    const BOOL keepForPair = nextIsSync && canPairGpuWait && !noCopy.count && !surfWritten.count &&
                        !surfaceReads.count && rn_gpu_wait_pair(records, index + 1, dev);
                    const BOOL endOfSeg = pairedSignal || rec == lastRecord || (nextIsSync && !keepForPair);
                    if (endOfSeg && st != MTLCommandBufferStatusError)
                        rn_encode_shared_surface_exports(renderBatch, sharedSurface, surfWritten, scanout.copies, scanoutCount, disallowSharedExport, &sharedExported, &sharedMirrorExported);
                    if (frame && (rec == lastRecord || st == MTLCommandBufferStatusError)) {
                        if (rec == lastRecord && st != MTLCommandBufferStatusError)
                            asyncExportTex = encodeHostExports(renderBatch, &asyncExportStart);
                        break;
                    }
                    if (endOfSeg) {
                        rn_vk_submit_observer previous = {0};
                        if (pairedSignal) previous = rn_vk_observe_submits((rn_vk_submit_observer){
                            rn_command_accepted, (__bridge void *)self});
                        finishSegmentBatch(renderBatch, renderUploads, st != MTLCommandBufferStatusError, next);
                        if (pairedSignal) rn_vk_observe_submits(previous);
                        renderBatch = NULL;
                        if (deferredDma.count && !rn_finish_dma_import(&deferredDma, st != MTLCommandBufferStatusError))
                            [self fail:@"the IOSurface read lock could not be released"];
                        if (pairedSignal && st != MTLCommandBufferStatusError) {
                            if ([pairedSignal isKindOfClass:[RNFenceOp class]]) {
                                RNFenceOp *op = pairedSignal;
                                [op->ticket signal];
                            } else {
                                RNEventOp *op = pairedSignal;
                                [op->event signalValueAtLeast:op->value];
                            }
                        }
                        // Import scanning stopped at the paired signal. The
                        // in-batch consumer only used buffers without host
                        // backing. Resume normal host imports for the tail.
                        if (pairedSignal) importSegment = YES;
                        pairedSignal = nil;
                    }
                    continue;
                }
                if (brc < 0) {
                    [self fail:blitErr ?: @"blit failed"];
                    if (!frame) {
                        rn_vk_render_batch_abort(renderBatch);
                        renderBatch = NULL;
                        rn_finish_uploads(vk, renderUploads, YES);
                        if (deferredDma.count) rn_finish_dma_import(&deferredDma, NO);
                    }
                    break;
                }
                // brc == 0: layout/overlap requires CPU fallback; finish recorded GPU work first.
                finishSegmentBatch(renderBatch, renderUploads, NO, nil);
                renderBatch = NULL;
                if (deferredDma.count && !rn_finish_dma_import(&deferredDma, st != MTLCommandBufferStatusError)) {
                    [self fail:@"the IOSurface read lock could not be released"];
                    break;
                }
                if (st != MTLCommandBufferStatusError) {
                    NSString *why = rn_run_blit((RNBlit *)rec);
                    if (why) [self fail:why];
                }
                continue;
            }
            if (!renderUploads && (((RNRenderPass *)rec)->splitDepthTex || ((RNRenderPass *)rec)->splitStencilTex))
                renderUploads = [NSMutableArray new];
            [self runRenderPass:rec batch:renderBatch uploads:renderUploads legacyScanout:!direct];
            if (st == MTLCommandBufferStatusError && !frame) {      // a failed pass: nothing partly recorded is submitted
                rn_vk_render_batch_abort(renderBatch);
                renderBatch = NULL;
                rn_finish_uploads(vk, renderUploads, YES);
                if (deferredDma.count) rn_finish_dma_import(&deferredDma, NO);
                break;
            }
            if (++passCount == batchLimit || rec == lastRecord || st == MTLCommandBufferStatusError) {
                if (direct && rec == lastRecord && st != MTLCommandBufferStatusError) {
                    BOOL abortFailed = NO;
                    scanoutCount = rn_encode_scanout_copies(renderBatch, direct, surfWritten, scanout.copies, unobserved, &abortFailed);
                    if (abortFailed) {
                        [self fail:@"the display rejected a scanout lease abort"];
                        rn_vk_render_batch_abort(renderBatch);
                        renderBatch = NULL;
                        rn_finish_uploads(vk, renderUploads, YES);
                        if (deferredDma.count) rn_finish_dma_import(&deferredDma, NO);
                        break;
                    }
                    if (env->skipScanoutSourceReadback) {
                        RNRenderPass *finalPass = rec;
                        NSMutableSet *sampledForScanout = [NSMutableSet new];
                        RedNaviMTLTexture *output = finalPass->nt == 1 ? finalPass->tex[0] : nil;
                        while (output && output->parent) output = output->parent;
                        for (unsigned copy = 0; copy < scanoutCount; copy++) {
                            if (output != scanout.copies[copy].texture) continue;
                            for (uint32_t di = 0; di < finalPass->drawCount; di++) {
                                const RNDraw *draw = &finalPass->draws[di];
                                RedNaviMTLRenderPipelineState *pipeline = draw->pso;
                                if (!pipeline) continue;
                                for (unsigned stage = 0; stage < 2; stage++) {
                                    if (!draw->texMask[stage]) continue;
                                    for (unsigned i = 0; i < pipeline->n[stage]; i++) {
                                        if ((pipeline->kind[stage][i] & 0xff) != RN_VK_SAMPLED_IMAGE) continue;
                                        unsigned first = pipeline->mi[stage][i], count = MAX(1u, pipeline->count[stage][i]);
                                        for (unsigned j = 0; j < count && first + j < RN_MTL_MAX_TEXTURES; j++) {
                                            if (!((draw->texMask[stage] >> (first + j)) & 1ull)) continue;
                                            RedNaviMTLTexture *source = draw->texs[stage][first + j];
                                            while (source && source->parent) source = source->parent;
                                            if (source && source->surf && ![disallowSharedExport containsObject:source]) {
                                                [sampledForScanout addObject:source];
                                                rn_vk_image_set_scanout_source(source->img);
                                            }
                                        }
                                    }
                                }
                            }
                        }
                        for (RedNaviMTLTexture *texture in surfWritten) {
                            int untrusted = 0;
                            rn_vk_image_surface_seed(texture->img, NULL, &untrusted, NULL);
                            if (!texture->surf || untrusted || rn_surface_requires_pixel_check((uint32_t)texture->w, (uint32_t)texture->h) ||
                                (size_t)texture->w * texture->h * texture->texel <= RN_DMA_HASH_ALWAYS_BYTES ||
                                !rn_vk_image_scanout_source(texture->img) || [disallowSharedExport containsObject:texture]) continue;
                            // A source produced in an earlier batch can stay on the GPU through the final scanout draw (opt-in aggressive mode).
                            if (!rn_vk_render_batch_writes_image(renderBatch, texture->img) &&
                                !(env->skipScanoutSourceAggressive && [sampledForScanout containsObject:texture] &&
                                  rn_vk_image_is_initialized(texture->img) && !rn_vk_image_has_host_upload(texture->img))) continue;
                            BOOL alreadyScanout = NO;
                            for (unsigned i = 0; i < scanoutCount; i++)
                                if (scanout.copies[i].texture == texture && scanout.copies[i].skipWriteback) { alreadyScanout = YES; break; }
                            if (alreadyScanout) continue;
                            rn_vk_render_batch_skip_readback(renderBatch, texture->img);
                            if (!scanoutSourceSkipped) scanoutSourceSkipped = [NSMutableSet new];
                            [scanoutSourceSkipped addObject:texture];
                        }
                    }
                }
                id next = index + 1 < records.count ? records[index + 1] : nil;
                const BOOL endOfSeg = rec == lastRecord || rn_sync_record(next);
                if (endOfSeg && st != MTLCommandBufferStatusError)
                    rn_encode_shared_surface_exports(renderBatch, sharedSurface, surfWritten, scanout.copies, scanoutCount, disallowSharedExport, &sharedExported, &sharedMirrorExported);
                if (frame && (rec == lastRecord || st == MTLCommandBufferStatusError)) {
                    if (rec == lastRecord && st != MTLCommandBufferStatusError)
                        asyncExportTex = encodeHostExports(renderBatch, &asyncExportStart);
                    break;
                }
                if (!dumpPasses && rec != lastRecord && st != MTLCommandBufferStatusError &&
                    index + 1 < records.count &&
                    ([records[index + 1] isKindOfClass:[RNRenderPass class]] ||
                     ([records[index + 1] isKindOfClass:[RNBlit class]] && rn_blit_can_run_on_gpu(records[index + 1])) ||
                     ([records[index + 1] isKindOfClass:[RNDispatch class]] && rn_dispatch_can_batch_direct(records[index + 1], env))))
                    rn_vk_render_batch_defer_readbacks(renderBatch);
                finishSegmentBatch(renderBatch, renderUploads, endOfSeg && st != MTLCommandBufferStatusError, next);
                renderBatch = NULL;
                if (deferredDma.count && !rn_finish_dma_import(&deferredDma, st != MTLCommandBufferStatusError))
                    [self fail:@"the IOSurface read lock could not be released"];
                if (dumpPasses && st != MTLCommandBufferStatusError) [self dumpRenderTarget:rec directory:dumpPasses];
            }
            continue;
        }
        if (st == MTLCommandBufferStatusError) break;
        if ([rec isKindOfClass:[RNBlit class]]) {
            // A CPU-only blit runs now: what the render batch recorded so far must run first.
            if (renderBatch) { [self finishRenderBatch:renderBatch uploads:renderUploads]; renderBatch = NULL; }
            [RedNaviMTLBuffer flushDirtyManagedSync:vk];
            NSString *why = rn_run_blit(rec); if (why) [self fail:why]; continue;
        }
        if ([rec isKindOfClass:[RNSurfaceSync class]]) continue;   // the segment ended above: its surfaces are written, the next record imports again
        if ([rec isKindOfClass:[RNFenceOp class]]) {
            RNFenceOp *op = rec;
            if (op->barrierOnly) {
                if (!rn_vk_resource_barrier(vk)) [self fail:@"the GPU stage barrier failed"];
            } else if (!op->ticket) [self fail:@"fence has no matching update or belongs to another device"];
            else if (op->wait) {
                [self publishScheduled];
                if (env->gpuSync && [op->ticket isSignaled]) continue;
                if (executionQueue) rn_frame_leave(nil);
                BOOL ready = [op->ticket wait];
                if (executionQueue) rn_frame_enter(nil);
                if (!ready) [self fail:@"waiting for the fence timed out"];
            } else if (foldedFenceUpdate == op || rn_vk_resource_barrier(vk)) {
                foldedFenceUpdate = nil;
                [op->ticket signal];
            } else [self fail:@"the GPU fence barrier failed"];
            continue;
        }
        if ([rec isKindOfClass:[RNEventOp class]]) {
            RNEventOp *o = rec;
            if (![o->event isKindOfClass:[RedNaviMTLSharedEvent class]]) { [self fail:@"an event that is not from RedNavi"]; break; }
            // the batch ends first: a signal must not run ahead of the work before it, and a wait must not hold the card lock
            if (renderBatch) { [self finishRenderBatch:renderBatch uploads:renderUploads]; renderBatch = NULL; }
            if (!o->wait) {
                [self publishScheduled];
                [o->event signalValueAtLeast:o->value];
            }
            else {
                [self publishScheduled];
                if (env->gpuSync && o->event.signaledValue >= o->value) continue;
                if (executionQueue) rn_frame_leave(nil);
                BOOL ready = [o->event waitFor:o->value timeoutMS:10000];
                if (executionQueue) rn_frame_enter(nil);
                if (!ready) [self fail:[NSString stringWithFormat:@"waiting for an event to reach %llu timed out after 10 s (it is at %llu)", o->value, o->event.signaledValue]];
            }
            continue;
        }
        if ([rec isKindOfClass:[RNICBRangeRead class]]) {
            NSString *reason = [(RNICBRangeRead *)rec readOnDevice:vk];
            if (reason) [self fail:reason];
            continue;
        }
        if ([rec isKindOfClass:[RNICBBlit class]]) {
            [(RNICBBlit *)rec run];
            continue;
        }
        if ([rec isKindOfClass:[RNAccelOp class]]) {
            [RedNaviMTLBuffer flushDirtyManagedSync:vk];
            NSUInteger endIdx = index;
            while (endIdx + 1 < records.count && [records[endIdx + 1] isKindOfClass:[RNAccelOp class]])
                endIdx++;
            if (endIdx == index) {
                NSString *reason = [(RNAccelOp *)rec runOnDevice:vk];
                if (reason) [self fail:reason];
            } else {
                rn_vk_accel_batch *ab = rn_vk_accel_batch_begin(vk);
                if (!ab) {
                    [self fail:@"Could not begin acceleration structure batch"];
                } else {
                    NSString *reason = nil;
                    for (NSUInteger k = index; k <= endIdx && !reason; k++)
                        reason = [(RNAccelOp *)records[k] encodeIntoBatch:ab device:vk];
                    int frc = rn_vk_accel_batch_finish(ab, reason == nil);
                    if (reason) [self fail:reason];
                    else if (frc) [self fail:@"Batched acceleration structure submission failed"];
                }
                index = endIdx;
            }
            continue;
        }
        if ([rec isKindOfClass:[RNSparseOp class]]) {
            RNSparseOp *firstOp = rec;
            if (!firstOp->dstTexture && !firstOp->indirectBuf && firstOp->texture && firstOp->texture->img && firstOp->texture->isSparse_) {
                NSUInteger endIdx = index;
                while (endIdx + 1 < records.count && [records[endIdx + 1] isKindOfClass:[RNSparseOp class]]) {
                    RNSparseOp *nextOp = records[endIdx + 1];
                    if (nextOp->dstTexture || nextOp->indirectBuf ||
                        nextOp->texture != firstOp->texture || nextOp->mode != firstOp->mode)
                        break;
                    endIdx++;
                }
                if (endIdx > index) {
                    const uint32_t nregs = (uint32_t)(endIdx - index + 1);
                    rn_vk_sparse_region *regs = calloc(nregs, sizeof(*regs));
                    if (!regs) {
                        [self fail:@"Out of memory batching sparse texture mappings"];
                    } else {
                        for (uint32_t k = 0; k < nregs; k++) {
                            RNSparseOp *op = records[index + k];
                            regs[k] = (rn_vk_sparse_region){
                                .mip = (uint32_t)op->mipLevel, .slice = (uint32_t)op->slice,
                                .tx = (uint32_t)op->region.origin.x, .ty = (uint32_t)op->region.origin.y, .tz = (uint32_t)op->region.origin.z,
                                .tw_cnt = (uint32_t)op->region.size.width, .th_cnt = (uint32_t)op->region.size.height, .td_cnt = (uint32_t)op->region.size.depth,
                            };
                        }
                        const int map = (firstOp->mode == MTLSparseTextureMappingModeMap) ? 1 : 0;
                        if (rn_vk_sparse_bind_batch(vk, firstOp->texture->img, regs, nregs, map))
                            [self fail:@"Batched sparse texture mapping failed"];
                        free(regs);
                    }
                    index = endIdx;
                    continue;
                }
            }
            NSString *reason = [firstOp runOnDevice:vk];
            if (reason) [self fail:reason];
            continue;
        }
        Class tileDispCls = objc_lookUpClass("RNTileDispatch");
        if (tileDispCls && [rec isKindOfClass:tileDispCls]) {
            [RedNaviMTLBuffer flushDirtyManagedSync:vk];
            NSString *reason = [(id)rec runOnDevice:vk];
            if (reason) [self fail:reason];
            continue;
        }
        RNDispatch *d = dispatch;
        if (!d) { [self fail:@"unexpected command buffer record"]; break; }
        RedNaviMTLComputePipelineState *p = d->pso;
        if (!p->c) { rn_log("a dispatch of a compute pipeline that could not be built does nothing"); continue; }
        [RedNaviMTLBuffer flushDirtyManagedSync:vk];
        rn_vk_compute *compute = p->c;
        unsigned nbind = p->nbind;
        const unsigned *kind = p->kind;
        const unsigned *metalIndex = p->metalIndex;
        const unsigned *counts = p->count;
        if (p->tgMask) {
            rn_air_tg tgs[RN_MTL_MAX_THREADGROUP];
            unsigned ntgs = 0;
            for (unsigned i = 0; i < RN_MTL_MAX_THREADGROUP; i++) {
                if ((p->tgMask & (1u << i)) && d->tgBytes[i]) tgs[ntgs++] = (rn_air_tg){i, d->tgBytes[i]};
            }
            if (ntgs) {
                NSString *tgErr = nil;
                const RNComputeTGVariant *v = rn_compute_variant_for(p, vk, tgs, ntgs, &tgErr);
                if (!v) { [self fail:tgErr ?: @"compute pipeline variant for threadgroup memory failed"]; break; }
                compute = v->c;
                nbind = v->nbind;
                kind = v->kind;
                metalIndex = v->metalIndex;
                counts = v->count;
            }
        }
        rn_vk_arg av[RN_VK_MAX_BINDINGS];
        NSMutableArray<NSValue *> *temps = [NSMutableArray new];
        NSString *bad = rn_bind_dispatch_args(vk, NULL, d, compute, nbind, kind, metalIndex, counts, av, temps, NULL);
        if (bad) { rn_finish_uploads(vk, temps, YES); [self fail:bad]; break; }
        const uint32_t groups[3] = {(uint32_t)d->groups.width, (uint32_t)d->groups.height, (uint32_t)d->groups.depth};
        const uint32_t local[3] = {(uint32_t)d->tpt.width, (uint32_t)d->tpt.height, (uint32_t)d->tpt.depth};
        const uint32_t grid[3] = {(uint32_t)d->threads.width, (uint32_t)d->threads.height, (uint32_t)d->threads.depth};
        const void *push = d->pushLen ? d->push : NULL;
        int rc;
        if (d->indirect) {
            if (d->offset % 4 || d->offset > d->indirect->len || 3 * sizeof(uint32_t) > d->indirect->len - d->offset) rc = 4;
            else if (batchIndirect) {
                rc = rn_vk_render_batch_dispatch_indirect(renderBatch, compute, av, push, local, d->indirect->b, d->offset);
                // An encoding refusal leaves the producer intact. Submit
                // it even when there is no consumer to run.
                const int result = rn_vk_render_batch_finish(renderBatch);
                renderBatch = NULL;
                rn_finish_uploads(vk, renderUploads, result == 0 || result == 5);
                [renderUploads removeAllObjects];
                if (!result || result == 5) batchFirst = NSNotFound;
                if (result) rc = result;
            } else {
                rc = rn_vk_dispatch_indirect(vk, compute, av, push, local, d->indirect->b, d->offset);
            }
        } else {
            rc = p->dyn ? rn_vk_dispatch_threads(vk, compute, av, grid, local) : rn_vk_dispatch(vk, compute, av, push, groups, local);
        }
        rn_finish_uploads(vk, temps, rc == 0);
        if (!rc && rn_diag) {
            static _Atomic uint64_t standInsSeen;
            const uint64_t made = rn_vk_store_proxies_made();
            if (atomic_exchange(&standInsSeen, made) != made)
                rn_log("the kernel %s writes a texture through a linear stand-in (its format cannot be a storage image): %llu made so far", p->kernelName ? p->kernelName.UTF8String : "?", (unsigned long long)made);
        }
        if (rc) {
            rn_log("the dispatch of %s was refused (%d): %s", p->kernelName ? p->kernelName.UTF8String : "?", rc, rn_vk_last_error(vk));
            // What was bound, so that a refusal names the texture and its format instead of leaving them to be guessed.
            for (unsigned i = 0; i < nbind; i++) {
                const unsigned k = kind[i] & 0xff;
                if (k != RN_VK_SAMPLED_IMAGE && k != RN_VK_STORAGE_IMAGE && k != RN_VK_STORAGE_MIP_CHAIN && k != RN_VK_UNIFORM_TEXEL_BUFFER && k != RN_VK_STORAGE_TEXEL_BUFFER) continue;
                RedNaviMTLTexture *t = metalIndex[i] < RN_MTL_MAX_TEXTURES ? d->texs[metalIndex[i]] : nil;
                if (!t) { rn_log("  binding %u (kind %u, texture index %u, %u descriptors): nothing bound", i, k, metalIndex[i], counts[i]); continue; }
                rn_log("  binding %u (kind %u, texture index %u, %u descriptors): %lux%lux%lu format %lu type %lu levels %lu samples %lu usage 0x%lx%s%s%s, storage image %d", i, k, metalIndex[i], counts[i],
                    (unsigned long)t->w, (unsigned long)t->h, (unsigned long)t->d, (unsigned long)t->pf, (unsigned long)t->ttype, (unsigned long)t->levels, (unsigned long)t->samples, (unsigned long)t->usage_,
                    t->surf ? ", IOSurface" : "", t->isTexBuffer ? ", texture buffer" : "",
                    t->parent ? [NSString stringWithFormat:@", view of format %lu", (unsigned long)t->parent->pf].UTF8String : "", t->img ? rn_vk_image_can_store(t->img) : -1);
            }
        }
        if (rc == 4) [self fail:@"a buffer offset is not a multiple of the storage buffer offset alignment, or beyond the buffer"];
        else if (rc == 6) [self fail:@"a resource of the pipeline is missing or cannot be used as bound (a texture whose format cannot be a storage image?)"];
        else if (rc) [self fail:[NSString stringWithFormat:@"dispatch failed (%d)", rc]];
    }
    if (failPhase < 0) {                        // every record ran: what a later failure leaves unconfirmed is the render submission still open, if any
        execPhase = 3; execIndex = NSNotFound;
        tailFirst = renderBatch ? (batchFirst != NSNotFound ? batchFirst : records.count ? records.count - 1 : 0) : NSNotFound;
    }
    __block BOOL scanoutSeedAlreadyAdvanced = NO;
    __block BOOL scanoutHandedOffAsync = NO;
    __block uint32_t scanoutHandedOffSeed = 0;
    void (^finishHandoff)(void) = ^{
        if (rn_vk_device_quarantined(vk)) {
            if (self->st != MTLCommandBufferStatusError) [self fail:@"GPU completion could not be confirmed"];
            rn_quarantine_retain_object(self, NO, 0);
            return;
        }
        const uint64_t rendered = profile ? clock_gettime_nsec_np(CLOCK_UPTIME_RAW) : 0;
        if (self->st != MTLCommandBufferStatusError) {
            for (RedNaviMTLTexture *texture in surfWritten) {
                if (!texture->surf) continue;
                if ([hostExported containsObject:texture]) {
                    if ([sharedMirrorExported containsObject:texture])
                        rn_publish_shared_surface_at_seed(texture, sharedSurface);
                    continue;
                }
                BOOL skip = NO;
                for (unsigned i = 0; i < scanoutCount; i++) {
                    if (scanout.copies[i].texture == texture && scanout.copies[i].skipWriteback) {
                        skip = YES;
                        break;
                    }
                }
                if (skip && scanoutSeedAlreadyAdvanced && scanoutCount == 1u && scanout.copies[0].texture == texture) {
                    // Seed was already advanced right after GPU submission; re-apply
                    // gpuSeedValid after rn_vk_render_batch_retire cleared it.
                    if (texture->surfSeedValid && texture->surfSeed == scanoutHandedOffSeed && texture->img)
                        rn_vk_image_set_gpu_seed(texture->img, scanoutHandedOffSeed);
                    continue;
                }
                const BOOL exportedShared = [sharedExported containsObject:texture];
                const BOOL skippedSource = [scanoutSourceSkipped containsObject:texture];
                BOOL ok;
                if (exportedShared) ok = rn_publish_shared_surface(texture, sharedSurface);
                else if (skip || skippedSource) ok = [texture advanceSurfaceSeedOnly];
                else ok = [texture syncToSurface];
                if (ok && !exportedShared && [sharedMirrorExported containsObject:texture])
                    rn_publish_shared_surface_at_seed(texture, sharedSurface);
                if (skippedSource || (!skip && !exportedShared && rn_vk_image_scanout_source(texture->img))) {
                    atomic_fetch_add(&g_late_candidates, 1);
                    atomic_fetch_add(&g_late_candidate_bytes, (unsigned long)texture->w * texture->h * texture->texel);
                }
                if (!ok) {
                    [self fail:@"the IOSurface could not be updated after GPU completion"];
                    break;
                }
            }
        }
        if (!direct && self->legacyFrame && self->st != MTLCommandBufferStatusError &&
            !rn_present_legacy_frame(vk, self->legacyFrame)) {
            [self fail:@"the completed frame could not be presented on scanout surface 0"];
            if (rn_vk_device_quarantined(vk)) {
                rn_quarantine_retain_object(self, NO, 0);
                return;
            }
        }
        const BOOL ready = self->st != MTLCommandBufferStatusError;
        if (!scanoutHandedOffAsync &&
            !rn_finish_scanout_copies(direct, scanout.copies, scanoutCount, ready, rn_scanout_finish))
            [self fail:@"the display rejected a scanout lease finish"];
        if (direct && self->st != MTLCommandBufferStatusError) {
            for (RedNaviMTLTexture *texture in surfWritten) {
                unsigned i = 0;
                while (i < scanoutCount && scanout.copies[i].texture != texture) i++;
                const BOOL staged = !texture->surf || i != scanoutCount || [unobserved containsObject:texture] ||
                    rn_stage_scanout(vk, direct, texture, [scanoutSourceSkipped containsObject:texture]);
                if (rn_vk_device_quarantined(vk)) {
                    rn_quarantine_retain_object(self, NO, 0);
                    [self fail:@"scanout copy completion could not be confirmed"];
                    return;
                }
                if (!staged) {
                    [self fail:@"the display rejected a staged scanout lease finish"];
                    break;
                }
            }
        }
        if (profile && surfWritten.count)
            rn_log("compositor stages: input %.3f ms, execution %.3f ms, IOSurface output %.3f ms",
                (imported - start) / 1e6, (rendered - imported) / 1e6, (clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - rendered) / 1e6);
        if (allowTrace && rn_trace_file_present())
            for (id rec in self->records) if ([rec isKindOfClass:[RNRenderPass class]]) { RNRenderPass *rp = rec; if (rp->nt && rp->tex[0]) rn_trace_dump(rp->tex[0], (unsigned)rp->drawCount); }
        [RedNaviMTLBuffer syncNoCopyIn:NO forBuffers:noCopy];
        if (self->st != MTLCommandBufferStatusError)
            [self presentQueuedDrawables];
    };

    if (rn_frame_dependency_failed(frame)) [self fail:@"a GPU dependency's producer failed"];
    if (frame && renderBatch && st == MTLCommandBufferStatusError) {
        rn_vk_render_batch_abort(renderBatch);
        finishHostExports(asyncExportTex, asyncExportStart, NO);
        rn_finish_uploads(vk, renderUploads, YES);
    } else if (frame && renderBatch) {
        RNDmaImport *asyncDma = NULL;
        if (deferredDma.count && !(asyncDma = rn_move_dma_import(&deferredDma))) {
            rn_vk_render_batch_abort(renderBatch);
            finishHostExports(asyncExportTex, asyncExportStart, NO);
            rn_finish_uploads(vk, renderUploads, YES);
            [self fail:@"out of memory for async IOSurface host import"];
        } else {
            BOOL canAsyncScanoutHandoff = NO;
            if (direct && rn_direct_scanout_async_fence_capable() &&
                scanoutCount == 1u && surfWritten.count == 1u &&
                scanout.copies[0].skipWriteback &&
                scanout.copies[0].texture == [surfWritten firstObject] &&
                scanout.copies[0].texture->surf != NULL &&
                !asyncExportTex.count && !hostExported.count &&
                !sharedExported.count && !sharedMirrorExported.count &&
                !noCopy.count && !presents.count && !self->legacyFrame &&
                !self->usedWriteTextures.count &&
                !(allowTrace && rn_trace_file_present())) {
                RedNaviMTLTexture *scanTex = scanout.copies[0].texture;
                BOOL aliasesDma = NO;
                if (asyncDma) {
                    const uint32_t scanSurfId = scanTex->surfId;
                    for (unsigned i = 0; i < asyncDma->count; i++) {
                        RedNaviMTLTexture *dt = asyncDma->entries[i].texture;
                        if (dt == scanTex || (scanSurfId && dt && dt->surfId == scanSurfId)) {
                            aliasesDma = YES;
                            break;
                        }
                    }
                }
                canAsyncScanoutHandoff = !aliasesDma;
            }
            RNFrameSubmission submitContext = {(__bridge void *)self, (__bridge void *)frame, canAsyncScanoutHandoff};
            rn_vk_submit_observer previous = rn_vk_observe_submits((rn_vk_submit_observer){
                rn_frame_accepted, &submitContext});
            int rc = rn_vk_render_batch_submit(renderBatch);
            rn_vk_observe_submits(previous);
            if (!rc) {
                if (canAsyncScanoutHandoff) {
                    RedNaviMTLTexture *scanTex = scanout.copies[0].texture;
                    if ([scanTex advanceSurfaceSeedOnly]) {
                        scanoutSeedAlreadyAdvanced = YES;
                        scanoutHandedOffSeed = scanTex->surfSeed;
                        if (rn_scanout_finish_pending(direct, scanout.copies[0].lease, scanTex->surfSeed) == kIOReturnSuccess) {
                            scanoutHandedOffAsync = YES;
                            atomic_store_explicit(&self->asyncScanoutHandedOff, 1u, memory_order_release);
                        }
                    }
                    [self publishScheduled];
                }
                [frameCondition lock];
                frame->batchSubmitted = YES;
                if (frameWaiters || synchronousWaiters) [frameCondition broadcast];
                [frameCondition unlock];
                const BOOL simpleRetire = !asyncDma && !asyncExportTex.count && !renderUploads.count &&
                    !surfWritten.count && !self->legacyFrame && !scanoutCount && !noCopy.count &&
                    !self->presents.count && !allowTrace;
                if (simpleRetire) {
                    // Fast retirement closure for pure GPU batches: avoids heap-copying
                    // finishHandoff/finishHostExports and __block forwarding structs per CB.
                    void (^runRetire)(void) = ^{
                        @autoreleasepool {
#ifdef RN_MTL_OFFSCREEN_TEST
                            const char *delay = getenv("RN_MTL_TEST_RETIRE_DELAY_MS");
                            if (delay) usleep((useconds_t)MIN(strtoul(delay, NULL, 10), 1000ul) * 1000u);
#endif
                            const int result = rn_vk_render_batch_retire(renderBatch);
                            if (result) {
                                frameOverlapDisabled = true;
                                [self fail:[NSString stringWithFormat:@"render submission failed (%d)", result]];
                            }
                            if (!result && rn_frame_dependency_failed(frame)) [self fail:@"a GPU dependency's producer failed"];
                            if (result == RN_VK_UNCONFIRMED || rn_vk_device_quarantined(vk)) {
                                if (self->st != MTLCommandBufferStatusError) [self fail:@"GPU completion could not be confirmed"];
                                rn_quarantine_retain_object(self, NO, 0);
                            }
                            atomic_store(&frame->gpuFailed, self->st == MTLCommandBufferStatusError);
                            if (!atomic_load(&frame->gpuFailed))
                                for (id signal in frame->trailingSignals) rn_frame_publish_signal(signal);
                            frame->gpuPredecessors = nil;
                            self->kernelEndTime_ = rn_now_sec();
                            self->gpuEndTime_ = self->kernelEndTime_;
                            [self publishCompletion];
                            rn_frame_leave(frame);
                        }
                    };
                    [self scheduleDeferredRetirement:runRetire frame:frame];
                    return YES;
                }
                __block RNDmaImport *retiredDma = asyncDma;
                void (^runRetire)(void) = ^{
                    @autoreleasepool {
#ifdef RN_MTL_OFFSCREEN_TEST
                        // Separate GPU submission from host retirement in the test without blocking GPU work.
                        const char *delay = getenv("RN_MTL_TEST_RETIRE_DELAY_MS");
                        if (delay) usleep((useconds_t)MIN(strtoul(delay, NULL, 10), 1000ul) * 1000u);
#endif
                        const int result = rn_vk_render_batch_retire(renderBatch);
                        if (result) {
                            frameOverlapDisabled = true;
                            [self fail:[NSString stringWithFormat:@"render submission failed (%d)", result]];
                        }
                        if (!result && rn_frame_dependency_failed(frame)) [self fail:@"a GPU dependency's producer failed"];
                        if (result == RN_VK_UNCONFIRMED) {
                            // Keep the recorded resources and raw uploads alive in the bounded
                            // quarantine ledger. The unconfirmed copy may still own its scanout reservation.
                            for (RedNaviMTLTexture *target in asyncExportTex)
                                rn_quarantine_retain_object(target, YES, (size_t)target->w * target->h * target->texel);
                            if (retiredDma) {
                                for (unsigned i = 0; i < retiredDma->count; i++) {
                                    RedNaviMTLTexture *t = retiredDma->entries[i].texture;
                                    rn_quarantine_retain_object(t, YES, (size_t)t->w * t->h * t->texel);
                                }
                                rn_free_dma_import(retiredDma);
                                free(retiredDma);
                                retiredDma = NULL;
                            }
                            rn_quarantine_retain_object(self, NO, 0);
                        } else {
                            if (retiredDma) {
                                if (!rn_finish_dma_import(retiredDma, result == 0))
                                    [self fail:@"the IOSurface read lock could not be released"];
                                free(retiredDma);
                                retiredDma = NULL;
                            }
                            finishHostExports(asyncExportTex, asyncExportStart, result == 0);
                            rn_finish_uploads(vk, renderUploads, result == 0);
                            finishHandoff();
                        }
                        atomic_store(&frame->gpuFailed, self->st == MTLCommandBufferStatusError);
                        if (!atomic_load(&frame->gpuFailed))
                            for (id signal in frame->trailingSignals) rn_frame_publish_signal(signal);
                        frame->gpuPredecessors = nil;
                        self->kernelEndTime_ = rn_now_sec();
                        self->gpuEndTime_ = self->kernelEndTime_;
                        [self publishCompletion];
                        rn_frame_leave(frame);
                    }
                };
                [self scheduleDeferredRetirement:runRetire frame:frame];
                return YES;
            }
            frameOverlapDisabled = true;
            if (asyncDma) {
                rn_finish_dma_import(asyncDma, NO);
                free(asyncDma);
            }
            finishHostExports(asyncExportTex, asyncExportStart, NO);
            rn_finish_uploads(vk, renderUploads, NO);
            [self fail:[NSString stringWithFormat:@"render submission failed (%d)", rc]];
        }
    } else if (renderBatch) [self finishRenderBatch:renderBatch uploads:renderUploads];
    if (deferredDma.count && !rn_finish_dma_import(&deferredDma, st != MTLCommandBufferStatusError))
        [self fail:@"the IOSurface read lock could not be released"];
    finishHandoff();
    return NO;
}
- (void)scheduleDeferredRetirement:(void (^)(void))runRetire frame:(RNFrameResources *)frame {
    os_unfair_lock_lock(&self->stateLock);
    const BOOL hasCallbacksOrPresents =
        self->scheduled.count != 0 || self->completed.count != 0 ||
        self->presents.count != 0 || self->scheduledHandlersDone != nil ||
        self->completedHandlersDone != nil || frame->trailingSignals.count != 0;
    os_unfair_lock_unlock(&self->stateLock);
    BOOL allowInlineRetire = !hasCallbacksOrPresents &&
        !atomic_load_explicit(&self->asyncScanoutHandedOff, memory_order_relaxed) &&
        atomic_load_explicit(&g_pendingFrameCount, memory_order_acquire) == 1u;
#ifdef RN_MTL_OFFSCREEN_TEST
    if (getenv("RN_MTL_TEST_RETIRE_DELAY_MS")) allowInlineRetire = NO;
#endif
    if (allowInlineRetire) {
        os_unfair_lock_lock(&self->stateLock);
        self->retireThunk = runRetire;
        atomic_store_explicit(&self->retireClaimed, 0u, memory_order_release);
        os_unfair_lock_unlock(&self->stateLock);
        dispatch_async(frameRetirement, ^{
            if (atomic_exchange_explicit(&self->retireClaimed, 1u, memory_order_acq_rel) != 0u) {
                // Inline retirement was claimed on waitUntilCompleted; hold this
                // serial frameRetirement slot until completion is published so
                // subsequent frames on frameRetirement preserve strict FIFO order.
                if (!(atomic_load_explicit(&self->stateBits, memory_order_acquire) & 4u)) {
                    dispatch_group_t g = nil;
                    os_unfair_lock_lock(&self->stateLock);
                    if (!(atomic_load_explicit(&self->stateBits, memory_order_relaxed) & 4u)) {
                        if (!self->completion) {
                            self->completion = dispatch_group_create();
                            dispatch_group_enter(self->completion);
                        }
                        g = self->completion;
                    }
                    os_unfair_lock_unlock(&self->stateLock);
                    if (g) dispatch_group_wait(g, DISPATCH_TIME_FOREVER);
                }
                return;
            }
            os_unfair_lock_lock(&self->stateLock);
            self->retireThunk = nil;
            os_unfair_lock_unlock(&self->stateLock);
            runRetire();
        });
    } else {
        dispatch_async(frameRetirement, runRetire);
    }
}
- (void)waitUntilCompleted {
    if (!(atomic_load_explicit(&stateBits, memory_order_acquire) & 4u)) {
        // When this is the sole pending GPU frame, retire directly on the waiting thread
        // to avoid a two-way GCD thread wakeup hop (caller -> frameRetirement -> caller).
        if (atomic_load_explicit(&g_pendingFrameCount, memory_order_acquire) == 1u) {
            void (^thunk)(void) = nil;
            os_unfair_lock_lock(&stateLock);
            if (retireThunk && atomic_load_explicit(&g_pendingFrameCount, memory_order_acquire) == 1u &&
                atomic_exchange_explicit(&retireClaimed, 1u, memory_order_acq_rel) == 0u) {
                thunk = retireThunk;
                retireThunk = nil;
            }
            os_unfair_lock_unlock(&stateLock);
            if (thunk) thunk();
        }
    }
    if (!(atomic_load_explicit(&stateBits, memory_order_acquire) & 4u)) {
        dispatch_group_t g = nil;
        os_unfair_lock_lock(&stateLock);
        if (submitted && !(atomic_load_explicit(&stateBits, memory_order_relaxed) & 4u)) {
            if (!completion) {
                completion = dispatch_group_create();
                dispatch_group_enter(completion);
            }
            g = completion;
        }
        os_unfair_lock_unlock(&stateLock);
        if (g) dispatch_group_wait(g, DISPATCH_TIME_FOREVER);
    }
    if (!inCommandHandler && completedHandlersDone) dispatch_group_wait(completedHandlersDone, DISPATCH_TIME_FOREVER);
}
@end


static BOOL rn_client_texture_descriptor_supported(MTLTextureDescriptor *desc) {
    return desc && desc.textureType == MTLTextureType2D &&
        desc.depth == 1 && desc.arrayLength == 1 &&
        desc.sampleCount == 1 && desc.mipmapLevelCount == 1;
}

static BOOL rn_client_texture_fits(RedNaviMTLTexture *texture, NSUInteger offset, NSUInteger pitch, NSUInteger length) {
    if (!texture || texture->ttype != MTLTextureType2D || texture->d != 1 ||
        texture->alen != 1 || texture->samples != 1 || texture->levels != 1 ||
        texture->blockDim > 1 || !texture->w || !texture->h) return NO;
    const NSUInteger row = texture->w * texture->texel;
    NSUInteger offsetLastRow;
    return offset <= length && pitch >= row &&
        !__builtin_mul_overflow(texture->h - 1, pitch, &offsetLastRow) &&
        offsetLastRow <= length - offset && row <= length - offset - offsetLastRow;
}

// Client-storage textures keep their backing buffer and refresh changed rows.
// Linear buffer/client-memory textures only describe mip level 0; returning nil for
// mipmapLevelCount > 1 matches Metal linear-texture rules and lets CoreAnimation fall back
// to newTextureWithDescriptor: + replaceRegion: + generateMipmapsForTexture:.
@implementation RedNaviMTLBuffer (RNTexture)
- (id<MTLTexture>)newTiledTextureWithDescriptor:(MTLTextureDescriptor *)desc offset:(NSUInteger)offset bytesPerRow:(NSUInteger)bytesPerRow { return [self newTextureWithDescriptor:desc offset:offset bytesPerRow:bytesPerRow]; }
- (id<MTLTexture>)newTextureWithDescriptor:(MTLTextureDescriptor *)desc offset:(NSUInteger)offset bytesPerRow:(NSUInteger)bytesPerRow {
    static int said;
    if (said < 12) { said++; rn_log("newTextureWithDescriptor:offset:bytesPerRow: on a buffer of %lu bytes: %lux%lu format %lu type %ld mips %lu offset %lu bytes per row %lu", (unsigned long)len, (unsigned long)desc.width, (unsigned long)desc.height, (unsigned long)desc.pixelFormat, (long)desc.textureType, (unsigned long)desc.mipmapLevelCount, (unsigned long)offset, (unsigned long)bytesPerRow); }
    if (desc.textureType == MTLTextureTypeTextureBuffer)
        return (id)[[RedNaviMTLTexture alloc] initTextureBufferWithDevice:dev buffer:self descriptor:desc offset:offset];
    if (!rn_client_texture_descriptor_supported(desc)) return nil;
    RedNaviMTLTexture *t = [[RedNaviMTLTexture alloc] initWithDevice:dev descriptor:desc];
    if (!t) return nil;
    if (!rn_client_texture_fits(t, offset, bytesPerRow, len)) {
        rn_log("texture over a buffer: %lux%lu with %u bytes per texel, offset %lu, bytes per row %lu does not fit a buffer of %lu bytes", (unsigned long)t->w, (unsigned long)t->h, t->texel, (unsigned long)offset, (unsigned long)bytesPerRow, (unsigned long)len);
        return nil;
    }
    t->srcBuf = self; t->srcOff = offset; t->srcBpr = bytesPerRow;
    // Defer the initial buffer->staging copy until GPU use, getBytes:, or a partial replaceRegion:.
    return (id)t;
}
@end


// A texture over memory the caller owns (the SPI CoreAnimation uses for "client storage" images, newTiledTextureWithBytesNoCopy:...): the rows are copied out of the memory before each
// command buffer that uses the texture (the caller may change them between frames) and the caller's deallocator runs when the texture goes.
static RedNaviMTLTexture *rn_texture_over_bytes(id<MTLDevice> dev, MTLTextureDescriptor *desc, void *bytes, NSUInteger len, NSUInteger off, NSUInteger bpr, void (^dealloc)(void *, NSUInteger)) {
    static int said;
    if (said < 12) { said++; rn_log("texture over client memory: %lux%lu format %lu mips %lu, %lu bytes, offset %lu, bytes per row %lu", (unsigned long)desc.width, (unsigned long)desc.height, (unsigned long)desc.pixelFormat, (unsigned long)desc.mipmapLevelCount, (unsigned long)len, (unsigned long)off, (unsigned long)bpr); }
    if (!bytes || !rn_client_texture_descriptor_supported(desc)) return nil;
    RedNaviMTLTexture *t = [[RedNaviMTLTexture alloc] initWithDevice:dev descriptor:desc];
    if (!t) return nil;
    if (!rn_client_texture_fits(t, off, bpr, len)) {
        rn_log("texture over client memory: %lux%lu with %u bytes per texel does not fit %lu bytes at offset %lu, bytes per row %lu", (unsigned long)t->w, (unsigned long)t->h, t->texel, (unsigned long)len, (unsigned long)off, (unsigned long)bpr);
        return nil;
    }
    t->srcRaw = (uint8_t *)bytes + off; t->srcBase = bytes; t->srcLen = len; t->srcBpr = bpr;
    if (dealloc) t->srcDealloc = [dealloc copy];
    [t syncFromBuffer];
    return t;
}

@interface RedNaviMTLCommandQueue : NSObject {
    id<MTLDevice> dev;
    NSString *label_;
    dispatch_queue_t executionQueue, completionHandlers;
    NSMutableSet *residencySets_;
    _Atomic uint32_t residencyCount;
    os_unfair_lock inlineLock;
    _Atomic uint32_t queuedBlocks;
}
- (instancetype)initWithDevice:(id<MTLDevice>)d;
- (NSArray *)committedResidencySnapshots;
@end
@implementation RedNaviMTLCommandQueue
+ (void)load { class_addProtocol(self, @protocol(MTLCommandQueue)); }
- (instancetype)initWithDevice:(id<MTLDevice>)d {
    if ((self = [super init])) {
        dev = d;
        residencySets_ = [NSMutableSet new];
        atomic_init(&residencyCount, 0);
        inlineLock = OS_UNFAIR_LOCK_INIT;
        atomic_init(&queuedBlocks, 0);
        dispatch_queue_attr_t hiAttr = dispatch_queue_attr_make_with_qos_class(DISPATCH_QUEUE_SERIAL, QOS_CLASS_USER_INTERACTIVE, 0);
        completionHandlers = dispatch_queue_create("org.rednavi.metal.handlers", hiAttr);
        if (rn_async_frames_enabled())
            executionQueue = dispatch_queue_create("org.rednavi.metal.command-queue", hiAttr);
    }
    return self;
}
- (id<MTLDevice>)device { return dev; }
- (NSString *)label { return label_; }
- (void)setLabel:(NSString *)l { label_ = [l copy]; }
- (id<MTLCommandBuffer>)commandBuffer {
    RedNaviMTLCommandBuffer *cb = [[RedNaviMTLCommandBuffer alloc] initWithQueue:(id)self device:dev executionQueue:executionQueue handlers:completionHandlers];
    if (cb && executionQueue) {
        cb->inlineQueueLock = &inlineLock;
        cb->inlineQueuePending = &queuedBlocks;
    }
    return (id)cb;
}
- (id<MTLCommandBuffer>)commandBufferWithUnretainedReferences { return [self commandBuffer]; }
// References are always retained (an unretained command buffer may be retained too). The error options are kept: see -[RedNaviMTLCommandBuffer error].
- (id<MTLCommandBuffer>)commandBufferWithDescriptor:(MTLCommandBufferDescriptor *)descriptor {
    RedNaviMTLCommandBuffer *buffer = (id)[self commandBuffer];
    if (buffer && descriptor) buffer->errorOptions_ = descriptor.errorOptions;
    return (id)buffer;
}
#if __has_include(<Metal/MTLResidencySet.h>)
- (void)addResidencySet:(id<MTLResidencySet>)residencySet API_AVAILABLE(macos(15.0)) {
    [self addResidencySets:&residencySet count:1];
}
- (void)addResidencySets:(const id<MTLResidencySet> _Nonnull [_Nonnull])residencySets count:(NSUInteger)count API_AVAILABLE(macos(15.0)) {
    if (!count) return;
    @synchronized (self) {
        NSMutableSet *combined = [residencySets_ mutableCopy];
        for (NSUInteger i = 0; i < count; i++)
            [combined addObject:rn_mtl3_check_residency_set(dev, residencySets[i])];
        rn_mtl3_require(combined.count <= 32, @"Command queue supports at most 32 residency sets");
        residencySets_ = combined;
        atomic_store_explicit(&residencyCount, (uint32_t)combined.count, memory_order_release);
    }
}
- (void)removeResidencySet:(id<MTLResidencySet>)residencySet API_AVAILABLE(macos(15.0)) {
    [self removeResidencySets:&residencySet count:1];
}
- (void)removeResidencySets:(const id<MTLResidencySet> _Nonnull [_Nonnull])residencySets count:(NSUInteger)count API_AVAILABLE(macos(15.0)) {
    if (!count) return;
    @synchronized (self) {
        for (NSUInteger i = 0; i < count; i++) [residencySets_ removeObject:residencySets[i]];
        atomic_store_explicit(&residencyCount, (uint32_t)residencySets_.count, memory_order_release);
    }
}
- (NSArray *)committedResidencySnapshots {
    if (!atomic_load_explicit(&residencyCount, memory_order_acquire)) return nil;
    @synchronized (self) {
        return rn_residency_snapshots(nil, residencySets_);
    }
}
#else
- (NSArray *)committedResidencySnapshots { return nil; }
#endif
- (void)insertDebugCaptureBoundary {}
- (uint64_t)globalTraceObjectID { return (uint64_t)(uintptr_t)self; }
- (BOOL)setGPUPriority:(NSUInteger)priority { (void)priority; return NO; }
- (BOOL)setGPUPriority:(NSUInteger)priority offset:(uint16_t)offset { (void)priority; (void)offset; return NO; }
- (BOOL)setBackgroundGPUPriority:(NSUInteger)priority { (void)priority; return NO; }
- (BOOL)setBackgroundGPUPriority:(NSUInteger)priority offset:(uint16_t)offset { (void)priority; (void)offset; return NO; }
- (BOOL)_setGPUPriority:(NSUInteger)priority backgroundPriority:(NSUInteger)backgroundPriority {
    (void)priority;
    (void)backgroundPriority;
    return NO;
}
- (NSUInteger)getGPUPriority { return 2; }
- (NSUInteger)getBackgroundGPUPriority { return 2; }
@end


#include "rn_mtl3_io.inc"

#if __has_include(<Metal/MTL4CommandQueue.h>)
#include "rn_mtl4.inc"
#endif

// ---------------------------------------------------------------------------------------------------------------------------------------- libraries and functions


// Function constants (docs/M6_WINDOWSERVER_STUDY.md: QuartzCore builds its shaders from one source with them). MTLFunctionConstantValues has no public way to read back what was set;
// its internal class has newIndexedConstantArray and newNamedConstantArray (MTLIndexedConstantValue: index, dataType, data; MTLNamedConstantValue: the same with name). They are private,
// so they are used only if the object answers them, and a macOS without them makes function specialization fail with a message instead of ignoring the values.
static unsigned rn_data_type_size(MTLDataType t) {
    switch (t) {
    case MTLDataTypeBool: case MTLDataTypeChar: case MTLDataTypeUChar: return 1;
    case MTLDataTypeBool2: case MTLDataTypeChar2: case MTLDataTypeUChar2: case MTLDataTypeShort: case MTLDataTypeUShort: case MTLDataTypeHalf: return 2;
    case MTLDataTypeBool3: case MTLDataTypeChar3: case MTLDataTypeUChar3: return 3;
    case MTLDataTypeBool4: case MTLDataTypeChar4: case MTLDataTypeUChar4: case MTLDataTypeShort2: case MTLDataTypeUShort2: case MTLDataTypeHalf2: case MTLDataTypeInt: case MTLDataTypeUInt: case MTLDataTypeFloat: return 4;
    case MTLDataTypeShort3: case MTLDataTypeUShort3: case MTLDataTypeHalf3: return 6;
    case MTLDataTypeShort4: case MTLDataTypeUShort4: case MTLDataTypeHalf4: case MTLDataTypeInt2: case MTLDataTypeUInt2: case MTLDataTypeFloat2: return 8;
    case MTLDataTypeInt3: case MTLDataTypeUInt3: case MTLDataTypeFloat3: return 12;
    case MTLDataTypeInt4: case MTLDataTypeUInt4: case MTLDataTypeFloat4: return 16;
    default: return 0;
    }
}

// An argument encoder over inline constants only (docs/M6_ARGUMENT_BUFFERS.md). Its spans give, for a run of argument IDs, where each element lives in one argument buffer;
// constantDataAtIndex: points into the destination buffer, never into the encoder. Resource arguments are not supported and their setters raise.
@interface RNInlineArgumentEncoder : NSObject {
    id<MTLDevice> dev;
    NSString *label_;
    uint64_t length_, alignment_;
    NSData *spans_;                                  // rn_air_inline_span[], validated, immutable
    RedNaviMTLBuffer *dst;
    NSUInteger base;
}
+ (instancetype)encoderWithDevice:(id<MTLDevice>)device length:(uint64_t)length alignment:(uint64_t)alignment spans:(const rn_air_inline_span *)spans count:(uint32_t)count reserved:(uint32_t)reserved;
@end

@implementation RNInlineArgumentEncoder
+ (void)load { class_addProtocol(self, @protocol(MTLArgumentEncoder)); }
+ (instancetype)encoderWithDevice:(id<MTLDevice>)device length:(uint64_t)length alignment:(uint64_t)alignment spans:(const rn_air_inline_span *)spans count:(uint32_t)count reserved:(uint32_t)reserved {
    if (reserved || !count || !spans || !length || !alignment || (alignment & (alignment - 1)) || length % alignment || length > NSUIntegerMax) return nil;
    for (uint32_t i = 0; i < count; i++) {
        const rn_air_inline_span *s = &spans[i];
        if (!s->count || !s->size || s->index > UINT32_MAX - (s->count - 1)) return nil;
        if (s->size > length || s->offset > length - s->size) return nil;
        if (s->count > 1) {
            if (!s->stride || s->stride < s->size) return nil;
            if ((length - s->size - s->offset) / s->stride < (uint64_t)(s->count - 1)) return nil;
        }
    }
    RNInlineArgumentEncoder *e = [RNInlineArgumentEncoder new];
    e->dev = device; e->length_ = length; e->alignment_ = alignment;
    e->spans_ = [NSData dataWithBytes:spans length:(size_t)count * sizeof(*spans)];
    return e;
}
- (id<MTLDevice>)device { return dev; }
- (NSString *)label { return label_; }
- (void)setLabel:(NSString *)l { label_ = [l copy]; }
- (NSUInteger)encodedLength { return (NSUInteger)length_; }
- (NSUInteger)alignment { return (NSUInteger)alignment_; }
- (BOOL)attachBuffer:(id<MTLBuffer>)buffer atOffset:(uint64_t)offset {
    dst = nil; base = 0;
    if (![buffer isKindOfClass:[RedNaviMTLBuffer class]]) return NO;
    RedNaviMTLBuffer *b = (RedNaviMTLBuffer *)buffer;
    if (b->dev != dev || [b storageMode] == MTLStorageModePrivate || [b isAliasable]) return NO;
    const uint8_t *contents = [b contents];
    if (!contents || offset % alignment_ || ((uintptr_t)contents + offset) % alignment_) return NO;
    if (offset > b->len || length_ > b->len - offset) return NO;
    dst = b; base = (NSUInteger)offset;
    return YES;
}
- (void)setArgumentBuffer:(id<MTLBuffer>)buffer offset:(NSUInteger)offset {
    if (!buffer) { dst = nil; base = 0; return; }
    (void)[self attachBuffer:buffer atOffset:offset];
}
- (void)setArgumentBuffer:(id<MTLBuffer>)buffer startOffset:(NSUInteger)startOffset arrayElement:(NSUInteger)element {
    dst = nil; base = 0;
    if (!buffer) return;
    uint64_t step, total;
    if (__builtin_mul_overflow((uint64_t)element, length_, &step) || __builtin_add_overflow(step, (uint64_t)startOffset, &total)) return;
    (void)[self attachBuffer:buffer atOffset:total];
}
- (void *)constantDataAtIndex:(NSUInteger)index {
    if (!dst) return NULL;
    uint8_t *contents = [dst contents];
    if (!contents) return NULL;
    const rn_air_inline_span *spans = spans_.bytes;
    for (NSUInteger i = spans_.length / sizeof(*spans); i-- > 0;) {
        const rn_air_inline_span *s = &spans[i];
        if (index < s->index || index - s->index >= s->count) continue;
        return contents + base + s->offset + (uint64_t)(index - s->index) * s->stride;
    }
    return NULL;
}
- (void)rejectResource { [NSException raise:NSInvalidArgumentException format:@"this argument encoder holds only inline constants"]; }
- (void)setBuffer:(id<MTLBuffer>)buffer offset:(NSUInteger)offset atIndex:(NSUInteger)index { [self rejectResource]; }
- (void)setBuffers:(const id<MTLBuffer> __unsafe_unretained [])buffers offsets:(const NSUInteger [])offsets withRange:(NSRange)range { [self rejectResource]; }
- (void)setTexture:(id<MTLTexture>)texture atIndex:(NSUInteger)index { [self rejectResource]; }
- (void)setTextures:(const id<MTLTexture> __unsafe_unretained [])textures withRange:(NSRange)range { [self rejectResource]; }
- (void)setSamplerState:(id<MTLSamplerState>)sampler atIndex:(NSUInteger)index { [self rejectResource]; }
- (void)setSamplerStates:(const id<MTLSamplerState> __unsafe_unretained [])samplers withRange:(NSRange)range { [self rejectResource]; }
- (void)setRenderPipelineState:(id<MTLRenderPipelineState>)pipeline atIndex:(NSUInteger)index { [self rejectResource]; }
- (void)setComputePipelineState:(id<MTLComputePipelineState>)pipeline atIndex:(NSUInteger)index { [self rejectResource]; }
- (id<MTLArgumentEncoder>)newArgumentEncoderForBufferAtIndex:(NSUInteger)index { return nil; }
@end

// What the plain C types of an argument descriptor take in Metal memory: a vector or matrix column of three lanes occupies four, a matrix is its columns one after the other.
static BOOL rn_inline_type_layout(MTLDataType t, uint64_t *size, uint64_t *alignment) {
    unsigned comp = 0, rows = 1, cols = 1;
    switch (t) {
#define RN_IT(name, c, r, k) case MTLDataType##name: comp = c; rows = r; cols = k; break;
    RN_IT(Float, 4, 1, 1) RN_IT(Float2, 4, 2, 1) RN_IT(Float3, 4, 3, 1) RN_IT(Float4, 4, 4, 1)
    RN_IT(Float2x2, 4, 2, 2) RN_IT(Float2x3, 4, 3, 2) RN_IT(Float2x4, 4, 4, 2)
    RN_IT(Float3x2, 4, 2, 3) RN_IT(Float3x3, 4, 3, 3) RN_IT(Float3x4, 4, 4, 3)
    RN_IT(Float4x2, 4, 2, 4) RN_IT(Float4x3, 4, 3, 4) RN_IT(Float4x4, 4, 4, 4)
    RN_IT(Half, 2, 1, 1) RN_IT(Half2, 2, 2, 1) RN_IT(Half3, 2, 3, 1) RN_IT(Half4, 2, 4, 1)
    RN_IT(Half2x2, 2, 2, 2) RN_IT(Half2x3, 2, 3, 2) RN_IT(Half2x4, 2, 4, 2)
    RN_IT(Half3x2, 2, 2, 3) RN_IT(Half3x3, 2, 3, 3) RN_IT(Half3x4, 2, 4, 3)
    RN_IT(Half4x2, 2, 2, 4) RN_IT(Half4x3, 2, 3, 4) RN_IT(Half4x4, 2, 4, 4)
    RN_IT(Int, 4, 1, 1) RN_IT(Int2, 4, 2, 1) RN_IT(Int3, 4, 3, 1) RN_IT(Int4, 4, 4, 1)
    RN_IT(UInt, 4, 1, 1) RN_IT(UInt2, 4, 2, 1) RN_IT(UInt3, 4, 3, 1) RN_IT(UInt4, 4, 4, 1)
    RN_IT(Short, 2, 1, 1) RN_IT(Short2, 2, 2, 1) RN_IT(Short3, 2, 3, 1) RN_IT(Short4, 2, 4, 1)
    RN_IT(UShort, 2, 1, 1) RN_IT(UShort2, 2, 2, 1) RN_IT(UShort3, 2, 3, 1) RN_IT(UShort4, 2, 4, 1)
    RN_IT(Char, 1, 1, 1) RN_IT(Char2, 1, 2, 1) RN_IT(Char3, 1, 3, 1) RN_IT(Char4, 1, 4, 1)
    RN_IT(UChar, 1, 1, 1) RN_IT(UChar2, 1, 2, 1) RN_IT(UChar3, 1, 3, 1) RN_IT(UChar4, 1, 4, 1)
    RN_IT(Bool, 1, 1, 1) RN_IT(Bool2, 1, 2, 1) RN_IT(Bool3, 1, 3, 1) RN_IT(Bool4, 1, 4, 1)
#undef RN_IT
    default: return NO;
    }
    const unsigned lanes = rows == 3 ? 4 : rows;
    const uint64_t column = (uint64_t)comp * lanes;
    *alignment = column;
    *size = column * cols;
    return YES;
}

// newArgumentEncoderWithArguments: for descriptors of inline constants. nil for anything else (a resource, a bad index or count, an alignment after the first descriptor).
static RNInlineArgumentEncoder *rn_inline_descriptor_encoder(id<MTLDevice> dev, NSArray<MTLArgumentDescriptor *> *descs) {
    if (![descs isKindOfClass:[NSArray class]] || !descs.count || descs.count > UINT32_MAX) return nil;
    NSMutableData *spans = [NSMutableData dataWithLength:descs.count * sizeof(rn_air_inline_span)];
    rn_air_inline_span *out = spans.mutableBytes;
    uint64_t end = 0, layoutAlign = 1;
    NSUInteger n = 0;
    for (MTLArgumentDescriptor *d in descs) {
        if (![d isKindOfClass:[MTLArgumentDescriptor class]]) return nil;
        uint64_t size, align;
        if (!rn_inline_type_layout(d.dataType, &size, &align)) return nil;
        if (align > layoutAlign) layoutAlign = align;                  // the layout's alignment is the natural one, not a block alignment
        const NSUInteger index = d.index, blockAlign = d.constantBlockAlignment;
        uint64_t count = d.arrayLength ? d.arrayLength : 1;
        if (index > UINT32_MAX || count > UINT32_MAX || index > UINT32_MAX - (count - 1)) return nil;
        if (blockAlign) {
            if (n || (blockAlign & (blockAlign - 1))) return nil;
            if (blockAlign > align) align = blockAlign;
        }
        uint64_t offset, total, aligned;
        if (__builtin_add_overflow(end, align - 1, &aligned)) return nil;
        offset = aligned & ~(align - 1);
        if (__builtin_mul_overflow(size, count, &total) || __builtin_add_overflow(offset, total, &end)) return nil;
        out[n++] = (rn_air_inline_span){(uint32_t)index, (uint32_t)count, offset, size, size};
    }
    uint64_t padded;
    if (__builtin_add_overflow(end, layoutAlign - 1, &padded)) return nil;
    const uint64_t length = padded & ~(layoutAlign - 1);
    return [RNInlineArgumentEncoder encoderWithDevice:dev length:length alignment:layoutAlign spans:out count:(uint32_t)n reserved:0];
}

#include "rn_mtl3_argbuf.inc"

static NSArray<NSDictionary *> *rn_capture_constants(MTLFunctionConstantValues *values, NSString **why) {
    if (!values) return nil;
    SEL si = sel_registerName("newIndexedConstantArray"), sn = sel_registerName("newNamedConstantArray");
    if (![values respondsToSelector:si] || ![values respondsToSelector:sn]) { *why = @"cannot read the function constant values on this macOS (private accessors missing)"; return nil; }
    NSMutableArray *out = [NSMutableArray array];
    NSArray *idx = ((id (*)(id, SEL))objc_msgSend)(values, si), *named = ((id (*)(id, SEL))objc_msgSend)(values, sn);
    for (int k = 0; k < 2; k++) for (id v in (k ? named : idx)) {
        if (![v respondsToSelector:@selector(dataType)] || ![v respondsToSelector:@selector(data)]) { *why = @"unexpected function constant value object"; return nil; }
        const MTLDataType t = ((MTLDataType (*)(id, SEL))objc_msgSend)(v, @selector(dataType));
        const unsigned n = rn_data_type_size(t);
        const void *p = ((const void *(*)(id, SEL))objc_msgSend)(v, @selector(data));
        if (!n || !p) { *why = [NSString stringWithFormat:@"function constant with data type %lu is not supported", (unsigned long)t]; return nil; }
        NSData *d = [NSData dataWithBytes:p length:n];
        if (k) [out addObject:@{@"name": ((NSString *(*)(id, SEL))objc_msgSend)(v, @selector(name)), @"data": d}];
        else [out addObject:@{@"index": @(((NSUInteger (*)(id, SEL))objc_msgSend)(v, @selector(index))), @"data": d}];
    }
    return out;
}
// The C array rn_air_translate_stage_fc takes, for a function's constants (the strings and data stay owned by `fcs`). nil when the count cannot be represented.
static NSData *rn_fc_storage(NSArray<NSDictionary *> *fcs) {
    const NSUInteger count = fcs.count;
    if (count > UINT_MAX || count > SIZE_MAX / sizeof(rn_air_const)) return nil;
    NSMutableData *storage = [NSMutableData dataWithLength:count * sizeof(rn_air_const)];
    if (!storage) return nil;
    rn_air_const *out = storage.mutableBytes;
    NSUInteger n = 0;
    for (NSDictionary *d in fcs) {
        NSData *data = d[@"data"];
        out[n++] = (rn_air_const){d[@"index"] ? (int32_t)[d[@"index"] intValue] : -1, d[@"name"] ? [d[@"name"] UTF8String] : NULL, (uint32_t)data.length, data.bytes};
    }
    return storage;
}

@class RedNaviMTLLibrary;
@interface RedNaviMTLFunction : NSObject {
@public
    NSString *name;
    MTLFunctionType type;
    NSData *bitcode;
    NSString *specializedName;
    id<MTLDevice> dev;
    RedNaviMTLLibrary *ownerLibrary;
    MTLFunctionConstantValues *rawConstantValues;
    MTLFunctionDescriptor *rawDescriptor;
    NSString *label_;
    NSArray<NSDictionary *> *fcs;                    // function constants: @"index" (NSNumber) or @"name", and @"data" (NSData)
    NSArray<id<MTLDynamicLibrary>> *libraryDependencies;
    NSArray<NSString *> *dependencyNames;
    NSURL *libraryURL;
    NSDictionary<NSString *, MTLFunctionConstant *> *constantMetadata;
    NSArray<MTLVertexAttribute *> *vertexMetadata;
    NSArray<MTLAttribute *> *stageInputMetadata;
    MTLPatchType patchType_;
    NSInteger patchControlPointCount_;
    uint32_t msTexMask;
    BOOL isGL;
    BOOL isSpecialized;
    os_unfair_lock shaLock;
    uint8_t bitcodeSha256[CC_SHA256_DIGEST_LENGTH];
    BOOL hasBitcodeSha256;
}
@end

static void rn_function_bitcode_sha256(RedNaviMTLFunction *fn, uint8_t out[CC_SHA256_DIGEST_LENGTH]) {
    if (!fn) { memset(out, 0, CC_SHA256_DIGEST_LENGTH); return; }
    os_unfair_lock_lock(&fn->shaLock);
    if (!fn->hasBitcodeSha256) {
        if (fn->bitcode.length) CC_SHA256(fn->bitcode.bytes, (CC_LONG)fn->bitcode.length, fn->bitcodeSha256);
        else memset(fn->bitcodeSha256, 0, CC_SHA256_DIGEST_LENGTH);
        fn->hasBitcodeSha256 = YES;
    }
    memcpy(out, fn->bitcodeSha256, CC_SHA256_DIGEST_LENGTH);
    os_unfair_lock_unlock(&fn->shaLock);
}
static RedNaviMTLFunction *rn_gl_function(id f, id<MTLDevice> dev, NSString **why);   // defined with the render pipeline: a GL request -> AIR through Apple's libGLVMPlugin
// The carrier a GL request arrives in for rn_gl_function. AppleMetalOpenGLRenderer on this macOS (Metal -89.4) makes a GL function with
// -[MTLFunction newFunctionWithPluginData:bitcodeType:]: the data is the front end's request (a uint32 kind, 1 vertex state, 2 fragment
// state, 3 a GLSL program, 4 an ARB program), not bitcode.
@interface RNGLPluginRequest : NSObject {
@public
    NSData *req;
    MTLFunctionType type;
    id<MTLDevice> dev;
}
@end
@implementation RNGLPluginRequest
- (id)bitcodeData { return req; }
- (NSUInteger)bitcodeType { return 1; }
- (MTLFunctionType)functionType { return type; }
- (id<MTLDevice>)device { return dev; }
- (NSString *)name { return @"#main"; }
@end
@implementation RedNaviMTLFunction
+ (void)load { class_addProtocol(self, @protocol(MTLFunction)); }
- (id<MTLDevice>)device { return dev; }
- (NSString *)name { return specializedName ?: name; }
- (NSString *)label { return label_; }
- (void)setLabel:(NSString *)l { label_ = [l copy]; }
- (MTLFunctionType)functionType { return type; }
- (MTLPatchType)patchType { return patchType_; }
- (NSInteger)patchControlPointCount { return patchControlPointCount_; }
- (NSArray<MTLVertexAttribute *> *)vertexAttributes { return vertexMetadata; }
- (NSArray<MTLAttribute *> *)stageInputAttributes { return stageInputMetadata; }
- (NSDictionary<NSString *, MTLFunctionConstant *> *)functionConstantsDictionary { return constantMetadata ?: @{}; }
- (MTLFunctionOptions)options { return MTLFunctionOptionNone; }
- (const void *)bitCodeHash {
    uint8_t digest[CC_SHA256_DIGEST_LENGTH];
    rn_function_bitcode_sha256(self, digest);
    return self->bitcodeSha256;
}
// An encoder for the argument buffer at a buffer index, from the translator's full Tier 2
// layout query (falling back to the legacy inline-only query on older pinned translators).
- (id<MTLArgumentEncoder>)newArgumentEncoderWithBufferIndex:(NSUInteger)bufferIndex {
    if (bufferIndex > UINT32_MAX || !bitcode.length || !name) return nil;
    NSData * __attribute__((objc_precise_lifetime)) fcStore = rn_fc_storage(fcs);
    if (!fcStore) return nil;
    const rn_air_const *fcc = fcStore.length ? fcStore.bytes : NULL;
    char err[300] = "";
    if (rn_air_has_argument_layout(NULL)) {
        rn_air_arg_layout layout = {0};
        if (!rn_air_get_argument_layout(NULL, bitcode.bytes, bitcode.length, name.UTF8String, fcc, (unsigned)fcs.count, (unsigned)bufferIndex, &layout, err, sizeof(err))) {
            NSData *tData = [NSData dataWithBytesNoCopy:layout.tables length:layout.table_count * sizeof(rn_air_arg_table) freeWhenDone:YES];
            NSData *eData = [NSData dataWithBytesNoCopy:layout.entries length:layout.entry_count * sizeof(rn_air_arg_entry) freeWhenDone:YES];
            return (id)[RedNaviMTLArgumentEncoder encoderWithDevice:dev tables:tData entries:eData tableIndex:0];
        }
        rn_log("newArgumentEncoderWithBufferIndex:%lu on %s: %s", (unsigned long)bufferIndex, name.UTF8String, err);
        return nil;
    }
    rn_air_inline_layout layout;
    if (rn_air_get_inline_layout(NULL, bitcode.bytes, bitcode.length, name.UTF8String, fcc, (unsigned)fcs.count, (unsigned)bufferIndex, &layout, err, sizeof(err))) {
        rn_log("newArgumentEncoderWithBufferIndex:%lu on %s: %s", (unsigned long)bufferIndex, name.UTF8String, err);
        return nil;
    }
    RNInlineArgumentEncoder *encoder = [RNInlineArgumentEncoder encoderWithDevice:dev length:layout.length alignment:layout.alignment spans:layout.spans count:layout.count reserved:layout.reserved];
    free(layout.spans);
    return (id)encoder;
}
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
static MTLArgument *rn_make_argbuf_reflection(NSUInteger bufferIndex, NSUInteger alignment, NSUInteger encodedLength);
#pragma clang diagnostic pop

- (id<MTLArgumentEncoder>)newArgumentEncoderWithBufferIndex:(NSUInteger)bufferIndex reflection:(MTLAutoreleasedArgument *)reflection {
    id<MTLArgumentEncoder> enc = [self newArgumentEncoderWithBufferIndex:bufferIndex];
    if (reflection) {
        *reflection = enc ? rn_make_argbuf_reflection(bufferIndex, enc.alignment ? enc.alignment : 16, enc.encodedLength) : nil;
    }
    return enc;
}
// AppleMetalOpenGLRenderer builds its GL shader functions through this function-level SPI on this macOS (2026-11-22, RX 7600; on the
// run of 2026-11-21 it used -newFunctionWithGLCoreIR: instead). Without it the renderer gets nil for both stages and every draw is skipped.
- (id)newFunctionWithPluginData:(id)pluginData bitcodeType:(NSUInteger)bt {
    NSData *req = [pluginData isKindOfClass:[NSData class]] ? (NSData *)pluginData : nil;
    if (!req && [pluginData isKindOfClass:objc_getClass("OS_dispatch_data")]) {
        const void *p0; size_t n;
        dispatch_data_t m = dispatch_data_create_map((dispatch_data_t)pluginData, &p0, &n);
        req = m ? [NSData dataWithBytes:p0 length:n] : nil;
        (void)m;
    }
    {
        char hex[225] = "";
        const uint8_t *pb = req.bytes;
        for (NSUInteger i = 0; i < req.length && i < 112; i++) snprintf(hex + 2 * i, 3, "%02x", pb[i]);
        rn_log("newFunctionWithPluginData:bitcodeType:: on <%s %s type %lu gl %d bitcode %lu>, class %s, bitcodeType %lu, %lu bytes: %s",
            class_getName(object_getClass(self)), name ? name.UTF8String : "-", (unsigned long)type, isGL ? 1 : 0, (unsigned long)bitcode.length,
            class_getName(object_getClass(pluginData)), (unsigned long)bt, (unsigned long)req.length, hex);
    }
    if (bt != 1 || req.length < 4) {
        rn_log("newFunctionWithPluginData:bitcodeType:: bitcodeType %lu with %lu bytes is not handled", (unsigned long)bt, (unsigned long)req.length);
        return nil;
    }
    const uint32_t kind = *(const uint32_t *)req.bytes;
    if (isGL || kind > 4) {
        // A call on a GL function asks for a per-pipeline specialized variant of it (the plugin data is a specialization descriptor —
        // 128 bytes for a vertex program here, 112 for a fragment one; not decoded). The parent's module is already the right stage's
        // program, so the sibling shares it.
        RedNaviMTLFunction *w = [RedNaviMTLFunction new];
        w->name = name; w->type = type; w->bitcode = bitcode; w->fcs = fcs; w->isGL = isGL; w->msTexMask = msTexMask; w->dev = dev;
        return w;
    }
    RNGLPluginRequest *c = [RNGLPluginRequest new];
    c->req = req;
    c->type = kind == 1 ? MTLFunctionTypeVertex : kind == 2 ? MTLFunctionTypeFragment : type;
    c->dev = dev;
    NSString *why = nil;
    RedNaviMTLFunction *w = rn_gl_function(c, dev, &why);
    if (!w) { rn_log("newFunctionWithPluginData:bitcodeType:: %s", why ? why.UTF8String : "the GL code generator failed"); return nil; }
    return w;
}
@end

static void rn_function_load_metadata(RedNaviMTLFunction *function, NSData *blob, const rn_mtl_func *entry) {
    if (!entry->pub_size) return;
    unsigned count = 0;
    if (!rn_metallib_parse_func_constants(blob.bytes, blob.length, entry->pub_off, entry->pub_size, NULL, 0, &count) && count) {
        rn_mtl_func_const *constants = calloc(count, sizeof(*constants));
        if (constants && !rn_metallib_parse_func_constants(blob.bytes, blob.length, entry->pub_off, entry->pub_size, constants, count, NULL)) {
            NSMutableDictionary *metadata = [NSMutableDictionary dictionaryWithCapacity:count];
            for (unsigned i = 0; i < count; i++) {
                NSString *name = [NSString stringWithUTF8String:constants[i].name];
                if (!name.length) continue;
                RedNaviMTLFunctionConstant *value = [RedNaviMTLFunctionConstant new];
                value->name_ = name;
                value->type_ = (MTLDataType)constants[i].data_type;
                value->index_ = constants[i].index;
                value->required_ = constants[i].required != 0;
                metadata[name] = value;
            }
            function->constantMetadata = [metadata copy];
        }
        free(constants);
    }
    if (function->type != MTLFunctionTypeVertex ||
        rn_metallib_parse_vertex_attributes(blob.bytes, blob.length, entry->pub_off, entry->pub_size, NULL, 0, &count) || !count) return;
    rn_mtl_vert_attr *attributes = calloc(count, sizeof(*attributes));
    if (!attributes) return;
    if (!rn_metallib_parse_vertex_attributes(blob.bytes, blob.length, entry->pub_off, entry->pub_size, attributes, count, NULL)) {
        NSMutableArray *vertex = [NSMutableArray arrayWithCapacity:count];
        NSMutableArray *inputs = [NSMutableArray arrayWithCapacity:count];
        for (unsigned i = 0; i < count; i++) {
            const rn_mtl_vert_attr a = attributes[i];
            NSString *name = [NSString stringWithUTF8String:a.name];
            if (!name.length) continue;
            RedNaviMTLVertexAttribute *v = [RedNaviMTLVertexAttribute new];
            RedNaviMTLAttribute *input = [RedNaviMTLAttribute new];
            v->name_ = input->name_ = name;
            v->type_ = input->type_ = (MTLDataType)a.data_type;
            v->index_ = input->index_ = a.attribute_index;
            v->active_ = input->active_ = a.active != 0;
            v->patchData_ = input->patchData_ = a.patch_data != 0;
            v->patchControlPointData_ = input->patchControlPointData_ = a.patch_control_point_data != 0;
            [vertex addObject:v];
            [inputs addObject:input];
        }
        function->vertexMetadata = [vertex copy];
        function->stageInputMetadata = [inputs copy];
    }
    free(attributes);
}

static NSString *rn_native_dynamic_install_name(NSData *data, NSError **error) {
    char install[4097], reason[512] = "";
    int status = rn_air_dynamic_library_info(NULL, data.bytes, data.length, install, sizeof(install), reason, sizeof(reason));
    if (!status) return [NSString stringWithUTF8String:install];
    if (error) *error = [NSError errorWithDomain:MTLDynamicLibraryDomain
        code:status < 0 ? MTLDynamicLibraryErrorUnsupported : MTLDynamicLibraryErrorInvalidFile
        userInfo:@{NSLocalizedDescriptionKey: @(reason)}];
    return nil;
}

static NSData *rn_metallib_air_data(NSData *container) {
    size_t offset, length;
    if (rn_metallib_air_slice(container.bytes, container.length, &offset, &length)) return nil;
    return offset ? [container subdataWithRange:NSMakeRange(offset, length)] : container;
}

static NSArray<NSString *> *rn_dynamic_dependency_names(NSData *data) {
    const char *names[RN_AIR_MAX_DYNAMIC_LIBRARIES];
    unsigned count = 0;
    if (rn_metallib_dependencies(data.bytes, data.length, names, RN_AIR_MAX_DYNAMIC_LIBRARIES, &count)) return nil;
    NSMutableArray<NSString *> *result = [NSMutableArray arrayWithCapacity:count];
    for (unsigned i = 0; i < count; i++) {
        NSString *name = [NSString stringWithUTF8String:names[i]];
        if (!name) return nil;
        [result addObject:name];
    }
    return [result copy];
}

@interface RedNaviMTLLibrary : NSObject {
@public
    id<MTLDevice> dev;
    NSData *data;
    NSMutableDictionary<NSString *, RedNaviMTLFunction *> *funcs;
    NSArray<NSString *> *names;
    NSArray<NSString *> *externNames;
    NSString *label_;
    NSString *installName_;
    MTLLibraryType libraryType_;
    NSArray<id<MTLDynamicLibrary>> *dependencies_;
    NSArray<NSString *> *dependencyNames_;
    NSURL *libraryURL_;
    uint32_t msTexMask;
    id appleBackingLib;
    os_unfair_lock backingLock;
}
- (instancetype)initWithDevice:(id<MTLDevice>)d data:(NSData *)blob error:(NSError **)error;
@end
@implementation RedNaviMTLLibrary
+ (void)load { class_addProtocol(self, @protocol(MTLLibrary)); }
- (instancetype)initWithDevice:(id<MTLDevice>)d data:(NSData *)blob error:(NSError **)error {
    if (error) *error = nil;                         // callers (CoreDisplay) leave it uninitialised and read it after a success
    if (!(self = [super init])) return nil;
    backingLock = OS_UNFAIR_LOCK_INIT;
    unsigned cnt = 0;
    BOOL counted = NO;
    NSData *air = rn_metallib_air_data(blob);
    if (air) blob = air;
    // A fat file (QuartzCore's default.metallib: one slice of AIR and the rest GPU binaries for other targets) holds the AIR in the slice that parses
    if (blob.length > 8 && memcmp(blob.bytes, "\xca\xfe\xba\xbe", 4) == 0) {
        const uint8_t *b = blob.bytes;
        const unsigned nslices = (b[4] << 24) | (b[5] << 16) | (b[6] << 8) | b[7];
        for (unsigned i = 0; i < nslices && i < 32 && 8 + 20 * (i + 1) <= blob.length; i++) {
            const uint8_t *e = b + 8 + 20 * i;
            const unsigned long off = ((unsigned long)e[8] << 24) | (e[9] << 16) | (e[10] << 8) | e[11], sz = ((unsigned long)e[12] << 24) | (e[13] << 16) | (e[14] << 8) | e[15];
            if (off + sz > blob.length || sz < 8) continue;
            NSData *slice = [blob subdataWithRange:NSMakeRange(off, sz)];
            unsigned c2 = 0;
            if (rn_metallib_parse(slice.bytes, slice.length, NULL, 0, &c2) == 0) { blob = slice; cnt = c2; counted = YES; rn_log("library: fat file, using slice %u (%lu bytes)", i, sz); break; }
        }
    }
    const uint8_t *header = blob.bytes;
    if (blob.length >= 0x58 && !memcmp(header, "MTLB", 4) && header[10] == 2) {
        installName_ = rn_native_dynamic_install_name(blob, error);
        if (!installName_) return nil;
        libraryType_ = MTLLibraryTypeDynamic;
        names = @[];
        dev = d;
        data = blob;
        return self;
    }
    int rc = counted ? 0 : rn_metallib_parse(blob.bytes, blob.length, NULL, 0, &cnt);
    size_t tableBytes = 0;
    if (!rc && __builtin_mul_overflow((size_t)cnt, sizeof(rn_mtl_func), &tableBytes)) rc = -1;
    NSMutableData * __attribute__((objc_precise_lifetime)) fnStore = rc ? nil : [NSMutableData dataWithLength:tableBytes];
    rn_mtl_func *fn = (rn_mtl_func *)fnStore.mutableBytes;
    unsigned filled = 0;
    if (!rc && !fnStore) rc = -2;
    if (!rc) rc = rn_metallib_parse(blob.bytes, blob.length, fn, cnt, &filled);
    if (!rc && filled != cnt) rc = -3;
    if (rc) {
        rn_log("newLibraryWithData: not a metallib this reader understands (code %d)", rc);
        if (error) *error = [NSError errorWithDomain:MTLLibraryErrorDomain code:MTLLibraryErrorUnsupported userInfo:@{NSLocalizedDescriptionKey: [NSString stringWithFormat:@"unreadable metallib (%d)", rc]}];
        return nil;
    }
    dev = d; data = blob; funcs = [NSMutableDictionary new];
    dependencyNames_ = rn_dynamic_dependency_names(blob);
    NSMutableArray *nm = [NSMutableArray new];
    NSMutableArray *ext = [NSMutableArray new];
    for (unsigned i = 0; i < cnt; i++) {
        RedNaviMTLFunction *f = [RedNaviMTLFunction new];
        f->name = [NSString stringWithUTF8String:fn[i].name];
        if (!f->name) {
            if (error) *error = [NSError errorWithDomain:MTLLibraryErrorDomain code:MTLLibraryErrorUnsupported userInfo:@{NSLocalizedDescriptionKey: @"invalid UTF-8 in metallib function name"}];
            return nil;
        }
        // Map MTLB TYPE byte to Metal's MTLFunctionType:
        // 0 vertex->1, 1 fragment->2, 2 kernel->3, 4 visible->5, 5 extern->4, 6 intersection->6, 7 mesh->7, 8 object->8.
        switch (fn[i].type) {
        case 0: f->type = MTLFunctionTypeVertex; break;
        case 1: f->type = MTLFunctionTypeFragment; break;
        case 2: f->type = MTLFunctionTypeKernel; break;
        case 4: f->type = MTLFunctionTypeVisible; break;
        case 5: f->type = (MTLFunctionType)4; break; // extern (CoreImage)
        case 6: f->type = MTLFunctionTypeIntersection; break;
        case 7: f->type = MTLFunctionTypeMesh; break;
        case 8: f->type = MTLFunctionTypeObject; break;
        default: f->type = (MTLFunctionType)(fn[i].type + 1); break;
        }
        f->patchType_ = (MTLPatchType)fn[i].patch_type;
        f->patchControlPointCount_ = fn[i].patch_control_point_count;
        f->bitcode = [blob subdataWithRange:NSMakeRange(fn[i].bitcode_off, fn[i].bitcode_size)];
        f->dev = d;
        rn_function_load_metadata(f, blob, &fn[i]);
        funcs[f->name] = f;
        [nm addObject:f->name];
        if (fn[i].type == 3 || fn[i].type == 5) [ext addObject:f->name];
    }
    names = nm;
    externNames = ext;
    rn_log("library: %u functions", cnt);
    return self;
}
- (id<MTLDevice>)device { return dev; }
- (NSString *)label { return label_; }
- (void)setLabel:(NSString *)l { label_ = [l copy]; }
- (NSArray<NSString *> *)functionNames { return names; }
- (NSArray<NSString *> *)externFunctionNames { return externNames ?: @[]; }
- (MTLLibraryType)type { return libraryType_; }
- (NSString *)installName { return installName_; }
- (id<MTLFunction>)newFunctionWithName:(NSString *)functionName {
    RedNaviMTLFunction *f = funcs[functionName];
    rn_log("function requested: %s%s", functionName.UTF8String, f ? "" : " (not in the library)");
    if (!f) return nil;
    RedNaviMTLFunction *c = [RedNaviMTLFunction new];
    c->name = f->name; c->type = f->type; c->bitcode = f->bitcode; c->dev = f->dev;
    c->msTexMask = f->msTexMask ? f->msTexMask : msTexMask;
    c->constantMetadata = f->constantMetadata;
    c->vertexMetadata = f->vertexMetadata;
    c->stageInputMetadata = f->stageInputMetadata;
    c->patchType_ = f->patchType_;
    c->patchControlPointCount_ = f->patchControlPointCount_;
    c->libraryDependencies = dependencies_;
    c->dependencyNames = dependencyNames_;
    c->libraryURL = libraryURL_;
    c->ownerLibrary = self;
    rn_function_bitcode_sha256(f, c->bitcodeSha256);
    c->hasBitcodeSha256 = YES;
    return (id)c;
}
- (id<MTLFunction>)newFunctionWithName:(NSString *)functionName constantValues:(MTLFunctionConstantValues *)constantValues error:(NSError **)error {
    if (error) *error = nil;                         // CoreDisplay leaves it uninitialised and tests it after a success: a stale value crashed WindowServer
    RedNaviMTLFunction *c = (RedNaviMTLFunction *)[self newFunctionWithName:functionName];
    if (!c) { if (error) *error = [NSError errorWithDomain:MTLLibraryErrorDomain code:MTLLibraryErrorFunctionNotFound userInfo:@{NSLocalizedDescriptionKey: [NSString stringWithFormat:@"Function %@ was not found in the library", functionName]}]; return nil; }
    NSString *why = nil;
    c->fcs = rn_capture_constants(constantValues, &why);
    c->rawConstantValues = [constantValues copy];
    c->isSpecialized = YES;
    if (getenv("RN_LOG_CONSTANTS")) for (NSDictionary *d in c->fcs) {
        const uint8_t *p = [d[@"data"] bytes]; NSUInteger n = [d[@"data"] length]; char hex[40] = ""; for (NSUInteger i = 0; i < n && i < 16; i++) snprintf(hex + 2 * i, 3, "%02x", p[i]);
        rn_log("  constant %s = %s", d[@"index"] ? [[d[@"index"] description] UTF8String] : [d[@"name"] UTF8String], hex);
    }
    if (why) {
        rn_log("function constants of %s: %s", functionName.UTF8String, why.UTF8String);
        if (error) *error = [NSError errorWithDomain:MTLLibraryErrorDomain code:MTLLibraryErrorCompileFailure userInfo:@{NSLocalizedDescriptionKey: why}];
        return nil;
    }
    return (id)c;
}
- (id<MTLFunction>)newFunctionWithDescriptor:(MTLFunctionDescriptor *)descriptor error:(NSError **)error {
    if (error) *error = nil;
#if __has_include(<Metal/MTLLogState.h>)
    if (@available(macOS 15.0, *)) {
        if (descriptor.options & MTLFunctionOptionFailOnBinaryArchiveMiss) {
            if (error) *error = [NSError errorWithDomain:MTLBinaryArchiveDomain code:MTLBinaryArchiveErrorUnexpectedElement
                                                userInfo:@{NSLocalizedDescriptionKey: @"Standalone binary functions are unsupported"}];
            return nil;
        }
    }
#endif
    if (descriptor.binaryArchives.count || descriptor.options) rn_log("newFunctionWithDescriptor: binary archives and options are ignored");
    RedNaviMTLFunction *f = (RedNaviMTLFunction *)[self newFunctionWithName:descriptor.name constantValues:descriptor.constantValues error:error];
    if (f) f->rawDescriptor = [descriptor copy];
    if (f && (f->type == MTLFunctionTypeVisible || f->type == MTLFunctionTypeIntersection)) f->specializedName = [descriptor.specializedName copy];
    return (id)f;
}
- (void)newFunctionWithDescriptor:(MTLFunctionDescriptor *)descriptor completionHandler:(void (^)(id<MTLFunction>, NSError *))completionHandler {
    MTLFunctionDescriptor *descCopy = [descriptor copy];
    void (^handlerCopy)(id<MTLFunction>, NSError *) = [completionHandler copy];
    rn_compile_async(NO, ^{
        NSError *e = nil;
        id<MTLFunction> f = [self newFunctionWithDescriptor:descCopy error:&e];
        if (handlerCopy) handlerCopy(f, e);
    });
}
- (void)newFunctionWithName:(NSString *)functionName constantValues:(MTLFunctionConstantValues *)constantValues completionHandler:(void (^)(id<MTLFunction>, NSError *))completionHandler {
    NSString *nameCopy = [functionName copy];
    MTLFunctionConstantValues *constCopy = [constantValues copy];
    void (^handlerCopy)(id<MTLFunction>, NSError *) = [completionHandler copy];
    rn_compile_async(NO, ^{
        NSError *e = nil;
        id<MTLFunction> f = [self newFunctionWithName:nameCopy constantValues:constCopy error:&e];
        if (handlerCopy) handlerCopy(f, e);
    });
}
@end

// The check of the descriptors a module reads against the descriptors the plug-in binds.
//
// The plug-in binds each binding with the fixed length the module declares (an array of N is N descriptors, at most the count bound): the resources of the vertex stage in set 0,
// those of the fragment stage in set 1, and the colour inputs of a framebuffer fetch in set 3 (fragment only). A runtime-sized array (a heap) is not bound and is refused. A module that reads a descriptor the plug-in does not bind would take the address of it from a set that is never bound, which stays zero, and the shader would read its
// descriptor at address zero: that faults the graphics queue of the card (the first hub reports a read of page zero by the data cache of the shader, 0x10153c) and no reset brings
// the queue back. The check is on the (set, binding) pairs of the module and not on the sets alone: an array longer than the plug-in binds, a runtime array, and the table of the
// translator (which the plug-in does not bind at all) are caught by it.
//
// stage: 0 for a kernel or a vertex function, 1 for a fragment function. The reason of the refusal, or nil when the module reads nothing the plug-in does not bind.
static NSString *rn_descriptors_ok_ex(unsigned stage, const uint32_t *spv, size_t bytes, const rn_vk_binding *binds, unsigned n, BOOL usesHeap) {
    rn_air_descriptor d[RN_VK_MAX_BINDINGS];
    const unsigned nd = rn_air_spirv_descriptors(spv, bytes, d, RN_VK_MAX_BINDINGS);
    if (nd == (unsigned)-1) return @"has more descriptors than this plug-in can look at";
    for (unsigned i = 0; i < nd; i++) {
        const unsigned set = d[i].set, binding = d[i].binding;
        if (usesHeap && set == 2 && binding < 71u) continue;                   // device-global canonical Set 2 bindless descriptor heap
        unsigned found = 0, cap = 0;
        for (unsigned k = 0; k < n; k++) {
            if (binds[k].binding != binding) continue;
            if (set == 3) {                                                    // the colour inputs of a fragment function
                found = stage == 1 && binds[k].kind == RN_VK_INPUT_ATTACHMENT;
                if (found && d[i].input_attachment_index != binds[k].input_attachment_index)
                    return [NSString stringWithFormat:@"reads the input attachment %u at the binding %u, which this plug-in binds as colour %u", d[i].input_attachment_index, binding, binds[k].input_attachment_index];
            }
            else found = binds[k].kind != RN_VK_INPUT_ATTACHMENT && set == stage;
            if (!found) continue;
            cap = binds[k].count;
            break;
        }
        if (!found) return [NSString stringWithFormat:@"reads the descriptor %u of the set %u, which this plug-in does not bind", binding, set];
        if (!d[i].count) return [NSString stringWithFormat:@"reads a runtime-sized array at the binding %u, which this plug-in cannot bind", binding];
        if (d[i].count > cap) return [NSString stringWithFormat:@"reads %u descriptors at the binding %u, which this plug-in binds %u of", d[i].count, binding, cap];
    }
    return nil;
}

static NSString *rn_descriptors_ok(unsigned stage, const uint32_t *spv, size_t bytes, const rn_vk_binding *binds, unsigned n) {
    return rn_descriptors_ok_ex(stage, spv, bytes, binds, n, NO);
}

// Applies the array lengths the module declares to a binding list: the SPIR-V is the authority on how many descriptors each
// binding has. `binds` gets `count` set; `counts` (may be NULL) the same values for the argument paths. A static sampler can
// only ever be one descriptor, and the per-stage element total is bounded by the write arrays of rn_vk.c.
static NSString *rn_apply_spv_counts(unsigned stage, const uint32_t *spv, size_t bytes, rn_vk_binding *binds, unsigned *counts, unsigned n) {
    rn_air_descriptor d[RN_VK_MAX_BINDINGS];
    const unsigned nd = rn_air_spirv_descriptors(spv, bytes, d, RN_VK_MAX_BINDINGS);
    if (nd == (unsigned)-1) return @"has more descriptors than this plug-in can look at";
    unsigned nelem = 0;
    for (unsigned i = 0; i < n; i++) {
        unsigned cnt = 1;
        for (unsigned k = 0; k < nd; k++) {
            if (d[k].binding != binds[i].binding) continue;
            if (binds[i].kind == RN_VK_INPUT_ATTACHMENT ? d[k].set == 3 : d[k].set == stage) {
                if (!d[k].count)
                    return [NSString stringWithFormat:@"declares a runtime-sized array at the binding %u (a resource heap), which this plug-in cannot bind", binds[i].binding];
                cnt = d[k].count;
                break;
            }
        }
        if (binds[i].kind == RN_VK_STATIC_SAMPLER && cnt != 1)
            return [NSString stringWithFormat:@"declares an array of %u static samplers at the binding %u, which this plug-in cannot bind", cnt, binds[i].binding];
        binds[i].count = cnt;
        if (counts) counts[i] = cnt;
        if (cnt > RN_VK_MAX_BINDINGS - nelem)
            return [NSString stringWithFormat:@"needs more than the %u descriptors in one stage this plug-in can write", (unsigned)RN_VK_MAX_BINDINGS];
        nelem += cnt;
    }
    return nil;
}

// The state of a constexpr sampler as the translator reports it. A translator that fills the extension (RN_AIR_SAMPLER_EXT in `dim`) also reports the compare function,
// the anisotropy and the reduction; without it the compare function is not known (UINT32_MAX here, settled by rn_mark_sampler_use).
static rn_vk_sampler_desc rn_static_sampler_desc(const rn_air_binding *ab) {
    rn_vk_sampler_desc sd = {ab->min_filter, ab->mag_filter, ab->mip_filter, {ab->address[0], ab->address[1], ab->address[2]}, ab->pixel_coords, ab->border, ab->lod_min, ab->lod_max};
    sd.compare_op = UINT32_MAX;
    if (ab->dim & RN_AIR_SAMPLER_EXT) {
        sd.compare_op = ab->dim & 7u;
        const unsigned aniso = (ab->dim >> 4) & 0x1fu, reduction = (ab->dim >> 9) & 3u;
        sd.max_anisotropy = aniso >= 1 && aniso <= 16 ? (float)aniso : 0.0f;
        sd.reduction_mode = reduction <= 2 ? reduction : 0;
    }
    return sd;
}

// Marks how the module uses each of its sampler bindings: RN_SAMPLER_USE_* goes in the upper bits of the kind of a sampler the app binds (samplerForUse: picks the Vulkan sampler
// by it), and the comparison of a constexpr sampler (`sds[i]`, the state binds[i].sampler points at) is turned on exactly where the module compares with it. `stage` is the
// descriptor set of the bindings. A module whose comparisons cannot be traced leaves the app's samplers unmarked (the descriptor decides, as it did before) and its constexpr
// samplers without comparison.
static void rn_mark_sampler_use(unsigned stage, const uint32_t *spv, size_t bytes, const rn_vk_binding *binds, rn_vk_sampler_desc *sds, unsigned *kind, unsigned n) {
    rn_air_descriptor compared[RN_VK_MAX_BINDINGS];
    const unsigned ncompared = rn_air_spirv_compare_samplers(spv, bytes, compared, RN_VK_MAX_BINDINGS);
    const BOOL known = ncompared != (unsigned)-1;
    if (!known) { static _Atomic int said; if (!atomic_exchange(&said, 1)) rn_log("a module's depth comparisons could not be traced to its samplers: its sampler states decide the comparison by their descriptors"); }
    for (unsigned i = 0; i < n; i++) {
        const unsigned k = kind[i] & 0xff;
        if (k != RN_VK_SAMPLER && k != RN_VK_STATIC_SAMPLER) continue;
        BOOL compares = NO;
        for (unsigned c = 0; known && c < ncompared; c++) compares |= compared[c].set == stage && compared[c].binding == binds[i].binding;
        if (k == RN_VK_SAMPLER) { kind[i] = k | ((known ? (compares ? RN_SAMPLER_USE_COMPARE : RN_SAMPLER_USE_PLAIN) : RN_SAMPLER_USE_UNKNOWN) << 8); continue; }
        if (!binds[i].sampler || binds[i].sampler != &sds[i]) continue;
        if (compares && sds[i].compare_op == UINT32_MAX) {
            static _Atomic int said;
            if (!atomic_exchange(&said, 1)) rn_log("a constexpr sampler is used for a depth comparison and this translator does not report its compare function: it compares with Never");
        }
        sds[i].compare_enable = compares;
        sds[i].compare_op = compares && sds[i].compare_op <= 7u ? sds[i].compare_op : 0u;
    }
}

_Static_assert(RN_AIR_MAX_BINDINGS <= RN_VK_MAX_BINDINGS, "The Vulkan path must hold every AIR binding");

static NSString *rn_collect_compute_bindings_ex(const rn_air_kernel_info *info, rn_vk_binding binds[RN_VK_MAX_BINDINGS],
    rn_vk_sampler_desc sds[RN_VK_MAX_BINDINGS], unsigned metalIndex[RN_VK_MAX_BINDINGS],
    unsigned kind[RN_VK_MAX_BINDINGS], unsigned count[RN_VK_MAX_BINDINGS], unsigned *outDescCount, uint32_t *outTgMask,
    BOOL *outUsesHeap, rn_vk_push_field pushFields[RN_VK_MAX_PUSH_FIELDS], unsigned *outPushCount) {
    unsigned ndesc = 0, npush = 0;
    uint32_t tgMask = 0;
    BOOL usesHeap = NO;
    for (unsigned i = 0; i < info->binding_count; i++) {
        const rn_air_binding *ab = &info->bindings[i];
        if (ab->kind == RN_AIR_THREADGROUP_BUFFER) {
            if (ab->metal_index >= RN_MTL_MAX_THREADGROUP)
                return [NSString stringWithFormat:@"threadgroup buffer index %u exceeds limit %u", ab->metal_index, RN_MTL_MAX_THREADGROUP];
            tgMask |= 1u << ab->metal_index;
            continue;
        }
        if (ab->kind == RN_AIR_HEAP_MARKER) {
            usesHeap = YES;
            continue;
        }
        if (ab->kind == RN_AIR_PUSH_FIELD) {
            if (pushFields && npush < RN_VK_MAX_PUSH_FIELDS) {
                pushFields[npush++] = (rn_vk_push_field){
                    .kind = ab->metal_index,
                    .offset = ab->binding,
                    .aux = ab->writable,
                    .size = ab->dim,
                };
            }
            continue;
        }
        unsigned vkKind = ab->kind == RN_AIR_NULL_TEXTURE ? RN_VK_SAMPLED_IMAGE : ab->kind;
        if ((ab->kind == RN_AIR_TEXTURE || ab->kind == RN_AIR_STORAGE_IMAGE) && ab->dim == 4)
            vkKind = ab->kind == RN_AIR_STORAGE_IMAGE ? RN_VK_STORAGE_TEXEL_BUFFER : RN_VK_UNIFORM_TEXEL_BUFFER;
        binds[ndesc] = (rn_vk_binding){.binding = ab->binding, .writable = ab->writable, .kind = vkKind, .metal_index = ab->metal_index};
        if (ab->kind == RN_AIR_STATIC_SAMPLER) {
            sds[ndesc] = rn_static_sampler_desc(ab);
            binds[ndesc].sampler = &sds[ndesc];
        }
        metalIndex[ndesc] = ab->metal_index;
        kind[ndesc] = ab->kind == RN_AIR_NULL_TEXTURE ? (RN_AIR_NULL_TEXTURE | (ab->dim << 8)) : vkKind;
        count[ndesc] = 1;              // rn_apply_spv_counts raises it when the module declares an array at this binding
        ndesc++;
    }
    *outDescCount = ndesc;
    if (outTgMask) *outTgMask = tgMask;
    if (outUsesHeap) *outUsesHeap = usesHeap;
    if (outPushCount) *outPushCount = npush;
    return nil;
}

static NSString *rn_collect_compute_bindings(const rn_air_kernel_info *info, rn_vk_binding binds[RN_VK_MAX_BINDINGS],
    rn_vk_sampler_desc sds[RN_VK_MAX_BINDINGS], unsigned metalIndex[RN_VK_MAX_BINDINGS],
    unsigned kind[RN_VK_MAX_BINDINGS], unsigned count[RN_VK_MAX_BINDINGS], unsigned *outDescCount, uint32_t *outTgMask) {
    return rn_collect_compute_bindings_ex(info, binds, sds, metalIndex, kind, count, outDescCount, outTgMask, NULL, NULL, NULL);
}

static int rn_patch_ms_if_needed(uint32_t stageSet, uint32_t msTexMask, const rn_air_kernel_info *info,
                                 const uint32_t *spv, size_t spvBytes, uint32_t **outPatched, size_t *outBytes) {
    *outPatched = NULL;
    *outBytes = 0;
    if (!msTexMask) return 1;
    uint32_t bindings[RN_AIR_MAX_BINDINGS];
    unsigned n = 0;
    for (unsigned i = 0; i < info->binding_count && n < RN_AIR_MAX_BINDINGS; i++) {
        const rn_air_binding *ab = &info->bindings[i];
        if (ab->kind == RN_VK_SAMPLED_IMAGE && ab->metal_index < 32 && (msTexMask & (1u << ab->metal_index)))
            bindings[n++] = ab->binding;
    }
    if (!n) return 1;
    return rn_spirv_patch_ms_textures(spv, spvBytes, stageSet, bindings, n, outPatched, outBytes);
}

#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
@interface RedNaviMTLBinding : MTLArgument {
@public
    NSString *name_;
    MTLBindingType type_;
    MTLBindingAccess access_;
    NSUInteger index_;
    NSUInteger align_;
    NSUInteger dataSize_;
    MTLDataType dataType_;
    MTLTextureType texType_;
    MTLDataType texDataType_;
    BOOL isDepth_;
    NSUInteger arrayLen_;
}
@end
@implementation RedNaviMTLBinding
+ (void)load {
    class_addProtocol(self, @protocol(MTLBinding));
    class_addProtocol(self, @protocol(MTLBufferBinding));
    class_addProtocol(self, @protocol(MTLTextureBinding));
    class_addProtocol(self, @protocol(MTLThreadgroupBinding));
}
- (NSString *)name { return name_; }
- (MTLArgumentType)type { return (MTLArgumentType)type_; }
- (MTLBindingAccess)access { return access_; }
- (NSUInteger)index { return index_; }
- (BOOL)isActive { return YES; }
- (BOOL)isUsed { return YES; }
- (BOOL)isArgument { return YES; }
- (NSUInteger)bufferAlignment { return align_; }
- (NSUInteger)bufferDataSize { return dataSize_; }
- (MTLDataType)bufferDataType { return dataType_; }
- (MTLStructType *)bufferStructType { return nil; }
- (MTLPointerType *)bufferPointerType { return nil; }
- (NSUInteger)threadgroupMemoryAlignment { return align_; }
- (NSUInteger)threadgroupMemoryDataSize { return dataSize_; }
- (MTLTextureType)textureType { return texType_; }
- (MTLDataType)textureDataType { return texDataType_; }
- (BOOL)isDepthTexture { return isDepth_; }
- (NSUInteger)arrayLength { return arrayLen_; }
@end

#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
static MTLArgument *rn_make_argbuf_reflection(NSUInteger bufferIndex, NSUInteger alignment, NSUInteger encodedLength) {
    RedNaviMTLBinding *arg = [RedNaviMTLBinding new];
    arg->name_ = [NSString stringWithFormat:@"buffer(%lu)", (unsigned long)bufferIndex];
    arg->type_ = (MTLBindingType)MTLArgumentTypeBuffer;
    arg->access_ = MTLBindingAccessReadOnly;
    arg->index_ = bufferIndex;
    arg->align_ = alignment;
    arg->dataSize_ = encodedLength;
    arg->dataType_ = MTLDataTypeStruct;
    arg->arrayLen_ = 1;
    return arg;
}
#pragma clang diagnostic pop

@interface RedNaviMTLRenderPipelineReflection : MTLRenderPipelineReflection {
@public
    NSArray<RedNaviMTLBinding *> *vertex_;
    NSArray<RedNaviMTLBinding *> *fragment_;
}
@end
@implementation RedNaviMTLRenderPipelineReflection
- (NSArray<id<MTLBinding>> *)vertexBindings { return (id)vertex_ ?: @[]; }
- (NSArray<id<MTLBinding>> *)fragmentBindings { return (id)fragment_ ?: @[]; }
- (NSArray<id<MTLBinding>> *)tileBindings { return @[]; }
- (NSArray<id<MTLBinding>> *)objectBindings { return @[]; }
- (NSArray<id<MTLBinding>> *)meshBindings { return @[]; }
- (NSArray<MTLArgument *> *)vertexArguments { return vertex_ ?: @[]; }
- (NSArray<MTLArgument *> *)fragmentArguments { return fragment_ ?: @[]; }
@end

@interface RedNaviMTLComputePipelineReflection : MTLComputePipelineReflection {
@public
    NSArray<RedNaviMTLBinding *> *bindings_;
}
@end
@implementation RedNaviMTLComputePipelineReflection
- (NSArray<id<MTLBinding>> *)bindings { return (id)bindings_ ?: @[]; }
- (NSArray<MTLArgument *> *)arguments { return bindings_ ?: @[]; }
@end
#pragma clang diagnostic pop

static MTLTextureType rn_air_dim_to_mtl_type(uint32_t dim) {
    if (dim & 16) return (dim & 8) ? MTLTextureType2DMultisampleArray : MTLTextureType2DMultisample;
    switch (dim) {
    case 0: return MTLTextureType1D;
    case 2: return MTLTextureType3D;
    case 3: return MTLTextureTypeCube;
    case 4: return MTLTextureTypeTextureBuffer;
    case 8: return MTLTextureType1DArray;
    case 9: return MTLTextureType2DArray;
    case 11: return MTLTextureTypeCubeArray;
    default: return MTLTextureType2D;
    }
}

static NSArray<RedNaviMTLBinding *> *rn_build_reflection_bindings(int stage, BOOL isGL, const rn_air_kernel_info *info, const uint32_t *spv, size_t spvBytes, const rn_air_compute_resources *resources) {
    NSMutableArray<RedNaviMTLBinding *> *out = [NSMutableArray array];
    const uint32_t set = stage == 1 ? 1u : 0u;
    const char *prefix = stage == 1 ? "fs_" : stage == 0 ? "vs_" : "";
    rn_air_descriptor descs[RN_VK_MAX_BINDINGS];
    unsigned ndescs = rn_air_spirv_descriptors(spv, spvBytes, descs, RN_VK_MAX_BINDINGS);
    if (ndescs == (unsigned)-1) ndescs = 0;
    for (unsigned i = 0; i < info->binding_count; i++) {
        const rn_air_binding *ab = &info->bindings[i];
        if (ab->kind == RN_AIR_STATIC_SAMPLER || ab->kind == RN_AIR_NULL_TEXTURE || ab->kind == RN_AIR_COLOR_INPUT ||
            ab->kind >= RN_AIR_HANDLE_TABLE) continue;
        RedNaviMTLBinding *b = [RedNaviMTLBinding new];
        b->index_ = ab->metal_index;
        b->align_ = 16;
        b->dataSize_ = 16;
        b->dataType_ = MTLDataTypeStruct;
        b->texType_ = MTLTextureType2D;
        b->texDataType_ = MTLDataTypeFloat;
        b->arrayLen_ = 1;
        int mipChain = 0;   // a storage mip chain is one Metal texture, whatever the SPIR-V count of its array
        if (resources)
            for (uint32_t m = 0; m < resources->mip_count; m++)
                if (resources->mips[m].binding == ab->binding) mipChain = 1;
        if (ab->kind != RN_AIR_THREADGROUP_BUFFER && !mipChain)
            for (unsigned k = 0; k < ndescs; k++)
                if (descs[k].set == set && descs[k].binding == ab->binding) { if (descs[k].count) b->arrayLen_ = descs[k].count; break; }
        char spvName[128] = "";
        const int hasSpvName = (ab->kind != RN_AIR_THREADGROUP_BUFFER) &&
            rn_air_spirv_binding_name(spv, spvBytes, set, ab->binding, spvName, sizeof(spvName));
        if (ab->kind == RN_AIR_BUFFER || ab->kind == RN_AIR_UNIFORM_BUFFER) {
            b->type_ = MTLBindingTypeBuffer;
            b->access_ = ab->writable ? MTLBindingAccessReadWrite : MTLBindingAccessReadOnly;
            if (isGL && stage >= 0) {
                if (hasSpvName && !strncmp(spvName, prefix, strlen(prefix))) b->name_ = @(spvName);
                else if (ab->metal_index == 0) b->name_ = [NSString stringWithFormat:@"%suniform_buffer", prefix];
                else if (ab->metal_index >= 18) b->name_ = [NSString stringWithFormat:@"%subo_%u", prefix, ab->metal_index - 18];
                else b->name_ = [NSString stringWithFormat:@"%sbuf_%u", prefix, ab->metal_index];
            } else {
                b->name_ = hasSpvName ? @(spvName) : [NSString stringWithFormat:@"%sbuf_%u", prefix, ab->metal_index];
            }
        } else if (ab->kind == RN_AIR_TEXTURE || ab->kind == RN_AIR_STORAGE_IMAGE) {
            b->type_ = MTLBindingTypeTexture;
            b->access_ = (ab->kind == RN_AIR_STORAGE_IMAGE && ab->writable) ? MTLBindingAccessReadWrite : MTLBindingAccessReadOnly;
            b->texType_ = rn_air_dim_to_mtl_type(ab->dim);
            if (isGL && stage >= 0) {
                b->name_ = (hasSpvName && !strncmp(spvName, prefix, strlen(prefix))) ? @(spvName) : [NSString stringWithFormat:@"%stex_%u", prefix, ab->metal_index];
            } else {
                b->name_ = hasSpvName ? @(spvName) : [NSString stringWithFormat:@"%stex_%u", prefix, ab->metal_index];
            }
        } else if (ab->kind == RN_AIR_SAMPLER) {
            b->type_ = MTLBindingTypeSampler;
            b->access_ = MTLBindingAccessReadOnly;
            if (isGL && stage >= 0) {
                b->name_ = (hasSpvName && !strncmp(spvName, prefix, strlen(prefix))) ? @(spvName) : [NSString stringWithFormat:@"%ssmp_%u", prefix, ab->metal_index];
            } else {
                b->name_ = hasSpvName ? @(spvName) : [NSString stringWithFormat:@"%ssmp_%u", prefix, ab->metal_index];
            }
        } else if (ab->kind == RN_AIR_THREADGROUP_BUFFER) {
            b->type_ = MTLBindingTypeThreadgroupMemory;
            b->access_ = MTLBindingAccessReadWrite;
            b->dataSize_ = ab->dim ? ab->dim : 16;
            b->name_ = [NSString stringWithFormat:@"%stg_%u", prefix, ab->metal_index];
        } else {
            continue;
        }
        [out addObject:b];
    }
    return out;
}

static unsigned rn_dynamic_module_args(NSArray<NSData *> *modules, rn_air_dynamic_library *args) {
    unsigned count = 0;
    for (NSData *module in modules) args[count++] = (rn_air_dynamic_library){module.bytes, module.length};
    return count;
}

static NSString *rn_pack_linked_functions(id<MTLDevice> dev, NSArray<RedNaviMTLFunction *> *linked,
    NSArray<NSNumber *> *flags, BOOL allowExtendedFlags,
    NSMutableData * __autoreleasing *outStore, NSMutableArray<NSData *> * __autoreleasing *outConstOwners,
    NSArray<RedNaviMTLFunctionHandle *> * __autoreleasing *outHandles);

static rn_vk_compute *rn_build_compute_kernel_ex(rn_vk *vk, id<MTLDevice> dev, RedNaviMTLFunction *f,
    NSArray<RedNaviMTLFunction *> *linked, NSArray<NSNumber *> *linkedFlags,
    NSArray<NSData *> *nativeDynamicModules,
    const rn_air_tg *tgs, unsigned ntgs,
    unsigned metalIndex[RN_VK_MAX_BINDINGS], unsigned kind[RN_VK_MAX_BINDINGS], unsigned count[RN_VK_MAX_BINDINGS], unsigned *outNbind,
    uint32_t *outTgMask, unsigned outLocalSize[3], uint32_t outFacts[2],
    NSArray<RedNaviMTLBinding *> * __autoreleasing *outReflBindings,
    NSArray<RedNaviMTLFunctionHandle *> * __autoreleasing *outHandles, NSString **outWhy) {
    char err[300] = "";
    uint32_t *spv = NULL;
    size_t spvBytes = 0;
    rn_air_kernel_info info;
    memset(&info, 0, sizeof(info));
    NSData * __attribute__((objc_precise_lifetime)) fcStore = rn_fc_storage(f->fcs);
    if (!fcStore) { *outWhy = @"too many function constants"; return NULL; }
    const rn_air_const *fcc = fcStore.length ? fcStore.bytes : NULL;
    const unsigned nfc = (unsigned)f->fcs.count;
    NSMutableData * __attribute__((objc_precise_lifetime)) linkStore = nil;
    NSMutableArray<NSData *> * __attribute__((objc_precise_lifetime)) linkedConstants = nil;
    NSArray<RedNaviMTLFunctionHandle *> *handles = nil;
    if (linked.count) {
        NSString *packErr = rn_pack_linked_functions(dev, linked, linkedFlags, rn_air_has_render_linked(NULL) != 0,
            &linkStore, &linkedConstants, outHandles ? &handles : NULL);
        if (packErr) { *outWhy = packErr; return NULL; }
    }
    rn_air_dynamic_library dynamicModules[RN_AIR_MAX_DYNAMIC_LIBRARIES];
    NSArray<NSData *> * __attribute__((objc_precise_lifetime)) moduleOwners = nativeDynamicModules;
    unsigned numDynamicModules = rn_dynamic_module_args(moduleOwners, dynamicModules);
    rn_air_compute_resources res = {0};
    if (rn_air_translate_compute_dynamic(NULL, f->bitcode.bytes, f->bitcode.length, f->name.UTF8String,
            fcc, nfc, tgs, ntgs, linkStore.bytes, (unsigned)linked.count, dynamicModules, numDynamicModules,
            &info, &spv, &spvBytes, &res, err, sizeof(err))) {
        *outWhy = [NSString stringWithUTF8String:err];
        return NULL;
    }
    if (info.binding_count > RN_AIR_MAX_BINDINGS) {
        free(res.data);
        rn_air_free(spv, spvBytes);
        *outWhy = @"the translator reported more bindings than the interface allows";
        return NULL;
    }
    NSData *constants = nil;
    if (res.data && res.size) constants = [NSData dataWithBytesNoCopy:res.data length:res.size freeWhenDone:YES];
    else free(res.data);
    uint32_t *patchedSpv = NULL;
    size_t patchedBytes = 0;
    if (!rn_patch_ms_if_needed(0, f->msTexMask, &info, spv, spvBytes, &patchedSpv, &patchedBytes)) {
        rn_air_free(spv, spvBytes);
        *outWhy = @"multisampled texture SPIR-V patch failed";
        return NULL;
    }
    const uint32_t *useSpv = patchedSpv ? patchedSpv : spv;
    const size_t useBytes = patchedSpv ? patchedBytes : spvBytes;
    rn_vk_binding binds[RN_VK_MAX_BINDINGS];
    rn_vk_sampler_desc sds[RN_VK_MAX_BINDINGS];
    rn_vk_push_field pushFields[RN_VK_MAX_PUSH_FIELDS];
    unsigned ndesc = 0, npushFields = 0;
    BOOL usesHeap = NO;
    NSString *bad = rn_collect_compute_bindings_ex(&info, binds, sds, metalIndex, kind, count, &ndesc, outTgMask, &usesHeap, pushFields, &npushFields);
    const unsigned blobIndex = ndesc;
    if (!bad && constants) {
        if (ndesc >= RN_VK_MAX_BINDINGS) bad = @"needs one more descriptor for its constant blob than this plug-in can write";
        for (unsigned k = 0; !bad && k < ndesc; k++)
            if (binds[k].binding == res.binding) bad = [NSString stringWithFormat:@"the constant blob takes the binding %u, which the kernel already uses", res.binding];
        if (!bad) {
            binds[ndesc] = (rn_vk_binding){.binding = res.binding, .kind = RN_VK_BUFFER, .count = 1};
            metalIndex[ndesc] = 0;
            kind[ndesc] = RN_MTL_KERNEL_CONSTANTS;
            count[ndesc++] = 1;
        }
    }
    if (!bad) bad = rn_apply_spv_counts(0, useSpv, useBytes, binds, count, ndesc);   // the module's own array lengths, before it is checked and built
    if (!bad) rn_mark_sampler_use(0, useSpv, useBytes, binds, sds, kind, ndesc);          // which samplers the module compares with
    if (!bad && constants && count[blobIndex] != 1) bad = @"declares an array at the constant blob binding, which this plug-in cannot bind";
    if (!bad && ((res.data != NULL) != (res.size != 0) || res.size > ((size_t)64 << 20) || res.mip_count > RN_VK_MAX_BINDINGS))
        bad = @"the translator's constant blob or mip chains are malformed";
    for (unsigned m = 0; !bad && m < res.mip_count; m++) {   // each storage image array of the module is one mip chain: one view per level of the same texture
        unsigned k = 0;
        while (k < ndesc && binds[k].binding != res.mips[m].binding) k++;
        if (k == ndesc || binds[k].kind != RN_VK_STORAGE_IMAGE || res.mips[m].count < 2 || binds[k].count != res.mips[m].count)
            bad = [NSString stringWithFormat:@"the storage image array at the binding %u is not a mip chain of %u levels", res.mips[m].binding, res.mips[m].count];
        else {
            binds[k].kind = RN_VK_STORAGE_MIP_CHAIN;
            binds[k].level_count_offset = res.mips[m].push_offset;
            kind[k] = RN_VK_STORAGE_MIP_CHAIN;
        }
    }
    if (!bad) bad = rn_slot_ranges(ndesc, kind, metalIndex, count);
    if (!bad) {
        NSString *descBad = rn_descriptors_ok_ex(0, useSpv, useBytes, binds, ndesc, usesHeap);    // the kernel reads a descriptor the plug-in does not bind: the shader would read it from address zero
        if (descBad) bad = [NSString stringWithFormat:@"the kernel %@", descBad];
    }
    if (bad) {
        free(patchedSpv);
        rn_air_free(spv, spvBytes);
        *outWhy = bad;
        return NULL;
    }
    NSArray<RedNaviMTLBinding *> *reflBindings = outReflBindings ? rn_build_reflection_bindings(-1, f->isGL, &info, useSpv, useBytes, &res) : nil;
    rn_vk_compute *c = rn_vk_compute_create_full(vk, useSpv, useBytes, ndesc, ndesc ? binds : NULL, info.dispatch_push_bytes, 2,
        info.required_subgroup_size, info.requires_full_subgroups != 0, usesHeap ? 1 : 0, npushFields, npushFields ? pushFields : NULL);
    free(patchedSpv);
    rn_air_free(spv, spvBytes);
    if (!c) {
        *outWhy = @"RADV refused the translated module";
        return NULL;
    }
    if (constants && rn_vk_compute_set_constants(vk, c, constants.bytes, constants.length) != 0) {
        rn_vk_compute_destroy(vk, c);
        *outWhy = @"RADV refused the constant buffer of the kernel";
        return NULL;
    }
    *outNbind = ndesc;
    if (outLocalSize) for (int i = 0; i < 3; i++) outLocalSize[i] = info.local_size[i];
    // What a translator that knows them reports behind Metal's per-pipeline compute queries (RN_AIR_KERNEL_FACTS): the static threadgroup memory and the function's own thread cap.
    if (outFacts) for (int i = 0; i < 2; i++) outFacts[i] = info.render_target_count == RN_AIR_KERNEL_FACTS ? info.render_target_locations[i] : 0;
    if (outReflBindings) *outReflBindings = reflBindings;
    if (outHandles) *outHandles = handles;
    return c;
}

static rn_vk_compute *rn_build_compute_kernel(rn_vk *vk, RedNaviMTLFunction *f, NSArray<RedNaviMTLFunction *> *linked,
    NSArray<NSData *> *nativeDynamicModules, const rn_air_tg *tgs, unsigned ntgs,
    unsigned metalIndex[RN_VK_MAX_BINDINGS], unsigned kind[RN_VK_MAX_BINDINGS], unsigned count[RN_VK_MAX_BINDINGS], unsigned *outNbind,
    uint32_t *outTgMask, unsigned outLocalSize[3], uint32_t outFacts[2],
    NSArray<RedNaviMTLBinding *> * __autoreleasing *outReflBindings, NSString **outWhy) {
    return rn_build_compute_kernel_ex(vk, nil, f, linked, nil, nativeDynamicModules, tgs, ntgs,
        metalIndex, kind, count, outNbind, outTgMask, outLocalSize, outFacts, outReflBindings, NULL, outWhy);
}

static const RNComputeTGVariant *rn_compute_variant_for(RedNaviMTLComputePipelineState *p, rn_vk *vk,
    const rn_air_tg *tgs, unsigned ntgs, NSString **outWhy) {
    os_unfair_lock_lock(&p->tgLock);
    for (unsigned i = 0; i < p->ntgVariants; i++) {
        RNComputeTGVariant *v = p->tgVariants[i];
        if (v->ntgs == ntgs && !memcmp(v->tgs, tgs, ntgs * sizeof(*tgs))) {
            os_unfair_lock_unlock(&p->tgLock);
            return v;
        }
    }
    os_unfair_lock_unlock(&p->tgLock);

    if (!p->fn) { *outWhy = @"compute pipeline has no source function for dynamic threadgroup length"; return NULL; }
    RNComputeTGVariant *fresh = calloc(1, sizeof(*fresh));
    if (!fresh) { *outWhy = @"out of memory"; return NULL; }
    memcpy(fresh->tgs, tgs, ntgs * sizeof(*tgs));
    fresh->ntgs = ntgs;
    fresh->c = rn_build_compute_kernel_ex(vk, p->dev, p->fn, p->linkedFunctions, p->linkedFunctionFlags, p->nativeDynamicModules, tgs, ntgs,
        fresh->metalIndex, fresh->kind, fresh->count, &fresh->nbind, NULL, NULL, NULL, NULL, NULL, outWhy);
    if (!fresh->c) {
        rn_log("compute pipeline %s threadgroup variant failed: %s", p->fn->name.UTF8String, (*outWhy).UTF8String);
        free(fresh);
        return NULL;
    }

    os_unfair_lock_lock(&p->tgLock);
    for (unsigned i = 0; i < p->ntgVariants; i++) {
        RNComputeTGVariant *v = p->tgVariants[i];
        if (v->ntgs == ntgs && !memcmp(v->tgs, tgs, ntgs * sizeof(*tgs))) {
            os_unfair_lock_unlock(&p->tgLock);
            rn_vk_compute_destroy(vk, fresh->c);
            free(fresh);
            return v;
        }
    }
    if (p->ntgVariants == p->capTgVariants) {
        const unsigned nextCap = p->capTgVariants ? p->capTgVariants * 2 : 4;
        RNComputeTGVariant **grown = realloc(p->tgVariants, nextCap * sizeof(*grown));
        if (!grown) {
            os_unfair_lock_unlock(&p->tgLock);
            rn_vk_compute_destroy(vk, fresh->c);
            free(fresh);
            *outWhy = @"out of memory";
            return NULL;
        }
        p->tgVariants = grown;
        p->capTgVariants = nextCap;
    }
    p->tgVariants[p->ntgVariants++] = fresh;
    os_unfair_lock_unlock(&p->tgLock);
    return fresh;
}

static NSData *rn_extract_function_bitcode(id fobj) {
    static const char *const sels[] = {"bitcodeData", "bitcodeDataInternal"};
    for (unsigned i = 0; i < sizeof(sels) / sizeof(sels[0]); i++) {
        SEL s = sel_registerName(sels[i]);
        if (![fobj respondsToSelector:s]) continue;
        id bc = ((id (*)(id, SEL))objc_msgSend)(fobj, s);
        if ([bc isKindOfClass:[NSData class]] && [(NSData *)bc length]) return (NSData *)bc;
    }
    return nil;
}

static RedNaviMTLFunction *rn_ensure_function(id<MTLDevice> dev, id fobj) {
    if (!fobj) return nil;
    if ([fobj isKindOfClass:[RedNaviMTLFunction class]]) return (RedNaviMTLFunction *)fobj;
    // A function of the OpenGL front end (bitcodeType 1: its bitcodeData is the GL request, not LLVM bitcode — what the base class
    // answers to -newFunctionWithGLCoreIR:, and what a pluginData carrier carries): Apple's GL code generator makes the AIR of it.
    if ([fobj respondsToSelector:@selector(bitcodeType)] && [fobj respondsToSelector:@selector(bitcodeData)] &&
        ((NSUInteger (*)(id, SEL))objc_msgSend)(fobj, @selector(bitcodeType)) == 1) {
        NSString *why = nil;
        RedNaviMTLFunction *g = rn_gl_function(fobj, dev, &why);
        if (!g) rn_log("OpenGL function: %s", why ? why.UTF8String : "conversion failed");
        return g;
    }
    if ([fobj respondsToSelector:@selector(name)] && [fobj respondsToSelector:@selector(functionType)]) {
        NSString *fname = [fobj name];
        NSData *bc = rn_extract_function_bitcode(fobj);
        if (!fname.length) return nil;
        if (bc.length >= 4 && (!memcmp(bc.bytes, "MTLB", 4) || !memcmp(bc.bytes, "\xca\xfe\xba\xbe", 4))) {
            RedNaviMTLLibrary *lib = [[RedNaviMTLLibrary alloc] initWithDevice:dev data:bc error:NULL];
            const MTLFunctionType wantType = [fobj functionType];
            RedNaviMTLFunction *found = (RedNaviMTLFunction *)[lib newFunctionWithName:fname];
            if (!found && wantType == MTLFunctionTypeVisible && lib && lib->names.count == 1) {
                RedNaviMTLFunction *only = (RedNaviMTLFunction *)[lib newFunctionWithName:lib->names[0]];
                if (only && only->type == MTLFunctionTypeVisible) {
                    only->specializedName = [fname copy];
                    only->isSpecialized = YES;
                    return only;
                }
            }
            // The carrier identifies one entry. Only its extracted AIR may reach the translator.
            return found && found->type == wantType ? found : nil;
        }
        if (bc.length) {
            RedNaviMTLFunction *fn = [RedNaviMTLFunction new];
            fn->name = [fname copy];
            fn->type = [fobj functionType];
            fn->bitcode = bc;
            fn->dev = dev;
            return fn;
        }
    }
    return nil;
}

static NSData *rn_library_data(id<MTLLibrary> library) {
    if ([library isKindOfClass:[RedNaviMTLLibrary class]]) return ((RedNaviMTLLibrary *)library)->data;
    SEL selContents = sel_registerName("libraryDataContents");
    if (![library respondsToSelector:selContents]) return nil;
    id contents = ((id (*)(id, SEL))objc_msgSend)(library, selContents);
    return [contents isKindOfClass:[NSData class]] ? contents : nil;
}

static id rn_wrap_apple_library(id<MTLDevice> dev, id<MTLLibrary> appleLib, NSError **error) {
    if (!appleLib || [appleLib isKindOfClass:[RedNaviMTLLibrary class]]) return appleLib;
    NSData *contents = rn_library_data(appleLib);
    if (contents.length) {
        RedNaviMTLLibrary *wrapped = [[RedNaviMTLLibrary alloc] initWithDevice:dev data:contents error:error];
        if (wrapped) {
            wrapped->appleBackingLib = appleLib;
            wrapped->libraryType_ = appleLib.type;
            if (!wrapped->installName_) wrapped->installName_ = [appleLib.installName copy];
            wrapped->label_ = [appleLib.label copy];
            return wrapped;
        }
    }
    return appleLib;
}

static NSData *rn_read_pipeline_file(NSURL * _Nullable url, NSUInteger limit, NSError **error) {
    const char *path = url.isFileURL ? url.fileSystemRepresentation : NULL;
    const int fd = path ? open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC) : -1;
    struct stat st;
    if (fd < 0 || fstat(fd, &st) || !S_ISREG(st.st_mode) || st.st_size <= 0 || (uint64_t)st.st_size > limit) {
        if (fd >= 0) close(fd);
        return nil;
    }
    NSFileHandle *input = [[NSFileHandle alloc] initWithFileDescriptor:fd closeOnDealloc:YES];
    NSData *data = [input readDataUpToLength:limit + 1 error:error];
    return data.length <= limit ? data : nil;
}

#include "rn_mtl3_dynamic.inc"
#include "rn_mtl3_stitch.inc"

// In-process pipeline state cache so repeated animations/effects sharing identical shader & descriptor state
// reuse the compiled RedNaviMTL*PipelineState without re-running AIR translation, SPIR-V validation, or Vulkan PSO creation.
#define RN_MTL_RENDER_PSO_CACHE_CAP 1024
#define RN_MTL_COMPUTE_PSO_CACHE_CAP 512
static os_unfair_lock g_render_pso_lock = OS_UNFAIR_LOCK_INIT;
static NSMutableDictionary<NSData *, RedNaviMTLRenderPipelineState *> *g_render_pso_cache;
static uint64_t g_render_pso_tick;
static os_unfair_lock g_compute_pso_lock = OS_UNFAIR_LOCK_INIT;
static NSMutableDictionary<NSData *, RedNaviMTLComputePipelineState *> *g_compute_pso_cache;
static uint64_t g_compute_pso_tick;

static BOOL rn_pso_cache_enabled(void) {
    const char *v = getenv("RN_MTL_PSO_CACHE");
    if (v && strcmp(v, "0") == 0) return NO;
    if (getenv("RN_DUMP_SPV") || getenv("RN_SPV_OVERRIDE_DIR")) return NO;
    return YES;
}

static void rn_clear_pso_caches(void) {
    os_unfair_lock_lock(&g_render_pso_lock);
    [g_render_pso_cache removeAllObjects];
    g_render_pso_tick = 0;
    os_unfair_lock_unlock(&g_render_pso_lock);
    os_unfair_lock_lock(&g_compute_pso_lock);
    [g_compute_pso_cache removeAllObjects];
    g_compute_pso_tick = 0;
    os_unfair_lock_unlock(&g_compute_pso_lock);
}

static void rn_append_string_key(NSMutableData *buf, NSString *s) {
    const char *utf8 = s ? s.UTF8String : NULL;
    const uint32_t len = utf8 ? (uint32_t)strlen(utf8) : 0;
    [buf appendBytes:&len length:sizeof(len)];
    if (len) [buf appendBytes:utf8 length:len];
}

static void rn_append_function_key(NSMutableData *buf, RedNaviMTLFunction *fn) {
    const uint8_t present = fn != nil ? 1 : 0;
    [buf appendBytes:&present length:sizeof(present)];
    if (!fn) return;
    struct {
        uint64_t bitcodeLen;
        uint32_t type;
        uint32_t msTexMask;
        uint32_t isGL;
        uint32_t nfc;
    } hdr;
    memset(&hdr, 0, sizeof(hdr));
    hdr.bitcodeLen = (uint64_t)fn->bitcode.length;
    hdr.type = (uint32_t)fn->type;
    hdr.msTexMask = fn->msTexMask;
    hdr.isGL = fn->isGL ? 1u : 0u;
    hdr.nfc = (uint32_t)fn->fcs.count;
    [buf appendBytes:&hdr length:sizeof(hdr)];
    rn_append_string_key(buf, fn->name);
    uint8_t sha[CC_SHA256_DIGEST_LENGTH];
    rn_function_bitcode_sha256(fn, sha);
    [buf appendBytes:sha length:sizeof(sha)];
    for (NSDictionary *fc in fn->fcs) {
        NSNumber *idxNum = fc[@"index"];
        NSString *fcName = fc[@"name"];
        NSData *fcData = fc[@"data"];
        struct {
            int32_t idxVal;
            uint32_t hasIdx;
            uint32_t dlen;
            uint32_t pad;
        } fcRec;
        memset(&fcRec, 0, sizeof(fcRec));
        fcRec.idxVal = idxNum ? (int32_t)[idxNum intValue] : -1;
        fcRec.hasIdx = idxNum != nil ? 1u : 0u;
        fcRec.dlen = (uint32_t)fcData.length;
        [buf appendBytes:&fcRec length:sizeof(fcRec)];
        rn_append_string_key(buf, fcName);
        if (fcRec.dlen) [buf appendBytes:fcData.bytes length:fcRec.dlen];
    }
}

static NSData *rn_compute_pso_cache_key(id<MTLDevice> dev, rn_vk *vk, RedNaviMTLFunction *fn, NSString *label,
                                        NSUInteger maxTotalThreads, MTLSize required, BOOL embeddedReflection, BOOL indirectCommands) {
    NSMutableData *buf = [NSMutableData dataWithCapacity:256];
    struct {
        uintptr_t dev;
        uintptr_t vk;
        uint64_t maxThreads;
        uint64_t requiredThreads[3];
        uint32_t embeddedReflection, indirectCommands;
    } hdr;
    memset(&hdr, 0, sizeof(hdr));
    hdr.dev = (uintptr_t)(__bridge void *)dev;
    hdr.vk = (uintptr_t)vk;
    hdr.maxThreads = (uint64_t)maxTotalThreads;
    hdr.requiredThreads[0] = required.width;
    hdr.requiredThreads[1] = required.height;
    hdr.requiredThreads[2] = required.depth;
    hdr.embeddedReflection = embeddedReflection;
    hdr.indirectCommands = indirectCommands;
    [buf appendBytes:&hdr length:sizeof(hdr)];
    rn_append_string_key(buf, label);
    rn_append_function_key(buf, fn);
    return buf;
}

static RedNaviMTLComputePipelineState *rn_compute_pso_cache_lookup(NSData *key, BOOL needRefl) {
    os_unfair_lock_lock(&g_compute_pso_lock);
    RedNaviMTLComputePipelineState *hit = g_compute_pso_cache[key];
    if (hit && (!needRefl || hit->hasReflBindings)) {
        hit->psoCacheTick = ++g_compute_pso_tick;
        os_unfair_lock_unlock(&g_compute_pso_lock);
        return hit;
    }
    os_unfair_lock_unlock(&g_compute_pso_lock);
    return nil;
}

static void rn_compute_pso_cache_store(NSData *key, RedNaviMTLComputePipelineState *pso) {
    if (!key || !pso || !pso->c) return;
    os_unfair_lock_lock(&g_compute_pso_lock);
    if (!g_compute_pso_cache) g_compute_pso_cache = [NSMutableDictionary new];
    if (!g_compute_pso_cache[key] && g_compute_pso_cache.count >= RN_MTL_COMPUTE_PSO_CACHE_CAP) {
        NSData *victimKey = nil;
        uint64_t oldestTick = UINT64_MAX;
        for (NSData *k in g_compute_pso_cache) {
            RedNaviMTLComputePipelineState *entry = g_compute_pso_cache[k];
            if (entry->psoCacheTick <= oldestTick) { oldestTick = entry->psoCacheTick; victimKey = k; }
        }
        if (victimKey) [g_compute_pso_cache removeObjectForKey:victimKey];
    }
    pso->psoCacheTick = ++g_compute_pso_tick;
    g_compute_pso_cache[key] = pso;
    os_unfair_lock_unlock(&g_compute_pso_lock);
}

static NSError *rn_unresolved_function_error(NSString *stage) {
    NSString *reason = [NSString stringWithFormat:@"Could not resolve the supplied %@ function by name and stage", stage];
    return [NSError errorWithDomain:MTLLibraryErrorDomain code:MTLLibraryErrorFunctionNotFound userInfo:@{NSLocalizedDescriptionKey: reason}];
}

// A compute pipeline state from a function of a library: the function's bitcode goes to the translator (rn_air.h), the SPIR-V to RADV.
static RedNaviMTLComputePipelineState * _Nullable rn_pso_from_function_opts(id<MTLDevice> _Nullable dev, id _Nullable fobj, NSString * _Nullable label,
        NSUInteger maxTotalThreads, MTLSize required, BOOL embeddedReflection, BOOL indirectCommands, BOOL supportAddingBinaryFunctions,
        MTLLinkedFunctions * _Nullable links,
        NSArray<id<MTLDynamicLibrary>> * _Nullable libraries,
        MTLComputePipelineReflection * _Nullable __autoreleasing * _Nullable reflection,
        NSError * _Nullable __autoreleasing * _Nullable error) {
    if (error) *error = nil;
    if (reflection) *reflection = nil;
    RedNaviMTLFunction *f = rn_ensure_function(dev, fobj);
    if (fobj && !f) {
        if (error) *error = rn_unresolved_function_error(@"compute");
        return nil;
    }
    NSString *why = nil;
    if (!f) why = @"the function is not from a RedNavi library";
    else if (f->type != MTLFunctionTypeKernel) why = @"only kernel functions are supported";
    BOOL dynamic = libraries.count || (f && (f->libraryDependencies.count || f->dependencyNames.count));
    NSMutableArray<RedNaviMTLFunction *> *linked = [NSMutableArray array];
    NSMutableArray<NSNumber *> *linkedFlags = [NSMutableArray array];
    BOOL hasLinks = NO;
    NSMutableArray<NSData *> *nativeDynamicModules = nil;
    NSMutableArray<id<MTLDynamicLibrary>> *retainedLibraries = nil;
    if (!why && links) {
        why = rn_collect_linked_functions(dev, links, linked, linkedFlags, &hasLinks);
        if (why) {
            if (error) *error = [NSError errorWithDomain:MTLLibraryErrorDomain code:MTLLibraryErrorCompileFailure
                userInfo:@{NSLocalizedDescriptionKey: why}];
            return nil;
        }
    }
    if (!why && dynamic) {
        nativeDynamicModules = [NSMutableArray array];
        retainedLibraries = [NSMutableArray array];
        why = rn_dynamic_collect(dev, f, libraries, nativeDynamicModules, retainedLibraries);
    }
    rn_vk *vk = why ? NULL : rn_vk_shared();
    if (!why && !vk) why = @"RADV is not available";
    const NSUInteger deviceLimit = vk ? rn_vk_max_compute_threads(vk) : 0;
    if (!why && !deviceLimit) why = @"the device reports no compute threadgroup size limit";
    if (!why && maxTotalThreads > deviceLimit) {          // an explicit request above the limit is an error and no pipeline at all, not a pipeline that does no work
        NSString *over = [NSString stringWithFormat:@"maxTotalThreadsPerThreadgroup %lu is above the device limit of %lu", (unsigned long)maxTotalThreads, (unsigned long)deviceLimit];
        if (error) *error = [NSError errorWithDomain:MTLLibraryErrorDomain code:MTLLibraryErrorInternal userInfo:@{NSLocalizedDescriptionKey: over}];
        return nil;
    }
    const NSUInteger clampedMaxThreads = (maxTotalThreads > 0 && maxTotalThreads <= deviceLimit) ? maxTotalThreads : 0;
    const NSUInteger maxThreads = clampedMaxThreads ?: deviceLimit;
    const BOOL hasRequiredGroup = rn_has_required_threadgroup(required);
    if (!why && hasRequiredGroup && !rn_threadgroup_fits(required, maxThreads)) {
        if (error) *error = [NSError errorWithDomain:MTLLibraryErrorDomain code:MTLLibraryErrorInternal
            userInfo:@{NSLocalizedDescriptionKey: @"requiredThreadsPerThreadgroup exceeds the pipeline's limits or has an empty dimension"}];
        return nil;
    }
    const BOOL collectReflection = embeddedReflection || reflection != NULL;
    NSData *cacheKey = nil;
    if (!why && !hasLinks && !supportAddingBinaryFunctions && !nativeDynamicModules.count && !rn_vk_archive_cache_active(vk) && rn_pso_cache_enabled()) {
        const uint64_t start = rn_profile_start();
        cacheKey = rn_compute_pso_cache_key(dev, vk, f, label, clampedMaxThreads, required, embeddedReflection, indirectCommands);
        RedNaviMTLComputePipelineState *hit = rn_compute_pso_cache_lookup(cacheKey, collectReflection);
        if (hit) {
            if (reflection) {
                RedNaviMTLComputePipelineReflection *r = [RedNaviMTLComputePipelineReflection new];
                r->bindings_ = hit->reflBindings ?: @[];
                *reflection = r;
            }
            rn_profile_end("pipeline", "compute_pso_hit", start, hit->nbind, 0);
            return hit;
        }
    }
    if (!why) {
        unsigned metalIndex[RN_VK_MAX_BINDINGS], kind[RN_VK_MAX_BINDINGS], count[RN_VK_MAX_BINDINGS], n = 0, localSize[3] = {0};
        uint32_t tgMask = 0;
        NSArray<RedNaviMTLBinding *> *reflBindings = nil;
        NSArray<RedNaviMTLFunctionHandle *> *handles = nil;
        uint32_t facts[2] = {0, 0};
        rn_vk_compute *c = rn_build_compute_kernel_ex(vk, dev, f, linked, linkedFlags, nativeDynamicModules, NULL, 0,
            metalIndex, kind, count, &n, &tgMask, localSize, facts,
            collectReflection ? &reflBindings : NULL, hasLinks ? &handles : NULL, &why);
        if (c) {
            // The translator can further limit the number of threads for this function.
            const NSUInteger pipelineLimit = facts[1] && facts[1] < maxThreads ? facts[1] : maxThreads;
            if (hasRequiredGroup) {
                const uint32_t local[] = {(uint32_t)required.width, (uint32_t)required.height, (uint32_t)required.depth};
                if (!rn_threadgroup_fits(required, pipelineLimit) || !rn_vk_compute_local_size_fits(vk, c, local)) {
                    rn_vk_compute_destroy(vk, c);
                    if (error) *error = [NSError errorWithDomain:MTLLibraryErrorDomain code:MTLLibraryErrorInternal
                        userInfo:@{NSLocalizedDescriptionKey: @"requiredThreadsPerThreadgroup exceeds the translated kernel's limits"}];
                    return nil;
                }
            }
            RedNaviMTLComputePipelineState *p = [RedNaviMTLComputePipelineState new];
            p->c = c; p->nbind = n; p->push = 0; p->pushIndex = 0xffffffffu; p->spec = YES; p->dyn = YES; p->dev = dev;
            p->indirectCommands = indirectCommands;
            p->supportAddingBinaryFunctions_ = supportAddingBinaryFunctions;
            p->origMaxThreads_ = maxTotalThreads;
            p->origEmbeddedRefl_ = embeddedReflection;
            p->tgMask = tgMask; p->fn = (tgMask || supportAddingBinaryFunctions) ? f : nil;
            p->linkedFunctions = (tgMask || supportAddingBinaryFunctions) ? [linked copy] : nil;
            p->linkedFunctionFlags = (tgMask || supportAddingBinaryFunctions) ? [linkedFlags copy] : nil;
            p->sourceLinks = supportAddingBinaryFunctions ? [links copy] : nil;
            p->functionHandles = handles;
            p->nativeDynamicModules = tgMask ? [nativeDynamicModules copy] : nil;
            p->dynamicLibraries = [retainedLibraries copy];
            p->kernelName = f->name;
            if (label) p->label_ = [label copy];
            p->maxTotalThreads_ = pipelineLimit;
            p->requiredThreads_ = required;
            p->staticTgBytes_ = facts[0];
            memcpy(p->metalIndex, metalIndex, n * sizeof(*metalIndex));
            memcpy(p->kind, kind, n * sizeof(*kind));
            memcpy(p->count, count, n * sizeof(*count));
            memcpy(p->localSize, localSize, sizeof(localSize));
            if (collectReflection) {
                p->reflBindings = reflBindings ?: @[];
                p->hasReflBindings = YES;
                RedNaviMTLComputePipelineReflection *r = [RedNaviMTLComputePipelineReflection new];
                r->bindings_ = p->reflBindings;
                if (reflection) *reflection = r;
                if (embeddedReflection) p->embeddedReflection_ = r;
            }
            if (cacheKey) rn_compute_pso_cache_store(cacheKey, p);
            return p;
        }
    }
    why = why ?: @"Compute pipeline compilation failed";
    rn_log("compute pipeline for %s failed: %s", [f isKindOfClass:[RedNaviMTLFunction class]] ? f->name.UTF8String : "?", why.UTF8String);
    if (error) *error = [NSError errorWithDomain:MTLLibraryErrorDomain code:MTLLibraryErrorInternal
        userInfo:@{NSLocalizedDescriptionKey: why}];
    if (dynamic || hasLinks) return nil;
    // A nil pipeline state is an error the client asserts on (MPS does), so an empty one is given: it runs no work and the client goes on.
    RedNaviMTLComputePipelineState *p = [RedNaviMTLComputePipelineState new];
    p->c = NULL; p->nbind = 0; p->push = 0; p->pushIndex = 0xffffffffu; p->spec = NO; p->dyn = NO; p->dev = dev;
    if (label) p->label_ = [label copy];
    if (clampedMaxThreads) p->maxTotalThreads_ = clampedMaxThreads;
    return p;
}

static id rn_pso_from_function(id<MTLDevice> dev, id fobj, MTLComputePipelineReflection * __autoreleasing *reflection, NSError **error) {
    return rn_pso_from_function_opts(dev, fobj, nil, 0, (MTLSize){0}, NO, NO, NO, nil, nil, reflection, error);
}

static BOOL rn_has_link_requests(MTLLinkedFunctions *functions) {
    return functions.functions.count || functions.binaryFunctions.count || functions.privateFunctions.count || functions.groups.count;
}

static NSError *rn_pipeline_link_error(void) {
    return [NSError errorWithDomain:MTLLibraryErrorDomain code:MTLLibraryErrorUnsupported
        userInfo:@{NSLocalizedDescriptionKey: @"Pipeline function linking and dynamic libraries are unsupported"}];
}

static id rn_pso_from_compute_descriptor(id<MTLDevice> dev, MTLComputePipelineDescriptor *desc, MTLComputePipelineReflection * __autoreleasing *reflection, NSError **error) {
    MTLSize required = {0};
#if __has_include(<Metal/MTL4CommandQueue.h>)
    if (desc) {
        if (@available(macOS 26.0, *)) required = desc.requiredThreadsPerThreadgroup;
    }
#endif
    return rn_pso_from_function_opts(dev, desc ? desc.computeFunction : nil, desc ? desc.label : nil,
        desc ? desc.maxTotalThreadsPerThreadgroup : 0, required, NO, desc.supportIndirectCommandBuffers,
        desc.supportAddingBinaryFunctions, desc.linkedFunctions, desc.preloadedLibraries, reflection, error);
}

// A render pipeline state from a descriptor: both functions go to the translator (vertex module in set 0, fragment module in set 1) and the Vulkan pipeline for triangles is built.
// The LLVM C API of libLLVMContainer that reads the AIR metadata of a module (rn_gl_args).
static struct {
    unsigned (*nmd_count)(void *, const char *);
    void (*nmd_ops)(void *, const char *, void **);
    unsigned (*md_count)(void *);
    void (*md_ops)(void *, void **);
    const char *(*md_string)(void *, unsigned *);
    void *(*is_int)(void *);
    unsigned long long (*int_value)(void *);
} rn_llvm_md;
// The arguments of an OpenGL function as the AIR metadata lists them (the third operand of the air.vertex or air.fragment node): one dictionary per air.buffer, air.texture
// and air.sampler with @"type" (MTLArgumentType), @"index" (air.location_index), @"size" (air.buffer_size) and for textures @"textureType" and @"dataType", from air.arg_type_name.
// AppleMetalOpenGLRenderer binds only what the pipeline reflection lists (2026-11-21: without it no uniform buffer and no texture reached a draw).
static NSArray<NSDictionary *> *rn_gl_args(void *mod) {
    if (!rn_llvm_md.nmd_count || !rn_llvm_md.nmd_ops || !rn_llvm_md.md_count || !rn_llvm_md.md_ops || !rn_llvm_md.md_string || !rn_llvm_md.is_int || !rn_llvm_md.int_value) return nil;
    const char *stage = rn_llvm_md.nmd_count(mod, "air.vertex") ? "air.vertex" : rn_llvm_md.nmd_count(mod, "air.fragment") ? "air.fragment" : NULL;
    if (!stage) return nil;
    void *fnode = NULL;
    rn_llvm_md.nmd_ops(mod, stage, &fnode);
    if (!fnode || rn_llvm_md.md_count(fnode) < 3) return nil;
    void *fops[3] = {0};
    rn_llvm_md.md_ops(fnode, fops);
    if (!fops[2]) return nil;
    const unsigned na = rn_llvm_md.md_count(fops[2]);
    void **aops = calloc(na ? na : 1, sizeof(void *));
    rn_llvm_md.md_ops(fops[2], aops);
    NSMutableArray<NSDictionary *> *out = [NSMutableArray array];
    for (unsigned a = 0; a < na; a++) {
        const unsigned no = aops[a] ? rn_llvm_md.md_count(aops[a]) : 0;
        if (!no || no > 64) continue;
        void *ops[64] = {0};
        rn_llvm_md.md_ops(aops[a], ops);
        int type = -1;
        unsigned long long index = 0, size = 0;
        NSString *tname = nil;
        for (unsigned o = 0; o < no; o++) {
            unsigned len = 0;
            const char *str = ops[o] ? rn_llvm_md.md_string(ops[o], &len) : NULL;
            if (!str) continue;
            NSString *k = [[NSString alloc] initWithBytes:str length:len encoding:NSUTF8StringEncoding];
            void *next = o + 1 < no ? ops[o + 1] : NULL;
            const BOOL nextInt = next && rn_llvm_md.is_int(next);
            if ([k isEqualToString:@"air.buffer"]) type = MTLArgumentTypeBuffer;
            else if ([k isEqualToString:@"air.texture"]) type = MTLArgumentTypeTexture;
            else if ([k isEqualToString:@"air.sampler"]) type = MTLArgumentTypeSampler;
            else if ([k isEqualToString:@"air.location_index"] && nextInt) index = rn_llvm_md.int_value(next);
            else if ([k isEqualToString:@"air.buffer_size"] && nextInt) size = rn_llvm_md.int_value(next);
            else if ([k isEqualToString:@"air.arg_type_name"] && next) { unsigned l2 = 0; const char *t = rn_llvm_md.md_string(next, &l2); if (t) tname = [[NSString alloc] initWithBytes:t length:l2 encoding:NSUTF8StringEncoding]; }
        }
        if (type < 0) continue;
        NSMutableDictionary *d = [@{@"type": @(type), @"index": @(index), @"size": @(size), @"gl": @YES} mutableCopy];
        if (type == MTLArgumentTypeTexture) {
            MTLTextureType tt = MTLTextureType2D;
            if ([tname hasPrefix:@"texture2d_array"]) tt = MTLTextureType2DArray;
            else if ([tname hasPrefix:@"texture2d_ms"]) tt = MTLTextureType2DMultisample;
            else if ([tname hasPrefix:@"texture1d_array"]) tt = MTLTextureType1DArray;
            else if ([tname hasPrefix:@"texture1d"]) tt = MTLTextureType1D;
            else if ([tname hasPrefix:@"texture3d"]) tt = MTLTextureType3D;
            else if ([tname hasPrefix:@"texturecube_array"]) tt = MTLTextureTypeCubeArray;
            else if ([tname hasPrefix:@"texturecube"]) tt = MTLTextureTypeCube;
            else if ([tname hasPrefix:@"texture_buffer"]) tt = MTLTextureTypeTextureBuffer;
            else if ([tname hasPrefix:@"depth2d_array"]) { tt = MTLTextureType2DArray; d[@"depth"] = @YES; }
            else if ([tname hasPrefix:@"depthcube"]) { tt = MTLTextureTypeCube; d[@"depth"] = @YES; }
            else if ([tname hasPrefix:@"depth2d"]) { d[@"depth"] = @YES; }
            MTLDataType dt = MTLDataTypeFloat;
            if ([tname containsString:@"<uint"]) dt = MTLDataTypeUInt;
            else if ([tname containsString:@"<int"]) dt = MTLDataTypeInt;
            else if ([tname containsString:@"<half"]) dt = MTLDataTypeHalf;
            d[@"textureType"] = @(tt);
            d[@"dataType"] = @(dt);
        }
        [out addObject:d];
    }
    free(aops);
    return out;
}

static RedNaviMTLFunction *rn_gl_function(id f, id<MTLDevice> dev, NSString **why) {
    static void *(*ctx_create)(void), (*ctx_dispose)(void *), (*mod_dispose)(void *);
    static int (*to_fd)(void *, int, int, int);
    static void *(*gen)(void *, const void *, uint32_t);
    static dispatch_once_t once;
    static os_unfair_lock lock = OS_UNFAIR_LOCK_INIT;
    static NSMutableDictionary<NSData *, NSData *> *cache;      // request -> bitcode
    dispatch_once(&once, ^{
        void *gl = dlopen("/System/Library/Frameworks/OpenGL.framework/Versions/A/Libraries/libGLVMPlugin.dylib", RTLD_NOW | RTLD_LOCAL);
        void *ll = dlopen("/System/Library/PrivateFrameworks/GPUCompiler.framework/Versions/A/Libraries/libLLVMContainer.dylib", RTLD_NOW | RTLD_LOCAL);
        if (gl && ll) {
            ctx_create = dlsym(ll, "LLVMContextCreate"); ctx_dispose = dlsym(ll, "LLVMContextDispose"); mod_dispose = dlsym(ll, "LLVMDisposeModule");
            to_fd = dlsym(ll, "LLVMWriteBitcodeToFD"); gen = dlsym(gl, "oglCodeGenServiceGenerateIR");
            rn_llvm_md.nmd_count = dlsym(ll, "LLVMGetNamedMetadataNumOperands"); rn_llvm_md.nmd_ops = dlsym(ll, "LLVMGetNamedMetadataOperands");
            rn_llvm_md.md_count = dlsym(ll, "LLVMGetMDNodeNumOperands"); rn_llvm_md.md_ops = dlsym(ll, "LLVMGetMDNodeOperands");
            rn_llvm_md.md_string = dlsym(ll, "LLVMGetMDString"); rn_llvm_md.is_int = dlsym(ll, "LLVMIsAConstantInt"); rn_llvm_md.int_value = dlsym(ll, "LLVMConstIntGetZExtValue");
        }
        cache = [NSMutableDictionary new];
    });
    if (![f respondsToSelector:@selector(bitcodeData)] || ![f respondsToSelector:@selector(bitcodeType)] ||
        ((NSUInteger (*)(id, SEL))objc_msgSend)(f, @selector(bitcodeType)) != 1) { *why = [NSString stringWithFormat:@"the function is not from a RedNavi library (%s)", class_getName(object_getClass(f))]; return nil; }
    if (!ctx_create || !ctx_dispose || !mod_dispose || !to_fd || !gen) { *why = @"OpenGL function: libGLVMPlugin or libLLVMContainer is not usable"; return nil; }
    id bd = [f performSelector:@selector(bitcodeData)];
    NSData *req = [bd isKindOfClass:[NSData class]] ? bd : nil;
    if (!req && bd) { const void *p0; size_t len; dispatch_data_t m = dispatch_data_create_map((dispatch_data_t)bd, &p0, &len); req = [NSData dataWithBytes:p0 length:len]; (void)m; }
    if (req.length < 4) { *why = @"OpenGL function without a request"; return nil; }
    os_unfair_lock_lock(&lock);
    NSData *bc = cache[req];
    os_unfair_lock_unlock(&lock);
    if (!bc) {
        char path[PATH_MAX];
        if (!confstr(_CS_DARWIN_USER_TEMP_DIR, path, sizeof(path))) strlcpy(path, "/tmp/", sizeof(path));
        strlcat(path, "rn_gl_XXXXXX", sizeof(path));
        const int fd = mkstemp(path);
        if (fd < 0) { *why = @"OpenGL function: no temporary file"; return nil; }
        unlink(path);
        void *ctx = ctx_create();
        void *mod = gen(ctx, req.bytes, (uint32_t)req.length);
        const int werr = mod ? to_fd(mod, fd, 0, 0) : -1;
        NSArray<NSDictionary *> *args = mod ? rn_gl_args(mod) : nil;
        if (mod) mod_dispose(mod);
        ctx_dispose(ctx);
        const off_t n = lseek(fd, 0, SEEK_END);
        NSMutableData *d = (!werr && n > 0) ? [NSMutableData dataWithLength:(NSUInteger)n] : nil;
        if (d && pread(fd, d.mutableBytes, (size_t)n, 0) != n) d = nil;
        close(fd);
        if (!d) { *why = [NSString stringWithFormat:@"OpenGL function: the GL code generator failed (request kind %u, %lu bytes)", *(const uint32_t *)req.bytes, (unsigned long)req.length]; return nil; }
        bc = d;
        os_unfair_lock_lock(&lock);
        cache[req] = bc;
        os_unfair_lock_unlock(&lock);
        NSMutableString *al = [NSMutableString string];
        for (NSDictionary *a in args) [al appendFormat:@" %c%@%@", "b?ts"[[a[@"type"] intValue] & 3], a[@"index"], [a[@"size"] unsignedLongLongValue] ? [NSString stringWithFormat:@"(%@)", a[@"size"]] : @""];
        rn_log("OpenGL function: request kind %u, %lu bytes, AIR %lu bytes, arguments:%s", *(const uint32_t *)req.bytes, (unsigned long)req.length, (unsigned long)bc.length, args ? al.UTF8String : " (metadata not readable)");
        const char *dump = rn_diag ? getenv("RN_DUMP_AIR") : NULL;
        if (dump) {
            static int seq; [bc writeToFile:[NSString stringWithFormat:@"%s/gl_%02d_kind%u.air", dump, seq, *(const uint32_t *)req.bytes] atomically:NO];
            [req writeToFile:[NSString stringWithFormat:@"%s/gl_%02d_kind%u.req", dump, seq++, *(const uint32_t *)req.bytes] atomically:NO];
            Ivar fdv = class_getInstanceVariable(object_getClass(f), "_functionData");
            if (fdv) {                                       // MTLFunctionData: functionInputs at +112 and airScript at +152 (dispatch data)
                const char *base = (const char *)(__bridge void *)f + ivar_getOffset(fdv);
                const char *nm[2] = {"inputs", "airscript"}; const size_t off[2] = {112, 152};
                for (int k = 0; k < 2; k++) {
                    id o = (__bridge id)*(void * const *)(base + off[k]);
                    if (!o) { rn_log("GL function %s: nil", nm[k]); continue; }
                    const void *p0; size_t len; dispatch_data_t m = dispatch_data_create_map((dispatch_data_t)o, &p0, &len);
                    [[NSData dataWithBytes:p0 length:len] writeToFile:[NSString stringWithFormat:@"%s/gl_%02d_%s.bin", dump, seq - 1, nm[k]] atomically:NO];
                    rn_log("GL function %s: %lu bytes", nm[k], (unsigned long)len); (void)m;
                }
            }
            for (Class c = object_getClass(f); c && c != [NSObject class]; c = class_getSuperclass(c)) {
                unsigned ni = 0; Ivar *iv = class_copyIvarList(c, &ni);
                for (unsigned i = 0; i < ni; i++) {
                    const char *t = ivar_getTypeEncoding(iv[i]);
                    NSString *v = @"";
                    if (t && t[0] == '@') { id o = object_getIvar(f, iv[i]); v = o ? [[o description] substringToIndex:MIN((NSUInteger)300, [[o description] length])] : @"nil"; }
                    else if (t && (t[0] == 'Q' || t[0] == 'q' || t[0] == 'I' || t[0] == 'i')) v = [NSString stringWithFormat:@"%lld", (long long)*(int64_t *)((char *)(__bridge void *)f + ivar_getOffset(iv[i])) & (t[0] == 'I' || t[0] == 'i' ? 0xffffffffLL : -1LL)];
                    rn_log("GL function ivar %s.%s (%s): %s", class_getName(c), ivar_getName(iv[i]), t, v.UTF8String);
                }
                free(iv);
            }
        }
    }
    RedNaviMTLFunction *w = [RedNaviMTLFunction new];
    w->name = @"#main";
    w->type = [(id<MTLFunction>)f functionType];
    w->bitcode = bc;
    w->isGL = YES;                                       // the reflection names its arguments the way the GL renderer looks them up (vs_tex_0, fs_uniform_buffer, ...)
    w->dev = dev;
    return w;
}
// The fragment call stack depth of a descriptor (0 when the SDK object lacks the property); it is part of the pipeline cache key and of the render state sent to the translator.
static NSUInteger rn_desc_call_depth(MTLRenderPipelineDescriptor *desc) {
    return [desc respondsToSelector:@selector(maxFragmentCallStackDepth)] ? desc.maxFragmentCallStackDepth : 0;
}
static NSData *rn_render_pso_cache_key(id<MTLDevice> dev, rn_vk *vk, MTLRenderPipelineDescriptor *desc,
                                        RedNaviMTLFunction *vs, RedNaviMTLFunction *fs) {
    NSMutableData *buf = [NSMutableData dataWithCapacity:512];
    struct {
        uintptr_t dev;
        uintptr_t vk;
        uint64_t depthFmt;
        uint64_t stencilFmt;
        uint64_t samples;
        uint32_t flags;
        uint32_t pad;
        uint64_t callDepth;
    } hdr;
    memset(&hdr, 0, sizeof(hdr));
    hdr.dev = (uintptr_t)(__bridge void *)dev;
    hdr.vk = (uintptr_t)vk;
    hdr.depthFmt = (uint64_t)desc.depthAttachmentPixelFormat;
    hdr.stencilFmt = (uint64_t)desc.stencilAttachmentPixelFormat;
    hdr.samples = (uint64_t)desc.rasterSampleCount;
    hdr.callDepth = (uint64_t)rn_desc_call_depth(desc);
    hdr.flags = (desc.alphaToCoverageEnabled ? 1u : 0u) |
                (desc.alphaToOneEnabled ? 2u : 0u) |
                (desc.isRasterizationEnabled ? 4u : 0u) |
                (desc.vertexDescriptor != nil ? 8u : 0u) |
                (desc.supportIndirectCommandBuffers ? 16u : 0u);
    [buf appendBytes:&hdr length:sizeof(hdr)];
    rn_append_string_key(buf, desc.label);
    for (NSUInteger i = 0; i < 8; i++) {
        MTLRenderPipelineColorAttachmentDescriptor *ca = desc.colorAttachments[i];
        const MTLPixelFormat pf = ca.pixelFormat;
        const BOOL blend = pf != MTLPixelFormatInvalid && ca.blendingEnabled;
        struct {
            uint64_t pixelFormat;
            uint64_t writeMask;
            uint64_t blendingEnabled;
            uint64_t srcRgb, dstRgb, srcA, dstA, opRgb, opA;
        } rec;
        memset(&rec, 0, sizeof(rec));
        rec.pixelFormat = (uint64_t)pf;
        rec.writeMask = pf == MTLPixelFormatInvalid ? 0 : (uint64_t)ca.writeMask;
        rec.blendingEnabled = blend ? 1u : 0u;
        if (blend) {
            rec.srcRgb = (uint64_t)ca.sourceRGBBlendFactor;
            rec.dstRgb = (uint64_t)ca.destinationRGBBlendFactor;
            rec.srcA = (uint64_t)ca.sourceAlphaBlendFactor;
            rec.dstA = (uint64_t)ca.destinationAlphaBlendFactor;
            rec.opRgb = (uint64_t)ca.rgbBlendOperation;
            rec.opA = (uint64_t)ca.alphaBlendOperation;
        }
        [buf appendBytes:&rec length:sizeof(rec)];
    }
    MTLVertexDescriptor *vd = desc.vertexDescriptor;
    if (vd) {
        uint32_t usedMask = 0;
        for (NSUInteger i = 0; i < 31; i++) {
            MTLVertexAttributeDescriptor *a = vd.attributes[i];
            if (a.format == MTLVertexFormatInvalid) continue;
            struct {
                uint64_t index;
                uint64_t format;
                uint64_t bufferIndex;
                uint64_t offset;
            } attr;
            memset(&attr, 0, sizeof(attr));
            attr.index = (uint64_t)i;
            attr.format = (uint64_t)a.format;
            attr.bufferIndex = (uint64_t)a.bufferIndex;
            attr.offset = (uint64_t)a.offset;
            [buf appendBytes:&attr length:sizeof(attr)];
            if (a.bufferIndex < 31) usedMask |= 1u << (uint32_t)a.bufferIndex;
        }
        const uint32_t sentinel = UINT32_MAX;
        [buf appendBytes:&sentinel length:sizeof(sentinel)];
        [buf appendBytes:&usedMask length:sizeof(usedMask)];
        for (NSUInteger i = 0; i < 31; i++) {
            if (!(usedMask & (1u << (uint32_t)i))) continue;
            MTLVertexBufferLayoutDescriptor *l = vd.layouts[i];
            struct {
                uint64_t index;
                uint64_t stepFunction;
                uint64_t stride;
                uint64_t stepRate;
            } lay;
            memset(&lay, 0, sizeof(lay));
            lay.index = (uint64_t)i;
            lay.stepFunction = (uint64_t)l.stepFunction;
            lay.stride = (uint64_t)l.stride;
            lay.stepRate = (uint64_t)l.stepRate;
            [buf appendBytes:&lay length:sizeof(lay)];
        }
    }
    rn_append_function_key(buf, vs);
    rn_append_function_key(buf, fs);
    return buf;
}

static RedNaviMTLRenderPipelineState *rn_render_pso_cache_lookup(NSData *key, BOOL needRefl) {
    os_unfair_lock_lock(&g_render_pso_lock);
    RedNaviMTLRenderPipelineState *hit = g_render_pso_cache[key];
    if (hit && (!needRefl || hit->hasReflBindings)) {
        hit->psoCacheTick = ++g_render_pso_tick;
        os_unfair_lock_unlock(&g_render_pso_lock);
        return hit;
    }
    os_unfair_lock_unlock(&g_render_pso_lock);
    return nil;
}

static void rn_render_pso_cache_store(NSData *key, RedNaviMTLRenderPipelineState *pso) {
    if (!key || !pso || pso->dead) return;
    os_unfair_lock_lock(&g_render_pso_lock);
    if (!g_render_pso_cache) g_render_pso_cache = [NSMutableDictionary new];
    if (!g_render_pso_cache[key] && g_render_pso_cache.count >= RN_MTL_RENDER_PSO_CACHE_CAP) {
        NSData *victimKey = nil;
        uint64_t oldestTick = UINT64_MAX;
        for (NSData *k in g_render_pso_cache) {
            RedNaviMTLRenderPipelineState *entry = g_render_pso_cache[k];
            if (entry->psoCacheTick <= oldestTick) { oldestTick = entry->psoCacheTick; victimKey = k; }
        }
        if (victimKey) [g_render_pso_cache removeObjectForKey:victimKey];
    }
    pso->psoCacheTick = ++g_render_pso_tick;
    g_render_pso_cache[key] = pso;
    os_unfair_lock_unlock(&g_render_pso_lock);
}

static NSString *rn_tess_translate_into_pso(id<MTLDevice> dev, MTLRenderPipelineDescriptor *desc,
        RedNaviMTLFunction *vsFn, RedNaviMTLFunction *fsFn,
        const rn_air_render_state *renderState,
        const rn_air_linked_function *vsLinks, unsigned nvsLinks,
        const rn_air_linked_function *fsLinks, unsigned nfsLinks,
        const rn_air_dynamic_library *vsLibs, unsigned nvsLibs,
        const rn_air_dynamic_library *fsLibs, unsigned nfsLibs,
        RedNaviMTLRenderPipelineState *p);

static id rn_render_pso_from_descriptor(id<MTLDevice> dev, MTLRenderPipelineDescriptor *desc, MTLRenderPipelineReflection * __autoreleasing *reflection, NSError **error) {
    if (error) *error = nil;
    if (reflection) *reflection = nil;
    NSString *why = nil;
    id rawFn[2] = {desc.vertexFunction, desc.fragmentFunction};
    RedNaviMTLFunction *fn[2] = {rn_ensure_function(dev, rawFn[0]), rn_ensure_function(dev, rawFn[1])};
    MTLLinkedFunctions *stageLinks[2] = {desc.vertexLinkedFunctions, desc.fragmentLinkedFunctions};
    NSMutableArray<RedNaviMTLFunction *> *linkedFns[2] = {[NSMutableArray array], [NSMutableArray array]};
    NSMutableArray<NSNumber *> *linkedFlags[2] = {[NSMutableArray array], [NSMutableArray array]};
    NSArray<RedNaviMTLFunctionHandle *> *stageHandles[2] = {nil, nil};
    BOOL hasLinks = NO;
    for (unsigned stage = 0; stage < 2; stage++) {
        if (stageLinks[stage]) {
            BOOL stageHas = NO;
            why = rn_collect_linked_functions(dev, stageLinks[stage], linkedFns[stage], linkedFlags[stage], &stageHas);
            if (why) {
                if (error) *error = [NSError errorWithDomain:MTLLibraryErrorDomain code:MTLLibraryErrorCompileFailure
                    userInfo:@{NSLocalizedDescriptionKey: why}];
                return nil;
            }
            if (stageHas) hasLinks = YES;
        }
    }
    NSArray<id<MTLDynamicLibrary>> *preloads[2] = {desc.vertexPreloadedLibraries, desc.fragmentPreloadedLibraries};
    NSMutableArray<id<MTLDynamicLibrary>> *retained[2] = {nil, nil};
    NSMutableArray<NSData *> *modules[2] = {nil, nil};
    BOOL dynamic = NO;
    // A supplied but unresolved fragment must never hit a cached vertex-only pipeline.
    for (unsigned stage = 0; stage < 2; stage++) {
        if (rawFn[stage] && !fn[stage]) {
            if (error) *error = rn_unresolved_function_error(stage ? @"fragment" : @"vertex");
            return nil;
        }
        if (preloads[stage].count || (fn[stage] && (fn[stage]->libraryDependencies.count || fn[stage]->dependencyNames.count))) {
            dynamic = YES;
            modules[stage] = [NSMutableArray array];
            retained[stage] = [NSMutableArray array];
            why = !fn[stage] || fn[stage]->type != (stage ? MTLFunctionTypeFragment : MTLFunctionTypeVertex) ?
                @"A stage specifying dynamic libraries must supply a function of that stage" :
                rn_dynamic_collect(dev, fn[stage], preloads[stage], modules[stage], retained[stage]);
            if (why) {
                if (error) *error = rn_dynamic_error(MTLDynamicLibraryErrorDependencyLoadFailure, why);
                return nil;
            }
        }
    }
    NSArray<RedNaviMTLBinding *> *stageBindings[2] = {nil, nil};
    rn_vk *vk = rn_vk_shared();
    // The translator is loaded here, before its state is looked at: registering the device only stores the handles.
    const BOOL orderedState = vk && rn_env_flags()->framebufferFetch &&
        rn_vk_supports_ordered_fetch(vk) &&
        rn_air_has_ordered_fetch_contract(NULL) && rn_air_ordered_fetch_active();
    const BOOL allowAddBinary = desc.supportAddingVertexBinaryFunctions || desc.supportAddingFragmentBinaryFunctions;
    NSData *cacheKey = nil;
    if (!dynamic && !hasLinks && !allowAddBinary && rn_pso_cache_enabled() && vk && fn[0] && !rn_vk_archive_cache_active(vk)) {
        const uint64_t start = rn_profile_start();
        cacheKey = rn_render_pso_cache_key(dev, vk, desc, fn[0], fn[1]);
        RedNaviMTLRenderPipelineState *hit = rn_render_pso_cache_lookup(cacheKey, reflection != NULL);
        if (hit) {
            if (reflection) {
                RedNaviMTLRenderPipelineReflection *r = [RedNaviMTLRenderPipelineReflection new];
                r->vertex_ = hit->reflBindings[0] ?: @[];
                r->fragment_ = hit->reflBindings[1] ?: @[];
                *reflection = r;
            }
            rn_profile_end("pipeline", "render_pso_hit", start, hit->n[0] + hit->n[1], 0);
            return hit;
        }
    }
    RedNaviMTLRenderPipelineState *p = [RedNaviMTLRenderPipelineState new];
    p->indirectCommands = desc.supportIndirectCommandBuffers;
    const MTLPixelFormat zfmt = desc.depthAttachmentPixelFormat, sfmt = desc.stencilAttachmentPixelFormat;
    if (zfmt != MTLPixelFormatInvalid && zfmt != MTLPixelFormatDepth16Unorm && zfmt != MTLPixelFormatDepth32Float &&
        zfmt != MTLPixelFormatDepth32Float_Stencil8 && zfmt != MTLPixelFormatDepth24Unorm_Stencil8)
        why = @"unsupported depth attachment format";
    if (sfmt != MTLPixelFormatInvalid && sfmt != MTLPixelFormatStencil8 && sfmt != MTLPixelFormatDepth32Float_Stencil8 &&
        sfmt != MTLPixelFormatDepth24Unorm_Stencil8 && sfmt != MTLPixelFormatX32_Stencil8 && sfmt != MTLPixelFormatX24_Stencil8)
        why = @"unsupported stencil attachment format";
    p->depthFormat = rn_pipeline_depth_format(zfmt, sfmt);
    p->samples = (unsigned)desc.rasterSampleCount;
    p->alphaToCoverage = desc.alphaToCoverageEnabled;
    p->alphaToOne = desc.alphaToOneEnabled;
    p->rasterizerDiscard = !desc.isRasterizationEnabled;
    rn_log("render pipeline asked: vertex %s, fragment %s", fn[0] ? fn[0]->name.UTF8String : "-", fn[1] ? fn[1]->name.UTF8String : "-");
    if (!vk) why = @"RADV is not available";
    else if (!rawFn[0]) why = @"a render pipeline needs a vertex function";
    else if (fn[0] && fn[0]->patchType_ != MTLPatchTypeNone && rn_air_has_tessellation_pipeline(NULL)) {
        if (!rn_vk_supports_tessellation(vk)) {
            why = @"tessellationShader is not supported on this Vulkan device";
        } else {
            rn_air_attachment fetchAttachments[8];
            for (NSUInteger i = 0; i < 8; i++) {
                MTLRenderPipelineColorAttachmentDescriptor *ca = desc.colorAttachments[i];
                fetchAttachments[i] = (rn_air_attachment){.pixel_format = (uint32_t)ca.pixelFormat, .blending_enabled = ca.blendingEnabled, .write_mask = (uint32_t)ca.writeMask,
                    .src_rgb = (uint32_t)ca.sourceRGBBlendFactor, .dst_rgb = (uint32_t)ca.destinationRGBBlendFactor,
                    .src_a = (uint32_t)ca.sourceAlphaBlendFactor, .dst_a = (uint32_t)ca.destinationAlphaBlendFactor,
                    .op_rgb = (uint32_t)ca.rgbBlendOperation, .op_a = (uint32_t)ca.alphaBlendOperation};
            }
            const NSUInteger callDepth = rn_desc_call_depth(desc);
            rn_air_render_state tessRs = {.attachments = fetchAttachments, .nattachments = 8,
                .depth_or_stencil = (desc.depthAttachmentPixelFormat != MTLPixelFormatInvalid || desc.stencilAttachmentPixelFormat != MTLPixelFormatInvalid),
                .alpha_to_coverage = desc.alphaToCoverageEnabled, .raster_sample_count = desc.rasterSampleCount > UINT32_MAX ? UINT32_MAX : (uint32_t)desc.rasterSampleCount,
                .rasterization_enabled = desc.rasterizationEnabled, .max_call_stack_depth = callDepth > UINT32_MAX ? UINT32_MAX : (uint32_t)callDepth};
            rn_air_dynamic_library vsLibs[RN_AIR_MAX_DYNAMIC_LIBRARIES], fsLibs[RN_AIR_MAX_DYNAMIC_LIBRARIES];
            unsigned nvsLibs = rn_dynamic_module_args(modules[0], vsLibs), nfsLibs = rn_dynamic_module_args(modules[1], fsLibs);
            NSMutableData * __attribute__((objc_precise_lifetime)) vsLinkStore = nil, *fsLinkStore = nil;
            NSMutableArray<NSData *> * __attribute__((objc_precise_lifetime)) vsLinkConsts = nil, *fsLinkConsts = nil;
            NSArray<RedNaviMTLFunctionHandle *> *vHandles = nil, *fHandles = nil;
            if (linkedFns[0].count) { why = rn_pack_linked_functions(dev, linkedFns[0], linkedFlags[0], YES, &vsLinkStore, &vsLinkConsts, &vHandles); stageHandles[0] = vHandles; }
            if (!why && linkedFns[1].count) { why = rn_pack_linked_functions(dev, linkedFns[1], linkedFlags[1], YES, &fsLinkStore, &fsLinkConsts, &fHandles); stageHandles[1] = fHandles; }
            if (!why) {
                why = rn_tess_translate_into_pso(dev, desc, fn[0], fn[1], &tessRs,
                    vsLinkStore.bytes, (unsigned)linkedFns[0].count, fsLinkStore.bytes, (unsigned)linkedFns[1].count,
                    vsLibs, nvsLibs, fsLibs, nfsLibs, p);
            }
        }
    } else {
        uint32_t *stageSpv[2] = {NULL, NULL};
        size_t stageBytes[2] = {0, 0};
        rn_air_kernel_info stageInfo[2];
        memset(stageInfo, 0, sizeof(stageInfo));
        BOOL pairTranslated = NO;
        // With framebuffer fetch enabled, an ordered device and a translator that took the feature, the fragment function compiles under the real pipeline state (Metal's own
        // enum values); otherwise the state is NULL as before. A blend state the translator cannot lower is the translator's refusal, not a second blend here.
        rn_air_attachment fetchAttachments[8];
        rn_air_render_state fetchState;
        const rn_air_render_state *renderState = NULL;
        if (orderedState) {
            for (NSUInteger i = 0; i < 8; i++) {
                MTLRenderPipelineColorAttachmentDescriptor *ca = desc.colorAttachments[i];
                fetchAttachments[i] = (rn_air_attachment){.pixel_format = (uint32_t)ca.pixelFormat, .blending_enabled = ca.blendingEnabled, .write_mask = (uint32_t)ca.writeMask,
                    .src_rgb = (uint32_t)ca.sourceRGBBlendFactor, .dst_rgb = (uint32_t)ca.destinationRGBBlendFactor,
                    .src_a = (uint32_t)ca.sourceAlphaBlendFactor, .dst_a = (uint32_t)ca.destinationAlphaBlendFactor,
                    .op_rgb = (uint32_t)ca.rgbBlendOperation, .op_a = (uint32_t)ca.alphaBlendOperation};
            }
            const NSUInteger callDepth = rn_desc_call_depth(desc);
            fetchState = (rn_air_render_state){.attachments = fetchAttachments, .nattachments = 8,
                .depth_or_stencil = (desc.depthAttachmentPixelFormat != MTLPixelFormatInvalid || desc.stencilAttachmentPixelFormat != MTLPixelFormatInvalid),
                .alpha_to_coverage = desc.alphaToCoverageEnabled, .raster_sample_count = desc.rasterSampleCount > UINT32_MAX ? UINT32_MAX : (uint32_t)desc.rasterSampleCount,
                .rasterization_enabled = desc.rasterizationEnabled, .max_call_stack_depth = callDepth > UINT32_MAX ? UINT32_MAX : (uint32_t)callDepth};
            renderState = &fetchState;
        }
        if (dynamic || hasLinks) {
            char err[300] = "";
            rn_air_dynamic_library vsLibs[RN_AIR_MAX_DYNAMIC_LIBRARIES], fsLibs[RN_AIR_MAX_DYNAMIC_LIBRARIES];
            NSArray<NSData *> * __attribute__((objc_precise_lifetime)) vsModules = modules[0], *fsModules = modules[1];
            unsigned nvsLibs = rn_dynamic_module_args(vsModules, vsLibs), nfsLibs = rn_dynamic_module_args(fsModules, fsLibs);
            NSData * __attribute__((objc_precise_lifetime)) vsConstants = rn_fc_storage(fn[0]->fcs);
            NSData * __attribute__((objc_precise_lifetime)) fsConstants = fn[1] ? rn_fc_storage(fn[1]->fcs) : nil;
            NSMutableData * __attribute__((objc_precise_lifetime)) vsLinkStore = nil, *fsLinkStore = nil;
            NSMutableArray<NSData *> * __attribute__((objc_precise_lifetime)) vsLinkConsts = nil, *fsLinkConsts = nil;
            NSArray<RedNaviMTLFunctionHandle *> *vHandles = nil, *fHandles = nil;
            if (linkedFns[0].count) {
                why = rn_pack_linked_functions(dev, linkedFns[0], linkedFlags[0], YES, &vsLinkStore, &vsLinkConsts, &vHandles);
                stageHandles[0] = vHandles;
            }
            if (!why && linkedFns[1].count) {
                why = rn_pack_linked_functions(dev, linkedFns[1], linkedFlags[1], YES, &fsLinkStore, &fsLinkConsts, &fHandles);
                stageHandles[1] = fHandles;
            }
            if (why) {
                // error captured above
            } else if (fn[0]->type != MTLFunctionTypeVertex || (fn[1] && fn[1]->type != MTLFunctionTypeFragment)) {
                why = @"the function has the wrong type for its stage";
            } else if (!vsConstants || (fn[1] && !fsConstants)) {
                why = @"too many function constants";
            } else if (rn_air_translate_render_linked(NULL,
                    fn[0]->bitcode.bytes, fn[0]->bitcode.length, fn[0]->name.UTF8String, vsConstants.bytes, (unsigned)fn[0]->fcs.count,
                    fn[1] ? fn[1]->bitcode.bytes : NULL, fn[1] ? fn[1]->bitcode.length : 0, fn[1] ? fn[1]->name.UTF8String : NULL,
                    fsConstants.bytes, fn[1] ? (unsigned)fn[1]->fcs.count : 0, renderState,
                    vsLinkStore.bytes, (unsigned)linkedFns[0].count, fsLinkStore.bytes, (unsigned)linkedFns[1].count,
                    vsLibs, nvsLibs, fsLibs, nfsLibs,
                    &stageInfo[0], &stageSpv[0], &stageBytes[0], &stageInfo[1], &stageSpv[1], &stageBytes[1], err, sizeof(err))) {
                why = @(err);
            } else {
                pairTranslated = YES;
            }
        } else if (rawFn[0] && rawFn[1] && fn[0] && fn[1] &&
            fn[0]->type == MTLFunctionTypeVertex && fn[1]->type == MTLFunctionTypeFragment &&
            rn_air_has_render_pair(NULL)) {
            char err[300] = "";
            NSData * __attribute__((objc_precise_lifetime)) fcStore0 = rn_fc_storage(fn[0]->fcs);
            NSData * __attribute__((objc_precise_lifetime)) fcStore1 = rn_fc_storage(fn[1]->fcs);
            const rn_air_const *fcc0 = fcStore0.length ? fcStore0.bytes : NULL, *fcc1 = fcStore1.length ? fcStore1.bytes : NULL;
            const unsigned nfc0 = (unsigned)fn[0]->fcs.count, nfc1 = (unsigned)fn[1]->fcs.count;
            if (!fcStore0 || !fcStore1) {
                why = @"too many function constants";
            } else if (rn_air_translate_render_pair(NULL,
                    fn[0]->bitcode.bytes, fn[0]->bitcode.length, fn[0]->name.UTF8String, fcc0, nfc0,
                    fn[1]->bitcode.bytes, fn[1]->bitcode.length, fn[1]->name.UTF8String, fcc1, nfc1,
                    renderState,
                    &stageInfo[0], &stageSpv[0], &stageBytes[0],
                    &stageInfo[1], &stageSpv[1], &stageBytes[1],
                    err, sizeof(err))) {
                why = [NSString stringWithFormat:@"%s+%s: %s", fn[0]->name.UTF8String, fn[1]->name.UTF8String, err];
            } else {
                pairTranslated = YES;
            }
        }
        for (int s = 0; s < 2 && !why; s++) {
            if (!rawFn[s]) continue;
            if (fn[s]->type != (s ? MTLFunctionTypeFragment : MTLFunctionTypeVertex)) { why = @"the function has the wrong type for its stage"; break; }
            uint32_t *spv = stageSpv[s];
            size_t spvBytes = stageBytes[s];
            rn_air_kernel_info info = stageInfo[s];
            stageSpv[s] = NULL; stageBytes[s] = 0;
            if (!pairTranslated) {
                char err[300] = "";
                memset(&info, 0, sizeof(info));
                NSData * __attribute__((objc_precise_lifetime)) fcStore = rn_fc_storage(fn[s]->fcs);
                if (!fcStore) { why = @"too many function constants"; break; }
                const rn_air_const *fcc = fcStore.length ? fcStore.bytes : NULL;
                const unsigned nfc = (unsigned)fn[s]->fcs.count;
                if (getenv("RN_DUMP_SPV")) {                         // debugging: the specialized LLVM module next to the SPIR-V (the translator writes it where RN_AIR_DEBUG_LL says)
                    static unsigned llSeq;
                    setenv("RN_AIR_DEBUG_LL", [NSString stringWithFormat:@"%s/%02u_%s_%s.ll", getenv("RN_DUMP_SPV"), llSeq++, s ? "frag" : "vert", fn[s]->name.UTF8String].UTF8String, 1);
                }
                const int translated = (renderState && s == 1 && rn_air_has_render_state(NULL))
                    ? rn_air_translate_stage_rp(NULL, RN_AIR_FRAGMENT, fn[s]->bitcode.bytes, fn[s]->bitcode.length, fn[s]->name.UTF8String, fcc, nfc, NULL, 0, renderState, &info, &spv, &spvBytes, err, sizeof(err))
                    : rn_air_translate_stage_fc(NULL, s ? RN_AIR_FRAGMENT : RN_AIR_VERTEX, fn[s]->bitcode.bytes, fn[s]->bitcode.length, fn[s]->name.UTF8String, fcc, nfc, &info, &spv, &spvBytes, err, sizeof(err));
                if (translated) {
                    why = [NSString stringWithFormat:@"%s function %s: %s", s ? "fragment" : "vertex", fn[s]->name.UTF8String, err];
                    break;
                }
            }
            if (info.binding_count > RN_AIR_MAX_BINDINGS) {
                rn_air_free(spv, spvBytes);
                why = [NSString stringWithFormat:@"%s function %s: the translator reported more bindings than the interface allows", s ? "fragment" : "vertex", fn[s]->name.UTF8String];
                break;
            }
            uint32_t *patchedSpv = NULL;
            size_t patchedBytes = 0;
            if (!rn_patch_ms_if_needed((uint32_t)s, fn[s]->msTexMask, &info, spv, spvBytes, &patchedSpv, &patchedBytes)) {
                rn_air_free(spv, spvBytes);
                why = [NSString stringWithFormat:@"%s function %s: multisampled texture SPIR-V patch failed", s ? "fragment" : "vertex", fn[s]->name.UTF8String];
                break;
            }
            const uint32_t *useSpv = patchedSpv ? patchedSpv : spv;
            const size_t useBytes = patchedSpv ? patchedBytes : spvBytes;
            p->names[s] = fn[s]->name;
            p->spv[s] = [NSData dataWithBytes:useSpv length:useBytes];
            if (getenv("RN_SPV_OVERRIDE_DIR") || getenv("RN_DUMP_SPV")) {              // debugging: a module is known by the FNV-1a hash of its SPIR-V; a file <hash>.spv in the override directory replaces it
                uint32_t h = 2166136261u; for (size_t b = 0; b < useBytes; b++) h = (h ^ ((const uint8_t *)useSpv)[b]) * 16777619u;
                if (getenv("RN_DUMP_SPV")) rn_log("spv hash %08x: %s %s (%lu bytes)", h, s ? "fragment" : "vertex", fn[s]->name.UTF8String, (unsigned long)useBytes);
                if (getenv("RN_SPV_OVERRIDE_DIR")) {
                    NSData *o = [NSData dataWithContentsOfFile:[NSString stringWithFormat:@"%s/%08x.spv", getenv("RN_SPV_OVERRIDE_DIR"), h]];
                    if (o) { p->spv[s] = o; rn_log("spv hash %08x replaced by the override file (%lu bytes)", h, (unsigned long)o.length); }
                }
            }
            if (getenv("RN_DUMP_SPV")) {                         // debugging: the SPIR-V of every translated stage, to read with spirv-dis
                static unsigned spvSeq;
                NSString *f = [NSString stringWithFormat:@"%s/%02u_%s_%s.spv", getenv("RN_DUMP_SPV"), spvSeq++, s ? "frag" : "vert", fn[s]->name.UTF8String];
                [p->spv[s] writeToFile:f atomically:NO];
            }
            unsigned n = 0;
            BOOL stageUsesHeap = NO;
            p->stagePushBytes[s] = info.dispatch_push_bytes;
            p->npushFields[s] = 0;
            if (s == 0) p->vsRequiredSubgroupSize = info.required_subgroup_size;
            else p->fsRequiredSubgroupSize = info.required_subgroup_size;
            for (unsigned i = 0; i < info.binding_count; i++) {
                const rn_air_binding *ab = &info.bindings[i];
                if (ab->kind == RN_AIR_HEAP_MARKER) {
                    stageUsesHeap = YES;
                    p->usesHeap = YES;
                    continue;
                }
                if (ab->kind == RN_AIR_PUSH_FIELD) {
                    if (p->npushFields[s] < RN_VK_MAX_PUSH_FIELDS) {
                        p->pushFields[s][p->npushFields[s]++] = (rn_vk_push_field){
                            .kind = ab->metal_index,
                            .offset = ab->binding,
                            .aux = ab->writable,
                            .size = ab->dim,
                        };
                    }
                    continue;
                }
                unsigned vkKind = ab->kind == RN_AIR_NULL_TEXTURE ? RN_VK_SAMPLED_IMAGE : ab->kind;
                if ((ab->kind == RN_AIR_TEXTURE || ab->kind == RN_AIR_STORAGE_IMAGE) && ab->dim == 4)
                    vkKind = ab->kind == RN_AIR_STORAGE_IMAGE ? RN_VK_STORAGE_TEXEL_BUFFER : RN_VK_UNIFORM_TEXEL_BUFFER;
                if (ab->kind == RN_AIR_COLOR_INPUT && rn_env_flags()->framebufferFetch && (!rn_vk_supports_ordered_fetch(vk) || !rn_air_ordered_fetch_active())) {
                    why = @"reads a colour attachment, and the device or the translator cannot order framebuffer fetch inside a draw";
                    break;
                }
                if (ab->kind == RN_AIR_COLOR_INPUT) {
                    // Fixed-function blending of a fetch pipeline would blend a second time over the shader's own result: refused until the translator hands back a blend sidecar.
                    BOOL anyBlend = NO;
                    for (NSUInteger c = 0; c < 8; c++) anyBlend |= desc.colorAttachments[c].pixelFormat != MTLPixelFormatInvalid && desc.colorAttachments[c].blendingEnabled;
                    if (anyBlend) { why = @"reads a colour attachment in a pipeline with fixed-function blending, which is not supported for framebuffer fetch yet"; break; }
                }
                p->binds[s][n] = (rn_vk_binding){.binding = ab->binding, .writable = ab->writable, .kind = vkKind, .count = 1, .metal_index = ab->metal_index};
                if (ab->kind == RN_AIR_COLOR_INPUT) p->binds[s][n].input_attachment_index = ab->metal_index;
                p->kind[s][n] = ab->kind == RN_AIR_NULL_TEXTURE ? (RN_AIR_NULL_TEXTURE | (ab->dim << 8)) : vkKind;   // the dimension of a placeholder texture rides in the upper bits
                p->mi[s][n] = ab->metal_index;
                p->count[s][n] = 1;
                if (ab->kind == RN_AIR_STATIC_SAMPLER) {
                    p->sampl[s][n] = rn_static_sampler_desc(ab);
                    p->binds[s][n].sampler = &p->sampl[s][n];
                }
                n++;
            }
            p->n[s] = n;
            if (!why) why = rn_apply_spv_counts(s, p->spv[s].bytes, p->spv[s].length, p->binds[s], p->count[s], p->n[s]);   // the array lengths the module declares
            if (!why) rn_mark_sampler_use((unsigned)s, p->spv[s].bytes, p->spv[s].length, p->binds[s], p->sampl[s], p->kind[s], p->n[s]);   // which samplers the module compares with
            if (!why) why = rn_slot_ranges(p->n[s], p->kind[s], p->mi[s], p->count[s]);
            if (why) {
                free(patchedSpv);
                rn_air_free(spv, spvBytes);
                why = [NSString stringWithFormat:@"%s function %s %@", s ? "fragment" : "vertex", fn[s]->name.UTF8String, why];
                break;
            }
            if (reflection) stageBindings[s] = rn_build_reflection_bindings(s, fn[s]->isGL, &info, p->spv[s].bytes, p->spv[s].length, NULL);
            {   // a module that reads a descriptor the plug-in does not bind would read it from address zero, which faults the graphics queue of the card
                const NSString *bad = rn_descriptors_ok_ex(s, p->spv[s].bytes, p->spv[s].length, p->binds[s], p->n[s], stageUsesHeap);
                free(patchedSpv);
                rn_air_free(spv, spvBytes);
                if (bad) {
                    why = [NSString stringWithFormat:@"%s function %s %@", s ? "fragment" : "vertex", fn[s]->name.UTF8String, bad];
                    break;
                }
            }
        }
        for (int s = 0; s < 2; s++) if (stageSpv[s]) rn_air_free(stageSpv[s], stageBytes[s]);
    }
    if (!why) {
        for (NSUInteger i = 0; i < 8; i++) {
            const MTLPixelFormat pf = desc.colorAttachments[i].pixelFormat;
            if (pf == MTLPixelFormatInvalid) {
                p->tfmt[i] = 0;
                p->blend[i] = (rn_vk_blend){.src_rgb = 1, .src_a = 1};
                continue;
            }
            const int f = rn_vk_format_of(pf);
            if (!f) { why = [NSString stringWithFormat:@"colour attachment %lu: pixel format %lu is not supported", (unsigned long)i, (unsigned long)pf]; break; }
            MTLRenderPipelineColorAttachmentDescriptor *ca = desc.colorAttachments[i];
            rn_vk_blend *bl = &p->blend[i];
            bl->write_mask = rn_vk_write_mask(ca.writeMask);
            if (ca.blendingEnabled) {
                bl->enabled = 1;
                if (!rn_vk_blend_factor(ca.sourceRGBBlendFactor, &bl->src_rgb) || !rn_vk_blend_factor(ca.destinationRGBBlendFactor, &bl->dst_rgb) ||
                    !rn_vk_blend_factor(ca.sourceAlphaBlendFactor, &bl->src_a) || !rn_vk_blend_factor(ca.destinationAlphaBlendFactor, &bl->dst_a) ||
                    !rn_vk_blend_op(ca.rgbBlendOperation, &bl->op_rgb) || !rn_vk_blend_op(ca.alphaBlendOperation, &bl->op_a)) { why = @"a blend factor or operation is not supported"; break; }
            } else {
                bl->src_rgb = bl->src_a = 1;                       // Vulkan wants valid values even when blending is off
            }
            p->tfmt[i] = f;
            p->nt = (unsigned)i + 1;
        }
        // The vertex descriptor of [[stage_in]] vertex functions: layouts[i] is vertex buffer index i, attribute n is the shader's [[attribute(n)]].
        const uint32_t intLocMask = p->spv[0] ? rn_air_spirv_vertex_int_locations(p->spv[0].bytes, p->spv[0].length) : 0;
        MTLVertexDescriptor *vd = desc.vertexDescriptor;
        for (NSUInteger i = 0; vd && !why && i < 31; i++) {
            MTLVertexAttributeDescriptor *a = vd.attributes[i];
            if (a.format == MTLVertexFormatInvalid) continue;
            const int wantInt = (i < 32) && ((intLocMask & (1u << i)) != 0);
            const unsigned vf = rn_vk_vertex_format(a.format, wantInt);
            if (!vf) { why = [NSString stringWithFormat:@"vertex attribute %lu: format %lu is not supported", (unsigned long)i, (unsigned long)a.format]; break; }
            if (a.bufferIndex >= 31) { why = @"a vertex buffer index is 31 or more"; break; }
            p->vattr[p->nvattr++] = (rn_vk_vattr){(unsigned)i, (unsigned)a.bufferIndex, vf, (unsigned)a.offset};
        }
        for (NSUInteger i = 0; vd && !why && i < 31; i++) {
            MTLVertexBufferLayoutDescriptor *l = vd.layouts[i];
            BOOL used = NO;
            for (unsigned k = 0; k < p->nvattr; k++) if (p->vattr[k].binding == i) used = YES;
            if (!used) continue;
            // Constant: every vertex reads the first element (OpenGL's current value of an attribute array that is not enabled), which is a per-vertex binding with stride 0 in Vulkan.
            const BOOL constant = l.stepFunction == MTLVertexStepFunctionConstant;
            const BOOL perInst = l.stepFunction == MTLVertexStepFunctionPerInstance;
            if (l.stepFunction != MTLVertexStepFunctionPerVertex && !perInst && !constant) { why = @"this vertex step function is not supported"; break; }
            const BOOL dynStride = (l.stride == MTLBufferLayoutStrideDynamic);
            if (dynStride) {
                if (!rn_vk_supports_dynamic_vstride(vk)) { why = @"dynamic vertex attribute stride is not supported"; break; }
                p->dynamicVstride = YES;
                p->dynamicVstrideMask |= 1u << i;
                for (unsigned k = 0; !constant && k < p->nvattr; k++) {
                    const rn_vk_vattr *a = &p->vattr[k];
                    if (a->binding != i) continue;
                    const uint64_t extent = (uint64_t)a->offset + rn_vk_vertex_format_size(a->format);
                    p->minDynamicVstride[i] = (uint32_t)MAX(MIN(extent, UINT32_MAX), p->minDynamicVstride[i]);
                }
            } else if (l.stride > UINT32_MAX) {
                why = @"a vertex buffer layout stride is larger than 32 bits"; break;
            }
            uint8_t hasDiv = 0;
            unsigned div = 1;
            if (perInst && l.stepRate != 1) {
                if (!rn_vk_supports_vertex_divisor(vk) || (l.stepRate == 0 && !rn_vk_supports_zero_divisor(vk)) || l.stepRate > UINT32_MAX) {
                    why = @"vertex instance step rate is not supported"; break;
                }
                hasDiv = 1;
                div = (unsigned)l.stepRate;
            }
            p->vlayout[p->nvlayout++] = (rn_vk_vlayout){(unsigned)i, (constant || dynStride) ? 0u : (unsigned)l.stride, perInst ? 1u : 0u, div, hasDiv, constant ? 1u : 0u};
        }
        p->dfmt = rn_depth_format_of(desc.depthAttachmentPixelFormat) ?: rn_depth_format_of(desc.stencilAttachmentPixelFormat);
        if (!why && !p->nt && !p->depthFormat) p->attachmentless = YES;
        // A vertex-only pass may update depth/stencil with color attachments bound.
        if (!why && !rn_vk_supports_sample_count(vk, p->samples)) why = @"unsupported raster sample count";
        if (!why && ![p renderForPrimitive:3 cull:0 clockwise:YES depth:NULL]) why = @"RADV refused the pipeline";
    }
    if (why) {
        rn_log("render pipeline failed: %s", why.UTF8String);
        if (error) *error = [NSError errorWithDomain:MTLLibraryErrorDomain code:MTLLibraryErrorInternal userInfo:@{NSLocalizedDescriptionKey: why}];
        if (dynamic || hasLinks) return nil;
        // The pipeline state is handed over even when it could not be built: the compositor of the window server aborts when it gets none (the crash of 2026-11-16 20:19,
        // docs/M6_WINDOWSERVER_STUDY.md). A pipeline whose draws do nothing leaves a hole in the picture, a missing pipeline takes the window server down.
        p->dead = YES;
        p->dev = dev;
        return p;
    }
    if (desc.label) p->label_ = [desc.label copy];
    if (reflection) {
        p->reflBindings[0] = stageBindings[0] ?: @[];
        p->reflBindings[1] = stageBindings[1] ?: @[];
        p->hasReflBindings = YES;
        RedNaviMTLRenderPipelineReflection *r = [RedNaviMTLRenderPipelineReflection new];
        r->vertex_ = p->reflBindings[0];
        r->fragment_ = p->reflBindings[1];
        p->embeddedReflection_ = r;
        *reflection = r;
    }
    p->dev = dev;
    p->dynamicLibraries[0] = [retained[0] copy];
    p->dynamicLibraries[1] = [retained[1] copy];
    p->functionHandles[0] = stageHandles[0];
    p->functionHandles[1] = stageHandles[1];
    if (allowAddBinary) p->sourceDesc = [desc copy];
    if (cacheKey) rn_render_pso_cache_store(cacheKey, p);
    rn_log("render pipeline %p made: vertex %lu bytes of SPIR-V (%u bindings), fragment %lu (%u bindings), %u vertex attributes", p, (unsigned long)p->spv[0].length, p->n[0], (unsigned long)p->spv[1].length, p->n[1], p->nvattr);
    return p;
}

@implementation RedNaviMTLComputePipelineState (RNFunctionTables)
- (id<MTLFunctionHandle>)functionHandleWithFunction:(id<MTLFunction>)function {
    return rn_lookup_function_handle(dev, functionHandles, function);
}
- (id<MTLVisibleFunctionTable>)newVisibleFunctionTableWithDescriptor:(MTLVisibleFunctionTableDescriptor *)descriptor {
    if (!descriptor) return nil;
    return [[RedNaviMTLVisibleFunctionTable alloc] initWithDevice:dev functionCount:descriptor.functionCount];
}
- (id<MTLIntersectionFunctionTable>)newIntersectionFunctionTableWithDescriptor:(MTLIntersectionFunctionTableDescriptor *)descriptor {
    if (!descriptor) return nil;
    return [[RedNaviMTLIntersectionFunctionTable alloc] initWithDevice:dev functionCount:descriptor.functionCount];
}
- (id<MTLComputePipelineState>)newComputePipelineStateWithAdditionalBinaryFunctions:(NSArray<id<MTLFunction>> *)functions error:(NSError **)error {
    if (error) *error = nil;
    if (!supportAddingBinaryFunctions_ || !fn) {
        if (error) *error = [NSError errorWithDomain:MTLLibraryErrorDomain code:MTLLibraryErrorUnsupported
            userInfo:@{NSLocalizedDescriptionKey: @"compute pipeline was not created with supportAddingBinaryFunctions"}];
        return nil;
    }
    MTLLinkedFunctions *merged = sourceLinks ? [sourceLinks copy] : [MTLLinkedFunctions linkedFunctions];
    NSArray *existing = merged.binaryFunctions ?: @[];
    merged.binaryFunctions = [existing arrayByAddingObjectsFromArray:functions ?: @[]];
    return rn_pso_from_function_opts(dev, fn, label_, origMaxThreads_, requiredThreads_, origEmbeddedRefl_,
        indirectCommands, YES, merged, dynamicLibraries, NULL, error);
}
@end

@implementation RedNaviMTLRenderPipelineState (RNFunctionTables)
- (id<MTLFunctionHandle>)functionHandleWithFunction:(id<MTLFunction>)function stage:(MTLRenderStages)stage {
    if (stage & MTLRenderStageObject) return rn_lookup_function_handle(dev, objectFunctionHandles, function);
    const unsigned idx = (stage & MTLRenderStageFragment) ? 1u : 0u;
    return rn_lookup_function_handle(dev, functionHandles[idx], function);
}
- (id<MTLVisibleFunctionTable>)newVisibleFunctionTableWithDescriptor:(MTLVisibleFunctionTableDescriptor *)descriptor stage:(MTLRenderStages)stage {
    (void)stage;
    if (!descriptor) return nil;
    return [[RedNaviMTLVisibleFunctionTable alloc] initWithDevice:dev functionCount:descriptor.functionCount];
}
- (id<MTLIntersectionFunctionTable>)newIntersectionFunctionTableWithDescriptor:(MTLIntersectionFunctionTableDescriptor *)descriptor stage:(MTLRenderStages)stage {
    (void)stage;
    if (!descriptor) return nil;
    return [[RedNaviMTLIntersectionFunctionTable alloc] initWithDevice:dev functionCount:descriptor.functionCount];
}
- (id<MTLRenderPipelineState>)newRenderPipelineStateWithAdditionalBinaryFunctions:(MTLRenderPipelineFunctionsDescriptor *)additionalBinaryFunctions error:(NSError **)error {
    if (error) *error = nil;
    if (!sourceDesc) {
        if (error) *error = [NSError errorWithDomain:MTLLibraryErrorDomain code:MTLLibraryErrorUnsupported
            userInfo:@{NSLocalizedDescriptionKey: @"render pipeline was not created with supportAdding*BinaryFunctions"}];
        return nil;
    }
    MTLRenderPipelineDescriptor *mergedDesc = [sourceDesc copy];
    if (additionalBinaryFunctions.vertexAdditionalBinaryFunctions.count) {
        MTLLinkedFunctions *vl = mergedDesc.vertexLinkedFunctions ? [mergedDesc.vertexLinkedFunctions copy] : [MTLLinkedFunctions linkedFunctions];
        vl.binaryFunctions = [(vl.binaryFunctions ?: @[]) arrayByAddingObjectsFromArray:additionalBinaryFunctions.vertexAdditionalBinaryFunctions];
        mergedDesc.vertexLinkedFunctions = vl;
    }
    if (additionalBinaryFunctions.fragmentAdditionalBinaryFunctions.count) {
        MTLLinkedFunctions *fl = mergedDesc.fragmentLinkedFunctions ? [mergedDesc.fragmentLinkedFunctions copy] : [MTLLinkedFunctions linkedFunctions];
        fl.binaryFunctions = [(fl.binaryFunctions ?: @[]) arrayByAddingObjectsFromArray:additionalBinaryFunctions.fragmentAdditionalBinaryFunctions];
        mergedDesc.fragmentLinkedFunctions = fl;
    }
    return rn_render_pso_from_descriptor(dev, mergedDesc, NULL, error);
}
@end

static BOOL rn_archive_requires_hit(MTLPipelineOption options, NSError * _Nullable * _Nullable error);
#include "rn_mtl3_mesh_tess.inc"
#include "rn_mtl3_tile.inc"

// Test hook for tools/mtl_library_test.m: a library from data without a device.
id rn_test_library(NSData *blob, NSError **error) { return [[RedNaviMTLLibrary alloc] initWithDevice:nil data:blob error:error]; }

// ---------------------------------------------------------------------------------------------------------------------------------------- installation on the device class

typedef uintptr_t (*rn_imp_len_opt)(id, SEL, NSUInteger, NSUInteger);
typedef uintptr_t (*imp_fn_err1)(id, SEL, id);
typedef uintptr_t (*rn_imp_bytes)(id, SEL, const void *, NSUInteger, NSUInteger);

#include "rn_mtl3_archive.inc"

static NSError *rn_binary_archive_unsupported_error(void) {
    return [NSError errorWithDomain:MTLBinaryArchiveDomain code:MTLBinaryArchiveErrorInvalidFile
        userInfo:@{NSLocalizedDescriptionKey: @"RedNavi: binary archives are not supported"}];
}

#if __has_include(<Metal/MTLLogState.h>)
API_AVAILABLE(macos(15.0))
@interface RedNaviMTLLogState : NSObject <MTLLogState> {
@public
    MTLLogLevel level_;
    NSInteger bufferSize_;
    NSMutableArray *handlers_;
}
- (instancetype)initWithDescriptor:(MTLLogStateDescriptor *)desc;
@end
@implementation RedNaviMTLLogState
+ (void)load { class_addProtocol(self, @protocol(MTLLogState)); }
- (instancetype)initWithDescriptor:(MTLLogStateDescriptor *)desc {
    if (!(self = [super init])) return nil;
    level_ = desc.level;
    bufferSize_ = desc.bufferSize;
    handlers_ = [NSMutableArray new];
    return self;
}
- (void)addLogHandler:(void (^)(NSString *subSystem, NSString *category, MTLLogLevel logLevel, NSString *message))block {
    if (!block) return;
    @synchronized (self) { [handlers_ addObject:[block copy]]; }
}
@end
API_AVAILABLE(macos(15.0))
static id<MTLLogState> rn_create_log_state(MTLLogStateDescriptor *desc, NSError **error) {
    if (!desc) {
        if (error) *error = [NSError errorWithDomain:MTLLogStateErrorDomain code:MTLLogStateErrorInvalid
                                            userInfo:@{NSLocalizedDescriptionKey: @"MTLLogStateDescriptor must not be nil"}];
        return nil;
    }
    if (desc.bufferSize < 1024) {
        if (error) *error = [NSError errorWithDomain:MTLLogStateErrorDomain code:MTLLogStateErrorInvalidSize
                                            userInfo:@{NSLocalizedDescriptionKey: @"MTLLogStateDescriptor.bufferSize must be at least 1024 bytes"}];
        return nil;
    }
    if (error) *error = nil;
    return [[RedNaviMTLLogState alloc] initWithDescriptor:desc];
}
#endif

void rn_compute_install(Class k, Class sup) {
#if __has_include(<Metal/MTLIOCommandQueue.h>)
    if (@available(macOS 13.0, *)) rn_mtl3_install_io(k, sup);
#endif
#if __has_include(<Metal/MTL4CommandQueue.h>)
    if (@available(macOS 26.0, *)) rn_mtl4_install(k);
#endif
    // The recorder of a hang: one per process, made here, so that the path of a frame never allocates.
    if (!g_hang) {
        g_hang = rn_hang_create();
        rn_vk_set_hang_reporter(rn_hang_report, NULL);
    }
    {
        const char *classes[] = {"RedNaviMTLBuffer", "RedNaviMTLTexture", "RedNaviMTLSamplerState", "RedNaviMTLComputePipelineState", "RedNaviMTLRenderPipelineState", "RedNaviMTLComputeCommandEncoder",
                                 "RedNaviMTLRenderCommandEncoder", "RedNaviMTLBlitCommandEncoder", "RedNaviMTLCommandBuffer", "RedNaviMTLCommandQueue", "RedNaviMTLFunction", "RedNaviMTLLibrary",
                                 "RedNaviMTLDepthStencilState", "RedNaviMTLSharedEvent", "RedNaviMTLBinding", "RedNaviMTLRenderPipelineReflection", "RedNaviMTLComputePipelineReflection",
                                 "RedNaviMTLHeap", "RedNaviMTLCounterSampleBuffer", "RedNaviMTLResidencySet",
                                 "RedNaviMTLFunctionHandle", "RedNaviMTLVisibleFunctionTable", "RedNaviMTLIntersectionFunctionTable",
                                 "RedNaviMTLAccelerationStructure", "RedNaviMTLAccelerationStructureCommandEncoder",
                                 "RedNaviMTLResourceStateCommandEncoder", "RedNaviMTLRasterizationRateMap"};
        for (unsigned i = 0; i < sizeof(classes) / sizeof(classes[0]); i++) { Class c = objc_getClass(classes[i]); if (c) rn_add_default_resolver(c); }
    }
#if __has_include(<Metal/MTLAllocation.h>)
    if (@available(macOS 15.0, *)) {
        class_addProtocol([RedNaviMTLBuffer class], @protocol(MTLAllocation));
        class_addProtocol([RedNaviMTLTexture class], @protocol(MTLAllocation));
        class_addProtocol([RedNaviMTLHeap class], @protocol(MTLAllocation));
    }
#endif
    // The device's name. The base class answers "Apple" (for name and vendorName), and AppleMetalOpenGLRenderer (GLDDeviceRec::initWithDisplayMask) only accepts a device whose
    // name contains AMD or ATI, NVIDIA or Intel: anything else is "Unknown GPU!!" and an assertion, so no OpenGL context. The RADV device name contains AMD.
    // WindowServer keeps the base class's answers for now: whether QuartzCore picks vendor-specific paths by name is not known, and the compositor works as it is.
    {
        extern const char *getprogname(void);
        if (strcmp(getprogname(), "WindowServer") != 0) {
            SEL sn = sel_registerName("name"), sv = sel_registerName("vendorName");
            Method mn = class_getInstanceMethod(sup, sn), mv = class_getInstanceMethod(sup, sv);
            IMP on = mn ? method_getImplementation(mn) : NULL, ov = mv ? method_getImplementation(mv) : NULL;
            class_addMethod(k, sn, imp_implementationWithBlock(^id(id self) {
                const rn_vk_probe_info *p = rn_gate() ? rn_vk_probe_shared() : NULL;
                return p ? [NSString stringWithUTF8String:p->device_name] : (on ? ((id(*)(id, SEL))on)(self, sn) : nil);
            }), "@16@0:8");
            class_addMethod(k, sv, imp_implementationWithBlock(^id(id self) {
                return rn_gate() && rn_vk_probe_shared() ? @"AMD" : (ov ? ((id(*)(id, SEL))ov)(self, sv) : nil);
            }), "@16@0:8");
            // Queries the GL renderer makes while it creates its device. The generic stub cannot answer a struct (MTLSize comes back through a hidden pointer, which the
            // stub took for self and crashed on).
            SEL threads = @selector(maxThreadsPerThreadgroup);
            Method inherited = class_getInstanceMethod(sup, threads);
            typedef MTLSize (*imp_threads)(id, SEL);
            imp_threads nativeThreads = inherited ? (imp_threads)method_getImplementation(inherited) : NULL;
            class_addMethod(k, threads, imp_implementationWithBlock(^MTLSize(id self) {
                if (!rn_gate()) return nativeThreads ? nativeThreads(self, threads) : MTLSizeMake(0, 0, 0);
                const rn_vk_probe_info *p = rn_vk_probe_shared();
                return p ? MTLSizeMake(MIN(p->max_compute_group_size[0], 1024u), MIN(p->max_compute_group_size[1], 1024u),
                    MIN(p->max_compute_group_size[2], 1024u)) : MTLSizeMake(0, 0, 0);
            }), inherited ? method_getTypeEncoding(inherited) : "{?=QQQ}16@0:8");
            class_addMethod(k, sel_registerName("supportsSampleCount:"), imp_implementationWithBlock(^BOOL(id self, NSUInteger n) {
                return rn_gate() ? (n <= UINT32_MAX && rn_vk_probe_supports_sample_count(rn_vk_probe_shared(), (uint32_t)n)) : (n == 1);
            }), "c24@0:8Q16");
            class_addMethod(k, sel_registerName("gpuCoreCount"), imp_implementationWithBlock(^NSUInteger(id self) {
                const rn_vk_probe_info *p = rn_gate() ? rn_vk_probe_shared() : NULL;
                return p && p->gpu_core_count ? p->gpu_core_count : 32;
            }), "Q16@0:8");
        }
    }
    if (@available(macOS 14.0, *)) {
        SEL arch = @selector(architecture);
        Method method = class_getInstanceMethod(sup, arch);
        typedef id (*RNArchitectureIMP)(id, SEL);
        RNArchitectureIMP native = method ? (RNArchitectureIMP)method_getImplementation(method) : NULL;
        class_addMethod(k, arch, imp_implementationWithBlock(^id(id self) {
            return rn_gate() ? rn_mtl3_architecture() : (native ? native(self, arch) : nil);
        }), method ? method_getTypeEncoding(method) : "@16@0:8");
    }
    // Command queues: every newCommandQueue* method of the superclass chain (the base class would call them in a loop, see M6_ACCELERATOR_STUDY.md section 10).
    for (Class c = sup; c && c != [NSObject class]; c = class_getSuperclass(c)) {
        unsigned n = 0;
        Method *list = class_copyMethodList(c, &n);
        for (unsigned i = 0; i < n; i++) {
            SEL sel = method_getName(list[i]);
            if (strncmp(sel_getName(sel), "newCommandQueue", 15) != 0) continue;
            const char *enc = method_getTypeEncoding(list[i]);
            // The queue factory ignores the optional queue limit/descriptor.
            IMP imp = imp_implementationWithBlock(^uintptr_t(id self) {
                if (!rn_gate() || !rn_vk_shared()) {
                    rn_log("-%s: gate/RADV unavailable, answering nil", sel_getName(sel));
                    return 0;
                }
                return (uintptr_t)CFBridgingRetain([[RedNaviMTLCommandQueue alloc] initWithDevice:(id<MTLDevice>)self]);
            });
            if (class_addMethod(k, sel, imp, enc)) rn_log("installed -%s (%s) of %s", sel_getName(sel), enc ? enc : "?", class_getName(c));
        }
        free(list);
    }
#if __has_include(<Metal/MTLResidencySet.h>)
    if (@available(macOS 15.0, *)) {
        SEL srs = @selector(newResidencySetWithDescriptor:error:);
        Method mrs = class_getInstanceMethod(sup, srs);
        typedef uintptr_t (*imp_rs)(id, SEL, id, NSError **);
        imp_rs ors = mrs ? (imp_rs)method_getImplementation(mrs) : NULL;
        class_addMethod(k, srs, imp_implementationWithBlock(^uintptr_t(id self, MTLResidencySetDescriptor *desc, NSError **error) {
            if (!rn_gate()) return ors ? ors(self, srs, desc, error) : 0;
            if (error) *error = nil;
            if (!desc) {
                if (error) *error = [NSError errorWithDomain:NSPOSIXErrorDomain code:EINVAL
                                                    userInfo:@{NSLocalizedDescriptionKey: @"MTLResidencySetDescriptor must not be nil"}];
                return 0;
            }
            return (uintptr_t)CFBridgingRetain([[RedNaviMTLResidencySet alloc] initWithDevice:(id<MTLDevice>)self
                                                                                       label:desc.label
                                                                                    capacity:desc.initialCapacity]);
        }), mrs ? method_getTypeEncoding(mrs) : "@32@0:8@16^@24");
    }
#endif
#if __has_include(<Metal/MTLLogState.h>)
    if (@available(macOS 15.0, *)) {
        SEL sls = @selector(newLogStateWithDescriptor:error:);
        Method mls = class_getInstanceMethod(sup, sls);
        typedef uintptr_t (*imp_ls)(id, SEL, id, NSError **);
        imp_ls ols = mls ? (imp_ls)method_getImplementation(mls) : NULL;
        class_addMethod(k, sls, imp_implementationWithBlock(^uintptr_t(id self, MTLLogStateDescriptor *desc, NSError **error) {
            if (!rn_gate()) return ols ? ols(self, sls, desc, error) : 0;
            id<MTLLogState> ls = rn_create_log_state(desc, error);
            return ls ? (uintptr_t)CFBridgingRetain(ls) : 0;
        }), mls ? method_getTypeEncoding(mls) : "@32@0:8@16^@24");
    }
#endif
    SEL archive = @selector(newBinaryArchiveWithDescriptor:error:);
    Method archiveMethod = class_getInstanceMethod(sup, archive);
    typedef uintptr_t (*RNArchiveFactory)(id, SEL, id, NSError **);
    RNArchiveFactory nativeArchive = archiveMethod ? (RNArchiveFactory)method_getImplementation(archiveMethod) : NULL;
    class_addMethod(k, archive, imp_implementationWithBlock(^uintptr_t(id self, MTLBinaryArchiveDescriptor *descriptor, NSError **error) {
        if (!rn_gate()) return nativeArchive ? nativeArchive(self, archive, descriptor, error) : 0;
        return (uintptr_t)CFBridgingRetain([[RedNaviMTLBinaryArchive alloc] initWithDevice:self descriptor:descriptor error:error]);
    }), archiveMethod ? method_getTypeEncoding(archiveMethod) : "@32@0:8@16^@24");

    const SEL dynamicFactories[] = {@selector(newDynamicLibrary:error:), @selector(newDynamicLibraryWithURL:error:)};
    typedef uintptr_t (*RNDynamicFactory)(id, SEL, id, NSError **);
    for (NSUInteger i = 0; i < sizeof(dynamicFactories) / sizeof(*dynamicFactories); i++) {
        SEL selector = dynamicFactories[i];
        Method method = class_getInstanceMethod(sup, selector);
        RNDynamicFactory native = method ? (RNDynamicFactory)method_getImplementation(method) : NULL;
        const BOOL fromURL = selector == @selector(newDynamicLibraryWithURL:error:);
        class_addMethod(k, selector, imp_implementationWithBlock(^uintptr_t(id self, id argument, NSError **error) {
            if (!rn_gate()) return native ? native(self, selector, argument, error) : 0;
            RedNaviMTLDynamicLibrary *library = fromURL ? rn_dynamic_from_url(self, argument, error) : rn_dynamic_from_library(self, argument, error);
            return (uintptr_t)CFBridgingRetain(library);
        }), method ? method_getTypeEncoding(method) : "@32@0:8@16^@24");
    }

    SEL sicb = @selector(newIndirectCommandBufferWithDescriptor:maxCommandCount:options:);
    Method micb = class_getInstanceMethod(sup, sicb);
    typedef uintptr_t (*RNICBFactory)(id, SEL, id, NSUInteger, MTLResourceOptions);
    RNICBFactory nativeICB = micb ? (RNICBFactory)method_getImplementation(micb) : NULL;
    class_addMethod(k, sicb, imp_implementationWithBlock(^uintptr_t(id self, MTLIndirectCommandBufferDescriptor *descriptor,
                                                                    NSUInteger count, MTLResourceOptions options) {
        if (!rn_gate()) return nativeICB ? nativeICB(self, sicb, descriptor, count, options) : 0;
        return (uintptr_t)CFBridgingRetain([[RedNaviMTLIndirectCommandBuffer alloc] initWithDevice:self
            descriptor:descriptor size:count options:options]);
    }), micb ? method_getTypeEncoding(micb) : "@40@0:8@16Q24Q32");

    // Hardware Ray Tracing (Acceleration Structures)
    SEL sAsSz = @selector(accelerationStructureSizesWithDescriptor:);
    Method mAsSz = class_getInstanceMethod(sup, sAsSz);
    typedef MTLAccelerationStructureSizes (*RNAsSizesIMP)(id, SEL, id);
    RNAsSizesIMP nativeAsSz = mAsSz ? (RNAsSizesIMP)method_getImplementation(mAsSz) : NULL;
    class_addMethod(k, sAsSz, imp_implementationWithBlock(^MTLAccelerationStructureSizes(id self, MTLAccelerationStructureDescriptor *descriptor) {
        if (!rn_gate()) return nativeAsSz ? nativeAsSz(self, sAsSz, descriptor) : (MTLAccelerationStructureSizes){0, 0, 0};
        return rn_mtl_accel_sizes_for_desc(descriptor);
    }), mAsSz ? method_getTypeEncoding(mAsSz) : "{?=QQQ}24@0:8@16");

    SEL sAsNewSz = @selector(newAccelerationStructureWithSize:);
    Method mAsNewSz = class_getInstanceMethod(sup, sAsNewSz);
    typedef uintptr_t (*RNAsNewSzIMP)(id, SEL, NSUInteger);
    RNAsNewSzIMP nativeAsNewSz = mAsNewSz ? (RNAsNewSzIMP)method_getImplementation(mAsNewSz) : NULL;
    class_addMethod(k, sAsNewSz, imp_implementationWithBlock(^uintptr_t(id self, NSUInteger size) {
        if (!rn_gate()) return nativeAsNewSz ? nativeAsNewSz(self, sAsNewSz, size) : 0;
        // Generic type (2) allows building either BLAS or TLAS while having a valid GPU address immediately.
        return (uintptr_t)CFBridgingRetain([[RedNaviMTLAccelerationStructure alloc] initWithDevice:self size:size kind:2]);
    }), mAsNewSz ? method_getTypeEncoding(mAsNewSz) : "@24@0:8Q16");

    SEL sAsNewDesc = @selector(newAccelerationStructureWithDescriptor:);
    Method mAsNewDesc = class_getInstanceMethod(sup, sAsNewDesc);
    typedef uintptr_t (*RNAsNewDescIMP)(id, SEL, id);
    RNAsNewDescIMP nativeAsNewDesc = mAsNewDesc ? (RNAsNewDescIMP)method_getImplementation(mAsNewDesc) : NULL;
    class_addMethod(k, sAsNewDesc, imp_implementationWithBlock(^uintptr_t(id self, MTLAccelerationStructureDescriptor *descriptor) {
        if (!rn_gate()) return nativeAsNewDesc ? nativeAsNewDesc(self, sAsNewDesc, descriptor) : 0;
        MTLAccelerationStructureSizes sz = rn_mtl_accel_sizes_for_desc(descriptor);
        if (!sz.accelerationStructureSize) return 0;
        const int isTlas = [descriptor isKindOfClass:[MTLPrimitiveAccelerationStructureDescriptor class]] ? 0 : 1;
        return (uintptr_t)CFBridgingRetain([[RedNaviMTLAccelerationStructure alloc] initWithDevice:self
            size:sz.accelerationStructureSize kind:isTlas]);
    }), mAsNewDesc ? method_getTypeEncoding(mAsNewDesc) : "@24@0:8@16");
    // Buffers
    SEL s1 = sel_registerName("newBufferWithLength:options:");
    Method m1 = class_getInstanceMethod(sup, s1);
    rn_imp_len_opt o1 = m1 ? (rn_imp_len_opt)method_getImplementation(m1) : NULL;
    class_addMethod(k, s1, imp_implementationWithBlock(^uintptr_t(id self, NSUInteger length, NSUInteger options) {
        if (!rn_gate()) return o1 ? o1(self, s1, length, options) : 0;
        return (uintptr_t)CFBridgingRetain([[RedNaviMTLBuffer alloc] initWithDevice:(id<MTLDevice>)self length:length options:options]);
    }), m1 ? method_getTypeEncoding(m1) : "@32@0:8Q16Q24");
    SEL s2 = sel_registerName("newBufferWithBytes:length:options:");
    Method m2 = class_getInstanceMethod(sup, s2);
    rn_imp_bytes o2 = m2 ? (rn_imp_bytes)method_getImplementation(m2) : NULL;
    class_addMethod(k, s2, imp_implementationWithBlock(^uintptr_t(id self, const void *bytes, NSUInteger length, NSUInteger options) {
        if (!rn_gate()) return o2 ? o2(self, s2, bytes, length, options) : 0;
        RedNaviMTLBuffer *b = [[RedNaviMTLBuffer alloc] initWithDevice:(id<MTLDevice>)self length:length options:options];
        if (b && bytes && length) {
            if (b->cpuShadow) {
                void *shadow = rn_vk_buffer_contents(b->cpuShadow);
                if (!shadow) return 0;
                memcpy(shadow, bytes, length);
                [b didModifyRange:NSMakeRange(0, length)];
            } else {
                void *dst = rn_vk_buffer_contents(b->b);
                if (dst) {
                    memcpy(dst, bytes, length);
                } else {
                    rn_vk *vk = rn_vk_shared();
                    rn_vk_buffer *stage = vk ? rn_vk_upload_acquire(vk, length) : NULL;
                    if (!stage) return 0;
                    memcpy(rn_vk_buffer_contents(stage), bytes, length);
                    const int ok = rn_vk_buffer_copy(vk, stage, 0, b->b, 0, length);
                    if (ok) rn_vk_upload_release(vk, stage);
                    else rn_vk_buffer_destroy(vk, stage);
                    if (!ok) return 0;
                }
            }
        }
        return (uintptr_t)CFBridgingRetain(b);
    }), m2 ? method_getTypeEncoding(m2) : "@40@0:8r^v16Q24Q32");
    SEL s2b = sel_registerName("newBufferWithBytesNoCopy:length:options:deallocator:");
    Method m2b = class_getInstanceMethod(sup, s2b);
    typedef uintptr_t (*rn_imp_nocopy)(id, SEL, void *, NSUInteger, NSUInteger, id);
    rn_imp_nocopy o2b = m2b ? (rn_imp_nocopy)method_getImplementation(m2b) : NULL;
    class_addMethod(k, s2b, imp_implementationWithBlock(^uintptr_t(id self, void *bytes, NSUInteger length, NSUInteger options, void (^dealloc)(void *, NSUInteger)) {
        if (!rn_gate()) return o2b ? o2b(self, s2b, bytes, length, options, dealloc) : 0;
        const NSUInteger hostOptions = (options & MTLResourceStorageModeMask) == MTLResourceStorageModePrivate
            ? ((options & ~MTLResourceStorageModeMask) | MTLResourceStorageModeShared) : options;
        if (rn_env_flags()->noCopyHostImport && bytes && length && (((uintptr_t)bytes | length) & 4095) == 0 &&
            rn_range_live(bytes, length, true)) {
            rn_vk *vk = rn_vk_shared();
            rn_vk_buffer *imported = rn_vk_supports_buffer_address(vk)
                ? rn_vk_import_host_buffer_rw_addressable(vk, bytes, length) : NULL;
            if (!imported) imported = rn_vk_import_host_buffer_rw(vk, bytes, length);
            if (imported) {
                RedNaviMTLBuffer *zb = [[RedNaviMTLBuffer alloc] initWithDevice:(id<MTLDevice>)self length:length
                                                                        options:hostOptions imported:imported
                                                                        userPtr:bytes deallocator:dealloc];
                if (zb) {
                    static atomic_uint zc_logged;
                    if (atomic_fetch_add(&zc_logged, 1) < 12)
                        rn_log("a zero-copy buffer over the caller's memory: %lu bytes at %p", (unsigned long)length, bytes);
                    return (uintptr_t)CFBridgingRetain(zb);
                }
                rn_vk_buffer_destroy(vk, imported);
            }
        }
        RedNaviMTLBuffer *b = [[RedNaviMTLBuffer alloc] initWithDevice:(id<MTLDevice>)self length:length options:hostOptions];
        if (!b) return 0;
        b->userPtr = bytes; b->userDealloc = [dealloc copy];
        if (bytes && length) memcpy(rn_vk_buffer_contents(b->b), bytes, length);
        @synchronized([RedNaviMTLBuffer class]) {
            b->trackedNoCopy = YES;
            atomic_fetch_add_explicit(&g_nocopy_active, 1, memory_order_release);
            [[RedNaviMTLBuffer noCopyBuffers] addObject:b];
        }
        static atomic_uint nocopy_logged;
        if (atomic_fetch_add(&nocopy_logged, 1) < 12)
            rn_log("a buffer over the caller's memory: %lu bytes at %p (the content is copied now and refreshed before each command buffer that uses it)", (unsigned long)length, bytes);
        return (uintptr_t)CFBridgingRetain(b);
    }), m2b ? method_getTypeEncoding(m2b) : "@48@0:8^v16Q24Q32@?40");
    // Textures and sampler states
    SEL s7 = sel_registerName("newTextureWithDescriptor:");
    Method m7 = class_getInstanceMethod(sup, s7);
    imp_fn_err1 o7 = m7 ? (imp_fn_err1)method_getImplementation(m7) : NULL;
    class_addMethod(k, s7, imp_implementationWithBlock(^uintptr_t(id self, MTLTextureDescriptor *desc) {
        if (!rn_gate()) return o7 ? o7(self, s7, desc) : 0;
        return (uintptr_t)CFBridgingRetain([[RedNaviMTLTexture alloc] initWithDevice:(id<MTLDevice>)self descriptor:desc]);
    }), m7 ? method_getTypeEncoding(m7) : "@24@0:8@16");
    // Full Argument Buffers Tier 2 encoder (constants, buffers, textures, samplers, ICBs, PSOs, function tables, accel structs).
    SEL sae = sel_registerName("newArgumentEncoderWithArguments:");
    Method mae = class_getInstanceMethod(sup, sae);
    imp_fn_err1 oae = mae ? (imp_fn_err1)method_getImplementation(mae) : NULL;
    class_addMethod(k, sae, imp_implementationWithBlock(^uintptr_t(id self, NSArray *descs) {
        if (!rn_gate()) return oae ? oae(self, sae, descs) : 0;
        return (uintptr_t)CFBridgingRetain(rn_descriptor_argument_encoder((id<MTLDevice>)self, descs));
    }), mae ? method_getTypeEncoding(mae) : "@24@0:8@16");
    // Heaps (see RedNaviMTLHeap)
    SEL sh = sel_registerName("newHeapWithDescriptor:");
    Method mh = class_getInstanceMethod(sup, sh);
    typedef uintptr_t (*imp_heap)(id, SEL, id);
    imp_heap oh = mh ? (imp_heap)method_getImplementation(mh) : NULL;
    class_addMethod(k, sh, imp_implementationWithBlock(^uintptr_t(id self, MTLHeapDescriptor *desc) {
        if (!rn_gate()) return oh ? oh(self, sh, desc) : 0;
        return (uintptr_t)CFBridgingRetain([[RedNaviMTLHeap alloc] initWithDevice:(id<MTLDevice>)self descriptor:desc]);
    }), mh ? method_getTypeEncoding(mh) : "@24@0:8@16");
    // Events (the first one of this process's plug-in creates a shared memory object per event)
    SEL se1 = sel_registerName("newSharedEvent"), se2 = sel_registerName("newEvent"), se3 = sel_registerName("newSharedEventWithHandle:");
    Method me1 = class_getInstanceMethod(sup, se1), me2 = class_getInstanceMethod(sup, se2), me3 = class_getInstanceMethod(sup, se3);
    typedef uintptr_t (*imp_noarg)(id, SEL);
    typedef uintptr_t (*imp_onearg)(id, SEL, id);
    imp_noarg oe1 = me1 ? (imp_noarg)method_getImplementation(me1) : NULL, oe2 = me2 ? (imp_noarg)method_getImplementation(me2) : NULL;
    imp_onearg oe3 = me3 ? (imp_onearg)method_getImplementation(me3) : NULL;
    class_addMethod(k, se1, imp_implementationWithBlock(^uintptr_t(id self) {
        if (!rn_gate()) return oe1 ? oe1(self, se1) : 0;
        return (uintptr_t)CFBridgingRetain([[RedNaviMTLSharedEvent alloc] initWithDevice:(id<MTLDevice>)self shmName:nil create:YES]);
    }), me1 ? method_getTypeEncoding(me1) : "@16@0:8");
    class_addMethod(k, se2, imp_implementationWithBlock(^uintptr_t(id self) {
        if (!rn_gate()) return oe2 ? oe2(self, se2) : 0;
        return (uintptr_t)CFBridgingRetain([[RedNaviMTLSharedEvent alloc] initLocalWithDevice:(id<MTLDevice>)self]);
    }), me2 ? method_getTypeEncoding(me2) : "@16@0:8");
    class_addMethod(k, se3, imp_implementationWithBlock(^uintptr_t(id self, id handle) {
        if (!rn_gate() || ![handle isKindOfClass:[RedNaviSharedEventHandle class]]) return oe3 ? oe3(self, se3, handle) : 0;
        return (uintptr_t)CFBridgingRetain([[RedNaviMTLSharedEvent alloc] initWithDevice:(id<MTLDevice>)self shmName:((RedNaviSharedEventHandle *)handle)->shmName create:NO]);
    }), me3 ? method_getTypeEncoding(me3) : "@24@0:8@16");
    SEL s7b = sel_registerName("newTextureWithDescriptor:iosurface:plane:");
    Method m7b = class_getInstanceMethod(sup, s7b);
    typedef uintptr_t (*imp_tex_io)(id, SEL, id, IOSurfaceRef, NSUInteger);
    imp_tex_io o7b = m7b ? (imp_tex_io)method_getImplementation(m7b) : NULL;
    class_addMethod(k, s7b, imp_implementationWithBlock(^uintptr_t(id self, MTLTextureDescriptor *desc, IOSurfaceRef io, NSUInteger plane) {
        if (!rn_gate()) return o7b ? o7b(self, s7b, desc, io, plane) : 0;
        id t = [[RedNaviMTLTexture alloc] initWithDevice:(id<MTLDevice>)self descriptor:desc iosurface:io plane:plane];
        // WindowServer builds the destination of the display compositor from a texture over the display's IOSurface (WSCompositeDestinationCreateWithMetalTexture); the large ones are logged.
        static int n;
        if (io && IOSurfaceGetWidth(io) >= 1024 && n < 400) {
            n++;
            rn_log("iosurface texture #%d: surface %u %zux%zu fmt 0x%x bpr %zu plane %lu, desc fmt %lu usage 0x%lx storage %lu type %lu -> %s", n, (unsigned)IOSurfaceGetID(io), IOSurfaceGetWidth(io), IOSurfaceGetHeight(io),
                   (unsigned)IOSurfaceGetPixelFormat(io), IOSurfaceGetBytesPerRow(io), (unsigned long)plane, (unsigned long)desc.pixelFormat, (unsigned long)desc.usage, (unsigned long)desc.storageMode, (unsigned long)desc.textureType, t ? "texture" : "nil");
        }
        return (uintptr_t)CFBridgingRetain(t);
    }), m7b ? method_getTypeEncoding(m7b) : "@40@0:8@16^{__IOSurface=}24Q32");
    SEL sharedDesc = @selector(newSharedTextureWithDescriptor:);
    SEL sharedHandle = @selector(newSharedTextureWithHandle:);
    Method descMethod = class_getInstanceMethod(sup, sharedDesc);
    Method handleMethod = class_getInstanceMethod(sup, sharedHandle);
    imp_onearg nativeDesc = descMethod ? (imp_onearg)method_getImplementation(descMethod) : NULL;
    imp_onearg nativeHandle = handleMethod ? (imp_onearg)method_getImplementation(handleMethod) : NULL;
    class_addMethod(k, sharedDesc, imp_implementationWithBlock(^uintptr_t(id self, MTLTextureDescriptor *desc) {
        if (!rn_gate()) return nativeDesc ? nativeDesc(self, sharedDesc, desc) : 0;
        return (uintptr_t)CFBridgingRetain(rn_mtl3_new_shared_texture(self, desc));
    }), descMethod ? method_getTypeEncoding(descMethod) : "@24@0:8@16");
    class_addMethod(k, sharedHandle, imp_implementationWithBlock(^uintptr_t(id self, MTLSharedTextureHandle *handle) {
        if (!rn_gate()) return nativeHandle ? nativeHandle(self, sharedHandle, handle) : 0;
        return (uintptr_t)CFBridgingRetain(rn_mtl3_new_shared_texture_from_handle(self, handle));
    }), handleMethod ? method_getTypeEncoding(handleMethod) : "@24@0:8@16");
    // Textures over the caller's memory (private Metal SPI that CoreAnimation tries for client storage images; Apple's answer on this device was nil, so the images were never drawn)
    SEL s9a = sel_registerName("newTiledTextureWithBytesNoCopy:length:descriptor:offset:bytesPerRow:");
    Method m9a = class_getInstanceMethod(sup, s9a);
    typedef uintptr_t (*imp_tile_a)(id, SEL, void *, NSUInteger, id, NSUInteger, NSUInteger);
    imp_tile_a o9a = m9a ? (imp_tile_a)method_getImplementation(m9a) : NULL;
    class_addMethod(k, s9a, imp_implementationWithBlock(^uintptr_t(id self, void *bytes, NSUInteger len, MTLTextureDescriptor *desc, NSUInteger off, NSUInteger bpr) {
        if (!rn_gate()) return o9a ? o9a(self, s9a, bytes, len, desc, off, bpr) : 0;
        return (uintptr_t)CFBridgingRetain(rn_texture_over_bytes((id<MTLDevice>)self, desc, bytes, len, off, bpr, nil));
    }), m9a ? method_getTypeEncoding(m9a) : "@56@0:8^v16Q24@32Q40Q48");
    SEL s9b = sel_registerName("newTiledTextureWithBytesNoCopy:length:deallocator:descriptor:offset:bytesPerRow:");
    Method m9b = class_getInstanceMethod(sup, s9b);
    typedef uintptr_t (*imp_tile_b)(id, SEL, void *, NSUInteger, id, id, NSUInteger, NSUInteger);
    imp_tile_b o9b = m9b ? (imp_tile_b)method_getImplementation(m9b) : NULL;
    class_addMethod(k, s9b, imp_implementationWithBlock(^uintptr_t(id self, void *bytes, NSUInteger len, void (^dealloc)(void *, NSUInteger), MTLTextureDescriptor *desc, NSUInteger off, NSUInteger bpr) {
        if (!rn_gate()) return o9b ? o9b(self, s9b, bytes, len, dealloc, desc, off, bpr) : 0;
        return (uintptr_t)CFBridgingRetain(rn_texture_over_bytes((id<MTLDevice>)self, desc, bytes, len, off, bpr, dealloc));
    }), m9b ? method_getTypeEncoding(m9b) : "@64@0:8^v16Q24@?32@40Q48Q56");
    SEL s8 = sel_registerName("newSamplerStateWithDescriptor:");
    Method m8 = class_getInstanceMethod(sup, s8);
    imp_fn_err1 o8 = m8 ? (imp_fn_err1)method_getImplementation(m8) : NULL;
    class_addMethod(k, s8, imp_implementationWithBlock(^uintptr_t(id self, MTLSamplerDescriptor *desc) {
        if (!rn_gate()) return o8 ? o8(self, s8, desc) : 0;
        return (uintptr_t)CFBridgingRetain(rn_new_sampler_state((id<MTLDevice>)self, desc));
    }), m8 ? method_getTypeEncoding(m8) : "@24@0:8@16");
    // Render pipeline states. Outside the gate everything goes to the superclass.
    typedef uintptr_t (*imp_desc_err)(id, SEL, id, NSError **);
    typedef uintptr_t (*imp_desc_opt_refl_err)(id, SEL, id, NSUInteger, MTLRenderPipelineReflection * __autoreleasing *, NSError **);
    typedef void (*imp_desc_handler)(id, SEL, id, id);
    typedef void (*imp_desc_opt_handler)(id, SEL, id, NSUInteger, id);
    SEL r1 = sel_registerName("newRenderPipelineStateWithDescriptor:error:");
    Method rm1 = class_getInstanceMethod(sup, r1);
    imp_desc_err ro1 = rm1 ? (imp_desc_err)method_getImplementation(rm1) : NULL;
    class_addMethod(k, r1, imp_implementationWithBlock(^uintptr_t(id self, id desc, NSError **error) {
        if (!rn_gate()) return ro1 ? ro1(self, r1, desc, error) : 0;
        return (uintptr_t)CFBridgingRetain(rn_archive_render_pipeline((id<MTLDevice>)self, desc, 0, NULL, error));
    }), rm1 ? method_getTypeEncoding(rm1) : "@32@0:8@16^@24");
    SEL r2 = sel_registerName("newRenderPipelineStateWithDescriptor:options:reflection:error:");
    Method rm2 = class_getInstanceMethod(sup, r2);
    imp_desc_opt_refl_err ro2 = rm2 ? (imp_desc_opt_refl_err)method_getImplementation(rm2) : NULL;
    class_addMethod(k, r2, imp_implementationWithBlock(^uintptr_t(id self, id desc, NSUInteger options, MTLRenderPipelineReflection * __autoreleasing *reflection, NSError **error) {
        if (!rn_gate()) return ro2 ? ro2(self, r2, desc, options, reflection, error) : 0;
        return (uintptr_t)CFBridgingRetain(rn_archive_render_pipeline((id<MTLDevice>)self, desc, options, reflection, error));
    }), rm2 ? method_getTypeEncoding(rm2) : "@48@0:8@16Q24^@32^@40");
    SEL r3 = sel_registerName("newRenderPipelineStateWithDescriptor:completionHandler:");
    Method rm3 = class_getInstanceMethod(sup, r3);
    imp_desc_handler ro3 = rm3 ? (imp_desc_handler)method_getImplementation(rm3) : NULL;
    class_addMethod(k, r3, imp_implementationWithBlock(^void(id self, id desc, void (^handler)(id, NSError *)) {
        if (!rn_gate()) { if (ro3) ro3(self, r3, desc, handler); return; }
        id descCopy = [desc copy];
        void (^handlerCopy)(id, NSError *) = [handler copy];
        rn_compile_async(YES, ^{
            NSError *error = nil;
            id p = rn_archive_render_pipeline((id<MTLDevice>)self, descCopy, 0, NULL, &error);
            if (handlerCopy) handlerCopy(p, error);
        });
    }), rm3 ? method_getTypeEncoding(rm3) : "v32@0:8@16@?24");
    SEL r4 = sel_registerName("newRenderPipelineStateWithDescriptor:options:completionHandler:");
    Method rm4 = class_getInstanceMethod(sup, r4);
    imp_desc_opt_handler ro4 = rm4 ? (imp_desc_opt_handler)method_getImplementation(rm4) : NULL;
    class_addMethod(k, r4, imp_implementationWithBlock(^void(id self, id desc, NSUInteger options, void (^handler)(id, id, NSError *)) {
        if (!rn_gate()) { if (ro4) ro4(self, r4, desc, options, (id)handler); return; }
        id descCopy = [desc copy];
        void (^handlerCopy)(id, id, NSError *) = [handler copy];
        rn_compile_async(YES, ^{
            NSError *error = nil;
            MTLRenderPipelineReflection *refl = nil;
            id p = rn_archive_render_pipeline((id<MTLDevice>)self, descCopy, options, &refl, &error);
            if (handlerCopy) handlerCopy(p, refl, error);
        });
    }), rm4 ? method_getTypeEncoding(rm4) : "v40@0:8@16Q24@?32");
    // Mesh / Object render pipeline states (Metal 3, VK_EXT_mesh_shader).
    {
        SEL rmSync0 = sel_registerName("newRenderPipelineStateWithMeshDescriptor:error:");
        Method mSync0 = class_getInstanceMethod(sup, rmSync0);
        imp_desc_err oSync0 = mSync0 ? (imp_desc_err)method_getImplementation(mSync0) : NULL;
        class_addMethod(k, rmSync0, imp_implementationWithBlock(^uintptr_t(id self, id desc, NSError **error) {
            if (!rn_gate()) return oSync0 ? oSync0(self, rmSync0, desc, error) : 0;
            return (uintptr_t)CFBridgingRetain(rn_mesh_pso_from_descriptor((id<MTLDevice>)self, desc, 0, NULL, error));
        }), mSync0 ? method_getTypeEncoding(mSync0) : "@32@0:8@16^@24");

        SEL rmAsync0 = sel_registerName("newRenderPipelineStateWithMeshDescriptor:completionHandler:");
        Method mAsync0 = class_getInstanceMethod(sup, rmAsync0);
        imp_desc_handler oAsync0 = mAsync0 ? (imp_desc_handler)method_getImplementation(mAsync0) : NULL;
        class_addMethod(k, rmAsync0, imp_implementationWithBlock(^void(id self, id desc, void (^handler)(id, NSError *)) {
            if (!rn_gate()) { if (oAsync0) oAsync0(self, rmAsync0, desc, (id)handler); return; }
            id descCopy = [desc copy];
            void (^handlerCopy)(id, NSError *) = [handler copy];
            rn_compile_async(YES, ^{
                NSError *error = nil;
                id p = rn_mesh_pso_from_descriptor((id<MTLDevice>)self, descCopy, 0, NULL, &error);
                if (handlerCopy) handlerCopy(p, error);
            });
        }), mAsync0 ? method_getTypeEncoding(mAsync0) : "v32@0:8@16@?24");

        SEL rmSync = sel_registerName("newRenderPipelineStateWithMeshDescriptor:options:reflection:error:");
        Method mSync = class_getInstanceMethod(sup, rmSync);
        imp_desc_opt_refl_err oSync = mSync ? (imp_desc_opt_refl_err)method_getImplementation(mSync) : NULL;
        class_addMethod(k, rmSync, imp_implementationWithBlock(^uintptr_t(id self, id desc, NSUInteger options, MTLRenderPipelineReflection * __autoreleasing *reflection, NSError **error) {
            if (!rn_gate()) return oSync ? oSync(self, rmSync, desc, options, reflection, error) : 0;
            return (uintptr_t)CFBridgingRetain(rn_mesh_pso_from_descriptor((id<MTLDevice>)self, desc, options, reflection, error));
        }), mSync ? method_getTypeEncoding(mSync) : "@48@0:8@16Q24^@32^@40");

        SEL rmAsync = sel_registerName("newRenderPipelineStateWithMeshDescriptor:options:completionHandler:");
        Method mAsync = class_getInstanceMethod(sup, rmAsync);
        imp_desc_opt_handler oAsync = mAsync ? (imp_desc_opt_handler)method_getImplementation(mAsync) : NULL;
        class_addMethod(k, rmAsync, imp_implementationWithBlock(^void(id self, id desc, NSUInteger options, void (^handler)(id, id, NSError *)) {
            if (!rn_gate()) { if (oAsync) oAsync(self, rmAsync, desc, options, (id)handler); return; }
            id descCopy = [desc copy];
            void (^handlerCopy)(id, id, NSError *) = [handler copy];
            rn_compile_async(YES, ^{
                NSError *error = nil;
                MTLRenderPipelineReflection *refl = nil;
                id p = rn_mesh_pso_from_descriptor((id<MTLDevice>)self, descCopy, options, &refl, &error);
                if (handlerCopy) handlerCopy(p, refl, error);
            });
        }), mAsync ? method_getTypeEncoding(mAsync) : "v40@0:8@16Q24@?32");

        // Tile render pipeline states (MTLTileRenderPipelineDescriptor).
        SEL rtSync = sel_registerName("newRenderPipelineStateWithTileDescriptor:options:reflection:error:");
        Method mtSync = class_getInstanceMethod(sup, rtSync);
        imp_desc_opt_refl_err otSync = mtSync ? (imp_desc_opt_refl_err)method_getImplementation(mtSync) : NULL;
        class_addMethod(k, rtSync, imp_implementationWithBlock(^uintptr_t(id self, id desc, NSUInteger options, MTLRenderPipelineReflection * __autoreleasing *reflection, NSError **error) {
            if (!rn_gate()) return otSync ? otSync(self, rtSync, desc, options, reflection, error) : 0;
            return (uintptr_t)CFBridgingRetain(rn_tile_pso_from_descriptor((id<MTLDevice>)self, desc, options, reflection, error));
        }), mtSync ? method_getTypeEncoding(mtSync) : "@48@0:8@16Q24^@32^@40");

        SEL rtAsync = sel_registerName("newRenderPipelineStateWithTileDescriptor:options:completionHandler:");
        Method mtAsync = class_getInstanceMethod(sup, rtAsync);
        imp_desc_opt_handler otAsync = mtAsync ? (imp_desc_opt_handler)method_getImplementation(mtAsync) : NULL;
        class_addMethod(k, rtAsync, imp_implementationWithBlock(^void(id self, id desc, NSUInteger options, void (^handler)(id, id, NSError *)) {
            if (!rn_gate()) { if (otAsync) otAsync(self, rtAsync, desc, options, (id)handler); return; }
            id descCopy = [desc copy];
            void (^handlerCopy)(id, id, NSError *) = [handler copy];
            rn_compile_async(YES, ^{
                NSError *error = nil;
                MTLRenderPipelineReflection *refl = nil;
                id p = rn_tile_pso_from_descriptor((id<MTLDevice>)self, descCopy, options, &refl, &error);
                if (handlerCopy) handlerCopy(p, refl, error);
            });
        }), mtAsync ? method_getTypeEncoding(mtAsync) : "v40@0:8@16Q24@?32");

        // Sparse texture queries, Variable Rate Shading, and Default Sample Positions.
        class_addMethod(k, @selector(sparseTileSizeInBytes), imp_implementationWithBlock(^NSUInteger(id self) {
            (void)self;
            return 65536u;
        }), "Q16@0:8");
        class_addMethod(k, sel_registerName("sparseTileSizeInBytesForSparsePageSize:"), imp_implementationWithBlock(^NSUInteger(id self, NSInteger pageSize) {
            (void)self;
            return rn_sparse_page_bytes_for_enum(pageSize);
        }), "Q24@0:8q16");
        {
            SEL ssts = @selector(sparseTileSizeWithTextureType:pixelFormat:sampleCount:);
            Method msts = class_getInstanceMethod(sup, ssts);
            typedef MTLSize (*imp_sts3)(id, SEL, MTLTextureType, MTLPixelFormat, NSUInteger);
            imp_sts3 osts = msts ? (imp_sts3)method_getImplementation(msts) : NULL;
            class_addMethod(k, ssts,
                imp_implementationWithBlock(^MTLSize(id self, MTLTextureType tt, MTLPixelFormat pf, NSUInteger sc) {
                    if (!rn_gate()) return osts ? osts(self, ssts, tt, pf, sc) : MTLSizeMake(0, 0, 0);
                    return rn_mtl_sparse_tile_size(tt, pf, sc, 65536u);
                }), msts ? method_getTypeEncoding(msts) : "{?=QQQ}40@0:8Q16Q24Q32");

            SEL sstsp = sel_registerName("sparseTileSizeWithTextureType:pixelFormat:sampleCount:sparsePageSize:");
            Method mstsp = class_getInstanceMethod(sup, sstsp);
            typedef MTLSize (*imp_sts4)(id, SEL, MTLTextureType, MTLPixelFormat, NSUInteger, NSInteger);
            imp_sts4 ostsp = mstsp ? (imp_sts4)method_getImplementation(mstsp) : NULL;
            class_addMethod(k, sstsp,
                imp_implementationWithBlock(^MTLSize(id self, MTLTextureType tt, MTLPixelFormat pf, NSUInteger sc, NSInteger sp) {
                    if (!rn_gate()) return ostsp ? ostsp(self, sstsp, tt, pf, sc, sp) : MTLSizeMake(0, 0, 0);
                    return rn_mtl_sparse_tile_size(tt, pf, sc, rn_sparse_page_bytes_for_enum(sp));
                }), mstsp ? method_getTypeEncoding(mstsp) : "{?=QQQ}48@0:8Q16Q24Q32q40");
        }
        class_addMethod(k, @selector(convertSparsePixelRegions:toTileRegions:withTileSize:alignmentMode:numRegions:),
            imp_implementationWithBlock(^void(id self, const MTLRegion *pr, MTLRegion *tr, MTLSize ts, MTLSparseTextureRegionAlignmentMode mode, NSUInteger n) {
                (void)self;
                rn_mtl_convert_sparse_pixel_regions(pr, tr, ts, mode, n);
            }), "v72@0:8r^{?={?=QQQ}{?=QQQ}}16^{?={?=QQQ}{?=QQQ}}24{?=QQQ}32Q56Q64");
        class_addMethod(k, @selector(convertSparseTileRegions:toPixelRegions:withTileSize:numRegions:),
            imp_implementationWithBlock(^void(id self, const MTLRegion *tr, MTLRegion *pr, MTLSize ts, NSUInteger n) {
                (void)self;
                rn_mtl_convert_sparse_tile_regions(tr, pr, ts, n);
            }), "v64@0:8r^{?={?=QQQ}{?=QQQ}}16^{?={?=QQQ}{?=QQQ}}24{?=QQQ}32Q56");
        class_addMethod(k, @selector(supportsRasterizationRateMapWithLayerCount:), imp_implementationWithBlock(^BOOL(id self, NSUInteger layerCount) {
            (void)self;
            if (!rn_gate() || !layerCount || layerCount > 8) return NO;
            const rn_vk_probe_info *pi = rn_vk_probe_shared();
            return pi && pi->supports_shading_rate != 0;
        }), "c24@0:8Q16");
        class_addMethod(k, @selector(newRasterizationRateMapWithDescriptor:), imp_implementationWithBlock(^uintptr_t(id self, MTLRasterizationRateMapDescriptor *desc) {
            if (!rn_gate()) return 0;
            return (uintptr_t)CFBridgingRetain([[RedNaviMTLRasterizationRateMap alloc] initWithDevice:(id<MTLDevice>)self descriptor:desc]);
        }), "@24@0:8@16");
        class_addMethod(k, @selector(getDefaultSamplePositions:count:), imp_implementationWithBlock(^void(id self, MTLSamplePosition *positions, NSUInteger count) {
            (void)self;
            rn_mtl_default_sample_positions(positions, count);
        }), "v32@0:8^{?=ff}16Q24");
    }
    // The private shader entry
    class_addMethod(k, sel_registerName("rn_newComputePipelineWithSPIRV:bufferCount:pushBytes:"), imp_implementationWithBlock(^id(id self, NSData *spirv, NSUInteger nbuf, NSUInteger push) {
        rn_vk *vk = rn_gate() ? rn_vk_shared() : NULL;
        if (!vk) return nil;
        if (nbuf == 0 || nbuf > 16) return nil;
        rn_vk_binding binds[16];
        for (unsigned i = 0; i < nbuf; i++) binds[i] = (rn_vk_binding){(uint32_t)i, 1, RN_VK_BUFFER, NULL};
        rn_vk_compute *c = rn_vk_compute_create(vk, spirv.bytes, spirv.length, (unsigned)nbuf, binds, (unsigned)push, 0);
        if (!c) { rn_log("compute pipeline from SPIR-V failed"); return nil; }
        RedNaviMTLComputePipelineState *p = [RedNaviMTLComputePipelineState new];
        p->c = c; p->nbind = (unsigned)nbuf; p->push = (unsigned)push; p->pushIndex = (unsigned)nbuf; p->spec = NO; p->dev = (id<MTLDevice>)self;
        for (unsigned i = 0; i < nbuf; i++) { p->metalIndex[i] = i; p->kind[i] = RN_VK_BUFFER; }
        return p;
    }), "@40@0:8@16Q24Q32");

    // Libraries and compute pipeline states built from them. Outside the gate everything goes to the superclass.
    typedef uintptr_t (*imp_data_err)(id, SEL, id, NSError **);
    typedef uintptr_t (*imp_fn_err)(id, SEL, id, NSError **);
    typedef uintptr_t (*imp_fn_opt_refl_err)(id, SEL, id, NSUInteger, void *, NSError **);
    typedef uintptr_t (*imp_fn_handler)(id, SEL, id, id);
    SEL s3 = sel_registerName("newLibraryWithData:error:");
    Method m3 = class_getInstanceMethod(sup, s3);
    imp_data_err o3 = m3 ? (imp_data_err)method_getImplementation(m3) : NULL;
    g_rn_orig_new_lib_data = o3;
    class_addMethod(k, s3, imp_implementationWithBlock(^uintptr_t(id self, id data, NSError **error) {
        if (!rn_gate()) return o3 ? o3(self, s3, data, error) : 0;
        const void *buf = NULL;
        size_t size = 0;
        dispatch_data_t map = dispatch_data_create_map((dispatch_data_t)data, &buf, &size);
        NSData *blob = [NSData dataWithBytes:buf length:size];
        (void)map;
        return (uintptr_t)CFBridgingRetain([[RedNaviMTLLibrary alloc] initWithDevice:(id<MTLDevice>)self data:blob error:error]);
    }), m3 ? method_getTypeEncoding(m3) : "@32@0:8@16^@24");
    {
        SEL sds = sel_registerName("newDepthStencilStateWithDescriptor:");
        Method mds = class_getInstanceMethod(sup, sds);
        typedef uintptr_t (*imp_ds)(id, SEL, id);
        imp_ds ods = mds ? (imp_ds)method_getImplementation(mds) : NULL;
        class_addMethod(k, sds, imp_implementationWithBlock(^uintptr_t(id self, MTLDepthStencilDescriptor *desc) {
            if (!rn_gate()) return ods ? ods(self, sds, desc) : 0;
            RedNaviMTLDepthStencilState *st = [RedNaviMTLDepthStencilState new];
            st->dev = (id<MTLDevice>)self;
            st->label_ = [desc.label copy];
            MTLStencilDescriptor *front = desc.frontFaceStencil, *back = desc.backFaceStencil;
            st->state = (rn_vk_depth_state){(uint32_t)desc.depthCompareFunction, desc.depthWriteEnabled, front != nil || back != nil,
                rn_stencil_state(front), rn_stencil_state(back)};
            MTLDepthStencilDescriptor *dd = (MTLDepthStencilDescriptor *)desc;
            if (dd) {
                st->ds.depth_test = 1;                                 // Metal always tests; Always passes
                st->ds.depth_write = dd.depthWriteEnabled; st->ds.depth_cmp = (unsigned)dd.depthCompareFunction;
                MTLStencilDescriptor *sf[2] = {dd.frontFaceStencil, dd.backFaceStencil};
                rn_vk_stencil_face *df[2] = {&st->ds.front, &st->ds.back};
                for (int f = 0; f < 2; f++) {
                    if (!sf[f]) { *df[f] = (rn_vk_stencil_face){0, 0, 0, 7, 0xffffffffu, 0xffffffffu, 0}; continue; }
                    *df[f] = (rn_vk_stencil_face){(unsigned)sf[f].stencilFailureOperation, (unsigned)sf[f].depthStencilPassOperation, (unsigned)sf[f].depthFailureOperation, (unsigned)sf[f].stencilCompareFunction, sf[f].readMask, sf[f].writeMask, 0};
                    if (sf[f].stencilCompareFunction != MTLCompareFunctionAlways || sf[f].stencilFailureOperation != MTLStencilOperationKeep || sf[f].depthFailureOperation != MTLStencilOperationKeep || sf[f].depthStencilPassOperation != MTLStencilOperationKeep) st->ds.stencil_test = 1;
                }
            }
            return (uintptr_t)CFBridgingRetain(st);
        }), mds ? method_getTypeEncoding(mds) : "@24@0:8@16");
        SEL fence = @selector(newFence);
        Method mf = class_getInstanceMethod(sup, fence);
        typedef uintptr_t (*imp_fence)(id, SEL);
        imp_fence native = mf ? (imp_fence)method_getImplementation(mf) : NULL;
        class_addMethod(k, fence, imp_implementationWithBlock(^uintptr_t(id self) {
            if (!rn_gate()) return native ? native(self, fence) : 0;
            return (uintptr_t)CFBridgingRetain([[RedNaviMTLFence alloc] initWithDevice:self]);
        }), mf ? method_getTypeEncoding(mf) : "@16@0:8");
    }
    // Stitched libraries (CoreImage / CoreUI / MTLFunctionStitchingGraph): translate RedNaviMTLFunction
    // inputs to backing Apple _MTLFunction objects so Apple's MTLCompilerService AIR stitcher executes
    // cleanly, then wrap the resulting stitched AIR library into a RedNaviMTLLibrary.
    {
        SEL ss = sel_registerName("newLibraryWithStitchedDescriptor:error:"), sa = sel_registerName("newLibraryWithStitchedDescriptor:completionHandler:");
        Method ms = class_getInstanceMethod(sup, ss), ma = class_getInstanceMethod(sup, sa);
        typedef uintptr_t (*imp_stitch)(id, SEL, id, NSError **);
        typedef void (*imp_stitch_async)(id, SEL, id, id);
        typedef uintptr_t (*imp_stitch3)(id, SEL, id, void *, NSError **);
        imp_stitch os = ms ? (imp_stitch)method_getImplementation(ms) : NULL;
        imp_stitch_async oa = ma ? (imp_stitch_async)method_getImplementation(ma) : NULL;
        static uintptr_t (^run_stitch)(id, SEL, imp_stitch, id, NSError **) = ^uintptr_t(id self, SEL sel, imp_stitch orig, id desc, NSError **error) {
            if (error) *error = nil;
            if (!orig) {
                if (error) *error = rn_stitch_error(@"stitched library compiler entry point unavailable");
                return 0;
            }
            NSError *prepErr = nil;
            id appleDesc = rn_stitch_descriptor_to_apple((id<MTLDevice>)self, desc, &prepErr);
            if (!appleDesc) {
                rn_log("stitched library prepare failed: %s", prepErr.localizedDescription.UTF8String ?: "?");
                if (error) *error = prepErr ?: rn_stitch_error(@"failed to prepare stitched library descriptor");
                return 0;
            }
            uintptr_t raw = orig(self, sel, appleDesc, error);
            if (!raw) return 0;
            id appleLib = CFBridgingRelease((void *)raw);
            NSError *wrapErr = nil;
            id wrapped = rn_finish_stitched_library((id<MTLDevice>)self, appleLib, &wrapErr);
            if (!wrapped && error && wrapErr) *error = wrapErr;
            return (uintptr_t)CFBridgingRetain(wrapped);
        };
        class_addMethod(k, ss, imp_implementationWithBlock(^uintptr_t(id self, id desc, NSError **error) {
            if (!rn_gate()) return os ? os(self, ss, desc, error) : 0;
            return run_stitch(self, ss, os, desc, error);
        }), ms ? method_getTypeEncoding(ms) : "@32@0:8@16^@24");
        class_addMethod(k, sa, imp_implementationWithBlock(^(id self, id desc, id handler) {
            if (!rn_gate()) { if (oa) oa(self, sa, desc, handler); return; }
            void (^cb)(id, NSError *) = [handler copy];
            if (!oa) {
                NSError *e = rn_stitch_error(@"asynchronous stitched library compiler unavailable");
                dispatch_async(dispatch_get_global_queue(QOS_CLASS_DEFAULT, 0), ^{ if (cb) cb(nil, e); });
                return;
            }
            NSError *prepErr = nil;
            id appleDesc = rn_stitch_descriptor_to_apple((id<MTLDevice>)self, desc, &prepErr);
            if (!appleDesc) {
                NSError *e = prepErr ?: rn_stitch_error(@"failed to prepare stitched library descriptor");
                dispatch_async(dispatch_get_global_queue(QOS_CLASS_DEFAULT, 0), ^{ if (cb) cb(nil, e); });
                return;
            }
            void (^wrap)(id, NSError *) = ^(id appleLib, NSError *err) {
                if (!appleLib) { if (cb) cb(nil, err); return; }
                NSError *wrapErr = nil;
                id wrapped = rn_finish_stitched_library((id<MTLDevice>)self, appleLib, &wrapErr);
                if (cb) cb(wrapped, wrapped ? err : (wrapErr ? wrapErr : err));
            };
            oa(self, sa, appleDesc, (id)wrap);
        }), ma ? method_getTypeEncoding(ma) : "v32@0:8@16@?24");
        SEL sspi = sel_registerName("newLibraryWithStitchedDescriptorSPI:error:");
        Method mspi = class_getInstanceMethod(sup, sspi);
        imp_stitch ospi = mspi ? (imp_stitch)method_getImplementation(mspi) : NULL;
        class_addMethod(k, sspi, imp_implementationWithBlock(^uintptr_t(id self, id desc, NSError **error) {
            if (!rn_gate()) return ospi ? ospi(self, sspi, desc, error) : 0;
            return run_stitch(self, sspi, ospi, desc, error);
        }), mspi ? method_getTypeEncoding(mspi) : "@32@0:8@16^@24");
        const char *const stitch3Sels[] = {
            "newLibraryWithStitchedDescriptor:destinationBinaryArchive:error:",
            "newLibraryWithDescriptor:destinationBinaryArchive:error:",
            "newLibraryWithDAG:functions:error:",
            "newLibraryWithCIFilters:imageFilterFunctionInfo:error:",
            "newLibraryWithImageFilterFunctionsSPI:imageFilterFunctionInfo:error:",
        };
        for (size_t i = 0; i < sizeof(stitch3Sels) / sizeof(stitch3Sels[0]); i++) {
            const char *sname = stitch3Sels[i];
            SEL s = sel_registerName(sname);
            Method m = class_getInstanceMethod(sup, s);
            imp_stitch3 orig = m ? (imp_stitch3)method_getImplementation(m) : NULL;
            class_addMethod(k, s, imp_implementationWithBlock(^uintptr_t(id self, id arg0, void *arg1, NSError **error) {
                if (!rn_gate()) return orig ? orig(self, s, arg0, arg1, error) : 0;
                if (error) *error = nil;
                if (!orig) {
                    if (error) *error = rn_stitch_error(@"stitched library SPI unavailable");
                    return 0;
                }
                NSError *prepErr = nil;
                id pass0 = arg0;
                void *pass1 = arg1;
                NSArray * __attribute__((objc_precise_lifetime)) convertedFns = nil;
                if (i == 0 || i == 1) {
                    pass0 = rn_stitch_descriptor_to_apple((id<MTLDevice>)self, arg0, &prepErr);
                    if (!pass0) { if (error) *error = prepErr; return 0; }
                    pass1 = NULL; // destinationBinaryArchive is not an Apple archive
                } else if (i == 2) {
                    id fnArr = (__bridge id)arg1;
                    if ([fnArr isKindOfClass:[NSArray class]]) {
                        convertedFns = rn_functions_array_to_apple((id<MTLDevice>)self, fnArr, &prepErr);
                        if (!convertedFns) { if (error) *error = prepErr; return 0; }
                        pass1 = (__bridge void *)convertedFns;
                    }
                } else {
                    if ([arg0 isKindOfClass:[NSArray class]]) {
                        convertedFns = rn_functions_array_to_apple((id<MTLDevice>)self, arg0, &prepErr);
                        if (!convertedFns) { if (error) *error = prepErr; return 0; }
                        pass0 = convertedFns;
                    }
                }
                uintptr_t raw = orig(self, s, pass0, pass1, error);
                if (!raw) return 0;
                id appleLib = CFBridgingRelease((void *)raw);
                NSError *wrapErr = nil;
                id wrapped = rn_finish_stitched_library((id<MTLDevice>)self, appleLib, &wrapErr);
                if (!wrapped && error && wrapErr) *error = wrapErr;
                return (uintptr_t)CFBridgingRetain(wrapped);
            }), m ? method_getTypeEncoding(m) : "@40@0:8@16@24^@32");
        }
        // Private binary-archive / binary-library SPIs: _MTLDevice's default implementation calls
        // +[MTLLoader sliceIDForDevice:...] and aborts via MTLReportFailure because a custom
        // Metal plug-in has no Apple compiler slice ID (observed crashing ControlCenter / RenderBox).
        // Public -newBinaryArchiveWithDescriptor:error: is handled by RedNaviMTLBinaryArchive above
        // (which also returns MTLBinaryArchiveErrorInvalidFile on foreign Apple-slice URLs); refuse
        // the private options/binary-library SPIs cleanly so RenderBox/SwiftUI fall back to AIR.
        {
            typedef uintptr_t (*imp_ba_opts)(id, SEL, id, NSUInteger, NSError **);
            SEL sbao = sel_registerName("newBinaryArchiveWithDescriptor:options:error:");
            Method mbao = class_getInstanceMethod(sup, sbao);
            imp_ba_opts obao = mbao ? (imp_ba_opts)method_getImplementation(mbao) : NULL;
            class_addMethod(k, sbao, imp_implementationWithBlock(^uintptr_t(id self, id desc, NSUInteger opts, NSError **error) {
                if (!rn_gate()) return obao ? obao(self, sbao, desc, opts, error) : 0;
                if (error) *error = rn_binary_archive_unsupported_error();
                return 0;
            }), mbao ? method_getTypeEncoding(mbao) : "@40@0:8@16Q24^@32");

            typedef uintptr_t (*imp_binlib)(id, SEL, NSUInteger, id, NSError **);
            SEL sbl = sel_registerName("newBinaryLibraryWithOptions:url:error:");
            Method mbl = class_getInstanceMethod(sup, sbl);
            imp_binlib obl = mbl ? (imp_binlib)method_getImplementation(mbl) : NULL;
            class_addMethod(k, sbl, imp_implementationWithBlock(^uintptr_t(id self, NSUInteger opts, id url, NSError **error) {
                if (!rn_gate()) return obl ? obl(self, sbl, opts, url, error) : 0;
                if (error) *error = rn_binary_archive_unsupported_error();
                return 0;
            }), mbl ? method_getTypeEncoding(mbl) : "@40@0:8Q16@24^@32");

            typedef uintptr_t (*imp_id1)(id, SEL, id);
            SEL slook = sel_registerName("lookupRecompiledBinaryArchive:");
            Method mlook = class_getInstanceMethod(sup, slook);
            imp_id1 olook = mlook ? (imp_id1)method_getImplementation(mlook) : NULL;
            class_addMethod(k, slook, imp_implementationWithBlock(^uintptr_t(id self, id desc) {
                if (!rn_gate()) return olook ? olook(self, slook, desc) : 0;
                return 0;
            }), mlook ? method_getTypeEncoding(mlook) : "@24@0:8@16");

            typedef void (*imp_void1)(id, SEL, id);
            SEL srec = sel_registerName("recordBinaryArchiveUsage:");
            Method mrec = class_getInstanceMethod(sup, srec);
            imp_void1 orec = mrec ? (imp_void1)method_getImplementation(mrec) : NULL;
            class_addMethod(k, srec, imp_implementationWithBlock(^(id self, id archive) {
                if (!rn_gate()) { if (orec) orec(self, srec, archive); return; }
            }), mrec ? method_getTypeEncoding(mrec) : "v24@0:8@16");
        }
    }
    // Capabilities. The base class answers these from tables its own driver fills in, which a device made by this plug-in does not have (calling -supportsFamily: ended in a call through
    // a null pointer inside QuartzCore's Metal context setup), so they are answered here: what a discrete RDNA 3 card on macOS supports as far as the plug-in and the translator go (nothing here is read from the card; checked on the 7800 XT only). The Apple
    // GPU families, tile shaders, memoryless targets, raster order groups, SIMD-group operations and YCbCr formats are NO; native FP16 is NO so that the float variants of shaders are asked for.
    {
        SEL sfam = sel_registerName("supportsFamily:"), sfs = sel_registerName("supportsFeatureSet:");
        Method mfam = class_getInstanceMethod(sup, sfam), mfs = class_getInstanceMethod(sup, sfs);
        typedef BOOL (*imp_bool_int)(id, SEL, NSInteger);
        imp_bool_int ofam = mfam ? (imp_bool_int)method_getImplementation(mfam) : NULL, ofs = mfs ? (imp_bool_int)method_getImplementation(mfs) : NULL;
        class_addMethod(k, sfam, imp_implementationWithBlock(^BOOL(id self, NSInteger family) {
#if __has_include(<Metal/MTL4CommandQueue.h>)
            if (@available(macOS 26.0, *)) {
                if (family == MTLGPUFamilyMetal4) return NO;
            }
#endif
            if (!rn_gate()) return ofam ? ofam(self, sfam, family) : NO;
            // MTLGPUFamilyMac1 2001, Mac2 2002, Common1..3 3001..3003, Metal3 5001 (default ON when descriptor indexing & BDA are probed; opt-out with RN_MTL_ADVERTISE_METAL3=0).
            static int advMetal3Env;
            static dispatch_once_t m3Once;
            dispatch_once(&m3Once, ^{
                const char *e = getenv("RN_MTL_ADVERTISE_METAL3");
                advMetal3Env = !e ? 1 : (strcmp(e, "0") != 0 ? 2 : 0);
            });
            const rn_vk_probe_info *mp = rn_vk_probe_shared();
            const BOOL metal3Ready = advMetal3Env == 2 ||
                (advMetal3Env == 1 && mp && mp->supports_descriptor_indexing && mp->supports_buffer_device_address);
            const BOOL yes = family == 2001 || family == 2002 || (family >= 3001 && family <= 3003) || (metal3Ready && family == 5001);
            // The compositor asks the capabilities of the device hundreds of times a second. The answer is the same every time, so it is
            // logged once and the number of the questions is counted: the log of the compositor keeps no line of its own for them.
            static int said;
            atomic_fetch_add(&g_cap_queries, 1);
            if (!said++) rn_log("supportsFamily: %ld -> %d", (long)family, yes);
            return yes;
        }), mfam ? method_getTypeEncoding(mfam) : "B24@0:8q16");
        class_addMethod(k, sfs, imp_implementationWithBlock(^BOOL(id self, NSInteger set) {
            if (!rn_gate()) return ofs ? ofs(self, sfs, set) : NO;
            const BOOL yes = set >= 10000 && set <= 10005 && set != 10002;     // as the real Intel GPU answers: macOS GPUFamily1 v1, v2, v4, GPUFamily2 v1, v2 (10002 is not one of them)
            static int said;
            atomic_fetch_add(&g_cap_queries, 1);
            if (!said++) rn_log("supportsFeatureSet: %ld -> %d", (long)set, yes);
            return yes;
        }), mfs ? method_getTypeEncoding(mfs) : "B24@0:8Q16");
        // The answers live in the capability registry (rn_caps) with their provenance;
        // this is the selector list of the table the registry replaced (slice 2).
        // The comments that justified single answers moved into the matrix:
        // docs/architecture/CAPABILITY_MATRIX.md keeps them row by row.
        static const char *const caps[] = {
            "supportsBufferlessClientStorageTexture",
            "isHeadless",
            "supportsExtendedXR10Formats",
            "supportsMemorylessRenderTargets",
            "supportsRasterOrderGroups",
            "areRasterOrderGroupsSupported",
            "supportsTileShaders",
            "supportsUnalignedVertexFetch",
            "supportsYCBCRFormats12",
            "supportsYCBCRPackedFormats12",
            "supportsExpectedWakeupBeforeCommitDeadline",
            "supports32BitFloatFiltering",
            "supportsFloat16InfNanFiltering",
            "supportsTextureSwizzle",
            "supportsQueryTextureLOD",
            "supportsInt64",
            "supportsBaseVertexInstanceDrawing",
            "supportsFragmentBufferWrites",
            "supportsRenderTextureWrites",
            "supportsExtendedVertexFormats",
            "supportsInvariantVertexPosition",
            "supportsNonUniformThreadgroupSize",
            "supportsShaderMinLODClamp",
            "supportsSamplerCompareFunction",
            "supportsBlackOrWhiteSamplerBorderColors",
            "supportsFastMathInfNaNPropagation",
            "supportsFixedLinePointFillDepthGradient",
            "supportsRelaxedTextureViewRequirements",
            "supportsTextureOutOfBoundsReads",
            "supportsLinearTextureFromSharedBuffer",
            "supportsPullModelInterpolation",
            "supportsSharedTextureHandles",
            "supportsBGR10A2",
            "supportsIndirectDrawAndDispatch",
            "supportsRaytracing",
            "supportsRaytracingFromRender",
            "supportsFunctionPointers",
            "supportsFunctionPointersFromRender",
            "supportsDynamicLibraries",
            "supportsRenderDynamicLibraries",
            "supportsBinaryArchives",
            "supportsBinaryLibraries",
            "supportsPrimitiveMotionBlur",
            "supportsShaderBarycentricCoordinates",
            "areBarycentricCoordsSupported",
            "supportsWritableArrayOfTextures",
            "supports32BitMSAA",
            "areProgrammableSamplePositionsSupported",
            "supportsProgrammableSamplePositions"};
        typedef BOOL (*imp_bool)(id, SEL);
        static int caps_said[sizeof(caps) / sizeof(caps[0])];
        // Resolve capability answers lazily after rn_gate() so bundle load in
        // non-admitted or enumeration-only processes never triggers rn_vk_probe().
        static _Atomic int8_t caps_val[sizeof(caps) / sizeof(caps[0])];
        for (unsigned i = 0; i < sizeof(caps) / sizeof(caps[0]); i++) {
            SEL sc = sel_registerName(caps[i]);
            Method mc = class_getInstanceMethod(sup, sc);
            imp_bool oc = mc ? (imp_bool)method_getImplementation(mc) : NULL;
            const char *nm = caps[i];
            const unsigned index = i;
            class_addMethod(k, sc, imp_implementationWithBlock(^BOOL(id self) {
                if (!rn_gate()) return oc ? oc(self, sc) : NO;
                int8_t cached = atomic_load_explicit(&caps_val[index], memory_order_relaxed);
                if (!cached) {
                    cached = rn_caps_answer(nm, NULL) != 0 ? 2 : 1;
                    atomic_store_explicit(&caps_val[index], cached, memory_order_relaxed);
                }
                const BOOL v = cached == 2;
                atomic_fetch_add(&g_cap_queries, 1);
                if (!caps_said[index]++) rn_log("%s -> %d", nm, v);
                return v;
            }), mc ? method_getTypeEncoding(mc) : "B16@0:8");
        }
        // Dynamic hardware-backed capability queries for WebGL 2 (ANGLE), WebGPU (Dawn), and Metal clients.
        // The answers live in the capability registry (rn_caps), probed once per
        // process; the selectors here are thin readers of the snapshot.
        static const char *const dynCaps[] = {
            "isBCTextureCompressionSupported",
            "supportsBCTextureCompression",
            "supportsMirrorClampToEdgeSamplerMode",
            "supportsSamplerReductionMode",
            "supportsDynamicAttributeStride",
            "supportsCountingOcclusionQuery",
            "supportsViewportAndScissorArray",
        };
        for (unsigned i = 0; i < sizeof(dynCaps) / sizeof(dynCaps[0]); i++) {
            SEL sc = sel_registerName(dynCaps[i]);
            Method mc = class_getInstanceMethod(sup, sc);
            imp_bool oc = mc ? (imp_bool)method_getImplementation(mc) : NULL;
            const char *capName = dynCaps[i];
            class_addMethod(k, sc, imp_implementationWithBlock(^BOOL(id self) {
                return rn_gate() ? (rn_caps_answer(capName, NULL) != 0) : (oc ? oc(self, sc) : NO);
            }), mc ? method_getTypeEncoding(mc) : "B16@0:8");
        }
        // Depth24Unorm_Stencil8: native D24S8 when RADV supports it, otherwise transparent D32S8 fallback.
        {
            SEL sd24 = sel_registerName("isDepth24Stencil8PixelFormatSupported");
            Method md24 = class_getInstanceMethod(sup, sd24);
            imp_bool od24 = md24 ? (imp_bool)method_getImplementation(md24) : NULL;
            class_addMethod(k, sd24, imp_implementationWithBlock(^BOOL(id self) {
                return rn_gate() ? (rn_caps_answer("isDepth24Stencil8PixelFormatSupported", NULL) != 0) : (od24 ? od24(self, sd24) : NO);
            }), md24 ? method_getTypeEncoding(md24) : "B16@0:8");
        }
        // SIMD-group operations & native FP16 (default ON when hardware-probed; opt-out killswitches RN_MTL_SIMD_GROUP=0 / RN_MTL_NATIVE_FP16=0).
        {
            static BOOL simdAllowed, fp16Allowed;
            static dispatch_once_t sfOnce;
            dispatch_once(&sfOnce, ^{
                const char *s = getenv("RN_MTL_SIMD_GROUP");
                simdAllowed = !s || strcmp(s, "0") != 0;
                const char *f = getenv("RN_MTL_NATIVE_FP16");
                fp16Allowed = !f || strcmp(f, "0") != 0;
            });
            static const struct { const char *name; const char *fact; BOOL *gate; } optCaps[] = {
                {"supportsSIMDGroup", "hwSIMDGroup", &simdAllowed},
                {"supportsSIMDReduction", "hwSIMDReduction", &simdAllowed},
                {"supportsSIMDShuffleAndFill", "hwSIMDShuffleAndFill", &simdAllowed},
                {"supportsNativeHardwareFP16", "hwNativeFP16", &fp16Allowed},
            };
            for (unsigned i = 0; i < sizeof(optCaps) / sizeof(optCaps[0]); i++) {
                SEL sc = sel_registerName(optCaps[i].name);
                Method mc = class_getInstanceMethod(sup, sc);
                imp_bool oc = mc ? (imp_bool)method_getImplementation(mc) : NULL;
                const char *fact = optCaps[i].fact;
                BOOL *gate = optCaps[i].gate;
                class_addMethod(k, sc, imp_implementationWithBlock(^BOOL(id self) {
                    return rn_gate() ? (*gate && rn_caps_answer(fact, NULL) != 0) : (oc ? oc(self, sc) : NO);
                }), mc ? method_getTypeEncoding(mc) : "B16@0:8");
            }
        }
        // Counters & GPU timestamps (MTLCommonCounterSetTimestamp / sampleTimestamps:gpuTimestamp:).
        {
            SEL scs = @selector(counterSets);
            Method mcs = class_getInstanceMethod(sup, scs);
            typedef uintptr_t (*imp_id)(id, SEL);
            imp_id ocs = mcs ? (imp_id)method_getImplementation(mcs) : NULL;
            class_addMethod(k, scs, imp_implementationWithBlock(^id(id self) {
                if (!rn_gate()) return ocs ? (__bridge id)(void *)ocs(self, scs) : @[];
                const rn_vk_probe_info *p = rn_vk_probe_shared();
                if (!p || !p->timestamp_valid_bits) return @[];
                static NSArray<id<MTLCounterSet>> *sets;
                static dispatch_once_t csOnce;
                dispatch_once(&csOnce, ^{
                    RedNaviMTLCounter *ts = [RedNaviMTLCounter new];
                    ts->name_ = MTLCommonCounterTimestamp;
                    RedNaviMTLCounterSet *set = [RedNaviMTLCounterSet new];
                    set->name_ = MTLCommonCounterSetTimestamp;
                    set->counters_ = @[ts];
                    sets = @[set];
                });
                return sets;
            }), mcs ? method_getTypeEncoding(mcs) : "@16@0:8");

            SEL sncsb = @selector(newCounterSampleBufferWithDescriptor:error:);
            Method mncsb = class_getInstanceMethod(sup, sncsb);
            typedef uintptr_t (*imp_csb)(id, SEL, id, NSError **);
            imp_csb oncsb = mncsb ? (imp_csb)method_getImplementation(mncsb) : NULL;
            class_addMethod(k, sncsb, imp_implementationWithBlock(^uintptr_t(id self, MTLCounterSampleBufferDescriptor *desc, NSError **error) {
                if (!rn_gate()) return oncsb ? oncsb(self, sncsb, desc, error) : 0;
                return (uintptr_t)CFBridgingRetain([[RedNaviMTLCounterSampleBuffer alloc] initWithDevice:(id<MTLDevice>)self descriptor:desc error:error]);
            }), mncsb ? method_getTypeEncoding(mncsb) : "@32@0:8@16^@24");

            SEL sscp = @selector(supportsCounterSampling:);
            Method mscp = class_getInstanceMethod(sup, sscp);
            typedef BOOL (*imp_scp)(id, SEL, MTLCounterSamplingPoint);
            imp_scp oscp = mscp ? (imp_scp)method_getImplementation(mscp) : NULL;
            class_addMethod(k, sscp, imp_implementationWithBlock(^BOOL(id self, MTLCounterSamplingPoint pt) {
                if (!rn_gate()) return oscp ? oscp(self, sscp, pt) : NO;
                const rn_vk_probe_info *p = rn_vk_probe_shared();
                if (!p || !p->timestamp_valid_bits) return NO;
                return pt == MTLCounterSamplingPointAtStageBoundary || pt == MTLCounterSamplingPointAtDrawBoundary ||
                       pt == MTLCounterSamplingPointAtDispatchBoundary || pt == MTLCounterSamplingPointAtBlitBoundary;
            }), mscp ? method_getTypeEncoding(mscp) : "B24@0:8Q16");

            SEL ssts = @selector(sampleTimestamps:gpuTimestamp:);
            Method msts = class_getInstanceMethod(sup, ssts);
            typedef void (*imp_sts)(id, SEL, MTLTimestamp *, MTLTimestamp *);
            imp_sts osts = msts ? (imp_sts)method_getImplementation(msts) : NULL;
            class_addMethod(k, ssts, imp_implementationWithBlock(^(id self, MTLTimestamp *cpuTimestamp, MTLTimestamp *gpuTimestamp) {
                if (!rn_gate()) { if (osts) osts(self, ssts, cpuTimestamp, gpuTimestamp); return; }
                uint64_t cpuNs = 0, gpuRaw = 0;
                rn_vk *vk = rn_vk_shared();
                if (vk && rn_vk_sample_timestamps(vk, &cpuNs, &gpuRaw)) {
                    const double period = rn_vk_timestamp_period(vk);
                    const uint64_t gpuNs = (uint64_t)((double)gpuRaw * (period > 0.0 ? period : 1.0));
                    if (cpuTimestamp) *cpuTimestamp = cpuNs;
                    if (gpuTimestamp) *gpuTimestamp = gpuNs;
                } else {
                    const uint64_t now = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
                    if (cpuTimestamp) *cpuTimestamp = now;
                    if (gpuTimestamp) *gpuTimestamp = now;
                }
            }), msts ? method_getTypeEncoding(msts) : "v32@0:8^Q16^Q24");
        }
        static const char *const fbfCaps[] = {"isFramebufferReadSupported", "supportsProgrammableBlending"};
        for (unsigned i = 0; i < 2; i++) {
            SEL sf = sel_registerName(fbfCaps[i]);
            Method mf = class_getInstanceMethod(sup, sf);
            imp_bool of = mf ? (imp_bool)method_getImplementation(mf) : NULL;
            class_addMethod(k, sf, imp_implementationWithBlock(^BOOL(id self) {
                if (!rn_gate()) return of ? of(self, sf) : NO;
                if (!rn_env_flags()->framebufferFetch) return NO;
                const rn_vk_probe_info *pi = rn_vk_probe_shared();
                return rn_vk_probe_supports_ordered_fetch(pi) && rn_air_has_ordered_fetch_contract(NULL);
            }), mf ? method_getTypeEncoding(mf) : "B16@0:8");
        }
        // Game-critical Metal 2/3 device tiers, VRAM budget, discrete GPU identity, and vertex amplification.
        {
            SEL sArg = @selector(argumentBuffersSupport);
            Method mArg = class_getInstanceMethod(sup, sArg);
            class_addMethod(k, sArg, imp_implementationWithBlock(^MTLArgumentBuffersTier(id self) {
                (void)self;
                if (!rn_gate()) return MTLArgumentBuffersTier1;
                const rn_vk_probe_info *pi = rn_vk_probe_shared();
                return (pi && pi->supports_descriptor_indexing) ? MTLArgumentBuffersTier2 : MTLArgumentBuffersTier1;
            }), mArg ? method_getTypeEncoding(mArg) : "Q16@0:8");

            SEL sRw = @selector(readWriteTextureSupport);
            Method mRw = class_getInstanceMethod(sup, sRw);
            class_addMethod(k, sRw, imp_implementationWithBlock(^MTLReadWriteTextureTier(id self) {
                (void)self;
                if (!rn_gate()) return MTLReadWriteTextureTierNone;
                const rn_vk_probe_info *pi = rn_vk_probe_shared();
                if (!pi) return MTLReadWriteTextureTier1;
                return pi->supports_rw_texture_tier2 ? MTLReadWriteTextureTier2 : MTLReadWriteTextureTier1;
            }), mRw ? method_getTypeEncoding(mRw) : "Q16@0:8");

            SEL sWss = @selector(recommendedMaxWorkingSetSize);
            Method mWss = class_getInstanceMethod(sup, sWss);
            uint64_t (^vramBytesBlock)(id) = ^uint64_t(id self) {
                (void)self;
                const rn_vk_probe_info *pi = rn_gate() ? rn_vk_probe_shared() : NULL;
                return (pi && pi->device_local_memory_bytes) ? pi->device_local_memory_bytes : (4ull << 30);
            };
            class_addMethod(k, sWss, imp_implementationWithBlock(vramBytesBlock), mWss ? method_getTypeEncoding(mWss) : "Q16@0:8");

            SEL sDed = sel_registerName("dedicatedMemorySize");
            Method mDed = class_getInstanceMethod(sup, sDed);
            class_addMethod(k, sDed, imp_implementationWithBlock(vramBytesBlock), mDed ? method_getTypeEncoding(mDed) : "Q16@0:8");

            SEL sMaxWss = sel_registerName("maxWorkingSetSize");
            Method mMaxWss = class_getInstanceMethod(sup, sMaxWss);
            class_addMethod(k, sMaxWss, imp_implementationWithBlock(vramBytesBlock), mMaxWss ? method_getTypeEncoding(mMaxWss) : "Q16@0:8");

            SEL sCur = @selector(currentAllocatedSize);
            Method mCur = class_getInstanceMethod(sup, sCur);
            class_addMethod(k, sCur, imp_implementationWithBlock(^NSUInteger(id self) {
                (void)self;
                return (NSUInteger)(atomic_load_explicit(&g_tex_bytes, memory_order_relaxed) +
                                    atomic_load_explicit(&g_buf_bytes, memory_order_relaxed) +
                                    atomic_load_explicit(&g_heap_bytes, memory_order_relaxed));
            }), mCur ? method_getTypeEncoding(mCur) : "Q16@0:8");

            SEL sUni = @selector(hasUnifiedMemory);
            Method mUni = class_getInstanceMethod(sup, sUni);
            class_addMethod(k, sUni, imp_implementationWithBlock(^BOOL(id self) { (void)self; return NO; }),
                mUni ? method_getTypeEncoding(mUni) : "B16@0:8");

            SEL sLp = @selector(isLowPower);
            Method mLp = class_getInstanceMethod(sup, sLp);
            class_addMethod(k, sLp, imp_implementationWithBlock(^BOOL(id self) { (void)self; return NO; }),
                mLp ? method_getTypeEncoding(mLp) : "B16@0:8");

            SEL sRem = @selector(isRemovable);
            Method mRem = class_getInstanceMethod(sup, sRem);
            class_addMethod(k, sRem, imp_implementationWithBlock(^BOOL(id self) { (void)self; return NO; }),
                mRem ? method_getTypeEncoding(mRem) : "B16@0:8");

            SEL sVamp = @selector(supportsVertexAmplificationCount:);
            Method mVamp = class_getInstanceMethod(sup, sVamp);
            class_addMethod(k, sVamp, imp_implementationWithBlock(^BOOL(id self, NSUInteger count) {
                (void)self;
                return count == 1;
            }), mVamp ? method_getTypeEncoding(mVamp) : "B24@0:8Q16");
        }
        SEL sampleCount = @selector(supportsTextureSampleCount:);
        Method previous = class_getInstanceMethod(sup, sampleCount);
        typedef BOOL (*imp_sample_count)(id, SEL, NSUInteger);
        imp_sample_count nativeSampleCount = previous ? (imp_sample_count)method_getImplementation(previous) : NULL;
        class_addMethod(k, sampleCount, imp_implementationWithBlock(^BOOL(id self, NSUInteger count) {
            return rn_gate() ? count <= UINT32_MAX && rn_vk_probe_supports_sample_count(rn_vk_probe_shared(), (uint32_t)count) :
                (nativeSampleCount ? nativeSampleCount(self, sampleCount, count) : NO);
        }), previous ? method_getTypeEncoding(previous) : "B24@0:8Q16");
    }
    // Limits: the base class reads them from tables the vendor driver fills in, so a device made by this plug-in answers 0 (a 128 x 128 texture descriptor failed validation as "greater than
    // the maximum allowed size of 0" inside QuartzCore's context setup). The values are fixed, not read from the card: what is known of a macOS AMD device and of RADV on the 7800 XT (texture sizes and binding counts, alignments of its memory);
    // they are not checked on any other card (RADV's own limits on a Navi 33 are to be compared, docs/NAVI33_LADDER.md). The type of each answer is the type the base class method returns.
    {
        // Numeric limits: same migration, values unchanged (slice 2).
        static const char *const limits[] = {
            "maxTextureWidth1D",
            "maxTextureWidth2D",
            "maxTextureHeight2D",
            "maxTextureWidth3D",
            "maxTextureHeight3D",
            "maxTextureDepth3D",
            "maxTextureDimensionCube",
            "maxTextureLayers",
            "maxColorAttachments",
            "maxVertexBuffers",
            "maxFragmentBuffers",
            "maxComputeBuffers",
            "maxTileBuffers",
            "maxVertexTextures",
            "maxFragmentTextures",
            "maxComputeTextures",
            "maxTileTextures",
            "maxVertexSamplers",
            "maxFragmentSamplers",
            "maxComputeSamplers",
            "maxTileSamplers",
            "maxVertexAttributes",
            "maxComputeAttributes",
            "maxInterpolants",
            "maxInterpolatedComponents",
            "maxTotalComputeThreadsPerThreadgroup",
            "maxComputeThreadgroupMemory",
            "maxConstantBufferArguments",
            "maxFunctionConstantIndices",
            "maxLineWidth",
            "maxPointSize",
            "maxBufferLength",
            "maxFramebufferStorageBits",
            "maxVertexInlineDataSize",
            "maxFragmentInlineDataSize",
            "maxComputeInlineDataSize",
            "maxTileInlineDataSize",
            "maxCustomSamplePositions",
            "maxTessellationFactor",
            "maxArgumentBufferSamplerCount",
            "linearTextureAlignmentBytes",
            "deviceLinearTextureAlignmentBytes",
            "deviceLinearReadOnlyTextureAlignmentBytes",
            "linearTextureArrayAlignmentBytes",
            "linearTextureArrayAlignmentSlice",
            "iosurfaceTextureAlignmentBytes",
            "iosurfaceReadOnlyTextureAlignmentBytes",
            "minConstantBufferAlignmentBytes",
            "minBufferNoCopyAlignmentBytes",
            "maxComputeThreadgroupMemoryAlignmentBytes"};
        // Resolve numeric limits lazily after rn_gate() so bundle load never probes RADV.
        static _Atomic uint8_t limits_ready[sizeof(limits) / sizeof(limits[0])];
        static _Atomic uint64_t limits_bits[sizeof(limits) / sizeof(limits[0])];
        for (unsigned i = 0; i < sizeof(limits) / sizeof(limits[0]); i++) {
            SEL sl = sel_registerName(limits[i]);
            Method ml = class_getInstanceMethod(sup, sl);
            if (!ml) continue;
            char rt[8]; method_getReturnType(ml, rt, sizeof(rt));
            typedef uintptr_t (*imp_u)(id, SEL);
            typedef float (*imp_f)(id, SEL);
            typedef double (*imp_d)(id, SEL);
            imp_u ol = (imp_u)method_getImplementation(ml);
            imp_f olf = (imp_f)method_getImplementation(ml);
            imp_d old = (imp_d)method_getImplementation(ml);
            const char *lname = limits[i];
            const unsigned lidx = i;
            const char *enc = method_getTypeEncoding(ml);
            switch (rt[0]) {
            case 'Q': case 'q': case 'L': case 'l':
                class_addMethod(k, sl, imp_implementationWithBlock(^uint64_t(id self) {
                    if (!rn_gate()) return (uint64_t)ol(self, sl);
                    double v = 0.0;
                    if (atomic_load_explicit(&limits_ready[lidx], memory_order_acquire)) {
                        uint64_t bits = atomic_load_explicit(&limits_bits[lidx], memory_order_relaxed);
                        memcpy(&v, &bits, sizeof(v));
                    } else {
                        v = rn_caps_limit(lname, NULL);
                        uint64_t bits = 0;
                        memcpy(&bits, &v, sizeof(bits));
                        atomic_store_explicit(&limits_bits[lidx], bits, memory_order_relaxed);
                        atomic_store_explicit(&limits_ready[lidx], 1, memory_order_release);
                    }
                    return (uint64_t)v;
                }), enc); break;
            case 'I': case 'i':
                class_addMethod(k, sl, imp_implementationWithBlock(^uint32_t(id self) {
                    if (!rn_gate()) return (uint32_t)ol(self, sl);
                    double v = 0.0;
                    if (atomic_load_explicit(&limits_ready[lidx], memory_order_acquire)) {
                        uint64_t bits = atomic_load_explicit(&limits_bits[lidx], memory_order_relaxed);
                        memcpy(&v, &bits, sizeof(v));
                    } else {
                        v = rn_caps_limit(lname, NULL);
                        uint64_t bits = 0;
                        memcpy(&bits, &v, sizeof(bits));
                        atomic_store_explicit(&limits_bits[lidx], bits, memory_order_relaxed);
                        atomic_store_explicit(&limits_ready[lidx], 1, memory_order_release);
                    }
                    return (uint32_t)v;
                }), enc); break;
            case 'f':
                class_addMethod(k, sl, imp_implementationWithBlock(^float(id self) {
                    if (!rn_gate()) return olf(self, sl);
                    double v = 0.0;
                    if (atomic_load_explicit(&limits_ready[lidx], memory_order_acquire)) {
                        uint64_t bits = atomic_load_explicit(&limits_bits[lidx], memory_order_relaxed);
                        memcpy(&v, &bits, sizeof(v));
                    } else {
                        v = rn_caps_limit(lname, NULL);
                        uint64_t bits = 0;
                        memcpy(&bits, &v, sizeof(bits));
                        atomic_store_explicit(&limits_bits[lidx], bits, memory_order_relaxed);
                        atomic_store_explicit(&limits_ready[lidx], 1, memory_order_release);
                    }
                    return (float)v;
                }), enc); break;
            case 'd':
                class_addMethod(k, sl, imp_implementationWithBlock(^double(id self) {
                    if (!rn_gate()) return old(self, sl);
                    double v = 0.0;
                    if (atomic_load_explicit(&limits_ready[lidx], memory_order_acquire)) {
                        uint64_t bits = atomic_load_explicit(&limits_bits[lidx], memory_order_relaxed);
                        memcpy(&v, &bits, sizeof(v));
                    } else {
                        v = rn_caps_limit(lname, NULL);
                        uint64_t bits = 0;
                        memcpy(&bits, &v, sizeof(bits));
                        atomic_store_explicit(&limits_bits[lidx], bits, memory_order_relaxed);
                        atomic_store_explicit(&limits_ready[lidx], 1, memory_order_release);
                    }
                    return v;
                }), enc); break;
            default: rn_log("limit %s: return type %c not handled", limits[i], rt[0]); break;
            }
        }
        SEL shb = sel_registerName("heapBufferSizeAndAlignWithLength:options:");
        Method mhb = class_getInstanceMethod(sup, shb);
        typedef MTLSizeAndAlign (*imp_hb)(id, SEL, NSUInteger, NSUInteger);
        imp_hb ohb = mhb ? (imp_hb)method_getImplementation(mhb) : NULL;
        class_addMethod(k, shb, imp_implementationWithBlock(^MTLSizeAndAlign(id self, NSUInteger len, NSUInteger opt) {
            if (!rn_gate()) return ohb ? ohb(self, shb, len, opt) : (MTLSizeAndAlign){0, 0};
            rn_vk *vk = rn_vk_shared();
            const rn_vk_size_alignment layout = rn_vk_heap_buffer_requirements_ex(vk, len, rn_vk_supports_buffer_address(vk));
            return (MTLSizeAndAlign){layout.size, layout.alignment};
        }), mhb ? method_getTypeEncoding(mhb) : "{?=QQ}32@0:8Q16Q24");
        SEL sht = @selector(heapTextureSizeAndAlignWithDescriptor:);
        Method mht = class_getInstanceMethod(sup, sht);
        typedef MTLSizeAndAlign (*imp_ht)(id, SEL, MTLTextureDescriptor *);
        imp_ht oht = mht ? (imp_ht)method_getImplementation(mht) : NULL;
        class_addMethod(k, sht, imp_implementationWithBlock(^MTLSizeAndAlign(id self, MTLTextureDescriptor *desc) {
            if (!rn_gate()) return oht ? oht(self, sht, desc) : (MTLSizeAndAlign){0};
            RNTextureLayout a;
            if (!rn_texture_layout(desc, &a)) return (MTLSizeAndAlign){0};
            const rn_vk_size_alignment layout = rn_vk_heap_image_requirements(rn_vk_shared(), rn_vk_format_of(desc.pixelFormat),
                a.w, a.h, a.d, a.samples, a.levels, a.layers, a.type);
            return (MTLSizeAndAlign){layout.size, layout.alignment};
        }), mht ? method_getTypeEncoding(mht) : "{?=QQ}24@0:8@16");
        SEL heap = @selector(newHeapWithDescriptor:);
        Method mh = class_getInstanceMethod(sup, heap);
        typedef uintptr_t (*imp_heap)(id, SEL, MTLHeapDescriptor *);
        imp_heap nativeHeap = mh ? (imp_heap)method_getImplementation(mh) : NULL;
        class_addMethod(k, heap, imp_implementationWithBlock(^uintptr_t(id self, MTLHeapDescriptor *desc) {
            if (!rn_gate()) return nativeHeap ? nativeHeap(self, heap, desc) : 0;
            return (uintptr_t)CFBridgingRetain([[RedNaviMTLHeap alloc] initWithDevice:self descriptor:desc]);
        }), mh ? method_getTypeEncoding(mh) : "@24@0:8@16");
        SEL smin = sel_registerName("minimumLinearTextureAlignmentForPixelFormat:");
        Method mmin = class_getInstanceMethod(sup, smin);
        typedef NSUInteger (*imp_align)(id, SEL, NSUInteger);
        imp_align omin = mmin ? (imp_align)method_getImplementation(mmin) : NULL;
        class_addMethod(k, smin, imp_implementationWithBlock(^NSUInteger(id self, NSUInteger pf) { return rn_gate() ? 256 : (omin ? omin(self, smin, pf) : 0); }), mmin ? method_getTypeEncoding(mmin) : "Q24@0:8Q16");
        SEL smtba = sel_registerName("minimumTextureBufferAlignmentForPixelFormat:");
        Method mmtba = class_getInstanceMethod(sup, smtba);
        imp_align omtba = mmtba ? (imp_align)method_getImplementation(mmtba) : NULL;
        class_addMethod(k, smtba, imp_implementationWithBlock(^NSUInteger(id self, NSUInteger pf) {
            if (!rn_gate()) return omtba ? omtba(self, smtba, pf) : 0;
            const int f = rn_vk_format_of((MTLPixelFormat)pf);
            const NSUInteger tb = f ? rn_vk_format_texel_bytes(f) : 0;
            if (!tb || rn_vk_format_block_dim(f) != 1) return 0;
            const rn_vk_probe_info *p = rn_vk_probe_shared();
            const NSUInteger hw = (p && p->min_texel_buffer_offset_alignment) ? p->min_texel_buffer_offset_alignment : 16u;
            NSUInteger a = tb, b = hw;
            while (b) { NSUInteger t = a % b; a = b; b = t; }
            return (tb / a) * hw;
        }), mmtba ? method_getTypeEncoding(mmtba) : "Q24@0:8Q16");
        SEL stgm = sel_registerName("maxThreadgroupMemoryLength");
        Method mtgm = class_getInstanceMethod(sup, stgm);
        typedef NSUInteger (*imp_tgm)(id, SEL);
        imp_tgm otgm = mtgm ? (imp_tgm)method_getImplementation(mtgm) : NULL;
        // Resolve lazily after rn_gate() so bundle load in non-admitted/sandboxed processes never probes RADV.
        static _Atomic uint8_t tgMemReady;
        static _Atomic NSUInteger tgMemVal;
        class_addMethod(k, stgm, imp_implementationWithBlock(^NSUInteger(id self) {
            if (!rn_gate()) return otgm ? otgm(self, stgm) : 0;
            if (!atomic_load_explicit(&tgMemReady, memory_order_acquire)) {
                const NSUInteger v = (NSUInteger)rn_caps_limit("maxComputeThreadgroupMemory", NULL);
                atomic_store_explicit(&tgMemVal, v, memory_order_relaxed);
                atomic_store_explicit(&tgMemReady, 1, memory_order_release);
                return v;
            }
            return atomic_load_explicit(&tgMemVal, memory_order_relaxed);
        }), mtgm ? method_getTypeEncoding(mtgm) : "Q16@0:8");
        SEL smtb = sel_registerName("maxTextureBufferWidth");
        Method mmtb = class_getInstanceMethod(sup, smtb);
        typedef NSUInteger (*imp_mtb)(id, SEL);
        imp_mtb omtb = mmtb ? (imp_mtb)method_getImplementation(mmtb) : NULL;
        class_addMethod(k, smtb, imp_implementationWithBlock(^NSUInteger(id self) {
            if (!rn_gate()) return omtb ? omtb(self, smtb) : 0;
            const rn_vk_probe_info *p = rn_vk_probe_shared();
            return p ? p->max_texel_buffer_elements : 0;
        }), mmtb ? method_getTypeEncoding(mmtb) : "Q16@0:8");
    }
    // Libraries from files: the URL or path of a metallib, the default library of the main bundle or another one (default.metallib in its resources). Outside the gate: the superclass.
    {
        typedef uintptr_t (*imp_url_err)(id, SEL, id, NSError **);
        typedef uintptr_t (*imp_noerr)(id, SEL);
        static uintptr_t (^load_file)(id, NSString *, NSError **) = ^uintptr_t(id self, NSString *path, NSError **error) {
            if (error) *error = nil;
            NSData *blob = path ? [NSData dataWithContentsOfFile:path] : nil;
            if (!blob) {
                rn_log("library from %s: cannot read the file", path.UTF8String);
                if (error) *error = [NSError errorWithDomain:MTLLibraryErrorDomain code:MTLLibraryErrorUnsupported userInfo:@{NSLocalizedDescriptionKey: [NSString stringWithFormat:@"cannot read %@", path]}];
                return 0;
            }
            rn_log("library from %s (%lu bytes)", path.UTF8String, (unsigned long)blob.length);
            RedNaviMTLLibrary *library = [[RedNaviMTLLibrary alloc] initWithDevice:(id<MTLDevice>)self data:blob error:error];
            if (library) library->libraryURL_ = [NSURL fileURLWithPath:path];
            return (uintptr_t)CFBridgingRetain(library);
        };
        SEL su = sel_registerName("newLibraryWithURL:error:"), sf = sel_registerName("newLibraryWithFile:error:"), sd = sel_registerName("newDefaultLibrary"), sb = sel_registerName("newDefaultLibraryWithBundle:error:");
        Method mu = class_getInstanceMethod(sup, su), mf = class_getInstanceMethod(sup, sf), md = class_getInstanceMethod(sup, sd), mb = class_getInstanceMethod(sup, sb);
        imp_url_err ou = mu ? (imp_url_err)method_getImplementation(mu) : NULL, of = mf ? (imp_url_err)method_getImplementation(mf) : NULL, ob = mb ? (imp_url_err)method_getImplementation(mb) : NULL;
        imp_noerr od = md ? (imp_noerr)method_getImplementation(md) : NULL;
        class_addMethod(k, su, imp_implementationWithBlock(^uintptr_t(id self, NSURL *url, NSError **error) {
            if (!rn_gate()) return ou ? ou(self, su, url, error) : 0;
            return load_file(self, url.path, error);
        }), mu ? method_getTypeEncoding(mu) : "@32@0:8@16^@24");
        class_addMethod(k, sf, imp_implementationWithBlock(^uintptr_t(id self, NSString *path, NSError **error) {
            if (!rn_gate()) return of ? of(self, sf, path, error) : 0;
            return load_file(self, path, error);
        }), mf ? method_getTypeEncoding(mf) : "@32@0:8@16^@24");
        class_addMethod(k, sb, imp_implementationWithBlock(^uintptr_t(id self, NSBundle *bundle, NSError **error) {
            if (!rn_gate()) return ob ? ob(self, sb, bundle, error) : 0;
            return load_file(self, [bundle pathForResource:@"default" ofType:@"metallib"], error);
        }), mb ? method_getTypeEncoding(mb) : "@32@0:8@16^@24");
        class_addMethod(k, sd, imp_implementationWithBlock(^uintptr_t(id self) {
            if (!rn_gate()) return od ? od(self, sd) : 0;
            NSError *e = nil;
            return load_file(self, [[NSBundle mainBundle] pathForResource:@"default" ofType:@"metallib"], &e);
        }), md ? method_getTypeEncoding(md) : "@16@0:8");
        SEL ssrc = sel_registerName("newLibraryWithSource:options:error:");
        SEL ssrca = sel_registerName("newLibraryWithSource:options:completionHandler:");
        Method msrc = class_getInstanceMethod(sup, ssrc), msrca = class_getInstanceMethod(sup, ssrca);
        typedef uintptr_t (*imp_src_err)(id, SEL, id, id, NSError **);
        typedef void (*imp_src_async)(id, SEL, id, id, id);
        imp_src_err osrc = msrc ? (imp_src_err)method_getImplementation(msrc) : NULL;
        imp_src_async osrca = msrca ? (imp_src_async)method_getImplementation(msrca) : NULL;
        if (osrc) {
            class_addMethod(k, ssrc, imp_implementationWithBlock(^uintptr_t(id self, NSString *source, MTLCompileOptions *options, NSError **error) {
                if (!rn_gate()) return osrc(self, ssrc, source, options, error);
                NSArray<id<MTLDynamicLibrary>> *dependencies = nil;
                if (!rn_dynamic_source_options(self, &options, &dependencies, error)) return 0;
                uint32_t msMask = 0;
                NSString *compileSrc = source;
                if (source && !rn_air_native_multisample(NULL)) {
                    const char *utf8 = source.UTF8String;
                    char *rewritten = utf8 ? rn_msl_rewrite_texture2d_ms(utf8, strlen(utf8), &msMask) : NULL;
                    if (rewritten) { compileSrc = @(rewritten); free(rewritten); }
                }
                uintptr_t raw = osrc(self, ssrc, compileSrc, options, error);
                if (!raw) return 0;
                id appleLib = CFBridgingRelease((void *)raw);
                NSError *wrapErr = nil;
                id wrapped = rn_finish_source_library(self, appleLib, msMask, dependencies, &wrapErr);
                if (!wrapped && error && wrapErr) *error = wrapErr;
                return (uintptr_t)CFBridgingRetain(wrapped);
            }), method_getTypeEncoding(msrc));
        }
        if (osrca) {
            class_addMethod(k, ssrca, imp_implementationWithBlock(^(id self, NSString *source, MTLCompileOptions *options, void (^handler)(id, NSError *)) {
                if (!rn_gate() || !handler) { osrca(self, ssrca, source, options, (id)handler); return; }
                NSArray<id<MTLDynamicLibrary>> *dependencies = nil;
                NSError *optionsError = nil;
                if (!rn_dynamic_source_options(self, &options, &dependencies, &optionsError)) {
                    rn_compile_async(NO, ^{ handler(nil, optionsError); });
                    return;
                }
                uint32_t msMask = 0;
                NSString *compileSrc = source;
                if (source && !rn_air_native_multisample(NULL)) {
                    const char *utf8 = source.UTF8String;
                    char *rewritten = utf8 ? rn_msl_rewrite_texture2d_ms(utf8, strlen(utf8), &msMask) : NULL;
                    if (rewritten) { compileSrc = @(rewritten); free(rewritten); }
                }
                void (^wrap)(id, NSError *) = ^(id appleLib, NSError *err) {
                    if (!appleLib) { handler(nil, err); return; }
                    NSError *wrapErr = nil;
                    id wrapped = rn_finish_source_library(self, appleLib, msMask, dependencies, &wrapErr);
                    handler(wrapped, wrapped ? err : (wrapErr ? wrapErr : err));
                };
                osrca(self, ssrca, compileSrc, options, (id)wrap);
            }), method_getTypeEncoding(msrca));
        }
        // OpenGL-on-Metal (AppleMetalOpenGLRenderer): compile GLCoreIR / GLIR via superclass compiler and wrap the returned AIR function.
        static const char *const gl2Sels[] = {"newFunctionWithGLCoreIR:functionType:", "newFunctionWithGLIR:functionType:"};
        typedef uintptr_t (*imp_gl2)(id, SEL, void *, NSUInteger);
        for (unsigned i = 0; i < sizeof(gl2Sels) / sizeof(gl2Sels[0]); i++) {
            SEL s = sel_registerName(gl2Sels[i]);
            Method m = class_getInstanceMethod(sup, s);
            imp_gl2 orig = m ? (imp_gl2)method_getImplementation(m) : NULL;
            if (!orig) continue;
            class_addMethod(k, s, imp_implementationWithBlock(^uintptr_t(id self, void *ir, NSUInteger fnType) {
                uintptr_t raw = orig(self, s, ir, fnType);
                if (!rn_gate() || !raw) return raw;
                id appleFn = CFBridgingRelease((void *)raw);
                RedNaviMTLFunction *wrapped = rn_ensure_function((id<MTLDevice>)self, appleFn);
                if (wrapped) { wrapped->isGL = YES; return (uintptr_t)CFBridgingRetain(wrapped); }
                return (uintptr_t)CFBridgingRetain(appleFn);
            }), method_getTypeEncoding(m));
        }
        static const char *const gl3Sels[] = {"newFunctionWithGLCoreIR:inputsDescription:functionType:", "newFunctionWithGLIR:inputsDescription:functionType:"};
        typedef uintptr_t (*imp_gl3)(id, SEL, void *, id, NSUInteger);
        for (unsigned i = 0; i < sizeof(gl3Sels) / sizeof(gl3Sels[0]); i++) {
            SEL s = sel_registerName(gl3Sels[i]);
            Method m = class_getInstanceMethod(sup, s);
            imp_gl3 orig = m ? (imp_gl3)method_getImplementation(m) : NULL;
            if (!orig) continue;
            class_addMethod(k, s, imp_implementationWithBlock(^uintptr_t(id self, void *ir, id inputs, NSUInteger fnType) {
                uintptr_t raw = orig(self, s, ir, inputs, fnType);
                if (!rn_gate() || !raw) return raw;
                id appleFn = CFBridgingRelease((void *)raw);
                RedNaviMTLFunction *wrapped = rn_ensure_function((id<MTLDevice>)self, appleFn);
                if (wrapped) { wrapped->isGL = YES; return (uintptr_t)CFBridgingRetain(wrapped); }
                return (uintptr_t)CFBridgingRetain(appleFn);
            }), method_getTypeEncoding(m));
        }
    }
    typedef uintptr_t (*imp_c_opt_refl_err)(id, SEL, id, NSUInteger, MTLComputePipelineReflection * __autoreleasing *, NSError **);
    SEL s4 = sel_registerName("newComputePipelineStateWithFunction:error:");
    Method m4 = class_getInstanceMethod(sup, s4);
    imp_fn_err o4 = m4 ? (imp_fn_err)method_getImplementation(m4) : NULL;
    class_addMethod(k, s4, imp_implementationWithBlock(^uintptr_t(id self, id fn, NSError **error) {
        if (!rn_gate()) return o4 ? o4(self, s4, fn, error) : 0;
        return (uintptr_t)CFBridgingRetain(rn_pso_from_function((id<MTLDevice>)self, fn, NULL, error));
    }), m4 ? method_getTypeEncoding(m4) : "@32@0:8@16^@24");
    SEL s5 = sel_registerName("newComputePipelineStateWithFunction:options:reflection:error:");
    Method m5 = class_getInstanceMethod(sup, s5);
    imp_c_opt_refl_err o5 = m5 ? (imp_c_opt_refl_err)method_getImplementation(m5) : NULL;
    class_addMethod(k, s5, imp_implementationWithBlock(^uintptr_t(id self, id fn, NSUInteger options, MTLComputePipelineReflection * __autoreleasing *reflection, NSError **error) {
        if (!rn_gate()) return o5 ? o5(self, s5, fn, options, reflection, error) : 0;
        if (rn_archive_requires_hit(options, error)) { if (reflection) *reflection = nil; return 0; }
        return (uintptr_t)CFBridgingRetain(rn_pso_from_function((id<MTLDevice>)self, fn, reflection, error));
    }), m5 ? method_getTypeEncoding(m5) : "@48@0:8@16Q24^@32^@40");
    SEL s6 = sel_registerName("newComputePipelineStateWithFunction:completionHandler:");
    Method m6 = class_getInstanceMethod(sup, s6);
    imp_fn_handler o6 = m6 ? (imp_fn_handler)method_getImplementation(m6) : NULL;
    class_addMethod(k, s6, imp_implementationWithBlock(^void(id self, id fn, void (^handler)(id, NSError *)) {
        if (!rn_gate()) { if (o6) o6(self, s6, fn, handler); return; }
        void (^handlerCopy)(id, NSError *) = [handler copy];
        rn_compile_async(YES, ^{
            NSError *error = nil;
            id p = rn_pso_from_function((id<MTLDevice>)self, fn, NULL, &error);
            if (handlerCopy) handlerCopy(p, error);
        });
    }), m6 ? method_getTypeEncoding(m6) : "v32@0:8@16@?24");
    // MPS (WindowServer's blur) and others build compute pipelines from a descriptor, or with options and a handler
    typedef void (*imp_fn_opt_handler)(id, SEL, id, NSUInteger, id);
    SEL cs7 = sel_registerName("newComputePipelineStateWithFunction:options:completionHandler:");
    Method cm7 = class_getInstanceMethod(sup, cs7);
    imp_fn_opt_handler o7p = cm7 ? (imp_fn_opt_handler)method_getImplementation(cm7) : NULL;
    class_addMethod(k, cs7, imp_implementationWithBlock(^void(id self, id fn, NSUInteger options, void (^handler)(id, id, NSError *)) {
        if (!rn_gate()) { if (o7p) o7p(self, cs7, fn, options, (id)handler); return; }
        void (^handlerCopy)(id, id, NSError *) = [handler copy];
        rn_compile_async(YES, ^{
            NSError *error = nil;
            MTLComputePipelineReflection *refl = nil;
            id p = rn_archive_requires_hit(options, &error) ? nil : rn_pso_from_function((id<MTLDevice>)self, fn, &refl, &error);
            if (handlerCopy) handlerCopy(p, refl, error);
        });
    }), cm7 ? method_getTypeEncoding(cm7) : "v40@0:8@16Q24@?32");
    // CoreAnimation (CA::OGL::MetalContext::get_compute_pipeline, e.g. compute_average_luma on macOS 26)
    // calls the 2-arg SPI selector directly; _MTLDevice forwards it to [self compiler] rather than
    // newComputePipelineStateWithDescriptor:options:reflection:error:, which returned nil with error=nil.
    SEL cs10 = sel_registerName("newComputePipelineStateWithDescriptor:error:");
    Method cm10 = class_getInstanceMethod(sup, cs10);
    imp_desc_err o10p = cm10 ? (imp_desc_err)method_getImplementation(cm10) : NULL;
    class_addMethod(k, cs10, imp_implementationWithBlock(^uintptr_t(id self, MTLComputePipelineDescriptor *desc, NSError **error) {
        if (!rn_gate()) return o10p ? o10p(self, cs10, (id)desc, error) : 0;
        return (uintptr_t)CFBridgingRetain(rn_archive_compute_pipeline((id<MTLDevice>)self, desc, 0, NULL, error));
    }), cm10 ? method_getTypeEncoding(cm10) : "@32@0:8@16^@24");
    SEL cs11 = sel_registerName("newComputePipelineStateWithDescriptor:completionHandler:");
    Method cm11 = class_getInstanceMethod(sup, cs11);
    imp_desc_handler o11p = cm11 ? (imp_desc_handler)method_getImplementation(cm11) : NULL;
    class_addMethod(k, cs11, imp_implementationWithBlock(^void(id self, MTLComputePipelineDescriptor *desc, void (^handler)(id, NSError *)) {
        if (!rn_gate()) { if (o11p) o11p(self, cs11, (id)desc, (id)handler); return; }
        MTLComputePipelineDescriptor *descCopy = [desc copy];
        void (^handlerCopy)(id, NSError *) = [handler copy];
        rn_compile_async(YES, ^{
            NSError *error = nil;
            id p = rn_archive_compute_pipeline((id<MTLDevice>)self, descCopy, 0, NULL, &error);
            if (handlerCopy) handlerCopy(p, error);
        });
    }), cm11 ? method_getTypeEncoding(cm11) : "v32@0:8@16@?24");
    SEL cs8 = sel_registerName("newComputePipelineStateWithDescriptor:options:reflection:error:");
    Method cm8 = class_getInstanceMethod(sup, cs8);
    imp_c_opt_refl_err o8p = cm8 ? (imp_c_opt_refl_err)method_getImplementation(cm8) : NULL;
    class_addMethod(k, cs8, imp_implementationWithBlock(^uintptr_t(id self, MTLComputePipelineDescriptor *desc, NSUInteger options, MTLComputePipelineReflection * __autoreleasing *reflection, NSError **error) {
        if (!rn_gate()) return o8p ? o8p(self, cs8, (id)desc, options, reflection, error) : 0;
        return (uintptr_t)CFBridgingRetain(rn_archive_compute_pipeline((id<MTLDevice>)self, desc, options, reflection, error));
    }), cm8 ? method_getTypeEncoding(cm8) : "@48@0:8@16Q24^@32^@40");
    SEL cs9 = sel_registerName("newComputePipelineStateWithDescriptor:options:completionHandler:");
    Method cm9 = class_getInstanceMethod(sup, cs9);
    imp_fn_opt_handler o9p = cm9 ? (imp_fn_opt_handler)method_getImplementation(cm9) : NULL;
    class_addMethod(k, cs9, imp_implementationWithBlock(^void(id self, MTLComputePipelineDescriptor *desc, NSUInteger options, void (^handler)(id, id, NSError *)) {
        if (!rn_gate()) { if (o9p) o9p(self, cs9, (id)desc, options, (id)handler); return; }
        MTLComputePipelineDescriptor *descCopy = [desc copy];
        void (^handlerCopy)(id, id, NSError *) = [handler copy];
        rn_compile_async(YES, ^{
            NSError *error = nil;
            MTLComputePipelineReflection *refl = nil;
            id p = rn_archive_compute_pipeline((id<MTLDevice>)self, descCopy, options, &refl, &error);
            if (handlerCopy) handlerCopy(p, refl, error);
        });
    }), cm9 ? method_getTypeEncoding(cm9) : "v40@0:8@16Q24@?32");
}
