// The shared reflection types are the same, while the host wrappers take an
// additional translator directory argument.
#define rn_air_translate_stage rn_host_translate_stage
#define rn_air_translate_compute_resources rn_host_translate_compute_resources
#include "rn_air.h"
#undef rn_air_translate_stage
#undef rn_air_translate_compute_resources
#include <stdlib.h>
#include <string.h>

int rn_air_abi_version(void) { return 3; }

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
    (void)stage; (void)bitcode; (void)length; (void)entry; (void)err; (void)errlen;
    return emit_fixture(RN_FIXTURE_MARKER, info, spirv, bytes);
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

void rn_air_free(uint32_t *spirv, size_t bytes) { (void)bytes; free(spirv); }
