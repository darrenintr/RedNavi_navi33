// rn_caps.c — the capability snapshot (ADA-04 slice 1). See rn_caps.h.
#include "rn_caps.h"
#include <pthread.h>
#include <stdlib.h>
#include <string.h>

static rn_caps g_caps;
static int g_caps_ready;

static void rn_caps_add(const char *name, int answer, rn_caps_provenance prov) {
    if (g_caps.count >= sizeof(g_caps.entries) / sizeof(g_caps.entries[0])) return;
    g_caps.entries[g_caps.count].name = name;
    g_caps.entries[g_caps.count].answer = answer ? 1 : 0;
    g_caps.entries[g_caps.count].prov = prov;
    g_caps.count++;
}

static void rn_caps_init(void) {
    memset(&g_caps, 0, sizeof(g_caps));
    char err[200] = "";
    if (rn_vk_probe(NULL, &g_caps.probe, err, sizeof(err)) == 0) {
        g_caps.probe_valid = 1;
        fprintf(stderr, "rn_caps: RADV probed: %s\n", g_caps.probe.device_name);
    } else {
        fprintf(stderr, "rn_caps: RADV probe not available: %s\n", err);
    }
    const rn_vk_probe_info *p = g_caps.probe_valid ? &g_caps.probe : NULL;
    g_caps.d24s8_native = p ? p->supports_d24s8 : 0;

    // The probe-backed capabilities compute.m answered through the dynCaps
    // table. Answers are bit-identical to the pre-registry behaviour: every
    // one of them is NO when the probe is not there.
    rn_caps_add("isBCTextureCompressionSupported", p && p->supports_bc, RN_CAPS_PROBE);
    rn_caps_add("supportsMirrorClampToEdgeSamplerMode", p && p->supports_mirror_clamp_to_edge, RN_CAPS_PROBE);
    rn_caps_add("supportsSamplerReductionMode", p && p->supports_sampler_reduction_mode, RN_CAPS_PROBE);
    rn_caps_add("supportsDynamicAttributeStride", p && p->supports_dynamic_vstride, RN_CAPS_PROBE);
    rn_caps_add("supportsCountingOcclusionQuery", p && p->supports_occlusion_query, RN_CAPS_PROBE);
    rn_caps_add("supportsViewportAndScissorArray", p && p->supports_multi_viewport, RN_CAPS_PROBE);
    // The staged translator experiments: the hardware fact is probed, the
    // Metal answer stays behind the opt-in in compute.m (RN_MTL_SIMD_GROUP,
    // RN_MTL_NATIVE_FP16) until the translation is implemented. The registry
    // records the hardware fact with the gated provenance.
    rn_caps_add("hwSIMDGroup", p && p->supports_simd_group, RN_CAPS_PROBE_GATED);
    rn_caps_add("hwSIMDReduction", p && p->supports_simd_reduction, RN_CAPS_PROBE_GATED);
    rn_caps_add("hwSIMDShuffleAndFill", p && p->supports_simd_shuffle, RN_CAPS_PROBE_GATED);
    rn_caps_add("hwNativeFP16", p && p->supports_fp16, RN_CAPS_PROBE_GATED);
    // D24S8 is answered YES either way — natively where the hardware has it,
    // through the transparent D32S8 fallback otherwise — because the contract
    // is implemented on both paths. The native hardware fact is kept on the
    // snapshot itself for the path selection in rn_vk.
    rn_caps_add("isDepth24Stencil8PixelFormatSupported", p != NULL, RN_CAPS_STATIC_VERIFIED);

    g_caps_ready = 1;
    if (getenv("RN_CAPS_DUMP")) rn_caps_dump(stderr);
}

const rn_caps *rn_caps_snapshot(void) {
    static pthread_once_t once = PTHREAD_ONCE_INIT;
    pthread_once(&once, rn_caps_init);
    return &g_caps;
}

const rn_vk_probe_info *rn_caps_probe(void) {
    const rn_caps *c = rn_caps_snapshot();
    return c->probe_valid ? &c->probe : NULL;
}

int rn_caps_answer(const char *name, rn_caps_provenance *prov) {
    const rn_caps *c = rn_caps_snapshot();
    for (unsigned i = 0; i < c->count; i++) {
        if (!strcmp(c->entries[i].name, name)) {
            if (prov) *prov = c->entries[i].prov;
            return c->entries[i].answer;
        }
    }
    if (prov) *prov = RN_CAPS_REFUSAL;
    return 0;
}

const char *rn_caps_provenance_name(rn_caps_provenance prov) {
    switch (prov) {
        case RN_CAPS_REFUSAL: return "refusal";
        case RN_CAPS_STATIC: return "static";
        case RN_CAPS_STATIC_VERIFIED: return "static-verified";
        case RN_CAPS_PROBE: return "probe";
        case RN_CAPS_PROBE_GATED: return "probe-gated";
    }
    return "?";
}

void rn_caps_dump(FILE *out) {
    const rn_caps *c = rn_caps_snapshot();
    fprintf(out, "rn_caps probe_valid=%d device=%s d24s8_native=%d\n",
        c->probe_valid, c->probe_valid ? c->probe.device_name : "-", c->d24s8_native);
    for (unsigned i = 0; i < c->count; i++)
        fprintf(out, "rn_caps name=%s answer=%d provenance=%s\n",
            c->entries[i].name, c->entries[i].answer, rn_caps_provenance_name(c->entries[i].prov));
}
