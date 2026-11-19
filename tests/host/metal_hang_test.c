// The recorder of the hang: the digests of the submissions, the state of the card and the file that is written when the GPU stops.
#include "../../RedNaviMTL/rn_hang.c"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static int described;
static void describe(void *ctx, void *records, FILE *out) {
    (void)ctx;
    described++;
    fprintf(out, "records %s\n", records ? "here" : "none");
}

static char *slurp(const char *path) {
    FILE *f = fopen(path, "r");
    if (!f) return NULL;
    static char text[65536];
    const size_t n = fread(text, 1, sizeof(text) - 1, f);
    text[n] = 0;
    fclose(f);
    return text;
}

int main(void) {
    char dir[] = "/tmp/rn_hang_test_XXXXXX";
    assert(mkdtemp(dir));

    rn_hang *h = rn_hang_create();
    assert(h);

    // The state of the card is kept, line by line.
    rn_hang_state(h, "navi33-mmhub-vm.gfx_fault_status", "0x0");
    rn_hang_state(h, "navi33-mmhub-vm.gfx_fault_addr_lo", "0x1d");
    assert(rn_hang_current_number(h) == 0);

    // The submissions are kept, and the oldest is dropped when the ring is full.
    for (unsigned i = 0; i < RN_HANG_HISTORY + 5; i++) {
        rn_hang_set_current(h, (void *)(uintptr_t)(i + 1));
        char digest[64];
        snprintf(digest, sizeof(digest), "digest %u", i);
        rn_hang_submit(h, digest);
        rn_hang_clear_current(h);
    }

    // The dump writes the header, the state, the description of the command buffer in flight and the digests.
    rn_hang_set_current(h, (void *)(uintptr_t)0x1234);
    described = 0;
    const char *file = rn_hang_dump(h, dir, 4242, "render", -4, -4, describe, NULL);
    assert(file);
    assert(described == 1);
    assert(strstr(file, "rednavi-hang-") != NULL);

    const char *text = slurp(file);
    assert(text);
    assert(strstr(text, "vulkan serial 4242"));
    assert(strstr(text, "wait render"));
    assert(strstr(text, "wait result -4"));
    assert(strstr(text, "navi33-mmhub-vm.gfx_fault_status = 0x0"));
    assert(strstr(text, "records here"));
    // The oldest digest that is kept is the one of the fifth submission; the newest is the last.
    assert(strstr(text, "digest 5"));
    assert(strstr(text, "digest 68"));
    assert(!strstr(text, "digest 4\n"));

    // A directory that does not exist gives no file.
    rn_hang *h2 = rn_hang_create();
    assert(h2);
    assert(rn_hang_dump(h2, "/nonexistent-directory-for-the-test", 1, "render", -4, -4, describe, NULL) == NULL);

    rn_hang_destroy(h);
    rn_hang_destroy(h2);
    printf("metal_hang_test: PASS\n");
    return 0;
}
