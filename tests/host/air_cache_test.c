#include "rn_air.h"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

_Static_assert(sizeof(rn_air_binding) == 60, "AIR binding C ABI");
_Static_assert(offsetof(rn_air_kernel_info, dispatch_push_bytes) == 0xf1c, "AIR dispatch C ABI");
_Static_assert(offsetof(rn_air_kernel_info, required_subgroup_size) == 3920, "AIR v2 reflection size");
_Static_assert(sizeof(rn_air_kernel_info) == 3928, "AIR v3 reflection size");

const char *rn_vk_dir(void) { return NULL; }
void rn_log(const char *format, ...) { (void)format; }

enum { plain, resource, prewarm };

static void translate(const char *dir, unsigned char input, int mode, uint32_t want, int sidecar) {
    rn_air_kernel_info info = {0};
    rn_air_compute_resources resources = {0};
    uint32_t *spirv = NULL;
    size_t bytes = 0;
    char error[256] = "";
    const char *entry = "cache_fixture";
    int rc;
    switch (mode) {
    case resource:
        rc = rn_air_translate_compute_resources(dir, &input, 1, entry, NULL, 0, NULL, 0,
            &info, &spirv, &bytes, &resources, error, sizeof(error));
        break;
    case prewarm:
        rc = rn_air_stage_for_prewarm(dir, RN_AIR_KERNEL, &input, 1, entry, NULL, 0,
            &info, &spirv, &bytes, error, sizeof(error));
        break;
    default:
        rc = rn_air_translate_stage(dir, RN_AIR_KERNEL, &input, 1, entry,
            &info, &spirv, &bytes, error, sizeof(error));
        break;
    }
    if (rc || bytes != 2 * sizeof(*spirv) || !spirv || spirv[1] != want ||
        (sidecar ? !resources.data || resources.size != 1 || resources.binding != 5 || *(unsigned char *)resources.data != 42
                 : resources.data || resources.size || resources.mip_count)) {
        fprintf(stderr, "AIR cache mode %d: compiler marker %u (want %u), sidecar bytes %zu (want %d), error %s\n",
            mode, spirv && bytes >= 2 * sizeof(*spirv) ? spirv[1] : 0, want, resources.size, sidecar, error);
        exit(1);
    }
    rn_air_free(spirv, bytes);
    free(resources.data);
}

int main(int argc, char **argv) {
    if (argc < 3) return 2;
    if (!strcmp(argv[1], "populate")) {
        translate(argv[2], 0, plain, 2, 0);
    } else if (!strcmp(argv[1], "identity") && argc == 4) {
        assert(rn_air_native_multisample(argv[2]));
        translate(argv[3], 0, plain, 1, 0);
        puts("AIR cache uses the loaded compiler's identity");
    } else if (!strcmp(argv[1], "retry") && argc == 4) {
        assert(!rn_air_available(argv[2]));
        assert(rn_air_available(argv[3]));
        translate(argv[3], 0, plain, 1, 0);
        puts("AIR availability recovered after a failed translator load");
    } else if (!strcmp(argv[1], "reject-layout")) {
        const unsigned char input = 0;
        rn_air_kernel_info info = {0};
        uint32_t *spirv = NULL;
        size_t bytes = 0;
        char error[256] = "";
        assert(rn_air_translate_stage(argv[2], RN_AIR_KERNEL, &input, 1, "cache_fixture",
            &info, &spirv, &bytes, error, sizeof(error)) != 0);
        assert(!spirv && !bytes && strstr(error, "64-slot AIR translator ABI"));
        puts("AIR rejected a translator without a matching layout before translation");
    } else if (!strcmp(argv[1], "resources")) {
        translate(argv[2], 1, plain, 1, 0);
        translate(argv[2], 1, resource, 11, 1);
        translate(argv[2], 1, resource, 11, 1);
        translate(argv[2], 0, prewarm, 11, 0);
        assert(setenv("RN_AIR_NO_MEMORY_CACHE", "1", 1) == 0);
        assert(setenv("RN_AIR_TEST_DENY_RESOURCE_TRANSLATION", "1", 1) == 0);
        translate(argv[2], 0, resource, 11, 0);
        translate(argv[2], 0, plain, 1, 0);
        puts("AIR cache separates compute resources and preserves prewarming");
    } else return 2;
    return 0;
}
