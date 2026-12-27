// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026 Helemen7 and RedNavi contributors

#include "rn_air.h"
#include "rn_air_cache.h"
#include "rn_vk.h"
#include <dlfcn.h>
#include <mach-o/loader.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>
#include <fcntl.h>
#include <stdatomic.h>
#include <string.h>
#include <pthread.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <errno.h>

extern void rn_log(const char *fmt, ...);

// The translator has two ways of giving a shader its textures. The ordinary one gives every texture its own descriptor in the set of its stage, which is what this plug-in
// binds. The other one (the translator calls it bindless-all) puts the textures into a heap of 131072 slots in descriptor set 2 and lets the shader read the slot out of a
// table. This plug-in does not bind that set: a module that reads it takes the address of its descriptors from a set that is never bound, which stays zero, and the shader
// reads its descriptor at address zero. That faults the graphics queue of the card (the first hub reports a read of page zero by the data cache of the shader, 0x10153c)
// and no reset brings the queue back. The switch turns the heap off; it is in the key of the cache, so the modules of the old cache (with the heap in them) are not used.
#define RN_AIR_NO_BINDLESS_ALL 1

typedef void (*free_fn)(void *, size_t);

typedef int (*translate_stage_fn)(unsigned, const void *, size_t, const char *, rn_air_kernel_info *, uint32_t **, size_t *, char *, size_t);
static translate_stage_fn g_translate;
typedef int (*translate_fc_fn)(unsigned, const void *, size_t, const char *, const rn_air_const *, unsigned, rn_air_kernel_info *, uint32_t **, size_t *, char *, size_t);
static translate_fc_fn g_translate_fc;
typedef int (*translate_tg_fn)(unsigned, const void *, size_t, const char *, const rn_air_const *, unsigned, const rn_air_tg *, unsigned, rn_air_kernel_info *, uint32_t **, size_t *, char *, size_t);
static translate_tg_fn g_translate_tg;
typedef int (*translate_rp_fn)(unsigned, const void *, size_t, const char *, const rn_air_const *, unsigned, const rn_air_tg *, unsigned, const rn_air_render_state *, rn_air_kernel_info *, uint32_t **, size_t *, char *, size_t);
static translate_rp_fn g_translate_rp;
typedef int (*translate_resources_fn)(const void *, size_t, const char *, const rn_air_const *, unsigned, const rn_air_tg *, unsigned, rn_air_kernel_info *, uint32_t **, size_t *, rn_air_compute_resources *, char *, size_t);
static translate_resources_fn g_translate_compute_resources;
typedef int (*translate_linked_fn)(const void *, size_t, const char *, const rn_air_const *, unsigned,
    const rn_air_tg *, unsigned, const rn_air_linked_function *, unsigned, rn_air_kernel_info *,
    uint32_t **, size_t *, rn_air_compute_resources *, char *, size_t);
static translate_linked_fn g_translate_compute_linked;
typedef int (*dynamic_library_info_fn)(const void *, size_t, char *, size_t, char *, size_t);
static dynamic_library_info_fn g_dynamic_library_info;
typedef int (*translate_dynamic_fn)(const void *, size_t, const char *, const rn_air_const *, unsigned,
    const rn_air_tg *, unsigned, const rn_air_linked_function *, unsigned, const rn_air_dynamic_library *, unsigned,
    rn_air_kernel_info *, uint32_t **, size_t *, rn_air_compute_resources *, char *, size_t);
static translate_dynamic_fn g_translate_compute_dynamic;
typedef int (*inline_layout_fn)(const void *, size_t, const char *, const rn_air_const *, unsigned, unsigned, rn_air_inline_layout *, char *, size_t);
static inline_layout_fn g_inline_layout;
typedef int (*arg_layout_fn)(const void *, size_t, const char *, const rn_air_const *, unsigned, unsigned, rn_air_arg_layout *, char *, size_t);
static arg_layout_fn g_arg_layout;
typedef int (*arg_layout_descs_fn)(const rn_air_arg_desc *, unsigned, rn_air_arg_layout *, char *, size_t);
static arg_layout_descs_fn g_arg_layout_descs;
typedef uint32_t (*tex_handle_flags_fn)(uint32_t, uint32_t, uint32_t);
static tex_handle_flags_fn g_tex_handle_flags;
typedef uint32_t (*ycbcr_tex_word_fn)(uint32_t, uint32_t, uint32_t, uint32_t);
static ycbcr_tex_word_fn g_ycbcr_tex_word;
typedef uint32_t (*sampler_word_fn)(uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, float, float, uint32_t, uint32_t, uint32_t);
static sampler_word_fn g_sampler_word;
typedef int (*identity_constants_fn)(rn_air_identity_constants *, size_t);
static identity_constants_fn g_identity_constants;
typedef void (*semantics_version_fn)(uint32_t *, uint32_t *);
static semantics_version_fn g_semantics_version;
typedef uint32_t (*supported_vk_features_fn)(void);
static supported_vk_features_fn g_supported_vk_features;
typedef int (*translate_pair_fn)(
    const void *, size_t, const char *, const rn_air_const *, unsigned,
    const void *, size_t, const char *, const rn_air_const *, unsigned,
    const rn_air_render_state *,
    rn_air_kernel_info *, uint32_t **, size_t *,
    rn_air_kernel_info *, uint32_t **, size_t *,
    char *, size_t);
static translate_pair_fn g_translate_pair;
typedef int (*translate_render_dynamic_fn)(
    const void *, size_t, const char *, const rn_air_const *, unsigned,
    const void *, size_t, const char *, const rn_air_const *, unsigned,
    const rn_air_render_state *, const rn_air_dynamic_library *, unsigned, const rn_air_dynamic_library *, unsigned,
    rn_air_kernel_info *, uint32_t **, size_t *, rn_air_kernel_info *, uint32_t **, size_t *, char *, size_t);
static translate_render_dynamic_fn g_translate_render_dynamic;
typedef int (*translate_render_linked_fn)(
    const void *, size_t, const char *, const rn_air_const *, unsigned,
    const void *, size_t, const char *, const rn_air_const *, unsigned,
    const rn_air_render_state *,
    const rn_air_linked_function *, uint32_t, const rn_air_linked_function *, uint32_t,
    const rn_air_dynamic_library *, uint32_t, const rn_air_dynamic_library *, uint32_t,
    rn_air_kernel_info *, uint32_t **, size_t *, rn_air_kernel_info *, uint32_t **, size_t *, char *, size_t);
static translate_render_linked_fn g_translate_render_linked;
typedef int (*translate_graphics_stage_fn)(int, const void *, size_t, const char *, const rn_air_const *, unsigned,
    const rn_air_render_state *, rn_air_kernel_info *, uint32_t **, size_t *, rn_air_compute_resources *, char *, size_t);
static translate_graphics_stage_fn g_graphics_stage;
typedef int (*translate_render_resources_fn)(
    const void *, size_t, const char *, const rn_air_const *, unsigned,
    const void *, size_t, const char *, const rn_air_const *, unsigned,
    const rn_air_render_state *,
    const rn_air_linked_function *, uint32_t, const rn_air_linked_function *, uint32_t,
    const rn_air_dynamic_library *, uint32_t, const rn_air_dynamic_library *, uint32_t,
    rn_air_kernel_info *, uint32_t **, size_t *, rn_air_kernel_info *, uint32_t **, size_t *, rn_air_compute_resources *, char *, size_t);
static translate_render_resources_fn g_render_resources;
typedef int (*set_thread_vd_fn)(uint32_t, const rn_air_vattr_desc *, uint32_t, const rn_air_vlayout_desc *);
static set_thread_vd_fn g_set_thread_vd;
typedef int (*func_table_handles_fn)(const rn_air_linked_function *, uint32_t, uint32_t *, char *, size_t);
static func_table_handles_fn g_func_table_handles;
typedef int (*translate_tess_fn)(const rn_air_stage_input *, const rn_air_stage_input *, const rn_air_render_state *,
    const rn_air_tess_desc *, rn_air_tess_result *, char *, size_t);
static translate_tess_fn g_translate_tess;
typedef int (*translate_mesh_fn)(const rn_air_stage_input *, const rn_air_stage_input *, const rn_air_stage_input *,
    const rn_air_render_state *, const rn_air_mesh_desc *, rn_air_mesh_result *, char *, size_t);
static translate_mesh_fn g_translate_mesh;
typedef int (*translate_tile_fn)(const rn_air_stage_input *, const rn_air_tile_desc *, rn_air_tile_result *, char *, size_t);
static translate_tile_fn g_translate_tile;
typedef void (*set_vk_device_fn)(void *, void *, void *);
static set_vk_device_fn g_set_vk_device;
typedef uint32_t (*set_vk_features_fn)(void *, void *, void *, uint32_t);
static set_vk_features_fn g_set_vk_features;            // optional rn_air_set_vk_device_features_v1
static void *g_vk_inst, *g_vk_pd, *g_vk_gipa;
static uint32_t g_vk_features;
static int g_vk_registered;                             // the first registration wins
static _Atomic uint32_t g_features_accepted;            // what the translator reported as registered
static pthread_mutex_t g_load_mu = PTHREAD_MUTEX_INITIALIZER;   // serializes loading and the registration of the device handles
static free_fn g_free;
static char g_ll_dir[1200];
static int g_native_translator;
static int g_legacy_prepared_only;
static int g_native_abi_version;
static uint32_t g_semantics_ver;
static uint32_t g_artifact_fmt;
static uint64_t g_translator_stamp;                     // immutable after load; zero means no disk cache

static int tools_ok(const char *dir);
static void resolve_cache_dirs(const char **out_write, const char **out_read);

static int g_caller_cache_only;
static pthread_once_t g_env_once = PTHREAD_ONCE_INIT;
static void capture_caller_env(void) {
    g_caller_cache_only = getenv("RN_AIR_CACHE_ONLY") != NULL;
}

static int cache_only_process(void) {
    pthread_once(&g_env_once, capture_caller_env);
    return !strcmp(getprogname(), "WindowServer") || g_caller_cache_only;
}

// Native in-process translation needs no child exec or pre-generated .ll text, so WindowServer
// can persist its own translated SPIR-V unless the caller explicitly asked for RN_AIR_CACHE_ONLY.
static int allow_disk_write(void) {
    pthread_once(&g_env_once, capture_caller_env);
    if (getenv("RN_AIR_NO_CACHE") || g_caller_cache_only) return 0;
    return !g_legacy_prepared_only;
}

static int simulator_resource_cache_enabled(void) {
    const char *value = getenv("RN_AIR_SIM_RESOURCE_CACHE");
    if (!value || strcmp(value, "1")) return 0;
    const char *name = getprogname();
    return name && (!strcmp(name, "SimRenderServer") || !strcmp(name, "SimMetalHost") || !strncmp(name, "SimMetalHost (", sizeof("SimMetalHost (") - 1));
}

// The directory the translator is loaded from: the one RN_AIR_TRANSLATOR_DIR names, or the one the plug-in keeps its libraries in. Another build of the translator can be put in
// a directory of its own and named there, so that it can be tried without repacking the bundle. The stamp of the library and the keys of the cache follow the directory, so that
// a build in another directory has a cache of its own and never takes the modules of another one.
static const char *air_dir(const char *dir) {
    const char *d = getenv("RN_AIR_TRANSLATOR_DIR");
    if (d && *d) return d;
    return dir ? dir : rn_vk_dir();
}

static const uint8_t *translator_uuid(void *translate) {
    Dl_info image;
    if (!dladdr(translate, &image) || !image.dli_fbase) return NULL;
    const struct mach_header_64 *header = image.dli_fbase;
    if (header->magic != MH_MAGIC_64) return NULL;
    const unsigned char *commands = (const unsigned char *)(header + 1);
    size_t remaining = header->sizeofcmds;
    for (uint32_t i = 0; i < header->ncmds && remaining >= sizeof(struct load_command); i++) {
        const struct load_command *lc = (const struct load_command *)commands;
        if (lc->cmdsize < sizeof(*lc) || lc->cmdsize > remaining) break;
        if (lc->cmd == LC_UUID && lc->cmdsize == sizeof(struct uuid_command))
            return ((const struct uuid_command *)lc)->uuid;
        commands += lc->cmdsize;
        remaining -= lc->cmdsize;
    }
    return NULL;
}

// Existing paired builds predate the layout export. Their UUIDs identify the
// inspected Mach-O slices across ad-hoc signing.
static int paired_translator_abi(const uint8_t *uuid, int version) {
    static const struct { int version; uint8_t uuid[16]; } paired[] = {
        {0, {0xe0, 0x68, 0xf0, 0xce, 0x3e, 0x5e, 0x36, 0x93, 0xa6, 0x59, 0x07, 0x97, 0xbc, 0x1a, 0x64, 0xef}},
        {0, {0xec, 0xd8, 0x22, 0xda, 0x40, 0x2c, 0x3c, 0x8c, 0x9a, 0x51, 0x35, 0x6f, 0x49, 0x74, 0x68, 0xea}},
        {2, {0x6c, 0x79, 0xf4, 0xc0, 0xdd, 0xe8, 0x3d, 0x44, 0x9f, 0x9c, 0xf9, 0x95, 0xf7, 0xc1, 0x6a, 0xe8}},
        {3, {0x2b, 0x53, 0x65, 0x05, 0x60, 0xa4, 0x3a, 0x6e, 0xb1, 0x49, 0x15, 0x57, 0xbd, 0xe8, 0x50, 0xbc}},
        {3, {0xcb, 0x1a, 0x55, 0xf8, 0xcf, 0x6f, 0x34, 0xb6, 0x85, 0xc3, 0x26, 0xb5, 0xf4, 0x8a, 0x95, 0xfe}},
        {3, {0x76, 0xa8, 0x08, 0xb8, 0x5a, 0x4e, 0x3b, 0x51, 0xa0, 0x06, 0xd7, 0x26, 0x83, 0xf9, 0x48, 0x5f}},
        {3, {0x74, 0xb4, 0xc6, 0x54, 0x5f, 0x59, 0x30, 0x23, 0x8c, 0xb2, 0x22, 0x67, 0x4e, 0xad, 0x9f, 0x6c}},
    };
    if (!uuid) return 0;
    for (size_t i = 0; i < sizeof(paired) / sizeof(paired[0]); i++)
        if (version == paired[i].version && memcmp(uuid, paired[i].uuid, 16) == 0) return 1;
    return 0;
}

static int translator_matches_abi(void *lib, void *translate) {
    typedef int (*abi_fn)(void);
    typedef int (*layout_fn)(rn_air_abi_layout *, size_t);
    abi_fn abi = (abi_fn)dlsym(lib, "rn_air_abi_version");
    const int version = abi ? abi() : 0;
    if (abi && version != 2 && version != 3 && version != 4) return 0;
    layout_fn layout = (layout_fn)dlsym(lib, "rn_air_abi_layout_v1");
    if (layout && abi) {
        rn_air_abi_layout actual = {0};
        const rn_air_abi_layout expected = {
        .binding_count = RN_AIR_MAX_BINDINGS,
        .binding_bytes = sizeof(rn_air_binding),
        .binding_kind_offset = offsetof(rn_air_binding, kind),
        .binding_lod_offset = offsetof(rn_air_binding, lod_min),
        .kernel_info_bytes = version == 2 ? offsetof(rn_air_kernel_info, required_subgroup_size) : sizeof(rn_air_kernel_info),
        .bindings_offset = offsetof(rn_air_kernel_info, bindings),
        .local_size_offset = offsetof(rn_air_kernel_info, local_size),
        .push_bytes_offset = offsetof(rn_air_kernel_info, dispatch_push_bytes),
        .descriptor_set_offset = offsetof(rn_air_kernel_info, set),
        .render_targets_offset = offsetof(rn_air_kernel_info, render_target_locations),
        .vertex_index_offset = offsetof(rn_air_kernel_info, uses_vertex_index),
        .constant_bytes = sizeof(rn_air_const),
        .constant_data_offset = offsetof(rn_air_const, data),
        .threadgroup_bytes = sizeof(rn_air_tg),
        .resources_bytes = sizeof(rn_air_compute_resources),
        .resource_mips_offset = offsetof(rn_air_compute_resources, mips),
        .mip_bytes = sizeof(rn_air_storage_mips),
        .render_state_bytes = sizeof(rn_air_render_state),
        .render_rounding_offset = offsetof(rn_air_render_state, texture_write_rounding),
        .attachment_bytes = sizeof(rn_air_attachment),
        .inline_layout_bytes = sizeof(rn_air_inline_layout),
        .inline_spans_offset = offsetof(rn_air_inline_layout, spans),
        .inline_span_bytes = sizeof(rn_air_inline_span),
        };
        if (layout(&actual, sizeof(actual)) || memcmp(&actual, &expected, sizeof(actual))) return 0;
    } else if (!paired_translator_abi(translator_uuid(translate), version)) {
        return 0;
    }
    g_native_translator = abi != NULL;
    g_native_abi_version = version;
    return 1;
}

// Hands the registered device to the translator: through the versioned setter when it has one (the accepted flags are what it reports), else through the old one with no features.
// Caller holds g_load_mu.
static void publish_vk_device(void) {
    if (!g_vk_registered) return;
    if (g_set_vk_features) {
        uint32_t accepted = g_set_vk_features(g_vk_inst, g_vk_pd, g_vk_gipa, g_vk_features);
        if (!accepted && (g_vk_features & ~RN_AIR_VK_ORDERED_COLOR)) {
            // Older pinned translators only know RN_AIR_VK_ORDERED_COLOR and return 0
            // without freezing their device registration when newer bits are passed.
            accepted = g_set_vk_features(g_vk_inst, g_vk_pd, g_vk_gipa, g_vk_features & RN_AIR_VK_ORDERED_COLOR);
        }
        atomic_store(&g_features_accepted, accepted & g_vk_features);
    } else {
        atomic_store(&g_features_accepted, 0);
        if (g_set_vk_device) g_set_vk_device(g_vk_inst, g_vk_pd, g_vk_gipa);
    }
}

static int load_translator(const char *dir, char *err, size_t errlen) {
    if (g_translate) return 0;
    dir = air_dir(dir);
    if (!dir) { snprintf(err, errlen, "no AIR translator directory"); return 1; }
    const int cache_only = cache_only_process();
    char path[1024];
    if (snprintf(path, sizeof(path), "%s/librn_air2spirv.dylib", dir) >= (int)sizeof(path)) {
        snprintf(err, errlen, "AIR translator path is too long");
        return 1;
    }
    struct stat st;
    if (stat(path, &st) != 0 || !S_ISREG(st.st_mode)) {
        snprintf(err, errlen, "no AIR translator at %s", path);
        return 1;
    }
    // Only the legacy translator bundles libLLVM.dylib / llvm-dis / spirv-val and needs
    // DYLD_LIBRARY_PATH for them; the native Rust translator runs no external tool and
    // must not pollute child processes' DYLD_LIBRARY_PATH.
    if (!cache_only) {
        char legacy_probe[1024];
        struct stat lst;
        if ((snprintf(legacy_probe, sizeof(legacy_probe), "%s/libLLVM.dylib", dir) < (int)sizeof(legacy_probe) &&
             stat(legacy_probe, &lst) == 0) ||
            (snprintf(legacy_probe, sizeof(legacy_probe), "%s/llvm-dis", dir) < (int)sizeof(legacy_probe) &&
             stat(legacy_probe, &lst) == 0)) {
            const char *old = getenv("DYLD_LIBRARY_PATH");
            char lp[2048];
            snprintf(lp, sizeof(lp), "%s%s%s", dir, old && *old ? ":" : "", old && *old ? old : "");
            setenv("DYLD_LIBRARY_PATH", lp, 1);
        }
    }
    void *lib = dlopen(path, RTLD_NOW | RTLD_LOCAL | RTLD_FIRST);
    if (!lib) { snprintf(err, errlen, "no AIR translator: %s", dlerror()); return 1; }
    void *translate = dlsym(lib, "rn_air_translate_stage");
    free_fn release = (free_fn)dlsym(lib, "rn_air_free");
    if (!translate || !release || !translator_matches_abi(lib, translate)) {
        snprintf(err, errlen, "%.150s does not match the 64-slot AIR translator ABI", path);
        dlclose(lib);
        return 1;
    }
    if (cache_only) {
        if (!g_native_translator && !dlsym(lib, "rn_air_cache_only_supported")) {
            snprintf(err, errlen, "the AIR translator does not support cached-text-only input");
            dlclose(lib);
            return 1;
        }
        if (!g_native_translator) setenv("RN_AIR_CACHE_ONLY", "1", 1);
        setenv("METAL2VULKAN_NO_VALIDATE", "1", 1);
    } else if (!g_native_translator) {
        // Only the upstream translator runs llvm-dis and spirv-val; the native one parses the bitcode itself.
        static const char *const tools[][2] = {{"METAL2VULKAN_LLVM_DIS", "llvm-dis"}, {"METAL2VULKAN_SPIRV_VAL", "spirv-val"}};
        for (unsigned i = 0; i < 2; i++) {
            char tp[1024];
            snprintf(tp, sizeof(tp), "%s/%s", dir, tools[i][1]);
            struct stat tst;
            if (!getenv(tools[i][0]) && stat(tp, &tst) == 0) setenv(tools[i][0], tp, 0);
        }
        const char *validate = getenv("RN_AIR_VALIDATE");
        if (!validate || strcmp(validate, "1") != 0 || !tools_ok(dir)) setenv("METAL2VULKAN_NO_VALIDATE", "1", 0);
    }
    // Set translator options before publishing the entry points to other
    // threads. Every translation uses ordinary stage-local descriptors.
    setenv("NVMTL_NO_BINDLESS_ALL", "1", 1);
    g_legacy_prepared_only = cache_only && !g_native_translator;
    if (g_legacy_prepared_only) {
        const char *wdir = NULL, *rdir = NULL;
        resolve_cache_dirs(&wdir, &rdir);
        const char *cdir = rdir ? rdir : wdir;
        if (cdir && !getenv("RN_AIR_LL_DIR")) {
            char ll_dir[1200];
            snprintf(ll_dir, sizeof(ll_dir), "%s/" RN_AIR_LL_SUBDIR, cdir);
            setenv("RN_AIR_LL_DIR", ll_dir, 0);
        }
        const char *ll_dir = getenv("RN_AIR_LL_DIR");
        if (ll_dir && strlcpy(g_ll_dir, ll_dir, sizeof(g_ll_dir)) >= sizeof(g_ll_dir)) {
            snprintf(err, errlen, "the AIR text cache path is too long");
            dlclose(lib);
            return 1;
        }
    }
    g_translate_fc = (translate_fc_fn)dlsym(lib, "rn_air_translate_stage_fc");
    g_translate_tg = (translate_tg_fn)dlsym(lib, "rn_air_translate_stage_tg");
    g_translate_rp = (translate_rp_fn)dlsym(lib, "rn_air_translate_stage_rp");
    g_translate_compute_resources = (translate_resources_fn)dlsym(lib, "rn_air_translate_compute_resources");
    g_translate_compute_linked = (translate_linked_fn)dlsym(lib, "rn_air_translate_compute_linked_v1");
    g_dynamic_library_info = (dynamic_library_info_fn)dlsym(lib, "rn_air_dynamic_library_info_v1");
    g_translate_compute_dynamic = (translate_dynamic_fn)dlsym(lib, "rn_air_translate_compute_dynamic_v1");
    g_graphics_stage = (translate_graphics_stage_fn)dlsym(lib, "rn_air_translate_graphics_stage_v1");
    g_render_resources = (translate_render_resources_fn)dlsym(lib, "rn_air_translate_render_resources_v1");
    g_set_thread_vd = (set_thread_vd_fn)dlsym(lib, "rn_air_set_thread_vertex_desc_v1");
    g_translate_pair = (translate_pair_fn)dlsym(lib, "rn_air_translate_render_pair");
    g_translate_render_dynamic = (translate_render_dynamic_fn)dlsym(lib, "rn_air_translate_render_dynamic_v1");
    g_translate_render_linked = (translate_render_linked_fn)dlsym(lib, "rn_air_translate_render_linked_v1");
    g_func_table_handles = (func_table_handles_fn)dlsym(lib, "rn_air_function_table_handles_v1");
    g_translate_tess = (translate_tess_fn)dlsym(lib, "rn_air_translate_tessellation_pipeline_v1");
    g_translate_mesh = (translate_mesh_fn)dlsym(lib, "rn_air_translate_mesh_pipeline_v1");
    g_translate_tile = (translate_tile_fn)dlsym(lib, "rn_air_translate_tile_pipeline_v1");
    g_inline_layout = (inline_layout_fn)dlsym(lib, "rn_air_inline_layout_v1");
    g_arg_layout = (arg_layout_fn)dlsym(lib, "rn_air_argument_layout_v1");
    g_arg_layout_descs = (arg_layout_descs_fn)dlsym(lib, "rn_air_argument_layout_from_descs_v1");
    g_tex_handle_flags = (tex_handle_flags_fn)dlsym(lib, "rn_air_texture_handle_flags_v1");
    g_ycbcr_tex_word = (ycbcr_tex_word_fn)dlsym(lib, "rn_air_ycbcr_texture_word_v1");
    g_sampler_word = (sampler_word_fn)dlsym(lib, "rn_air_sampler_word_v1");
    g_identity_constants = (identity_constants_fn)dlsym(lib, "rn_air_identity_constants_v1");
    g_semantics_version = (semantics_version_fn)dlsym(lib, "rn_air_semantics_version_v1");
    g_supported_vk_features = (supported_vk_features_fn)dlsym(lib, "rn_air_supported_vk_features_v1");
    g_semantics_ver = 0;
    g_artifact_fmt = 0;
    if (g_semantics_version) g_semantics_version(&g_semantics_ver, &g_artifact_fmt);
    g_set_vk_device = (set_vk_device_fn)dlsym(lib, "rn_air_set_vk_device");
    g_set_vk_features = (set_vk_features_fn)dlsym(lib, "rn_air_set_vk_device_features_v1");
    publish_vk_device();
    // Use the loaded Mach-O slice. A later request can name another path
    // without replacing the live translator.
    const uint8_t *uuid = translator_uuid(translate);
    if (uuid) {
        static const uint32_t tag = 0x55554944u; // "UUID"
        g_translator_stamp = rn_air_hash(rn_air_hash(RN_AIR_HASH_SEED, &tag, sizeof(tag)), uuid, 16);
        if (!g_translator_stamp) g_translator_stamp = 1;
    }
    g_free = release;
    g_translate = (translate_stage_fn)translate;
    return 0;
}

static int load(const char *dir, char *err, size_t errlen) {
    pthread_mutex_lock(&g_load_mu);
    const int rc = load_translator(dir, err, errlen);
    pthread_mutex_unlock(&g_load_mu);
    return rc;
}

// Record the specializations of the compositor: the constants it asks for, and the ones it leaves out.
// The numbers of the constants are the indexes of the function, so the gaps between them are the constants that
// the caller did not give: a translator that cannot live with an undefined initializer produces a shader that
// reads a zero where the caller meant something else.
static void log_compositor_specialization(const char *entry, const rn_air_const *consts, unsigned count) {
    if (!count) return;
    if (!getenv("RN_AIR_LOG_SPECIALIZATIONS")) return;
    char values[4096];
    size_t used = 0;
    for (unsigned i = 0; i < count; i++) {
        const rn_air_const *c = &consts[i];
        if (!c->size || c->size > 16 || !c->data) return;
        const char *sep = i ? "," : "";
        int written;
        if (c->index >= 0 && !c->name) {
            written = snprintf(values + used, sizeof(values) - used, "%s%d=", sep, c->index);
        } else if (c->index == -1 && c->name && rn_air_fc_name_ok(c->name)) {
            written = snprintf(values + used, sizeof(values) - used, "%s%s=", sep, c->name);
        } else return;
        if (written < 0 || (size_t)written + 2u * c->size >= sizeof(values) - used) return;
        used += (size_t)written;
        const uint8_t *data = c->data;
        for (uint32_t byte = 0; byte < c->size; byte++) {
            static const char hex[] = "0123456789abcdef";
            values[used++] = hex[data[byte] >> 4];
            values[used++] = hex[data[byte] & 15];
        }
    }
    values[used] = '\0';
    static atomic_uint logged;
    const unsigned id = atomic_fetch_add_explicit(&logged, 1, memory_order_relaxed);
    if (id >= 512) return;
    const unsigned chunk_size = 700;  // rn_log and unified logging use bounded message buffers
    if (used <= chunk_size) {
        rn_log("compositor AIR specialization %s %s", entry, values);
        return;
    }
    const unsigned chunks = (unsigned)(used + chunk_size - 1) / chunk_size;
    for (unsigned i = 0; i < chunks; i++) {
        rn_log("compositor AIR specialization chunk %u %u %u %s %.*s",
            id, i + 1, chunks, entry, (int)chunk_size, values + i * chunk_size);
    }
}

// ---------------------------------------------------------------------------------------------------------------------------------- translation cache
// Translating one function takes seconds (QuartzCore asks for a hundred specializations when WindowServer starts), so the result is kept on disk, keyed by a hash of everything that
// goes into it: the translator library (size and time), the stage, the entry, the bitcode and the function constants. Only successes are kept. The directory is the one
// RN_AIR_CACHE_DIR names, or the shared one, or the user's own cache directory (confstr), mode 0700. It is used only if nobody else can write it: SPIR-V from there goes to the GPU.
// RN_AIR_NO_CACHE=1 turns it off.
#define RN_CACHE_MAGIC 0x31434e52u            // "RNC1"
typedef struct { uint32_t magic; uint32_t info_size; uint64_t spirv_bytes; uint64_t key; } rn_cache_head;

// Two-tier SPIR-V disk cache:
// - write_dir: writable private or shared cache directory where newly translated SPIR-V is stored
//   (including WindowServer under the native in-process translator, via /private/var/tmp/rednavi-air-cache-<euid>
//   which survives reboots and is owned exclusively by geteuid()).
// - read_dir: optional read-only fallback (/Users/Shared/rednavi-air-cache) when write_dir is a
//   per-user or daemon-private directory, so prewarmed translations remain visible.
static int ensure_private_cache_dir(const char *path) {
    struct stat st;
    if (mkdir(path, 0700) && errno != EEXIST) return 0;
    return lstat(path, &st) == 0 && S_ISDIR(st.st_mode) &&
           st.st_uid == geteuid() && !(st.st_mode & 022) && access(path, W_OK) == 0;
}

static void resolve_cache_dirs(const char **out_write, const char **out_read) {
    static char write_dir[1024];
    static char read_dir[1024];
    static int state;
    static pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER;
    pthread_mutex_lock(&mu);
    if (!state) {
        state = -1;
        write_dir[0] = '\0';
        read_dir[0] = '\0';
        if (!getenv("RN_AIR_NO_CACHE")) {
            const char *named = getenv("RN_AIR_CACHE_DIR");
            struct stat st;
            if (named && *named) {                  // the directory the caller names
                snprintf(write_dir, sizeof(write_dir), "%s", named);
                mkdir(write_dir, 0755);
                if (stat(write_dir, &st) == 0 && S_ISDIR(st.st_mode) && !(st.st_mode & 022)) state = 1;
                else write_dir[0] = '\0';
            } else {
                const int shared_safe = stat(RN_AIR_SHARED_CACHE, &st) == 0 && S_ISDIR(st.st_mode) && !(st.st_mode & 022);
                if (shared_safe && access(RN_AIR_SHARED_CACHE, W_OK) == 0) {
                    snprintf(write_dir, sizeof(write_dir), "%s", RN_AIR_SHARED_CACHE);
                    state = 1;
                } else {
                    if (shared_safe && access(RN_AIR_SHARED_CACHE, R_OK) == 0)
                        snprintf(read_dir, sizeof(read_dir), "%s", RN_AIR_SHARED_CACHE);
                    char base[900], cand[1024];
                    if (confstr(_CS_DARWIN_USER_CACHE_DIR, base, sizeof(base)) && base[0] &&
                        snprintf(cand, sizeof(cand), "%sorg.rednavi.metal", base) < (int)sizeof(cand) &&
                        ensure_private_cache_dir(cand)) {
                        strlcpy(write_dir, cand, sizeof(write_dir));
                    } else if (snprintf(cand, sizeof(cand), "/private/var/tmp/rednavi-air-cache-%d", (int)geteuid()) < (int)sizeof(cand) &&
                               ensure_private_cache_dir(cand)) {
                        strlcpy(write_dir, cand, sizeof(write_dir));
                    }
                    if (write_dir[0] || read_dir[0]) state = 1;
                }
            }
        }
    }
    const char *w = (state > 0 && write_dir[0]) ? write_dir : NULL;
    const char *r = (state > 0 && read_dir[0]) ? read_dir : NULL;
    pthread_mutex_unlock(&mu);
    if (out_write) *out_write = w;
    if (out_read) *out_read = r;
}

// The libraries the compositor of the window server asks for. Their functions must be in the cache of texts, or the window server gets no device at all: a device whose every
// pipeline fails draws nothing, and the compositor of the window server asserts and dies when a pipeline is nil.
static const char *const RN_AIR_NEEDED[] = {
    "/System/Library/Frameworks/CoreDisplay.framework/Resources/default.metallib",
    "/System/Library/PrivateFrameworks/SkyLight.framework/Resources/SkyLightShaders.air64.metallib",
    "/System/Library/Frameworks/QuartzCore.framework/Resources/default.metallib",
};

// Whether the shared cache holds the texts of the libraries the compositor asks for: the marker is written by the tools that made them (tools/air_prewarm.c, tools/air_ll_cache.c),
// one line per library and per kind of cache. A process that cannot translate anything itself (the window server cannot run llvm-dis) may use the cache, but only when it holds them all.
static int cache_ready(void) {
    const char *wdir = NULL, *rdir = NULL;
    resolve_cache_dirs(&wdir, &rdir);
    const char *cdir = rdir ? rdir : wdir;
    if (!cdir) return 0;
    char path[1200];
    snprintf(path, sizeof(path), "%s/ready", cdir);
    const int fd = open(path, O_RDONLY | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK);
    if (fd < 0) return 0;
    struct stat st;
    if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || (st.st_mode & 022) != 0) {
        close(fd);
        return 0;
    }
    FILE *f = fdopen(fd, "r");
    if (!f) { close(fd); return 0; }
    char line[1024];
    unsigned have = 0;
    while (fgets(line, sizeof(line), f)) {
        for (unsigned i = 0; i < sizeof(RN_AIR_NEEDED) / sizeof(RN_AIR_NEEDED[0]); i++) {
            char want[1024];
            snprintf(want, sizeof(want), "%s " RN_AIR_LL_MARKER " ", RN_AIR_NEEDED[i]);
            if (!strncmp(line, want, strlen(want))) have |= 1u << i;
        }
    }
    fclose(f);
    const unsigned all = (1u << (sizeof(RN_AIR_NEEDED) / sizeof(RN_AIR_NEEDED[0]))) - 1;
    return have == all;
}

// The translator opens <entry>.ll. Check that the entry aliases the cache object
// for the input bitcode so a different library cannot use it by sharing a function name.
static int prepared_text_matches(const char *entry, const void *bitcode, size_t bytes) {
    if (!*g_ll_dir || !rn_air_cache_entry_name_ok(entry)) return 0;
    char named[1600], object[1600];
    const uint64_t hash = rn_air_hash(RN_AIR_HASH_SEED, bitcode, bytes);
    if (snprintf(named, sizeof(named), "%s/%s.ll", g_ll_dir, entry) >= (int)sizeof(named) ||
        snprintf(object, sizeof(object), "%s/" RN_AIR_LL_OBJECTS "/%016llx.ll",
                 g_ll_dir, (unsigned long long)hash) >= (int)sizeof(object)) return 0;
    struct stat n, o;
    return lstat(named, &n) == 0 && lstat(object, &o) == 0 && S_ISREG(n.st_mode) &&
           n.st_dev == o.st_dev && n.st_ino == o.st_ino;
}

// The accepted device features are in the key only when there are some: the keys of a translator without them are the old keys.
uint64_t rn_air_mix_features(uint64_t h, uint32_t accepted) {
    if (accepted & RN_AIR_VK_ORDERED_COLOR) {
        static const char tag[4] = {'O', 'F', '0', '1'};
        h = rn_air_hash(h, tag, sizeof(tag));
    }
    const uint32_t ext = accepted & ~RN_AIR_VK_ORDERED_COLOR;
    if (ext) {
        static const char xtag[4] = {'V', 'F', '0', '2'};
        h = rn_air_hash(h, xtag, sizeof(xtag));
        h = rn_air_hash(h, &ext, sizeof(ext));
    }
    return h;
}

static uint64_t cache_key(int stage, const void *bitcode, size_t bytes, const char *entry, const rn_air_const *consts, unsigned nconsts, const rn_air_tg *tgs, unsigned ntgs, const rn_air_render_state *rs) {
    // Entries under the old schema may carry the identity of a different compiler.
    const uint32_t key_version = 2;
    uint64_t h = rn_air_hash(RN_AIR_HASH_SEED, &key_version, sizeof(key_version));
    h = rn_air_hash(h, &g_translator_stamp, sizeof(g_translator_stamp));
    const uint64_t heap = RN_AIR_NO_BINDLESS_ALL;    // the mode of the translator is in the key: the modules of the two modes are not the same modules
    h = rn_air_hash(h, &heap, sizeof(heap));
    h = rn_air_mix_features(h, atomic_load(&g_features_accepted));
    if (g_native_abi_version >= 4) {
        static const char idtag[4] = {'I', 'D', '0', '4'};
        h = rn_air_hash(h, idtag, sizeof(idtag));
        h = rn_air_hash(h, &g_native_abi_version, sizeof(g_native_abi_version));
        h = rn_air_hash(h, &g_semantics_ver, sizeof(g_semantics_ver));
        h = rn_air_hash(h, &g_artifact_fmt, sizeof(g_artifact_fmt));
    }
    h = rn_air_hash(h, &stage, sizeof(stage));
    h = rn_air_hash(h, entry, strlen(entry) + 1);
    h = rn_air_hash(h, bitcode, bytes);
    h = rn_air_hash(h, &nconsts, sizeof(nconsts));
    for (unsigned i = 0; i < nconsts; i++) {
        h = rn_air_hash(h, &consts[i].index, sizeof(int32_t));
        if (consts[i].name) h = rn_air_hash(h, consts[i].name, strlen(consts[i].name) + 1);
        h = rn_air_hash(h, &consts[i].size, sizeof(uint32_t));
        h = rn_air_hash(h, consts[i].data, consts[i].size);
    }
    h = rn_air_hash(h, &ntgs, sizeof(ntgs));
    for (unsigned i = 0; i < ntgs; i++) {
        h = rn_air_hash(h, &tgs[i].index, sizeof(uint32_t));
        h = rn_air_hash(h, &tgs[i].bytes, sizeof(uint32_t));
    }
    // The render state is in the key: the module a fragment function lowers to depends on the
    // attachments and the sample count it compiles for, so two pipelines of one function are two modules.
    if (rs) {
        h = rn_air_hash(h, &rs->nattachments, sizeof(rs->nattachments));
        h = rn_air_hash(h, &rs->depth_or_stencil, sizeof(rs->depth_or_stencil));
        h = rn_air_hash(h, &rs->alpha_to_coverage, sizeof(rs->alpha_to_coverage));
        h = rn_air_hash(h, &rs->raster_sample_count, sizeof(rs->raster_sample_count));
        h = rn_air_hash(h, &rs->rasterization_enabled, sizeof(rs->rasterization_enabled));
        h = rn_air_hash(h, &rs->max_call_stack_depth, sizeof(rs->max_call_stack_depth));
        h = rn_air_hash(h, &rs->texture_write_rounding, sizeof(rs->texture_write_rounding));
        const uint32_t na = rs->nattachments < 8 ? rs->nattachments : 8;
        for (uint32_t i = 0; i < na && rs->attachments; i++)
            h = rn_air_hash(h, &rs->attachments[i], sizeof(rs->attachments[i]));
    }
    return h;
}

// Buffers handed out from the cache are malloc'd here, not by the translator: rn_air_free tells them apart.
static void **g_cached; static size_t g_ncached, g_capcached;
static pthread_mutex_t g_cmu = PTHREAD_MUTEX_INITIALIZER;
static int remember(void *p) {
    pthread_mutex_lock(&g_cmu);
    if (g_ncached == g_capcached) {
        const size_t cap = g_capcached ? g_capcached * 2 : 64;
        void **cached = realloc(g_cached, cap * sizeof(void *));
        if (!cached) { pthread_mutex_unlock(&g_cmu); return 0; }
        g_cached = cached;
        g_capcached = cap;
    }
    g_cached[g_ncached++] = p;
    pthread_mutex_unlock(&g_cmu);
    return 1;
}
static int forget(void *p) {
    int found = 0;
    pthread_mutex_lock(&g_cmu);
    for (size_t i = 0; i < g_ncached; i++) if (g_cached[i] == p) { g_cached[i] = g_cached[--g_ncached]; found = 1; break; }
    pthread_mutex_unlock(&g_cmu);
    return found;
}

// Keep a generous bounded in-process hash-indexed cache of successful translations (1024 active entries in 2048 open-addressed slots, <=50% load).
#define RN_MEMORY_CACHE_SLOTS 2048u
#define RN_MEMORY_CACHE_MASK  (RN_MEMORY_CACHE_SLOTS - 1u)
#define RN_MEMORY_CACHE_MAX_LOAD 1024u
#define RN_MEMORY_CACHE_BYTES (128u << 20)
typedef struct {
    uint64_t key, last;
    size_t bytes;
    uint32_t *words;
    rn_air_kernel_info info;
    rn_air_compute_resources *resources;
    uint8_t state; // 0 = empty, 1 = occupied, 2 = tombstone
} rn_memory_entry;
static rn_memory_entry g_memory_cache[RN_MEMORY_CACHE_SLOTS];
static size_t g_memory_bytes;
static size_t g_memory_count;
static size_t g_memory_tombstones;
static uint64_t g_memory_clock;
static pthread_mutex_t g_memory_mu = PTHREAD_MUTEX_INITIALIZER;

static inline unsigned memory_cache_bucket(uint64_t key) {
    uint64_t x = key ^ (key >> 33);
    x *= 0xff51afd7ed558ccdull;
    x ^= x >> 33;
    return (unsigned)(x & RN_MEMORY_CACHE_MASK);
}

static void memory_cache_rehash_locked(void) {
    rn_memory_entry *tmp = calloc(RN_MEMORY_CACHE_SLOTS, sizeof(*tmp));
    if (!tmp) return;
    for (unsigned i = 0; i < RN_MEMORY_CACHE_SLOTS; i++) {
        if (g_memory_cache[i].state != 1) continue;
        unsigned idx = memory_cache_bucket(g_memory_cache[i].key);
        while (tmp[idx].state == 1) idx = (idx + 1u) & RN_MEMORY_CACHE_MASK;
        tmp[idx] = g_memory_cache[i];
    }
    memcpy(g_memory_cache, tmp, sizeof(g_memory_cache));
    free(tmp);
    g_memory_tombstones = 0;
}

// Concurrent requests for one specialization share its completed cache
// entry. Other keys can compile on separate threads.
static pthread_mutex_t g_compile_mu[] = {
    PTHREAD_MUTEX_INITIALIZER, PTHREAD_MUTEX_INITIALIZER,
    PTHREAD_MUTEX_INITIALIZER, PTHREAD_MUTEX_INITIALIZER,
    PTHREAD_MUTEX_INITIALIZER, PTHREAD_MUTEX_INITIALIZER,
    PTHREAD_MUTEX_INITIALIZER, PTHREAD_MUTEX_INITIALIZER,
    PTHREAD_MUTEX_INITIALIZER, PTHREAD_MUTEX_INITIALIZER,
    PTHREAD_MUTEX_INITIALIZER, PTHREAD_MUTEX_INITIALIZER,
    PTHREAD_MUTEX_INITIALIZER, PTHREAD_MUTEX_INITIALIZER,
    PTHREAD_MUTEX_INITIALIZER, PTHREAD_MUTEX_INITIALIZER,
};

static int memory_cache_load(uint64_t key, rn_air_kernel_info *info, uint32_t **spirv, size_t *bytes,
                             rn_air_compute_resources *resources) {
    int ok = 0;
    pthread_mutex_lock(&g_memory_mu);
    unsigned idx = memory_cache_bucket(key);
    for (unsigned step = 0; step < RN_MEMORY_CACHE_SLOTS; step++) {
        rn_memory_entry *entry = &g_memory_cache[idx];
        if (entry->state == 0) break;
        if (entry->state == 1 && entry->key == key) {
            if (!entry->words || (entry->resources && !resources)) break;
            uint32_t *copy = malloc(entry->bytes);
            const size_t data_bytes = entry->resources ? entry->resources->size : 0;
            void *data = data_bytes ? malloc(data_bytes) : NULL;
            if (copy && (!data_bytes || data) && remember(copy)) {
                memcpy(copy, entry->words, entry->bytes);
                *spirv = copy;
                *bytes = entry->bytes;
                *info = entry->info;
                if (entry->resources) {
                    *resources = *entry->resources;
                    resources->data = data;
                    if (data_bytes) memcpy(data, entry->resources->data, data_bytes);
                }
                entry->last = ++g_memory_clock;
                ok = 1;
            } else {
                free(copy);
                free(data);
            }
            break;
        }
        idx = (idx + 1u) & RN_MEMORY_CACHE_MASK;
    }
    pthread_mutex_unlock(&g_memory_mu);
    return ok;
}

static void memory_cache_store(uint64_t key, const rn_air_kernel_info *info, const uint32_t *spirv, size_t bytes,
                               const rn_air_compute_resources *resources) {
    if (!bytes || bytes > RN_MEMORY_CACHE_BYTES) return;
    size_t resource_bytes = 0;
    if (resources) {
        if (resources->mip_count > RN_AIR_MAX_BINDINGS || (resources->size != 0) != (resources->data != NULL) ||
            resources->size > RN_MEMORY_CACHE_BYTES - sizeof(*resources)) return;
        resource_bytes = sizeof(*resources) + resources->size;
        if (resource_bytes > RN_MEMORY_CACHE_BYTES - bytes) return;
    }
    uint32_t *copy = malloc(bytes);
    if (!copy) return;
    rn_air_compute_resources *resource_copy = resource_bytes ? malloc(resource_bytes) : NULL;
    if (resource_bytes && !resource_copy) { free(copy); return; }
    memcpy(copy, spirv, bytes);
    if (resource_copy) {
        *resource_copy = *resources;
        resource_copy->data = resources->size ? resource_copy + 1 : NULL;
        if (resources->size) memcpy(resource_copy->data, resources->data, resources->size);
    }
    pthread_mutex_lock(&g_memory_mu);
    // Check if key is already present via O(1) hash probe.
    unsigned idx = memory_cache_bucket(key);
    for (unsigned step = 0; step < RN_MEMORY_CACHE_SLOTS; step++) {
        rn_memory_entry *entry = &g_memory_cache[idx];
        if (entry->state == 0) break;
        if (entry->state == 1 && entry->key == key) {
            entry->last = ++g_memory_clock;
            pthread_mutex_unlock(&g_memory_mu);
            free(copy);
            free(resource_copy);
            return;
        }
        idx = (idx + 1u) & RN_MEMORY_CACHE_MASK;
    }
    while (g_memory_count >= RN_MEMORY_CACHE_MAX_LOAD || g_memory_bytes + bytes + resource_bytes > RN_MEMORY_CACHE_BYTES) {
        rn_memory_entry *oldest = NULL;
        for (unsigned i = 0; i < RN_MEMORY_CACHE_SLOTS; i++) {
            rn_memory_entry *entry = &g_memory_cache[i];
            if (entry->state == 1 && (!oldest || entry->last < oldest->last)) oldest = entry;
        }
        if (!oldest) break;
        g_memory_bytes -= oldest->bytes;
        if (oldest->resources) g_memory_bytes -= sizeof(*oldest->resources) + oldest->resources->size;
        free(oldest->resources);
        free(oldest->words);
        oldest->words = NULL;
        oldest->resources = NULL;
        oldest->state = 2;
        g_memory_count--;
        g_memory_tombstones++;
    }
    if (g_memory_tombstones > RN_MEMORY_CACHE_SLOTS / 4u)
        memory_cache_rehash_locked();
    idx = memory_cache_bucket(key);
    rn_memory_entry *slot = NULL;
    for (unsigned step = 0; step < RN_MEMORY_CACHE_SLOTS; step++) {
        rn_memory_entry *entry = &g_memory_cache[idx];
        if (entry->state != 1) {
            if (entry->state == 2) g_memory_tombstones--;
            slot = entry;
            break;
        }
        idx = (idx + 1u) & RN_MEMORY_CACHE_MASK;
    }
    if (!slot) {
        pthread_mutex_unlock(&g_memory_mu);
        free(copy);
        free(resource_copy);
        return;
    }
    *slot = (rn_memory_entry){key, ++g_memory_clock, bytes, copy, *info, resource_copy, 1};
    g_memory_bytes += bytes + resource_bytes;
    g_memory_count++;
    pthread_mutex_unlock(&g_memory_mu);
}

static int cache_load(const char *cdir, uint64_t key, rn_air_kernel_info *info, uint32_t **spirv, size_t *spirv_bytes) {
    char path[1200];
    snprintf(path, sizeof(path), "%s/%016llx.spv", cdir, (unsigned long long)key);
    int fd = open(path, O_RDONLY | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK);
    if (fd < 0) return 0;
    struct stat st;
    if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || (st.st_mode & 022) != 0) {
        close(fd);
        return 0;
    }
    rn_cache_head h;
    int ok = 0;
    uint32_t *buf = NULL;
    if (read(fd, &h, sizeof(h)) == (ssize_t)sizeof(h) && h.magic == RN_CACHE_MAGIC && h.key == key && h.info_size == sizeof(*info) && h.spirv_bytes && h.spirv_bytes < (64u << 20) && !(h.spirv_bytes & 3)) {
        buf = malloc(h.spirv_bytes);
        if (buf && read(fd, info, sizeof(*info)) == (ssize_t)sizeof(*info) && info->binding_count <= RN_AIR_MAX_BINDINGS &&
            read(fd, buf, h.spirv_bytes) == (ssize_t)h.spirv_bytes && buf[0] == 0x07230203u) ok = 1;
    }
    close(fd);
    if (!ok || !remember(buf)) { free(buf); return 0; }
    *spirv = buf; *spirv_bytes = h.spirv_bytes;
    return 1;
}

static void cache_store(const char *cdir, uint64_t key, const rn_air_kernel_info *info, const uint32_t *spirv, size_t spirv_bytes) {
    char path[1200], tmp[1260];
    snprintf(path, sizeof(path), "%s/%016llx.spv", cdir, (unsigned long long)key);
    snprintf(tmp, sizeof(tmp), "%s.%d.%p", path, (int)getpid(), (void *)&path);
    int fd = open(tmp, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0644);   // the window server reads the cache of another user
    if (fd < 0) return;
    rn_cache_head h = {RN_CACHE_MAGIC, (uint32_t)sizeof(*info), spirv_bytes, key};
    int ok = write(fd, &h, sizeof(h)) == (ssize_t)sizeof(h) && write(fd, info, sizeof(*info)) == (ssize_t)sizeof(*info) && write(fd, spirv, spirv_bytes) == (ssize_t)spirv_bytes;
    close(fd);
    if (ok) rename(tmp, path); else unlink(tmp);
}

// Whether the translator can work in this process. The upstream translator runs llvm-dis and spirv-val as child processes, and the sandbox of the window server forbids
// that: its profile (System/Library/Sandbox/Profiles/com.apple.WindowServer.sb) allows process-fork but process-exec only for loginwindow and LockScreen. The native
// translator parses the bitcode in-process and needs no exec at all. A process that cannot translate anything must not get a device: a device whose every pipeline fails
// draws nothing, which is a black screen instead of the software path. For the upstream translator the tools are tried once here, in a child, and the answer is kept; a
// process that cannot run them may still use the translations of the shared cache, when the cache says it is complete.
// Check both tools before trusting the dylib's own validation path. A
// sandboxed/cache-only process cannot exec either tool and is not probed.
static int tool_runs(const char *dir, const char *setting, const char *name) {
    const char *path = getenv(setting);
    char local[1024];
    if (!path || !*path) {
        if (snprintf(local, sizeof(local), "%s/%s", dir, name) >= (int)sizeof(local)) return 0;
        path = access(local, X_OK) == 0 ? local : name;
    }
    pid_t pid = fork();
    if (pid == 0) {
        char *args[] = {(char *)path, "--version", NULL};
        if (strchr(path, '/')) execv(path, args);
        else execvp(path, args);
        _exit(127);
    }
    if (pid < 0) return 0;
    int status = 0;
    pid_t done;
    do { done = waitpid(pid, &status, 0); } while (done < 0 && errno == EINTR);
    return done == pid && WIFEXITED(status) && WEXITSTATUS(status) == 0;
}

static int tools_ok(const char *dir) {
    if (cache_only_process()) return 0;
    static int state; // 0 unknown, 1 both usable, -1 missing a tool
    if (!state) state = tool_runs(dir, "METAL2VULKAN_LLVM_DIS", "llvm-dis") &&
                        tool_runs(dir, "METAL2VULKAN_SPIRV_VAL", "spirv-val") ? 1 : -1;
    return state == 1;
}

// The open device's handles and the optional features it enabled. The first registration wins (the translator freezes its device profile on it); later calls are ignored.
void rn_air_bind_vk_device(void *vk_instance, void *vk_physical_device, void *vk_get_instance_proc_addr, uint32_t features) {
    if (!vk_instance || !vk_physical_device || !vk_get_instance_proc_addr || (features & ~RN_AIR_VK_ALL_FEATURES)) return;   // unknown feature bits: nothing is registered
    pthread_mutex_lock(&g_load_mu);
    if (!g_vk_registered) {
        g_vk_inst = vk_instance;
        g_vk_pd = vk_physical_device;
        g_vk_gipa = vk_get_instance_proc_addr;
        g_vk_features = features;
        g_vk_registered = 1;
        if (g_translate) publish_vk_device();
    }
    pthread_mutex_unlock(&g_load_mu);
}

void rn_air_set_vk_device(void *vk_instance, void *vk_physical_device, void *vk_get_instance_proc_addr) {
    rn_air_bind_vk_device(vk_instance, vk_physical_device, vk_get_instance_proc_addr, 0);
}

// Whether the translator can take the ordered-colour contract: the optional symbol exists. No device is made.
int rn_air_has_ordered_fetch_contract(const char *dir) {
    char err[128] = "";
    if (load(dir, err, sizeof(err))) return 0;
    return g_set_vk_features != NULL;
}

// Whether the translator accepted the ordered-colour feature for the registered device.
int rn_air_ordered_fetch_active(void) {
    return (atomic_load(&g_features_accepted) & RN_AIR_VK_ORDERED_COLOR) != 0;
}

uint32_t rn_air_accepted_vk_features(void) {
    return atomic_load(&g_features_accepted);
}

// Whether the translator is there. The library is loaded once and kept: a device that cannot turn a shader into SPIR-V is of no use to a client that draws, and such a client
// gets a black screen instead of the software path, so the plug-in asks this before it hands out a device.
int rn_air_available(const char *dir) {
    static int ready;
    static pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER;
    pthread_mutex_lock(&mu);
    if (!ready) {
        if (!dir) dir = rn_vk_dir();
        char err[200] = "";
        if (load(dir, err, sizeof(err)) == 0) {
            // The native translator parses the bitcode in-process and needs no child tools or
            // prepared .ll text, even inside WindowServer's or Chrome's sandbox.
            if (g_native_translator) {
                rn_log("native AIR translator ready (in-process bitcode, pair-linked)");
                ready = 1;
            } else if (tools_ok(dir)) ready = 1;
            else {
                // The tools cannot be run in this process (the sandbox of the window server allows process-exec only for loginwindow and LockScreen). The translator then cannot have
                // a verdict on the modules it makes, and refusing them would refuse every shader of the compositor: the validator is turned off and the Vulkan driver that runs the
                // module still checks it.
                setenv("METAL2VULKAN_NO_VALIDATE", "1", 0);
                if (cache_ready()) {
                    rn_log("64-slot AIR translator ready with prepared text cache");
                    ready = 1;
                } else rn_log("64-slot AIR translator needs the prepared text cache");
            }
        } else rn_log("AIR translator unavailable: %s", err);
    }
    const int available = ready;
    pthread_mutex_unlock(&mu);
    return available;
}

uint64_t rn_air_binary_stamp(const char *dir) {
    return rn_air_available(dir) ? g_translator_stamp : 0;
}

int rn_air_translate_stage(const char *dir, int stage, const void *bitcode, size_t bytes, const char *entry, rn_air_kernel_info *info, uint32_t **spirv, size_t *spirv_bytes, char *err, size_t errlen) {
    return rn_air_translate_stage_fc(dir, stage, bitcode, bytes, entry, NULL, 0, info, spirv, spirv_bytes, err, errlen);
}

// One translator call for a stage: the render state, the threadgroup sizes and the function constants pick the entry point.
static int translate_once(unsigned stage, const void *bitcode, size_t bytes, const char *entry,
                          const rn_air_const *consts, unsigned nconsts,
                          const rn_air_tg *tgs, unsigned ntgs, const rn_air_render_state *rs,
                          rn_air_kernel_info *info, uint32_t **spirv, size_t *spirv_bytes, char *err, size_t errlen,
                          rn_air_compute_resources *blob) {
    if (info && g_native_abi_version < 3) {
        info->required_subgroup_size = 0;
        info->requires_full_subgroups = 0;
    }
    if (blob && stage != RN_AIR_KERNEL && g_graphics_stage)
        return g_graphics_stage(stage, bitcode, bytes, entry, consts, nconsts, rs, info, spirv, spirv_bytes, blob, err, errlen);
    if (blob && stage == RN_AIR_KERNEL && g_translate_compute_resources)
        return g_translate_compute_resources(bitcode, bytes, entry, consts, nconsts, tgs, ntgs, info, spirv, spirv_bytes, blob, err, errlen);
    return rs ? g_translate_rp(stage, bitcode, bytes, entry, consts, nconsts, tgs, ntgs, rs, info, spirv, spirv_bytes, err, errlen)
              : ntgs ? g_translate_tg(stage, bitcode, bytes, entry, consts, nconsts, tgs, ntgs, info, spirv, spirv_bytes, err, errlen)
              : nconsts ? g_translate_fc(stage, bitcode, bytes, entry, consts, nconsts, info, spirv, spirv_bytes, err, errlen)
                        : g_translate(stage, bitcode, bytes, entry, info, spirv, spirv_bytes, err, errlen);
}

// The name a "no function constant named X" error is about, or NULL when err does not say that.
static const char *fc_error_name(const char *err, char *out, size_t cap) {
    const char *p = err ? strstr(err, "no function constant named ") : NULL;
    if (!p) return NULL;
    p += strlen("no function constant named ");
    size_t n = 0;
    while (p[n] && p[n] != ' ' && n + 1 < cap) { out[n] = p[n]; n++; }
    out[n] = '\0';
    return n ? out : NULL;
}

// The Itanium spelling _Z<len><name> of the constant, when the "(the module declares ...)" part of the error lists it.
static int fc_mangled_spelling(const char *err, const char *name, char *out, size_t cap) {
    const char *d = strstr(err, "(the module declares");
    if (!d) return 0;
    const int n = snprintf(out, cap, "_Z%zu%s", strlen(name), name);
    if (n <= 0 || (size_t)n >= cap) return 0;
    const char *hit = strstr(d, out);
    if (!hit || (hit > d && (hit[-1] == '_' || (hit[-1] >= '0' && hit[-1] <= '9') ||
                              (hit[-1] >= 'A' && hit[-1] <= 'Z') || (hit[-1] >= 'a' && hit[-1] <= 'z')))) return 0;
    const char after = hit[n];
    return !(after == '_' || (after >= '0' && after <= '9') || (after >= 'A' && after <= 'Z') || (after >= 'a' && after <= 'z'));
}

static void resources_clear(rn_air_compute_resources *res) {
    if (!res) return;
    free(res->data);
    memset(res, 0, sizeof(*res));
}

// Validate before a cache can retain malformed bytes or discard a resource as empty.
static int graphics_resources_ok(const rn_air_compute_resources *res) {
    return !res->mip_count && (res->size != 0) == (res->data != NULL) && res->size <= ((size_t)64 << 20);
}

static int translate_stage_tg(const char *dir, int stage, const void *bitcode, size_t bytes, const char *entry, const rn_air_const *consts, unsigned nconsts, const rn_air_tg *tgs, unsigned ntgs, const rn_air_render_state *rs, rn_air_kernel_info *info, uint32_t **spirv, size_t *spirv_bytes, char *err, size_t errlen, int offline_staging, rn_air_compute_resources *blob) {
    if (load(dir, err, errlen)) return 1;
    if (nconsts && !g_translate_fc) { snprintf(err, errlen, "the AIR translator library has no rn_air_translate_stage_fc (function constants)"); return 1; }
    if (ntgs && !tgs) { snprintf(err, errlen, "missing threadgroup memory length array"); return 1; }
    if (ntgs && !g_translate_tg) { snprintf(err, errlen, "the AIR translator library has no rn_air_translate_stage_tg (threadgroup memory)"); return 1; }
    if (rs && !g_translate_rp) { snprintf(err, errlen, "the AIR translator library has no rn_air_translate_stage_rp (render state)"); return 1; }
    // The constants are recorded before the cache is looked at: a specialization that comes from the cache is
    // a specialization that is used, and the ones the cache was filled with are the ones that matter.
    log_compositor_specialization(entry, consts, nconsts);
    const char *wdir = NULL, *rdir = NULL;
    if (g_translator_stamp) resolve_cache_dirs(&wdir, &rdir);
    const int use_memory_cache = !getenv("RN_AIR_NO_CACHE") && !getenv("RN_AIR_NO_MEMORY_CACHE");
    const int graphics_resources = blob && stage != RN_AIR_KERNEL && g_graphics_stage;
    const int compute_resources = blob && stage == RN_AIR_KERNEL && g_translate_compute_resources;
    const int cache_resources = graphics_resources || (compute_resources && simulator_resource_cache_enabled());
    uint64_t key = 0;
    if (use_memory_cache || wdir || rdir) {
        key = cache_key(stage, bitcode, bytes, entry, consts, nconsts, tgs, ntgs, rs);
        // Only the resource entry point can certify that no sidecar is
        // needed. Plain stage results must never satisfy a resource request.
        if (compute_resources) key = rn_air_hash(key, "CR01", 4);
        if (graphics_resources) key = rn_air_hash(key, "GS01", 4);
        if (use_memory_cache && memory_cache_load(key, info, spirv, spirv_bytes, cache_resources ? blob : NULL)) return 0;
        if ((wdir && cache_load(wdir, key, info, spirv, spirv_bytes)) ||
            (rdir && cache_load(rdir, key, info, spirv, spirv_bytes))) {
            if (use_memory_cache) memory_cache_store(key, info, *spirv, *spirv_bytes, NULL);
            return 0;
        }
    }
    pthread_mutex_t *flight = NULL;
    if (use_memory_cache) {
        flight = &g_compile_mu[key % (sizeof(g_compile_mu) / sizeof(g_compile_mu[0]))];
        pthread_mutex_lock(flight);
        if (memory_cache_load(key, info, spirv, spirv_bytes, cache_resources ? blob : NULL)) {
            pthread_mutex_unlock(flight);
            return 0;
        }
    }
    if (g_legacy_prepared_only && !prepared_text_matches(entry, bitcode, bytes)) {
        snprintf(err, errlen, "no prepared AIR text for %s and its bitcode", entry);
        if (flight) pthread_mutex_unlock(flight);
        return 1;
    }
    int rc = translate_once((unsigned)stage, bitcode, bytes, entry, consts, nconsts, tgs, ntgs, rs, info, spirv, spirv_bytes, err, errlen, blob);
    // A constant values object names every constant of the program for both stages (ANGLE hands WebGL one object
    // for the vertex and the fragment function), but a stage's module declares only the constants that stage uses,
    // and the translator refuses a name the module does not declare. Retry on a private copy of the constants with
    // such a name dropped, or renamed to the mangled spelling the module declares when that is what it lists. The
    // caller's array and the cache key keep the original constants; at most nconsts retries.
    if (rc && nconsts && consts && err && errlen) {
        char wanted[256];
        if (fc_error_name(err, wanted, sizeof(wanted))) {
            rn_air_const *work = malloc(nconsts * sizeof(*work));
            char **slots = calloc(nconsts, sizeof(*slots));
            if (work && slots) {
                memcpy(work, consts, nconsts * sizeof(*work));
                unsigned wcount = nconsts;
                for (unsigned retry = 0; retry < nconsts; retry++) {
                    char name[256], mangled[288];
                    if (!fc_error_name(err, name, sizeof(name))) break;
                    unsigned named = 0;
                    for (unsigned i = 0; i < wcount; i++)
                        if (work[i].index < 0 && work[i].name && !strcmp(work[i].name, name)) named++;
                    if (!named) break;                       // no by-name constant of that name: the error stands
                    if (fc_mangled_spelling(err, name, mangled, sizeof(mangled))) {
                        unsigned renamed = 0;
                        for (unsigned i = 0; i < wcount; i++)
                            if (work[i].index < 0 && work[i].name && !strcmp(work[i].name, name) && !slots[i]) {
                                slots[i] = malloc(strlen(mangled) + 1);
                                if (slots[i]) { strcpy(slots[i], mangled); work[i].name = slots[i]; renamed++; }
                            }
                        if (!renamed) break;
                        rn_log("AIR %s: function constant %s matched mangled declaration %s", entry, name, mangled);
                    } else {
                        unsigned out = 0;
                        for (unsigned i = 0; i < wcount; i++) {
                            rn_air_const *c = &work[i];
                            if (c->index < 0 && c->name && !strcmp(c->name, name)) { free(slots[i]); continue; }
                            work[out] = *c;
                            slots[out] = slots[i];
                            out++;
                        }
                        memset(slots + out, 0, (nconsts - out) * sizeof(*slots));
                        wcount = out;
                        rn_log("AIR %s: function constant %s ignored: not declared by this function", entry, name);
                    }
                    resources_clear(blob);
                    rc = translate_once((unsigned)stage, bitcode, bytes, entry, wcount ? work : NULL, wcount, tgs, ntgs, rs, info, spirv, spirv_bytes, err, errlen, blob);
                    if (!rc) { if (err && errlen) err[0] = '\0'; break; }
                }
            }
            if (slots) { for (unsigned i = 0; i < nconsts; i++) free(slots[i]); free(slots); }
            free(work);
        }
    }
    if (!rc && info->binding_count > RN_AIR_MAX_BINDINGS) {
        snprintf(err, errlen, "%s reports %u AIR bindings (capacity %u)", entry, info->binding_count, RN_AIR_MAX_BINDINGS);
        g_free(*spirv, *spirv_bytes);
        *spirv = NULL;
        *spirv_bytes = 0;
        rc = 1;
    }
    if (!rc && graphics_resources && !graphics_resources_ok(blob)) {
        snprintf(err, errlen, "invalid graphics constant data");
        g_free(*spirv, *spirv_bytes);
        *spirv = NULL; *spirv_bytes = 0;
        rc = 1;
    }
    if (rc) resources_clear(blob);
    if (!rc) {
        const int has_resources = blob && (blob->data || blob->size || blob->mip_count);
        if (use_memory_cache && (!has_resources || cache_resources))
            memory_cache_store(key, info, *spirv, *spirv_bytes, has_resources ? blob : NULL);
        // The disk cache holds SPIR-V and reflection only.
        if (!has_resources && wdir && (offline_staging || allow_disk_write())) cache_store(wdir, key, info, *spirv, *spirv_bytes);
    }
    if (flight) pthread_mutex_unlock(flight);
    return rc;
}

int rn_air_translate_stage_tg(const char *dir, int stage, const void *bitcode, size_t bytes, const char *entry, const rn_air_const *consts, unsigned nconsts, const rn_air_tg *tgs, unsigned ntgs, rn_air_kernel_info *info, uint32_t **spirv, size_t *spirv_bytes, char *err, size_t errlen) {
    return translate_stage_tg(dir, stage, bitcode, bytes, entry, consts, nconsts, tgs, ntgs, NULL, info, spirv, spirv_bytes, err, errlen, 0, NULL);
}

int rn_air_translate_compute_resources(const char *dir, const void *bitcode, size_t bytes, const char *entry, const rn_air_const *consts, unsigned nconsts, const rn_air_tg *tgs, unsigned ntgs, rn_air_kernel_info *info, uint32_t **spirv, size_t *spirv_bytes, rn_air_compute_resources *blob, char *err, size_t errlen) {
    if (!blob) {
        if (err && errlen) snprintf(err, errlen, "the compute resources have no place for their answer");
        return 1;
    }
    memset(blob, 0, sizeof(*blob));
    return translate_stage_tg(dir, RN_AIR_KERNEL, bitcode, bytes, entry, consts, nconsts, tgs, ntgs, NULL, info, spirv, spirv_bytes, err, errlen, 0, blob);
}

int rn_air_dynamic_library_info(const char *dir, const void *data, size_t size, char *name, size_t namelen, char *err, size_t errlen) {
    if (load(dir, err, errlen)) return -1;
    if (!g_dynamic_library_info || (!g_translate_compute_dynamic && !g_translate_render_dynamic)) {
        snprintf(err, errlen, "the AIR translator does not support native dynamic libraries");
        return -1;
    }
    return g_dynamic_library_info(data, size, name, namelen, err, errlen);
}

static uint64_t hash_links_and_libs(uint64_t h, const rn_air_linked_function *links, unsigned nlinks,
                                    const rn_air_dynamic_library *libs, unsigned nlibs) {
    h = rn_air_hash(h, &nlinks, sizeof(nlinks));
    for (unsigned i = 0; i < nlinks; i++) {
        h = rn_air_hash(h, &links[i].specialized, sizeof(links[i].specialized));
        const char *nm = links[i].name ? links[i].name : "";
        const char *ln = links[i].link_name ? links[i].link_name : "";
        h = rn_air_hash(h, nm, strlen(nm) + 1);
        h = rn_air_hash(h, ln, strlen(ln) + 1);
        h = rn_air_hash(h, &links[i].bytes, sizeof(links[i].bytes));
        if (links[i].bytes && links[i].bitcode) h = rn_air_hash(h, links[i].bitcode, links[i].bytes);
        h = rn_air_hash(h, &links[i].nconsts, sizeof(links[i].nconsts));
        for (uint32_t j = 0; j < links[i].nconsts; j++) {
            h = rn_air_hash(h, &links[i].consts[j].index, sizeof(int32_t));
            if (links[i].consts[j].name) h = rn_air_hash(h, links[i].consts[j].name, strlen(links[i].consts[j].name) + 1);
            h = rn_air_hash(h, &links[i].consts[j].size, sizeof(uint32_t));
            if (links[i].consts[j].size) h = rn_air_hash(h, links[i].consts[j].data, links[i].consts[j].size);
        }
    }
    h = rn_air_hash(h, &nlibs, sizeof(nlibs));
    for (unsigned i = 0; i < nlibs; i++) {
        h = rn_air_hash(h, &libs[i].size, sizeof(libs[i].size));
        if (libs[i].size && libs[i].data) h = rn_air_hash(h, libs[i].data, libs[i].size);
    }
    return h;
}

int rn_air_translate_compute_dynamic(const char *dir, const void *bitcode, size_t bytes, const char *entry,
    const rn_air_const *consts, unsigned nconsts, const rn_air_tg *tgs, unsigned ntgs,
    const rn_air_linked_function *links, unsigned nlinks, const rn_air_dynamic_library *libraries, unsigned nlibraries, rn_air_kernel_info *info,
    uint32_t **spirv, size_t *spirv_bytes, rn_air_compute_resources *blob, char *err, size_t errlen) {
    if (!nlinks && !nlibraries) return rn_air_translate_compute_resources(dir, bitcode, bytes, entry, consts, nconsts,
        tgs, ntgs, info, spirv, spirv_bytes, blob, err, errlen);
    if ((nlinks && !links) || (nlibraries && !libraries) || !blob || !info || !spirv || !spirv_bytes) {
        snprintf(err, errlen, "invalid linked compute translation request");
        return 1;
    }
    memset(blob, 0, sizeof(*blob));
    *spirv = NULL;
    *spirv_bytes = 0;
    if (load(dir, err, errlen)) return 1;
    if (nlibraries ? !g_translate_compute_dynamic : !g_translate_compute_linked) {
        snprintf(err, errlen, "the AIR translator library does not support this compute link request");
        return 1;
    }
    const int use_memory_cache = !getenv("RN_AIR_NO_CACHE") && !getenv("RN_AIR_NO_MEMORY_CACHE");
    uint64_t key = 0;
    if (use_memory_cache) {
        key = cache_key(RN_AIR_KERNEL, bitcode, bytes, entry, consts, nconsts, tgs, ntgs, NULL);
        key = rn_air_hash(key, "CD01", 4);
        key = hash_links_and_libs(key, links, nlinks, libraries, nlibraries);
        if (memory_cache_load(key, info, spirv, spirv_bytes, blob)) return 0;
    }
    // A linked pipeline depends on the definitions, aliases and constants in the descriptor.
    int rc = nlibraries ? g_translate_compute_dynamic(bitcode, bytes, entry, consts, nconsts, tgs, ntgs,
        links, nlinks, libraries, nlibraries, info, spirv, spirv_bytes, blob, err, errlen) :
        g_translate_compute_linked(bitcode, bytes, entry, consts, nconsts, tgs, ntgs, links, nlinks,
            info, spirv, spirv_bytes, blob, err, errlen);
    if (!rc && info->binding_count > RN_AIR_MAX_BINDINGS) {
        snprintf(err, errlen, "%s reports %u AIR bindings (capacity %u)", entry, info->binding_count, RN_AIR_MAX_BINDINGS);
        rc = 1;
    }
    if (!rc && use_memory_cache) {
        memory_cache_store(key, info, *spirv, *spirv_bytes, (blob->size || blob->mip_count) ? blob : NULL);
    }
    if (rc) {
        if (*spirv) g_free(*spirv, *spirv_bytes);
        *spirv = NULL;
        *spirv_bytes = 0;
        resources_clear(blob);
    }
    return rc;
}

int rn_air_translate_compute_linked(const char *dir, const void *bitcode, size_t bytes, const char *entry,
    const rn_air_const *consts, unsigned nconsts, const rn_air_tg *tgs, unsigned ntgs,
    const rn_air_linked_function *links, unsigned nlinks, rn_air_kernel_info *info,
    uint32_t **spirv, size_t *spirv_bytes, rn_air_compute_resources *blob, char *err, size_t errlen) {
    return rn_air_translate_compute_dynamic(dir, bitcode, bytes, entry, consts, nconsts, tgs, ntgs,
        links, nlinks, NULL, 0, info, spirv, spirv_bytes, blob, err, errlen);
}

int rn_air_translate_graphics_stage(const char *dir, int stage, const void *bitcode, size_t bytes, const char *entry,
    const rn_air_const *consts, unsigned nconsts, const rn_air_render_state *rs, rn_air_kernel_info *info,
    uint32_t **spirv, size_t *spirv_bytes, rn_air_compute_resources *out, char *err, size_t errlen) {
    if (out) memset(out, 0, sizeof(*out));
    if (!out || (stage != RN_AIR_VERTEX && stage != RN_AIR_FRAGMENT)) {
        snprintf(err, errlen, "expected a graphics stage and resource output");
        return 1;
    }
    return translate_stage_tg(dir, stage, bitcode, bytes, entry, consts, nconsts, NULL, 0, rs,
                              info, spirv, spirv_bytes, err, errlen, 0, out);
}

int rn_air_translate_stage_fc(const char *dir, int stage, const void *bitcode, size_t bytes, const char *entry, const rn_air_const *consts, unsigned nconsts, rn_air_kernel_info *info, uint32_t **spirv, size_t *spirv_bytes, char *err, size_t errlen) {
    return translate_stage_tg(dir, stage, bitcode, bytes, entry, consts, nconsts, NULL, 0, NULL, info, spirv, spirv_bytes, err, errlen, 0, NULL);
}

int rn_air_translate_stage_rp(const char *dir, int stage, const void *bitcode, size_t bytes, const char *entry, const rn_air_const *consts, unsigned nconsts, const rn_air_tg *tgs, unsigned ntgs, const rn_air_render_state *rs, rn_air_kernel_info *info, uint32_t **spirv, size_t *spirv_bytes, char *err, size_t errlen) {
    return translate_stage_tg(dir, stage, bitcode, bytes, entry, consts, nconsts, tgs, ntgs, rs, info, spirv, spirv_bytes, err, errlen, 0, NULL);
}

int rn_air_stage_for_prewarm(const char *dir, int stage, const void *bitcode, size_t bytes, const char *entry, const rn_air_const *consts, unsigned nconsts, rn_air_kernel_info *info, uint32_t **spirv, size_t *spirv_bytes, char *err, size_t errlen) {
    rn_air_compute_resources resources = {0};
    int rc = translate_stage_tg(dir, stage, bitcode, bytes, entry, consts, nconsts, NULL, 0, NULL,
        info, spirv, spirv_bytes, err, errlen, 1, stage == RN_AIR_KERNEL ? &resources : NULL);
    resources_clear(&resources);
    return rc;
}

int rn_air_translate(const char *dir, const void *bitcode, size_t bytes, const char *entry, rn_air_kernel_info *info, uint32_t **spirv, size_t *spirv_bytes, char *err, size_t errlen) {
    return rn_air_translate_stage(dir, RN_AIR_KERNEL, bitcode, bytes, entry, info, spirv, spirv_bytes, err, errlen);
}

int rn_air_get_inline_layout(const char *dir, const void *bitcode, size_t bytes, const char *entry, const rn_air_const *fcs, unsigned nfcs, unsigned index, rn_air_inline_layout *out, char *err, size_t errlen) {
    if (err && errlen) err[0] = 0;
    if (!out) {
        if (err && errlen) snprintf(err, errlen, "the inline layout has no place for its answer");
        return 1;
    }
    memset(out, 0, sizeof(*out));
    char loadErr[200] = "";
    if (load(dir, loadErr, sizeof(loadErr))) {
        if (err && errlen) snprintf(err, errlen, "%s", loadErr);
        return 1;
    }
    if (!g_inline_layout) {
        if (err && errlen) snprintf(err, errlen, "the AIR translator library has no rn_air_inline_layout_v1 (inline argument layouts)");
        return 1;
    }
    if (!bitcode || !bytes || !entry || (nfcs && !fcs)) {
        if (err && errlen) snprintf(err, errlen, "invalid inline layout request");
        return 1;
    }
    rn_air_inline_layout got;
    memset(&got, 0, sizeof(got));
    const int rc = g_inline_layout(bitcode, bytes, entry, fcs, nfcs, index, &got, err, errlen);
    if (rc) {
        free(got.spans);
        return rc;
    }
    *out = got;
    return 0;
}

int rn_air_has_argument_layout(const char *dir) {
    char err[128] = "";
    if (load(dir, err, sizeof(err))) return 0;
    return g_arg_layout != NULL && g_arg_layout_descs != NULL;
}

int rn_air_get_argument_layout(const char *dir, const void *bitcode, size_t bytes, const char *entry, const rn_air_const *fcs, unsigned nfcs, unsigned index, rn_air_arg_layout *out, char *err, size_t errlen) {
    if (err && errlen) err[0] = 0;
    if (!out) {
        if (err && errlen) snprintf(err, errlen, "argument layout has no output buffer");
        return 1;
    }
    memset(out, 0, sizeof(*out));
    char loadErr[200] = "";
    if (load(dir, loadErr, sizeof(loadErr))) {
        if (err && errlen) snprintf(err, errlen, "%s", loadErr);
        return 1;
    }
    if (!g_arg_layout) {
        if (err && errlen) snprintf(err, errlen, "the AIR translator library has no rn_air_argument_layout_v1");
        return 1;
    }
    if (!bitcode || !bytes || !entry || (nfcs && !fcs)) {
        if (err && errlen) snprintf(err, errlen, "invalid argument layout request");
        return 1;
    }
    rn_air_arg_layout got;
    memset(&got, 0, sizeof(got));
    const int rc = g_arg_layout(bitcode, bytes, entry, fcs, nfcs, index, &got, err, errlen);
    if (rc) {
        free(got.tables);
        free(got.entries);
        return rc;
    }
    *out = got;
    return 0;
}

int rn_air_get_argument_layout_from_descs(const char *dir, const rn_air_arg_desc *descs, unsigned count, rn_air_arg_layout *out, char *err, size_t errlen) {
    if (err && errlen) err[0] = 0;
    if (!out) {
        if (err && errlen) snprintf(err, errlen, "argument layout has no output buffer");
        return 1;
    }
    memset(out, 0, sizeof(*out));
    char loadErr[200] = "";
    if (load(dir, loadErr, sizeof(loadErr))) {
        if (err && errlen) snprintf(err, errlen, "%s", loadErr);
        return 1;
    }
    if (!g_arg_layout_descs) {
        if (err && errlen) snprintf(err, errlen, "the AIR translator library has no rn_air_argument_layout_from_descs_v1");
        return 1;
    }
    if (!descs || !count) {
        if (err && errlen) snprintf(err, errlen, "invalid argument descriptor list");
        return 1;
    }
    rn_air_arg_layout got;
    memset(&got, 0, sizeof(got));
    const int rc = g_arg_layout_descs(descs, count, &got, err, errlen);
    if (rc) {
        free(got.tables);
        free(got.entries);
        return rc;
    }
    *out = got;
    return 0;
}

uint32_t rn_air_texture_handle_flags(const char *dir, uint32_t mtl_pixel_format, uint32_t mtl_texture_type, uint32_t swizzle_packed) {
    char err[128] = "";
    if (load(dir, err, sizeof(err)) || !g_tex_handle_flags) return 0;
    return g_tex_handle_flags(mtl_pixel_format, mtl_texture_type, swizzle_packed);
}

uint32_t rn_air_ycbcr_texture_word(const char *dir, uint32_t mtl_pixel_format, uint32_t swizzle_packed, uint32_t full_range, uint32_t matrix) {
    char err[128] = "";
    if (load(dir, err, sizeof(err)) || !g_ycbcr_tex_word) return 0;
    return g_ycbcr_tex_word(mtl_pixel_format, swizzle_packed, full_range, matrix);
}

int rn_air_is_identity_domain(const char *dir) {
    char err[128] = "";
    if (load(dir, err, sizeof(err))) return 0;
    return g_native_abi_version >= 4;
}

int rn_air_get_identity_constants(const char *dir, rn_air_identity_constants *out) {
    if (!out) return 1;
    memset(out, 0, sizeof(*out));
    char err[128] = "";
    if (load(dir, err, sizeof(err)) || !g_identity_constants) return 1;
    return g_identity_constants(out, sizeof(*out));
}

void rn_air_semantics_version(const char *dir, uint32_t *out_semantics, uint32_t *out_artifact_format) {
    if (out_semantics) *out_semantics = 0;
    if (out_artifact_format) *out_artifact_format = 0;
    char err[128] = "";
    if (load(dir, err, sizeof(err)) || !g_semantics_version) return;
    g_semantics_version(out_semantics, out_artifact_format);
}

uint32_t rn_air_supported_vk_features(const char *dir) {
    char err[128] = "";
    if (load(dir, err, sizeof(err)) || !g_supported_vk_features) return 0;
    return g_supported_vk_features();
}

uint32_t rn_air_sampler_word(const char *dir, uint32_t min_filter, uint32_t mag_filter, uint32_t mip_filter,
    uint32_t addr_s, uint32_t addr_t, uint32_t addr_r, uint32_t pixel_coords, uint32_t border,
    float lod_min, float lod_max, uint32_t compare_op, uint32_t max_anisotropy, uint32_t reduction) {
    char err[128] = "";
    if (load(dir, err, sizeof(err)) || !g_sampler_word) return 0;
    return g_sampler_word(min_filter, mag_filter, mip_filter, addr_s, addr_t, addr_r, pixel_coords, border,
        lod_min, lod_max, compare_op, max_anisotropy, reduction);
}

int rn_air_has_render_pair(const char *dir) {
    char err[128] = "";
    if (load(dir, err, sizeof(err))) return 0;
    return g_translate_pair != NULL;
}

int rn_air_has_render_state(const char *dir) {
    char err[128] = "";
    if (load(dir, err, sizeof(err))) return 0;
    return g_translate_rp != NULL;
}

int rn_air_native_multisample(const char *dir) {
    char err[128] = "";
    if (load(dir, err, sizeof(err))) return 0;
    return g_native_translator && g_native_abi_version >= 3;
}

static uint64_t render_pair_key(
    const void *vs_bc, size_t vs_len, const char *vs_entry, const rn_air_const *vs_c, unsigned vs_nc,
    const void *fs_bc, size_t fs_len, const char *fs_entry, const rn_air_const *fs_c, unsigned fs_nc,
    const rn_air_render_state *rs) {
    uint64_t vh = cache_key(RN_AIR_VERTEX, vs_bc, vs_len, vs_entry, vs_c, vs_nc, NULL, 0, NULL);
    uint64_t fh = cache_key(RN_AIR_FRAGMENT, fs_bc, fs_len, fs_entry, fs_c, fs_nc, NULL, 0, rs);
    static const uint32_t tag = 0x50414952u; // "PAIR"
    uint64_t h = rn_air_hash(RN_AIR_HASH_SEED, &tag, sizeof(tag));
    h = rn_air_hash(h, &vh, sizeof(vh));
    h = rn_air_hash(h, &fh, sizeof(fh));
    return h;
}

int rn_air_translate_render_resources(const char *dir,
    const void *vs_bitcode, size_t vs_bytes, const char *vs_entry, const rn_air_const *vs_consts, unsigned vs_nconsts,
    const void *fs_bitcode, size_t fs_bytes, const char *fs_entry, const rn_air_const *fs_consts, unsigned fs_nconsts,
    const rn_air_render_state *rs,
    const rn_air_linked_function *vs_links, unsigned vs_nlinks,
    const rn_air_linked_function *fs_links, unsigned fs_nlinks,
    const rn_air_dynamic_library *vs_libraries, unsigned vs_nlibraries,
    const rn_air_dynamic_library *fs_libraries, unsigned fs_nlibraries,
    rn_air_kernel_info *vs_info, uint32_t **vs_spirv, size_t *vs_spirv_bytes,
    rn_air_kernel_info *fs_info, uint32_t **fs_spirv, size_t *fs_spirv_bytes,
    rn_air_compute_resources out[2], char *err, size_t errlen) {
    return rn_air_translate_render_resources_vd(dir,
        vs_bitcode, vs_bytes, vs_entry, vs_consts, vs_nconsts,
        fs_bitcode, fs_bytes, fs_entry, fs_consts, fs_nconsts,
        rs, 0, NULL, 0, NULL,
        vs_links, vs_nlinks, fs_links, fs_nlinks,
        vs_libraries, vs_nlibraries, fs_libraries, fs_nlibraries,
        vs_info, vs_spirv, vs_spirv_bytes, fs_info, fs_spirv, fs_spirv_bytes,
        out, err, errlen);
}

int rn_air_translate_render_resources_vd(const char *dir,
    const void *vs_bitcode, size_t vs_bytes, const char *vs_entry, const rn_air_const *vs_consts, unsigned vs_nconsts,
    const void *fs_bitcode, size_t fs_bytes, const char *fs_entry, const rn_air_const *fs_consts, unsigned fs_nconsts,
    const rn_air_render_state *rs,
    unsigned nvattr, const rn_air_vattr_desc *vattrs,
    unsigned nvlayout, const rn_air_vlayout_desc *vlayouts,
    const rn_air_linked_function *vs_links, unsigned vs_nlinks,
    const rn_air_linked_function *fs_links, unsigned fs_nlinks,
    const rn_air_dynamic_library *vs_libraries, unsigned vs_nlibraries,
    const rn_air_dynamic_library *fs_libraries, unsigned fs_nlibraries,
    rn_air_kernel_info *vs_info, uint32_t **vs_spirv, size_t *vs_spirv_bytes,
    rn_air_kernel_info *fs_info, uint32_t **fs_spirv, size_t *fs_spirv_bytes,
    rn_air_compute_resources out[2], char *err, size_t errlen) {
    if (out) memset(out, 0, 2 * sizeof(*out));
    *vs_spirv = *fs_spirv = NULL;
    *vs_spirv_bytes = *fs_spirv_bytes = 0;
    if (load(dir, err, errlen)) return 1;
    const int extended = out && g_render_resources;
    const int linked = vs_nlinks || fs_nlinks || vs_nlibraries || fs_nlibraries || !fs_bitcode;
    if ((vs_nlinks && !vs_links) || (fs_nlinks && !fs_links) ||
        (vs_nlibraries && !vs_libraries) || (fs_nlibraries && !fs_libraries)) {
        snprintf(err, errlen, "missing render links or libraries");
        return 1;
    }
    if (linked && !extended)
        return rn_air_translate_render_linked(dir, vs_bitcode, vs_bytes, vs_entry, vs_consts, vs_nconsts,
            fs_bitcode, fs_bytes, fs_entry, fs_consts, fs_nconsts, rs, vs_links, vs_nlinks, fs_links, fs_nlinks,
            vs_libraries, vs_nlibraries, fs_libraries, fs_nlibraries,
            vs_info, vs_spirv, vs_spirv_bytes, fs_info, fs_spirv, fs_spirv_bytes, err, errlen);
    if (!extended && !g_translate_pair) {
        snprintf(err, errlen, "the AIR translator library has no rn_air_translate_render_pair");
        return 1;
    }
    log_compositor_specialization(vs_entry, vs_consts, vs_nconsts);
    if (fs_bitcode) log_compositor_specialization(fs_entry, fs_consts, fs_nconsts);
    const char *wdir = NULL, *rdir = NULL;
    if (!linked && g_translator_stamp) resolve_cache_dirs(&wdir, &rdir);
    const int use_memory_cache = vs_bitcode && fs_bitcode && !getenv("RN_AIR_NO_CACHE") && !getenv("RN_AIR_NO_MEMORY_CACHE");
    uint64_t kbase = 0, vk = 0, fk = 0;
    if (use_memory_cache || wdir || rdir) {
        kbase = render_pair_key(vs_bitcode, vs_bytes, vs_entry, vs_consts, vs_nconsts,
                                fs_bitcode, fs_bytes, fs_entry, fs_consts, fs_nconsts, rs);
        if (extended) kbase = rn_air_hash(kbase, "GP01", 4);
        if (nvattr || nvlayout) {
            kbase = rn_air_hash(kbase, "VD01", 4);
            kbase = rn_air_hash(kbase, &nvattr, sizeof(nvattr));
            if (nvattr && vattrs) kbase = rn_air_hash(kbase, vattrs, (size_t)nvattr * sizeof(*vattrs));
            kbase = rn_air_hash(kbase, &nvlayout, sizeof(nvlayout));
            if (nvlayout && vlayouts) kbase = rn_air_hash(kbase, vlayouts, (size_t)nvlayout * sizeof(*vlayouts));
        }
        if (linked) {
            kbase = hash_links_and_libs(kbase, vs_links, vs_nlinks, vs_libraries, vs_nlibraries);
            kbase = hash_links_and_libs(kbase, fs_links, fs_nlinks, fs_libraries, fs_nlibraries);
        }
        vk = kbase ^ 1ull;
        fk = kbase ^ 2ull;
        if (use_memory_cache &&
            memory_cache_load(vk, vs_info, vs_spirv, vs_spirv_bytes, extended ? &out[0] : NULL)) {
            if (memory_cache_load(fk, fs_info, fs_spirv, fs_spirv_bytes, extended ? &out[1] : NULL)) return 0;
            if (extended) resources_clear(&out[0]);
            rn_air_free(*vs_spirv, *vs_spirv_bytes);
            *vs_spirv = NULL; *vs_spirv_bytes = 0;
        }
        const char *dirs[2] = {wdir, rdir};
        for (int di = 0; di < 2; di++) {
            if (!dirs[di]) continue;
            if (cache_load(dirs[di], vk, vs_info, vs_spirv, vs_spirv_bytes)) {
                if (cache_load(dirs[di], fk, fs_info, fs_spirv, fs_spirv_bytes)) {
                    if (use_memory_cache) {
                        memory_cache_store(vk, vs_info, *vs_spirv, *vs_spirv_bytes, NULL);
                        memory_cache_store(fk, fs_info, *fs_spirv, *fs_spirv_bytes, NULL);
                    }
                    return 0;
                }
                rn_air_free(*vs_spirv, *vs_spirv_bytes);
                *vs_spirv = NULL; *vs_spirv_bytes = 0;
            }
        }
    }
    pthread_mutex_t *flight = NULL;
    if (use_memory_cache) {
        flight = &g_compile_mu[kbase % (sizeof(g_compile_mu) / sizeof(g_compile_mu[0]))];
        pthread_mutex_lock(flight);
        if (memory_cache_load(vk, vs_info, vs_spirv, vs_spirv_bytes, extended ? &out[0] : NULL)) {
            if (memory_cache_load(fk, fs_info, fs_spirv, fs_spirv_bytes, extended ? &out[1] : NULL)) {
                pthread_mutex_unlock(flight);
                return 0;
            }
            if (extended) resources_clear(&out[0]);
            rn_air_free(*vs_spirv, *vs_spirv_bytes);
            *vs_spirv = NULL; *vs_spirv_bytes = 0;
        }
    }
    if (g_native_abi_version < 3) {
        if (vs_info) { vs_info->required_subgroup_size = 0; vs_info->requires_full_subgroups = 0; }
        if (fs_info) { fs_info->required_subgroup_size = 0; fs_info->requires_full_subgroups = 0; }
    }
    if (g_set_thread_vd) g_set_thread_vd((nvattr && vattrs) ? nvattr : 0, (nvattr && vattrs) ? vattrs : NULL,
                                         (nvlayout && vlayouts) ? nvlayout : 0, (nvlayout && vlayouts) ? vlayouts : NULL);
    int rc = extended ? g_render_resources(vs_bitcode, vs_bytes, vs_entry, vs_consts, vs_nconsts,
        fs_bitcode, fs_bytes, fs_entry, fs_consts, fs_nconsts, rs, vs_links, vs_nlinks, fs_links, fs_nlinks,
        vs_libraries, vs_nlibraries, fs_libraries, fs_nlibraries,
        vs_info, vs_spirv, vs_spirv_bytes, fs_info, fs_spirv, fs_spirv_bytes, out, err, errlen)
        : g_translate_pair(vs_bitcode, vs_bytes, vs_entry, vs_consts, vs_nconsts,
            fs_bitcode, fs_bytes, fs_entry, fs_consts, fs_nconsts, rs,
            vs_info, vs_spirv, vs_spirv_bytes, fs_info, fs_spirv, fs_spirv_bytes, err, errlen);
    if (g_set_thread_vd) g_set_thread_vd(0, NULL, 0, NULL);
    if (!rc && (vs_info->binding_count > RN_AIR_MAX_BINDINGS || (fs_bitcode && fs_info->binding_count > RN_AIR_MAX_BINDINGS))) {
        snprintf(err, errlen, "a render stage reports more than %u AIR bindings", RN_AIR_MAX_BINDINGS);
        rc = 1;
    }
    if (!rc && extended && (!graphics_resources_ok(&out[0]) || !graphics_resources_ok(&out[1]) ||
                            (!fs_bitcode && out[1].size))) {
        snprintf(err, errlen, "invalid render constant data");
        rc = 1;
    }
    if (rc) {
        if (*vs_spirv) g_free(*vs_spirv, *vs_spirv_bytes);
        if (*fs_spirv) g_free(*fs_spirv, *fs_spirv_bytes);
        *vs_spirv = *fs_spirv = NULL;
        *vs_spirv_bytes = *fs_spirv_bytes = 0;
        if (out) { resources_clear(&out[0]); resources_clear(&out[1]); }
    } else {
        const rn_air_compute_resources *vr = extended && out[0].size ? &out[0] : NULL;
        const rn_air_compute_resources *fr = extended && out[1].size ? &out[1] : NULL;
        if (use_memory_cache) {
            memory_cache_store(vk, vs_info, *vs_spirv, *vs_spirv_bytes, vr);
            memory_cache_store(fk, fs_info, *fs_spirv, *fs_spirv_bytes, fr);
        }
        // Disk entries cannot represent either payload. Never publish half a pair.
        if (!vr && !fr && wdir && allow_disk_write()) {
            cache_store(wdir, vk, vs_info, *vs_spirv, *vs_spirv_bytes);
            cache_store(wdir, fk, fs_info, *fs_spirv, *fs_spirv_bytes);
        }
    }
    if (flight) pthread_mutex_unlock(flight);
    return rc;
}

int rn_air_translate_render_pair(const char *dir,
    const void *vs_bitcode, size_t vs_bytes, const char *vs_entry, const rn_air_const *vs_consts, unsigned vs_nconsts,
    const void *fs_bitcode, size_t fs_bytes, const char *fs_entry, const rn_air_const *fs_consts, unsigned fs_nconsts,
    const rn_air_render_state *rs,
    rn_air_kernel_info *vs_info, uint32_t **vs_spirv, size_t *vs_spirv_bytes,
    rn_air_kernel_info *fs_info, uint32_t **fs_spirv, size_t *fs_spirv_bytes,
    char *err, size_t errlen) {
    return rn_air_translate_render_resources(dir, vs_bitcode, vs_bytes, vs_entry, vs_consts, vs_nconsts,
        fs_bitcode, fs_bytes, fs_entry, fs_consts, fs_nconsts, rs, NULL, 0, NULL, 0, NULL, 0, NULL, 0,
        vs_info, vs_spirv, vs_spirv_bytes, fs_info, fs_spirv, fs_spirv_bytes, NULL, err, errlen);
}

int rn_air_translate_render_dynamic(const char *dir,
    const void *vs_bitcode, size_t vs_bytes, const char *vs_entry, const rn_air_const *vs_consts, unsigned vs_nconsts,
    const void *fs_bitcode, size_t fs_bytes, const char *fs_entry, const rn_air_const *fs_consts, unsigned fs_nconsts,
    const rn_air_render_state *rs, const rn_air_dynamic_library *vs_libraries, unsigned vs_nlibraries,
    const rn_air_dynamic_library *fs_libraries, unsigned fs_nlibraries,
    rn_air_kernel_info *vs_info, uint32_t **vs_spirv, size_t *vs_spirv_bytes,
    rn_air_kernel_info *fs_info, uint32_t **fs_spirv, size_t *fs_spirv_bytes, char *err, size_t errlen) {
    *vs_spirv = *fs_spirv = NULL;
    *vs_spirv_bytes = *fs_spirv_bytes = 0;
    if (load(dir, err, errlen)) return 1;
    if (!g_translate_render_dynamic) {
        snprintf(err, errlen, "the AIR translator does not support render dynamic libraries");
        return 1;
    }
    const int use_memory_cache = !getenv("RN_AIR_NO_CACHE") && !getenv("RN_AIR_NO_MEMORY_CACHE") && vs_bitcode && fs_bitcode;
    uint64_t vk = 0, fk = 0;
    if (use_memory_cache) {
        uint64_t kbase = render_pair_key(vs_bitcode, vs_bytes, vs_entry, vs_consts, vs_nconsts,
                                         fs_bitcode, fs_bytes, fs_entry, fs_consts, fs_nconsts, rs);
        kbase = rn_air_hash(kbase, "RD01", 4);
        kbase = hash_links_and_libs(kbase, NULL, 0, vs_libraries, vs_nlibraries);
        kbase = hash_links_and_libs(kbase, NULL, 0, fs_libraries, fs_nlibraries);
        vk = kbase ^ 1ull;
        fk = kbase ^ 2ull;
        if (memory_cache_load(vk, vs_info, vs_spirv, vs_spirv_bytes, NULL)) {
            if (memory_cache_load(fk, fs_info, fs_spirv, fs_spirv_bytes, NULL)) return 0;
            rn_air_free(*vs_spirv, *vs_spirv_bytes);
            *vs_spirv = NULL; *vs_spirv_bytes = 0;
        }
    }
    int status = g_translate_render_dynamic(vs_bitcode, vs_bytes, vs_entry, vs_consts, vs_nconsts,
        fs_bitcode, fs_bytes, fs_entry, fs_consts, fs_nconsts, rs, vs_libraries, vs_nlibraries, fs_libraries, fs_nlibraries,
        vs_info, vs_spirv, vs_spirv_bytes, fs_info, fs_spirv, fs_spirv_bytes, err, errlen);
    if (!status && vs_info->binding_count <= RN_AIR_MAX_BINDINGS && fs_info->binding_count <= RN_AIR_MAX_BINDINGS) {
        if (use_memory_cache) {
            memory_cache_store(vk, vs_info, *vs_spirv, *vs_spirv_bytes, NULL);
            memory_cache_store(fk, fs_info, *fs_spirv, *fs_spirv_bytes, NULL);
        }
        return 0;
    }
    if (!status) snprintf(err, errlen, "a render stage reports more than %u AIR bindings", RN_AIR_MAX_BINDINGS);
    if (*vs_spirv) g_free(*vs_spirv, *vs_spirv_bytes);
    if (*fs_spirv) g_free(*fs_spirv, *fs_spirv_bytes);
    *vs_spirv = *fs_spirv = NULL;
    *vs_spirv_bytes = *fs_spirv_bytes = 0;
    return 1;
}

int rn_air_has_render_linked(const char *dir) {
    char err[64];
    if (load(dir, err, sizeof(err))) return 0;
    return g_translate_render_linked != NULL;
}

int rn_air_translate_render_linked(const char *dir,
    const void *vs_bitcode, size_t vs_bytes, const char *vs_entry, const rn_air_const *vs_consts, unsigned vs_nconsts,
    const void *fs_bitcode, size_t fs_bytes, const char *fs_entry, const rn_air_const *fs_consts, unsigned fs_nconsts,
    const rn_air_render_state *rs,
    const rn_air_linked_function *vs_links, unsigned vs_nlinks,
    const rn_air_linked_function *fs_links, unsigned fs_nlinks,
    const rn_air_dynamic_library *vs_libraries, unsigned vs_nlibraries,
    const rn_air_dynamic_library *fs_libraries, unsigned fs_nlibraries,
    rn_air_kernel_info *vs_info, uint32_t **vs_spirv, size_t *vs_spirv_bytes,
    rn_air_kernel_info *fs_info, uint32_t **fs_spirv, size_t *fs_spirv_bytes, char *err, size_t errlen) {
    *vs_spirv = *fs_spirv = NULL;
    *vs_spirv_bytes = *fs_spirv_bytes = 0;
    if (!vs_nlinks && !fs_nlinks) {
        return rn_air_translate_render_dynamic(dir, vs_bitcode, vs_bytes, vs_entry, vs_consts, vs_nconsts,
            fs_bitcode, fs_bytes, fs_entry, fs_consts, fs_nconsts, rs,
            vs_libraries, vs_nlibraries, fs_libraries, fs_nlibraries,
            vs_info, vs_spirv, vs_spirv_bytes, fs_info, fs_spirv, fs_spirv_bytes, err, errlen);
    }
    if (load(dir, err, errlen)) return 1;
    if (!g_translate_render_linked) {
        snprintf(err, errlen, "the AIR translator does not support render linked functions");
        return 1;
    }
    const int use_memory_cache = !getenv("RN_AIR_NO_CACHE") && !getenv("RN_AIR_NO_MEMORY_CACHE") && vs_bitcode;
    uint64_t vk = 0, fk = 0;
    if (use_memory_cache) {
        uint64_t kbase = fs_bitcode
            ? render_pair_key(vs_bitcode, vs_bytes, vs_entry, vs_consts, vs_nconsts,
                              fs_bitcode, fs_bytes, fs_entry, fs_consts, fs_nconsts, rs)
            : cache_key(RN_AIR_VERTEX, vs_bitcode, vs_bytes, vs_entry, vs_consts, vs_nconsts, NULL, 0, rs);
        kbase = rn_air_hash(kbase, "RL01", 4);
        kbase = hash_links_and_libs(kbase, vs_links, vs_nlinks, vs_libraries, vs_nlibraries);
        kbase = hash_links_and_libs(kbase, fs_links, fs_nlinks, fs_libraries, fs_nlibraries);
        vk = kbase ^ 1ull;
        fk = kbase ^ 2ull;
        if (memory_cache_load(vk, vs_info, vs_spirv, vs_spirv_bytes, NULL)) {
            if (!fs_bitcode || memory_cache_load(fk, fs_info, fs_spirv, fs_spirv_bytes, NULL)) return 0;
            rn_air_free(*vs_spirv, *vs_spirv_bytes);
            *vs_spirv = NULL; *vs_spirv_bytes = 0;
        }
    }
    int status = g_translate_render_linked(vs_bitcode, vs_bytes, vs_entry, vs_consts, vs_nconsts,
        fs_bitcode, fs_bytes, fs_entry, fs_consts, fs_nconsts, rs,
        vs_links, vs_nlinks, fs_links, fs_nlinks,
        vs_libraries, vs_nlibraries, fs_libraries, fs_nlibraries,
        vs_info, vs_spirv, vs_spirv_bytes, fs_info, fs_spirv, fs_spirv_bytes, err, errlen);
    if (!status && vs_info->binding_count <= RN_AIR_MAX_BINDINGS &&
        (!fs_bitcode || fs_info->binding_count <= RN_AIR_MAX_BINDINGS)) {
        if (use_memory_cache) {
            memory_cache_store(vk, vs_info, *vs_spirv, *vs_spirv_bytes, NULL);
            if (fs_bitcode && *fs_spirv) memory_cache_store(fk, fs_info, *fs_spirv, *fs_spirv_bytes, NULL);
        }
        return 0;
    }
    if (!status) snprintf(err, errlen, "a render stage reports more than %u AIR bindings", RN_AIR_MAX_BINDINGS);
    if (*vs_spirv) g_free(*vs_spirv, *vs_spirv_bytes);
    if (*fs_spirv) g_free(*fs_spirv, *fs_spirv_bytes);
    *vs_spirv = *fs_spirv = NULL;
    *vs_spirv_bytes = *fs_spirv_bytes = 0;
    return 1;
}

static int rn_air_same_link(const rn_air_linked_function *a, const rn_air_linked_function *b) {
    if (a->bytes != b->bytes || a->nconsts != b->nconsts) return 0;
    if ((a->specialized & RN_AIR_LINK_SPECIALIZED) != (b->specialized & RN_AIR_LINK_SPECIALIZED)) return 0;
    const char *an = a->name ? a->name : "", *bn = b->name ? b->name : "";
    const char *aa = a->link_name ? a->link_name : "", *ba = b->link_name ? b->link_name : "";
    if (strcmp(an, bn) || strcmp(aa, ba)) return 0;
    if (a->bytes && a->bitcode != b->bitcode && memcmp(a->bitcode, b->bitcode, a->bytes)) return 0;
    for (uint32_t i = 0; i < a->nconsts; i++) {
        if (a->consts[i].index != b->consts[i].index || a->consts[i].size != b->consts[i].size) return 0;
        const char *acn = a->consts[i].name ? a->consts[i].name : "", *bcn = b->consts[i].name ? b->consts[i].name : "";
        if (strcmp(acn, bcn)) return 0;
        if (a->consts[i].size && memcmp(a->consts[i].data, b->consts[i].data, a->consts[i].size)) return 0;
    }
    return 1;
}

int rn_air_function_table_handles(const char *dir, const rn_air_linked_function *links, unsigned nlinks,
    uint32_t *out_words, char *err, size_t errlen) {
    if (!nlinks) return 0;
    if (!links || !out_words) {
        if (err && errlen) snprintf(err, errlen, "invalid function table handle query");
        return 1;
    }
    char lerr[64] = "";
    if (!load(dir, lerr, sizeof(lerr)) && g_func_table_handles)
        return g_func_table_handles(links, nlinks, out_words, err, errlen);
    // Exact local equivalent of m2v::pipeline::table::handles when running without the new translator export.
    uint32_t next_word = 2;
    for (unsigned i = 0; i < nlinks; i++) out_words[i] = 0;
    for (unsigned i = 0; i < nlinks; i++) {
        if (links[i].specialized & RN_AIR_LINK_PRIVATE) continue;
        uint32_t word = 0;
        for (unsigned j = 0; j < i; j++) {
            if (!(links[j].specialized & RN_AIR_LINK_PRIVATE) && rn_air_same_link(&links[j], &links[i])) {
                word = out_words[j];
                break;
            }
        }
        if (!word) word = next_word++;
        out_words[i] = word;
    }
    return 0;
}

int rn_air_has_tessellation_pipeline(const char *dir) {
    char err[64];
    if (load(dir, err, sizeof(err))) return 0;
    return g_translate_tess != NULL;
}

int rn_air_translate_tessellation_pipeline(const char *dir, const rn_air_stage_input *vs, const rn_air_stage_input *fs,
    const rn_air_render_state *rs, const rn_air_tess_desc *tess, rn_air_tess_result *out, char *err, size_t errlen) {
    if (out) memset(out, 0, sizeof(*out));
    if (load(dir, err, errlen)) return 1;
    if (!g_translate_tess) {
        if (err && errlen) snprintf(err, errlen, "the AIR translator does not support tessellation pipelines");
        return 1;
    }
    return g_translate_tess(vs, fs, rs, tess, out, err, errlen);
}

int rn_air_has_mesh_pipeline(const char *dir) {
    char err[64];
    if (load(dir, err, sizeof(err))) return 0;
    return g_translate_mesh != NULL;
}

int rn_air_translate_mesh_pipeline(const char *dir, const rn_air_stage_input *os, const rn_air_stage_input *ms,
    const rn_air_stage_input *fs, const rn_air_render_state *rs, const rn_air_mesh_desc *mesh,
    rn_air_mesh_result *out, char *err, size_t errlen) {
    if (out) memset(out, 0, sizeof(*out));
    if (load(dir, err, errlen)) return 1;
    if (!g_translate_mesh) {
        if (err && errlen) snprintf(err, errlen, "the AIR translator does not support mesh/object pipelines");
        return 1;
    }
    return g_translate_mesh(os, ms, fs, rs, mesh, out, err, errlen);
}

int rn_air_has_tile_pipeline(const char *dir) {
    char err[64];
    if (load(dir, err, sizeof(err))) return 0;
    return g_translate_tile != NULL;
}

int rn_air_translate_tile_pipeline(const char *dir, const rn_air_stage_input *tile, const rn_air_tile_desc *desc,
    rn_air_tile_result *out, char *err, size_t errlen) {
    if (out) memset(out, 0, sizeof(*out));
    if (load(dir, err, errlen)) return 1;
    if (!g_translate_tile) {
        if (err && errlen) snprintf(err, errlen, "the AIR translator does not support tile render pipelines");
        return 1;
    }
    return g_translate_tile(tile, desc, out, err, errlen);
}

void rn_air_free(uint32_t *spirv, size_t bytes) {
    if (forget(spirv)) { free(spirv); return; }
    if (g_free) g_free(spirv, bytes);
}

// The descriptors a module reads (see rn_air.h).
//
// A module is a stream of instructions: the first word of one is its length in words (the upper half) and its opcode (the lower half), and the rest are its operands. The
// descriptor variables, their types, decorations and names precede the first function in a Vulkan module.
#define RN_SPIRV_OP_FUNCTION 54
#define RN_SPIRV_OP_NAME 5
#define RN_SPIRV_OP_TYPE_INT 21
#define RN_SPIRV_OP_TYPE_VECTOR 23
#define RN_SPIRV_OP_DECORATE 71
#define RN_SPIRV_OP_TYPE_ARRAY 28
#define RN_SPIRV_OP_TYPE_POINTER 32
#define RN_SPIRV_OP_TYPE_RUNTIME_ARRAY 29
#define RN_SPIRV_OP_CONSTANT 43
#define RN_SPIRV_OP_VARIABLE 59
#define RN_SPIRV_DECORATION_LOCATION 30
#define RN_SPIRV_DECORATION_BINDING 33
#define RN_SPIRV_DECORATION_INPUT_ATTACHMENT_INDEX 43
#define RN_SPIRV_DECORATION_DESCRIPTOR_SET 34
#define RN_SPIRV_SC_UNIFORM_CONSTANT 0          // the images and the samplers
#define RN_SPIRV_SC_INPUT 1                     // shader stage inputs
#define RN_SPIRV_SC_UNIFORM 2                  // the uniform buffers
#define RN_SPIRV_SC_STORAGE_BUFFER 12          // the storage buffers

// Return the end of the global declarations, or zero if their framing or a required operand is invalid.
static size_t spirv_global_words(const uint32_t *spirv, size_t bytes) {
    if (!spirv || bytes < 20 || bytes % 4 || spirv[0] != 0x07230203u) return 0;
    const size_t words = bytes / 4;
    for (size_t i = 5; i < words;) {
        const unsigned count = spirv[i] >> 16;
        if (!count || count > words - i) return 0;
        switch (spirv[i] & 0xffff) {
        case RN_SPIRV_OP_FUNCTION:
            return count == 5 ? i : 0;
        case RN_SPIRV_OP_TYPE_POINTER:
        case RN_SPIRV_OP_TYPE_ARRAY:
        case RN_SPIRV_OP_TYPE_INT:
        case RN_SPIRV_OP_TYPE_VECTOR:
        case RN_SPIRV_OP_VARIABLE:
        case RN_SPIRV_OP_CONSTANT:
            if (count < 4) return 0;
            break;
        case RN_SPIRV_OP_DECORATE:
            if (count < 3) return 0;
            if (count == 3 && (spirv[i + 2] == RN_SPIRV_DECORATION_LOCATION ||
                               spirv[i + 2] == RN_SPIRV_DECORATION_BINDING ||
                               spirv[i + 2] == RN_SPIRV_DECORATION_DESCRIPTOR_SET ||
                               spirv[i + 2] == RN_SPIRV_DECORATION_INPUT_ATTACHMENT_INDEX)) return 0;
            break;
        case RN_SPIRV_OP_TYPE_RUNTIME_ARRAY:
        case RN_SPIRV_OP_NAME:
            if (count < 3) return 0;
            break;
        }
        i += count;
    }
    return words;
}

// The first instruction of the module with this opcode whose result (or target) is this id, or NULL. The id sits at the given word of the instruction.
static const uint32_t *spirv_find(const uint32_t *spirv, size_t words, unsigned op, unsigned idpos, uint32_t id) {
    for (size_t i = 5; i + idpos < words;) {
        const uint32_t word = spirv[i];
        const unsigned count = word >> 16;
        if (!count || i + count > words) break;
        if ((word & 0xffff) == op && idpos < count && spirv[i + idpos] == id) return &spirv[i];
        i += count;
    }
    return NULL;
}

// The value of a decoration of an id (Decoration DescriptorSet or Binding), or (uint32_t)-1 when the id has no such decoration.
static uint32_t spirv_decoration(const uint32_t *spirv, size_t words, uint32_t id, unsigned decoration) {
    for (size_t i = 5; i + 3 < words;) {
        const uint32_t word = spirv[i];
        const unsigned count = word >> 16;
        if (!count || i + count > words) break;
        if ((word & 0xffff) == RN_SPIRV_OP_DECORATE && count >= 4 && spirv[i + 1] == id && spirv[i + 2] == decoration) return spirv[i + 3];
        i += count;
    }
    return (uint32_t)-1;
}

// How many descriptors a variable holds: one, or the length of the array it is, or 0 when the array has no fixed length.
static uint32_t spirv_count(const uint32_t *spirv, size_t words, uint32_t pointee) {
    const uint32_t *arr = spirv_find(spirv, words, RN_SPIRV_OP_TYPE_ARRAY, 1, pointee);
    if (arr) {
        const uint32_t *c = spirv_find(spirv, words, RN_SPIRV_OP_CONSTANT, 2, arr[3]);    // the length of an array is a constant
        return c ? c[3] : 0;
    }
    if (spirv_find(spirv, words, RN_SPIRV_OP_TYPE_RUNTIME_ARRAY, 1, pointee)) return 0;  // an array without a length: the heap of the translator
    return 1;
}

unsigned rn_air_spirv_descriptors(const uint32_t *spirv, size_t bytes, rn_air_descriptor *out, unsigned max) {
    const size_t words = spirv_global_words(spirv, bytes);
    if (!words) return (unsigned)-1;
    const uint32_t bound = spirv[3];
    // Fast single-pass O(N) ID-indexed descriptor extraction when bound is reasonable.
    if (bound > 0 && bound <= 65536u) {
        typedef struct {
            uint32_t set, binding, inputIdx, pointee, arrLenId, constVal;
            uint8_t flags; // bit 0: isPointer, bit 1: isArray, bit 2: isRuntimeArray, bit 3: isConst
        } spirv_id_info;
        spirv_id_info *tbl = malloc((size_t)bound * sizeof(*tbl));
        if (tbl) {
            for (uint32_t k = 0; k < bound; k++) {
                tbl[k].set = (uint32_t)-1;
                tbl[k].binding = (uint32_t)-1;
                tbl[k].inputIdx = (uint32_t)-1;
                tbl[k].pointee = 0;
                tbl[k].arrLenId = 0;
                tbl[k].constVal = 0;
                tbl[k].flags = 0;
            }
            for (size_t i = 5; i < words;) {
                const uint32_t word = spirv[i];
                const unsigned count = word >> 16, op = word & 0xffff;
                if (!count || i + count > words) break;
                if (op == RN_SPIRV_OP_DECORATE && count >= 4 && spirv[i + 1] < bound) {
                    const uint32_t id = spirv[i + 1], dec = spirv[i + 2], val = spirv[i + 3];
                    if (dec == RN_SPIRV_DECORATION_DESCRIPTOR_SET && tbl[id].set == (uint32_t)-1) tbl[id].set = val;
                    else if (dec == RN_SPIRV_DECORATION_BINDING && tbl[id].binding == (uint32_t)-1) tbl[id].binding = val;
                    else if (dec == RN_SPIRV_DECORATION_INPUT_ATTACHMENT_INDEX && tbl[id].inputIdx == (uint32_t)-1) tbl[id].inputIdx = val;
                } else if (op == RN_SPIRV_OP_TYPE_POINTER && count >= 4 && spirv[i + 1] < bound && !(tbl[spirv[i + 1]].flags & 1u)) {
                    tbl[spirv[i + 1]].pointee = spirv[i + 3];
                    tbl[spirv[i + 1]].flags |= 1u;
                } else if (op == RN_SPIRV_OP_TYPE_ARRAY && count >= 4 && spirv[i + 1] < bound && !(tbl[spirv[i + 1]].flags & 2u)) {
                    tbl[spirv[i + 1]].arrLenId = spirv[i + 3];
                    tbl[spirv[i + 1]].flags |= 2u;
                } else if (op == RN_SPIRV_OP_TYPE_RUNTIME_ARRAY && count >= 3 && spirv[i + 1] < bound) {
                    tbl[spirv[i + 1]].flags |= 4u;
                } else if (op == RN_SPIRV_OP_CONSTANT && count >= 4 && spirv[i + 2] < bound && !(tbl[spirv[i + 2]].flags & 8u)) {
                    tbl[spirv[i + 2]].constVal = spirv[i + 3];
                    tbl[spirv[i + 2]].flags |= 8u;
                }
                i += count;
            }
            unsigned n = 0;
            for (size_t i = 5; i + 3 < words;) {
                const uint32_t word = spirv[i];
                const unsigned count = word >> 16;
                if (!count || i + count > words) break;
                if ((word & 0xffff) == RN_SPIRV_OP_VARIABLE && count >= 4) {
                    const uint32_t type = spirv[i + 1], id = spirv[i + 2], sc = spirv[i + 3];
                    if ((sc == RN_SPIRV_SC_UNIFORM_CONSTANT || sc == RN_SPIRV_SC_UNIFORM || sc == RN_SPIRV_SC_STORAGE_BUFFER) &&
                        type < bound && id < bound && (tbl[type].flags & 1u) &&
                        tbl[id].set != (uint32_t)-1 && tbl[id].binding != (uint32_t)-1) {
                        if (n >= max) { free(tbl); return (unsigned)-1; }
                        const uint32_t pointee = tbl[type].pointee;
                        uint32_t descCount = 1;
                        if (pointee < bound) {
                            if (tbl[pointee].flags & 2u) {
                                const uint32_t lid = tbl[pointee].arrLenId;
                                descCount = (lid < bound && (tbl[lid].flags & 8u)) ? tbl[lid].constVal : 0;
                            } else if (tbl[pointee].flags & 4u) {
                                descCount = 0;
                            }
                        }
                        out[n].set = tbl[id].set;
                        out[n].binding = tbl[id].binding;
                        out[n].count = descCount;
                        out[n].storage_class = sc;
                        out[n].input_attachment_index = tbl[id].set == 3 ? tbl[id].inputIdx : (uint32_t)-1;
                        n++;
                    }
                }
                i += count;
            }
            free(tbl);
            return n;
        }
    }
    unsigned n = 0;
    for (size_t i = 5; i + 3 < words;) {
        const uint32_t word = spirv[i];
        const unsigned count = word >> 16;
        if (!count || i + count > words) break;
        // OpVariable: the type, the result, the storage class
        if ((word & 0xffff) == RN_SPIRV_OP_VARIABLE && count >= 4) {
            const uint32_t type = spirv[i + 1], id = spirv[i + 2], sc = spirv[i + 3];
            if (sc == RN_SPIRV_SC_UNIFORM_CONSTANT || sc == RN_SPIRV_SC_UNIFORM || sc == RN_SPIRV_SC_STORAGE_BUFFER) {
                const uint32_t *ptr = spirv_find(spirv, words, RN_SPIRV_OP_TYPE_POINTER, 1, type);
                const uint32_t set = spirv_decoration(spirv, words, id, RN_SPIRV_DECORATION_DESCRIPTOR_SET);
                const uint32_t binding = spirv_decoration(spirv, words, id, RN_SPIRV_DECORATION_BINDING);
                if (ptr && set != (uint32_t)-1 && binding != (uint32_t)-1) {
                    if (n >= max) return (unsigned)-1;
                    out[n].set = set;
                    out[n].binding = binding;
                    out[n].count = spirv_count(spirv, words, ptr[3]);
                    out[n].storage_class = sc;
                    out[n].input_attachment_index = set == 3 ? spirv_decoration(spirv, words, id, RN_SPIRV_DECORATION_INPUT_ATTACHMENT_INDEX) : (uint32_t)-1;
                    n++;
                }
            }
        }
        i += count;
    }
    return n;
}

// The samplers of the depth comparisons (see rn_air.h). Unlike the descriptor list this walks the function bodies too.
#define RN_SPIRV_OP_FUNCTION_PARAMETER 55
#define RN_SPIRV_OP_FUNCTION_CALL 57
#define RN_SPIRV_OP_LOAD 61
#define RN_SPIRV_OP_ACCESS_CHAIN 65
#define RN_SPIRV_OP_IN_BOUNDS_ACCESS_CHAIN 66
#define RN_SPIRV_OP_COPY_OBJECT 83
#define RN_SPIRV_OP_SAMPLED_IMAGE 86
// OpImageSample[Proj]Dref{Implicit,Explicit}Lod, OpImageDrefGather and their sparse forms: the sampled image is the third word after the opcode word.
static int spirv_is_dref(unsigned op) {
    return op == 89 || op == 90 || op == 93 || op == 94 || op == 97 || op == 307 || op == 308 || op == 311 || op == 312 || op == 315;
}
typedef struct {
    const uint32_t *spirv;
    size_t words;
    uint32_t bound;
    uint32_t *src;       // per id: the id its value comes from (the pointer of a load, the base of an access chain, the operand of a copy, the sampler of a sampled image)
    uint32_t *fn;        // per function parameter: the function it belongs to
    uint32_t *idx;       // per function parameter: its position
    uint8_t *kind;       // per id: 1 a variable, 2 a function parameter
    rn_air_descriptor *out;
    unsigned n, max;
} spirv_compare_scan;
// Follows a sampler value back to its variable(s) and records them. 0: it cannot be traced, or there are more than max.
static int spirv_trace_sampler(spirv_compare_scan *c, uint32_t id, unsigned depth) {
    for (unsigned steps = 0; steps < 64; steps++) {
        if (!id || id >= c->bound) return 0;
        if (c->kind[id] == 1) {
            const uint32_t set = spirv_decoration(c->spirv, c->words, id, RN_SPIRV_DECORATION_DESCRIPTOR_SET);
            const uint32_t binding = spirv_decoration(c->spirv, c->words, id, RN_SPIRV_DECORATION_BINDING);
            if (set == (uint32_t)-1 || binding == (uint32_t)-1) return 0;
            for (unsigned k = 0; k < c->n; k++) if (c->out[k].set == set && c->out[k].binding == binding) return 1;
            if (c->n >= c->max) return 0;
            c->out[c->n++] = (rn_air_descriptor){set, binding, 1, (uint32_t)-1, RN_SPIRV_SC_UNIFORM_CONSTANT};
            return 1;
        }
        if (c->kind[id] == 2) {                      // a parameter: every call of its function passes a sampler that must be traced
            if (depth >= 8) return 0;
            for (size_t i = 5; i < c->words;) {
                const unsigned count = c->spirv[i] >> 16;
                if ((c->spirv[i] & 0xffff) == RN_SPIRV_OP_FUNCTION_CALL && count >= 4 && c->spirv[i + 3] == c->fn[id]) {
                    if (c->idx[id] >= count - 4 || !spirv_trace_sampler(c, c->spirv[i + 4 + c->idx[id]], depth + 1)) return 0;
                }
                i += count;
            }
            return 1;
        }
        id = c->src[id];
    }
    return 0;
}
unsigned rn_air_spirv_compare_samplers(const uint32_t *spirv, size_t bytes, rn_air_descriptor *out, unsigned max) {
    if (!spirv || bytes < 20 || bytes % 4 || spirv[0] != 0x07230203u) return (unsigned)-1;
    const size_t words = bytes / 4;
    const uint32_t bound = spirv[3];
    if (!bound || bound > 0x400000u) return (unsigned)-1;        // SPIR-V's own limit on the id bound
    int dref = 0;
    for (size_t i = 5; i < words;) {                             // framing first: nothing below reads past an instruction
        const unsigned count = spirv[i] >> 16;
        if (!count || count > words - i) return (unsigned)-1;
        if (spirv_is_dref(spirv[i] & 0xffff)) { if (count < 4) return (unsigned)-1; dref = 1; }
        i += count;
    }
    if (!dref) return 0;
    spirv_compare_scan c = {.spirv = spirv, .words = words, .bound = bound, .out = out, .max = max};
    c.src = calloc(bound, sizeof(*c.src)); c.fn = calloc(bound, sizeof(*c.fn)); c.idx = calloc(bound, sizeof(*c.idx)); c.kind = calloc(bound, 1);
    int ok = c.src && c.fn && c.idx && c.kind;
    uint32_t function = 0, param = 0;
    for (size_t i = 5; ok && i < words;) {
        const unsigned count = spirv[i] >> 16, op = spirv[i] & 0xffff;
        const uint32_t result = count >= 3 ? spirv[i + 2] : 0;
        switch (op) {
        case RN_SPIRV_OP_FUNCTION: if (count >= 3) { function = result; param = 0; } break;
        case RN_SPIRV_OP_FUNCTION_PARAMETER: if (count >= 3 && result < bound) { c.kind[result] = 2; c.fn[result] = function; c.idx[result] = param++; } break;
        case RN_SPIRV_OP_VARIABLE: if (count >= 4 && result < bound) c.kind[result] = 1; break;
        case RN_SPIRV_OP_LOAD: case RN_SPIRV_OP_ACCESS_CHAIN: case RN_SPIRV_OP_IN_BOUNDS_ACCESS_CHAIN: case RN_SPIRV_OP_COPY_OBJECT:
            if (count >= 4 && result < bound) c.src[result] = spirv[i + 3];
            break;
        case RN_SPIRV_OP_SAMPLED_IMAGE: if (count >= 5 && result < bound) c.src[result] = spirv[i + 4]; break;
        default: break;
        }
        i += count;
    }
    for (size_t i = 5; ok && i < words;) {
        const unsigned count = spirv[i] >> 16;
        if (spirv_is_dref(spirv[i] & 0xffff)) ok = spirv_trace_sampler(&c, spirv[i + 3], 0);
        i += count;
    }
    free(c.src); free(c.fn); free(c.idx); free(c.kind);
    return ok ? c.n : (unsigned)-1;
}

uint32_t rn_air_spirv_vertex_int_locations(const uint32_t *spirv, size_t bytes) {
    const size_t words = spirv_global_words(spirv, bytes);
    uint32_t mask = 0;
    for (size_t i = 5; i + 3 < words;) {
        const uint32_t word = spirv[i];
        const unsigned count = word >> 16;
        if (!count || i + count > words) break;
        if ((word & 0xffff) == RN_SPIRV_OP_VARIABLE && count >= 4 && spirv[i + 3] == RN_SPIRV_SC_INPUT) {
            const uint32_t type = spirv[i + 1], id = spirv[i + 2];
            const uint32_t loc = spirv_decoration(spirv, words, id, RN_SPIRV_DECORATION_LOCATION);
            if (loc < 32) {
                const uint32_t *ptr = spirv_find(spirv, words, RN_SPIRV_OP_TYPE_POINTER, 1, type);
                if (ptr && (ptr[0] >> 16) >= 4) {
                    uint32_t elem = ptr[3];
                    const uint32_t *vec = spirv_find(spirv, words, RN_SPIRV_OP_TYPE_VECTOR, 1, elem);
                    if (vec && (vec[0] >> 16) >= 3) elem = vec[2];
                    if (spirv_find(spirv, words, RN_SPIRV_OP_TYPE_INT, 1, elem)) mask |= 1u << loc;
                }
            }
        }
        i += count;
    }
    return mask;
}

int rn_air_spirv_binding_name(const uint32_t *spirv, size_t bytes, uint32_t set, uint32_t binding, char *out, size_t out_cap) {
    if (!out || !out_cap) return 0;
    out[0] = '\0';
    const size_t words = spirv_global_words(spirv, bytes);
    uint32_t target_id = 0;
    for (size_t i = 5; i + 3 < words;) {
        const uint32_t word = spirv[i];
        const unsigned count = word >> 16;
        if (!count || i + count > words) break;
        if ((word & 0xffff) == RN_SPIRV_OP_VARIABLE && count >= 4) {
            const uint32_t sc = spirv[i + 3], id = spirv[i + 2];
            if ((sc == RN_SPIRV_SC_UNIFORM_CONSTANT || sc == RN_SPIRV_SC_UNIFORM || sc == RN_SPIRV_SC_STORAGE_BUFFER) &&
                spirv_decoration(spirv, words, id, RN_SPIRV_DECORATION_DESCRIPTOR_SET) == set &&
                spirv_decoration(spirv, words, id, RN_SPIRV_DECORATION_BINDING) == binding) {
                target_id = id;
                break;
            }
        }
        i += count;
    }
    if (!target_id) return 0;
    for (size_t i = 5; i + 2 < words;) {
        const uint32_t word = spirv[i];
        const unsigned count = word >> 16;
        if (!count || i + count > words) break;
        if ((word & 0xffff) == RN_SPIRV_OP_NAME && count >= 3 && spirv[i + 1] == target_id) {
            const char *src = (const char *)&spirv[i + 2];
            const size_t max_bytes = (size_t)(count - 2) * 4;
            size_t len = 0;
            while (len < max_bytes && src[len] != '\0') len++;
            if (!len) return 0;
            if (len >= out_cap) len = out_cap - 1;
            memcpy(out, src, len);
            out[len] = '\0';
            return 1;
        }
        i += count;
    }
    return 0;
}

uint32_t rn_air_probe_caps(const char *dir) {
    char err[128] = "";
    if (load(dir, err, sizeof(err)) != 0) return 0;
    uint32_t caps = 0;
    pthread_mutex_lock(&g_load_mu);
    if (g_translate) {
        if (g_translate_tile) caps |= RN_AIR_CAP_TILE_PIPELINES;
        if (g_translate_tess) caps |= RN_AIR_CAP_TESS_PIPELINES;
        if (g_translate_mesh) caps |= RN_AIR_CAP_MESH_PIPELINES;
        if (g_translate_compute_linked && g_func_table_handles) caps |= RN_AIR_CAP_FUNCTION_POINTERS;
        if (g_dynamic_library_info && g_translate_compute_dynamic) caps |= RN_AIR_CAP_DYNAMIC_LIBRARIES;
        if (g_translate_render_linked && g_func_table_handles) caps |= RN_AIR_CAP_RENDER_FUNCTION_POINTERS;
        if (g_dynamic_library_info && g_translate_render_dynamic) caps |= RN_AIR_CAP_RENDER_DYNAMIC_LIBRARIES;
    }
    pthread_mutex_unlock(&g_load_mu);
    return caps;
}
