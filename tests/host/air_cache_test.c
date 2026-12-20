#include "rn_air.h"
#include <assert.h>
#include <dirent.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

_Static_assert(sizeof(rn_air_binding) == 60, "AIR binding C ABI");
_Static_assert(offsetof(rn_air_kernel_info, dispatch_push_bytes) == 0xf1c, "AIR dispatch C ABI");
_Static_assert(offsetof(rn_air_kernel_info, required_subgroup_size) == 3920, "AIR v2 reflection size");
_Static_assert(sizeof(rn_air_kernel_info) == 3928, "AIR v3 reflection size");

static unsigned g_spec_log_count;

const char *rn_vk_dir(void) { return NULL; }
void rn_log(const char *format, ...) {
    char buf[512];
    va_list ap;
    va_start(ap, format);
    vsnprintf(buf, sizeof(buf), format, ap);
    va_end(ap);
    if (strstr(buf, "compositor AIR specialization")) g_spec_log_count++;
}

static unsigned count_spv_files(const char *dir) {
    DIR *d = opendir(dir);
    if (!d) return 0;
    unsigned count = 0;
    struct dirent *de;
    while ((de = readdir(d)) != NULL) {
        const size_t n = strlen(de->d_name);
        if (n > 4 && strcmp(de->d_name + n - 4, ".spv") == 0) count++;
    }
    closedir(d);
    return count;
}

static void find_first_spv(const char *dir, char *out, size_t cap) {
    DIR *d = opendir(dir);
    assert(d != NULL);
    out[0] = '\0';
    struct dirent *de;
    while ((de = readdir(d)) != NULL) {
        const size_t n = strlen(de->d_name);
        if (n > 4 && strcmp(de->d_name + n - 4, ".spv") == 0) {
            snprintf(out, cap, "%s/%s", dir, de->d_name);
            break;
        }
    }
    closedir(d);
    assert(out[0] != '\0');
}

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

static void test_graphics_resources(const char *dir) {
    const unsigned char v = 1;
    rn_air_kernel_info info[2] = {0};
    rn_air_compute_resources r[2];
    uint32_t *spv[2] = {0};
    size_t bytes[2] = {0};
    char err[256] = "";
    const unsigned before = count_spv_files(getenv("RN_AIR_CACHE_DIR"));
    for (unsigned run = 0; run < 3; run++) {
        const unsigned char f = run == 0 ? 2 : 1;
        if (run == 2) assert(setenv("RN_AIR_TEST_DENY_RESOURCE_TRANSLATION", "1", 1) == 0);
        int rc = rn_air_translate_render_resources(dir, &v, 1, "vs", NULL, 0, &f, 1, "fs", NULL, 0,
            NULL, NULL, 0, NULL, 0, NULL, 0, NULL, 0, info, spv, bytes, info + 1, spv + 1, bytes + 1,
            r, err, sizeof(err));
        if (!run) {
            assert(rc && !spv[0] && !spv[1] && !bytes[0] && !bytes[1]);
            assert(!r[0].data && !r[1].data && !r[0].size && !r[1].size && !r[1].mip_count);
            continue;
        }
        assert(!rc);
        for (unsigned s = 0; s < 2; s++) {
            assert(spv[s][1] == 31 + s && r[s].size == 1 && r[s].binding == 2);
            assert(*(unsigned char *)r[s].data == 1 + s);
            *(unsigned char *)r[s].data = 0;
            free(r[s].data);
            rn_air_free(spv[s], bytes[s]);
        }
        assert(!rn_air_translate_graphics_stage(dir, RN_AIR_FRAGMENT, &f, 1, "fs", NULL, 0, NULL,
            info, spv, bytes, r, err, sizeof(err)));
        assert(spv[0][1] == 32 && r[0].size == 1 && *(unsigned char *)r[0].data == RN_AIR_FRAGMENT);
        free(r[0].data);
        rn_air_free(spv[0], bytes[0]);
    }
    assert(unsetenv("RN_AIR_TEST_DENY_RESOURCE_TRANSLATION") == 0);
    assert(count_spv_files(getenv("RN_AIR_CACHE_DIR")) == before);
    puts("AIR graphics resources: independent cached copies, rollback and no partial disk entries PASS");
}

int main(int argc, char **argv) {
    if (argc < 3) return 2;
    if (!strcmp(argv[1], "populate")) {
        const uint32_t marker = argc > 3 ? (uint32_t)atoi(argv[3]) : 2u;
        assert(rn_air_probe_caps(argv[2]) == (marker == 1 ? RN_AIR_CAP_DYNAMIC_LIBRARIES : RN_AIR_CAP_RENDER_DYNAMIC_LIBRARIES));
        translate(argv[2], 0, plain, marker, 0);
    } else if (!strcmp(argv[1], "identity") && argc == 4) {
        assert(rn_air_probe_caps(argv[2]) == RN_AIR_CAP_DYNAMIC_LIBRARIES);
        assert(rn_air_native_multisample(argv[2]));
        assert(rn_air_probe_caps(argv[3]) == RN_AIR_CAP_DYNAMIC_LIBRARIES);
        translate(argv[3], 0, plain, 1, 0);
        puts("AIR cache uses the loaded compiler's identity");
    } else if (!strcmp(argv[1], "retry") && argc == 4) {
        assert(!rn_air_available(argv[2]));
        assert(rn_air_available(argv[3]));
        translate(argv[3], 0, plain, 1, 0);
        puts("AIR availability recovered after a failed translator load");
    } else if (!strcmp(argv[1], "reject-layout")) {
        assert(rn_air_probe_caps(argv[2]) == 0);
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
        test_graphics_resources(argv[2]);
        translate(argv[2], 1, plain, 1, 0);
        translate(argv[2], 1, resource, 11, 1);
        translate(argv[2], 1, resource, 11, 1);
        translate(argv[2], 0, prewarm, 11, 0);
        assert(setenv("RN_AIR_NO_MEMORY_CACHE", "1", 1) == 0);
        assert(setenv("RN_AIR_TEST_DENY_RESOURCE_TRANSLATION", "1", 1) == 0);
        translate(argv[2], 0, resource, 11, 0);
        translate(argv[2], 0, plain, 1, 0);
        puts("AIR cache separates compute resources and preserves prewarming");
    } else if (!strcmp(argv[1], "readonly")) {
        // ADA-013: read-only cache dir serves cached hits and falls back cleanly on misses without error.
        const char *cdir = getenv("RN_AIR_CACHE_DIR");
        assert(cdir && *cdir);
        assert(setenv("RN_AIR_NO_MEMORY_CACHE", "1", 1) == 0);
        assert(setenv("RN_AIR_TEST_DENY_STAGE_TRANSLATION", "1", 1) == 0);
        translate(argv[2], 0, plain, 1, 0); // must hit pre-populated disk cache
        assert(unsetenv("RN_AIR_TEST_DENY_STAGE_TRANSLATION") == 0);
        const unsigned before = count_spv_files(cdir);
        translate(argv[2], 7, plain, 1, 0); // miss on read-only dir: must succeed without writing
        assert(count_spv_files(cdir) == before);
        puts("AIR read-only cache serves hits and translates misses without failing");
    } else if (!strcmp(argv[1], "cache-only")) {
        // ADA-012/013: RN_AIR_CACHE_ONLY suppresses disk writes while still serving disk hits and translating misses.
        const char *cdir = getenv("RN_AIR_CACHE_DIR");
        assert(cdir && *cdir);
        assert(setenv("RN_AIR_NO_MEMORY_CACHE", "1", 1) == 0);
        const unsigned before = count_spv_files(cdir);
        assert(setenv("RN_AIR_TEST_DENY_STAGE_TRANSLATION", "1", 1) == 0);
        translate(argv[2], 0, plain, 1, 0); // hit existing disk cache
        assert(unsetenv("RN_AIR_TEST_DENY_STAGE_TRANSLATION") == 0);
        translate(argv[2], 9, plain, 1, 0); // miss: must translate without persisting
        assert(count_spv_files(cdir) == before);
        puts("AIR cache-only mode suppresses disk writes without changing output");
    } else if (!strcmp(argv[1], "nocache")) {
        // ADA-013: RN_AIR_NO_CACHE bypasses disk cache read and write with identical output.
        const char *cdir = getenv("RN_AIR_CACHE_DIR");
        assert(cdir && *cdir);
        translate(argv[2], 0, plain, 1, 0);
        assert(count_spv_files(cdir) == 0);
        puts("AIR no-cache mode produces identical output with zero disk files");
    } else if (!strcmp(argv[1], "spec-log")) {
        // ADA-014: specialization logging is explicit-only and does not alter cache keys or SPIR-V.
        const unsigned char input = 3;
        const uint32_t fc_val = 0x12345678u;
        const rn_air_const fc = {.index = 0, .name = NULL, .size = sizeof(fc_val), .data = &fc_val};
        rn_air_kernel_info info1 = {0}, info2 = {0};
        uint32_t *spv1 = NULL, *spv2 = NULL;
        size_t bytes1 = 0, bytes2 = 0;
        char error[256] = "";
        assert(unsetenv("RN_AIR_LOG_SPECIALIZATIONS") == 0);
        assert(setenv("RN_AIR_NO_MEMORY_CACHE", "1", 1) == 0);
        g_spec_log_count = 0;
        assert(rn_air_translate_stage_fc(argv[2], RN_AIR_KERNEL, &input, 1, "cache_fixture",
            &fc, 1, &info1, &spv1, &bytes1, error, sizeof(error)) == 0);
        assert(g_spec_log_count == 0);
        assert(spv1 && bytes1 == 2 * sizeof(*spv1) && spv1[1] == 21);

        // Turn trace logging ON and deny live translation: must hit the exact same disk cache entry.
        assert(setenv("RN_AIR_LOG_SPECIALIZATIONS", "1", 1) == 0);
        assert(setenv("RN_AIR_TEST_DENY_STAGE_TRANSLATION", "1", 1) == 0);
        assert(rn_air_translate_stage_fc(argv[2], RN_AIR_KERNEL, &input, 1, "cache_fixture",
            &fc, 1, &info2, &spv2, &bytes2, error, sizeof(error)) == 0);
        assert(g_spec_log_count == 1);
        assert(bytes2 == bytes1 && memcmp(spv1, spv2, bytes1) == 0);
        rn_air_free(spv1, bytes1);
        rn_air_free(spv2, bytes2);
        puts("AIR specialization logging is explicit and cache-key invariant");
    } else if (!strcmp(argv[1], "untrusted-cache")) {
        // ADA-013: world-writable and symlinked .spv cache files are refused and regenerated cleanly.
        const char *cdir = getenv("RN_AIR_CACHE_DIR");
        assert(cdir && *cdir);
        assert(setenv("RN_AIR_NO_MEMORY_CACHE", "1", 1) == 0);
        translate(argv[2], 4, plain, 1, 0);
        char spvPath[1024], targetPath[1024];
        find_first_spv(cdir, spvPath, sizeof(spvPath));
        // Make it group/world-writable: cache_load must reject it (so denying translation must fail).
        assert(chmod(spvPath, 0666) == 0);
        assert(setenv("RN_AIR_TEST_DENY_STAGE_TRANSLATION", "1", 1) == 0);
        {
            const unsigned char input = 4;
            rn_air_kernel_info info = {0};
            uint32_t *spirv = NULL;
            size_t bytes = 0;
            char error[256] = "";
            assert(rn_air_translate_stage(argv[2], RN_AIR_KERNEL, &input, 1, "cache_fixture",
                &info, &spirv, &bytes, error, sizeof(error)) != 0);
        }
        // Replace with a symlink to a regular file: cache_load must reject O_NOFOLLOW.
        snprintf(targetPath, sizeof(targetPath), "%s/symlink_target.bin", cdir);
        assert(rename(spvPath, targetPath) == 0);
        assert(chmod(targetPath, 0644) == 0);
        assert(symlink(targetPath, spvPath) == 0);
        {
            const unsigned char input = 4;
            rn_air_kernel_info info = {0};
            uint32_t *spirv = NULL;
            size_t bytes = 0;
            char error[256] = "";
            assert(rn_air_translate_stage(argv[2], RN_AIR_KERNEL, &input, 1, "cache_fixture",
                &info, &spirv, &bytes, error, sizeof(error)) != 0);
        }
        // Allowing live translation regenerates a clean 0644 regular file via atomic rename.
        assert(unsetenv("RN_AIR_TEST_DENY_STAGE_TRANSLATION") == 0);
        translate(argv[2], 4, plain, 1, 0);
        struct stat st;
        assert(lstat(spvPath, &st) == 0 && S_ISREG(st.st_mode) && (st.st_mode & 022) == 0);
        puts("AIR cache refuses symlinks and writable entries and regenerates safely");
    } else return 2;
    return 0;
}
