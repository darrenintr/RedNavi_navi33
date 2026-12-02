// SPDX-License-Identifier: BSD-3-Clause

#include "../../RedNaviMTL/rn_air.h"
#include <assert.h>
#include <dlfcn.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

void rn_log(const char *fmt, ...) { (void)fmt; }
const char *rn_vk_dir(void) { return NULL; }

static void check_translation(const char *entry, uint32_t bitcode, int constants, int mips) {
    rn_air_kernel_info info = {0};
    rn_air_compute_resources resources;
    uint32_t *words = NULL;
    size_t bytes = 0;
    char err[256] = "";
    assert(!rn_air_translate_compute_resources(NULL, &bitcode, sizeof(bitcode), entry, NULL, 0, NULL, 0,
                                               &info, &words, &bytes, &resources, err, sizeof(err)));
    assert(bytes == 2 * sizeof(*words) && words[0] == 0x07230203u && words[1] == bitcode);
    assert(info.local_size[0] == 4);
    if (constants) {
        assert(resources.size == sizeof(bitcode) && resources.binding == 5);
        assert(resources.data && !memcmp(resources.data, &bitcode, sizeof(bitcode)));
        memset(resources.data, 0, resources.size);
    } else assert(!resources.data && !resources.size);
    assert(resources.mip_count == (unsigned)mips);
    if (mips) assert(resources.mips[0].binding == 7 && resources.mips[0].count == 4 && resources.mips[0].push_offset == 12);
    words[1] = 0;
    rn_air_free(words, bytes);
    free(resources.data);
}

static void *repeat_translations(void *unused) {
    (void)unused;
    for (unsigned i = 0; i < 8; i++) check_translation("combined", 33, 1, 1);
    return NULL;
}

int main(int argc, char **argv) {
    assert(argc == 4);
    setprogname(argv[1]);
    const unsigned expected_calls = (unsigned)strtoul(argv[2], NULL, 10);
    void *lib = dlopen(argv[3], RTLD_NOW | RTLD_LOCAL);
    assert(lib);
    unsigned (*calls)(void) = (unsigned (*)(void))dlsym(lib, "rn_fixture_resource_calls");
    assert(calls);

    if (expected_calls == 1) {
        // A legacy stage translation seeds both the normal memory and disk keys for the same input.
        uint32_t bc = 33, *words = NULL;
        size_t bytes = 0;
        rn_air_kernel_info info = {0};
        char err[256] = "";
        assert(!rn_air_translate(NULL, &bc, sizeof(bc), "combined", &info, &words, &bytes, err, sizeof(err)));
        rn_air_free(words, bytes);
    }

    pthread_t threads[8];
    for (unsigned i = 0; i < 8; i++) assert(!pthread_create(&threads[i], NULL, repeat_translations, NULL));
    for (unsigned i = 0; i < 8; i++) assert(!pthread_join(threads[i], NULL));
    assert(calls() == expected_calls);
    printf("%s: 64 requests, %u translator calls\n", argv[1], calls());

    if (expected_calls == 1) {
        check_translation("constants", 33, 1, 0);
        check_translation("constants", 33, 1, 0);
        check_translation("mips", 33, 0, 1);
        check_translation("mips", 33, 0, 1);
        check_translation("combined", 34, 1, 1);
        for (unsigned i = 0; i < 2; i++) {
            uint32_t bc = 33, *words = NULL;
            size_t bytes = 0;
            rn_air_kernel_info info = {0};
            rn_air_compute_resources resources;
            char err[256] = "";
            assert(rn_air_translate_compute_resources(NULL, &bc, sizeof(bc), "fail", NULL, 0, NULL, 0,
                                                      &info, &words, &bytes, &resources, err, sizeof(err)));
            assert(!words && !resources.data && !resources.mip_count);
        }
        assert(calls() == 6);

        // Fill the bounded memory cache and verify that an evicted translation is rebuilt.
        for (uint32_t bc = 100; bc < 1124; bc++) check_translation("combined", bc, 1, 1);
        check_translation("combined", 33, 1, 1);
        assert(calls() == 1031);
    }
    dlclose(lib);
    return 0;
}
