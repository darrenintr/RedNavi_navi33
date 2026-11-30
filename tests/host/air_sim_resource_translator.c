// SPDX-License-Identifier: BSD-3-Clause

// Fake translator exports have different signatures from the plug-in wrappers.
#define rn_air_translate_stage rn_air_bridge_translate_stage
#define rn_air_translate_compute_resources rn_air_bridge_translate_compute_resources
#define rn_air_free rn_air_bridge_free
#include "../../RedNaviMTL/rn_air.h"
#undef rn_air_translate_stage
#undef rn_air_translate_compute_resources
#undef rn_air_free

#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>

static atomic_uint calls;

unsigned rn_fixture_resource_calls(void) { return atomic_load(&calls); }
int rn_air_abi_version(void) { return 3; }
void rn_air_free(void *words, size_t bytes) { (void)bytes; free(words); }

int rn_air_translate_stage(unsigned stage, const void *bc, size_t bytes, const char *entry,
                           rn_air_kernel_info *info, uint32_t **words, size_t *word_bytes, char *err, size_t errlen) {
    (void)stage; (void)entry; (void)err; (void)errlen;
    if (bytes != sizeof(uint32_t)) return 1;
    uint32_t *module = malloc(2 * sizeof(*module));
    if (!module) return 1;
    module[0] = 0x07230203u;
    memcpy(&module[1], bc, sizeof(module[1]));
    *words = module;
    *word_bytes = 2 * sizeof(*module);
    *info = (rn_air_kernel_info){.local_size = {4, 1, 1}};
    return 0;
}

int rn_air_translate_compute_resources(const void *bc, size_t bytes, const char *entry,
    const rn_air_const *consts, unsigned nconsts, const rn_air_tg *tgs, unsigned ntgs,
    rn_air_kernel_info *info, uint32_t **words, size_t *word_bytes, rn_air_compute_resources *resources,
    char *err, size_t errlen) {
    (void)consts; (void)nconsts; (void)tgs; (void)ntgs;
    atomic_fetch_add(&calls, 1);
    if (!strcmp(entry, "fail")) return 1;
    if (rn_air_translate_stage(RN_AIR_KERNEL, bc, bytes, entry, info, words, word_bytes, err, errlen)) return 1;
    if (strcmp(entry, "mips")) {
        resources->data = malloc(bytes);
        if (!resources->data) { free(*words); *words = NULL; *word_bytes = 0; return 1; }
        memcpy(resources->data, bc, bytes);
        resources->size = bytes;
        resources->binding = 5;
    }
    if (strcmp(entry, "constants")) {
        resources->mip_count = 1;
        resources->mips[0] = (rn_air_storage_mips){.binding = 7, .count = 4, .push_offset = 12};
    }
    return 0;
}
