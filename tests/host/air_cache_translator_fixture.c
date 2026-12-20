// The shared reflection types are the same, while the host wrappers take an
// additional translator directory argument.
#define rn_air_translate_stage rn_host_translate_stage
#define rn_air_translate_stage_fc rn_host_translate_stage_fc
#define rn_air_translate_compute_resources rn_host_translate_compute_resources
#include "rn_air.h"
#undef rn_air_translate_stage
#undef rn_air_translate_stage_fc
#undef rn_air_translate_compute_resources
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

int rn_air_abi_version(void) { return 3; }

// Export-only fixtures: the capability probe must distinguish the two
// translator entry points and must not call either one.
void rn_air_dynamic_library_info_v1(void) { abort(); }
#if RN_FIXTURE_MARKER == 1
void rn_air_translate_compute_dynamic_v1(void) { abort(); }
#else
void rn_air_translate_render_dynamic_v1(void) { abort(); }
#endif

#if RN_FIXTURE_MARKER != 4
int rn_air_abi_layout_v1(rn_air_abi_layout *out, size_t bytes) {
    if (bytes != sizeof(*out)) return 1;
    *out = (rn_air_abi_layout){
        .binding_count = RN_FIXTURE_MARKER == 3 ? 32 : 64,
        .binding_bytes = sizeof(rn_air_binding),
        .binding_kind_offset = offsetof(rn_air_binding, kind),
        .binding_lod_offset = offsetof(rn_air_binding, lod_min),
        .kernel_info_bytes = sizeof(rn_air_kernel_info),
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
    return 0;
}
#endif

static int emit_fixture(int marker, rn_air_kernel_info *info, uint32_t **spirv, size_t *bytes) {
    uint32_t *words = malloc(2 * sizeof(*words));
    if (!words) return 1;
    memset(info, 0, sizeof(*info));
    words[0] = 0x07230203u;
    words[1] = marker;
    *spirv = words;
    *bytes = 2 * sizeof(*words);
    return 0;
}

int rn_air_translate_stage(unsigned stage, const void *bitcode, size_t length, const char *entry,
    rn_air_kernel_info *info, uint32_t **spirv, size_t *bytes, char *err, size_t errlen) {
    (void)stage; (void)bitcode; (void)length; (void)entry;
    if (getenv("RN_AIR_TEST_DENY_STAGE_TRANSLATION")) {
        snprintf(err, errlen, "stage translation denied by test");
        return 1;
    }
    return emit_fixture(RN_FIXTURE_MARKER, info, spirv, bytes);
}

int rn_air_translate_stage_fc(unsigned stage, const void *bitcode, size_t length, const char *entry,
    const rn_air_const *constants, unsigned nconstants,
    rn_air_kernel_info *info, uint32_t **spirv, size_t *bytes, char *err, size_t errlen) {
    (void)stage; (void)bitcode; (void)length; (void)entry; (void)constants; (void)nconstants;
    if (getenv("RN_AIR_TEST_DENY_STAGE_TRANSLATION")) {
        snprintf(err, errlen, "stage fc translation denied by test");
        return 1;
    }
    return emit_fixture(RN_FIXTURE_MARKER + 20, info, spirv, bytes);
}

int rn_air_translate_compute_resources(const void *bitcode, size_t length, const char *entry,
    const rn_air_const *constants, unsigned nconstants, const rn_air_tg *tgs, unsigned ntgs,
    rn_air_kernel_info *info, uint32_t **spirv, size_t *bytes, rn_air_compute_resources *resources, char *err, size_t errlen) {
    (void)entry; (void)constants; (void)nconstants; (void)tgs; (void)ntgs; (void)err; (void)errlen;
    if (getenv("RN_AIR_TEST_DENY_RESOURCE_TRANSLATION")) return 1;
    // In this mock the resource API emits a distinct module, and input 1
    // requires a sidecar that is unavailable through the plain stage API.
    if (length && *(const unsigned char *)bitcode == 1) {
        resources->data = malloc(1);
        if (!resources->data) return 1;
        *(unsigned char *)resources->data = 42;
        resources->size = 1;
        resources->binding = 5;
    }
    return emit_fixture(RN_FIXTURE_MARKER + 10, info, spirv, bytes);
}

#if RN_FIXTURE_MARKER == 1
int rn_air_translate_graphics_stage_v1(int stage, const void *code, size_t len, const char *entry,
    const rn_air_const *fc, unsigned nfc, const rn_air_render_state *rs,
    rn_air_kernel_info *info, uint32_t **spirv, size_t *bytes, rn_air_compute_resources *out, char *err, size_t cap) {
    (void)entry; (void)fc; (void)nfc; (void)rs; (void)err; (void)cap;
    if (getenv("RN_AIR_TEST_DENY_RESOURCE_TRANSLATION")) return 1;
    if (len && *(const unsigned char *)code) {
        out->data = malloc(1);
        if (!out->data) return 1;
        *(unsigned char *)out->data = (unsigned char)stage;
        out->size = 1;
        out->binding = 2;
    }
    return emit_fixture(30 + stage, info, spirv, bytes);
}

int rn_air_translate_render_resources_v1(
    const void *v, size_t nv, const char *ve, const rn_air_const *vc, unsigned nvc,
    const void *f, size_t nf, const char *fe, const rn_air_const *fc, unsigned nfc, const rn_air_render_state *rs,
    const rn_air_linked_function *vl, unsigned nvl, const rn_air_linked_function *fl, unsigned nfl,
    const rn_air_dynamic_library *vd, unsigned nvd, const rn_air_dynamic_library *fd, unsigned nfd,
    rn_air_kernel_info *vi, uint32_t **vs, size_t *vb, rn_air_kernel_info *fi, uint32_t **fs, size_t *fb,
    rn_air_compute_resources out[2], char *err, size_t cap) {
    (void)vl; (void)nvl; (void)fl; (void)nfl; (void)vd; (void)nvd; (void)fd; (void)nfd;
    if (rn_air_translate_graphics_stage_v1(RN_AIR_VERTEX, v, nv, ve, vc, nvc, NULL, vi, vs, vb, out, err, cap)) return 1;
    if (rn_air_translate_graphics_stage_v1(RN_AIR_FRAGMENT, f, nf, fe, fc, nfc, rs, fi, fs, fb, out + 1, err, cap)) return 1;
    // A malformed second stage must invalidate both results without poisoning either cache entry.
    if (nf && *(const unsigned char *)f == 2) out[1].mip_count = 1;
    return 0;
}
#endif

void rn_air_free(uint32_t *spirv, size_t bytes) { (void)bytes; free(spirv); }
