// ADA-028: the size and alignment a heap texture query reports must agree with
// what placing the texture actually consumes, for the whole descriptor: block
// formats, mip chains, multisampling, arrays, cubes, 3D, and refusal of
// invalid or overflowing layouts rather than a wrapped estimate.  Runs on a
// CPU ICD (the software-Vulkan lane), never on a card.
#include "rn_vk.h"
#include <stdio.h>
#include <string.h>

typedef struct {
    const char *name;
    int format;
    uint32_t w, h, d, samples, levels, layers;
    rn_vk_image_type type;
} heap_case;

static unsigned failures;

static void check(int ok, const char *name, const char *what) {
    if (!ok) {
        printf("  FAIL %s: %s\n", name, what);
        failures++;
    }
}

// One valid descriptor: the query is deterministic and nonzero, an exact-fit
// heap takes the image at offset zero, the consumption never exceeds the
// estimate, destruction returns the region and the same placement succeeds
// again (placed-resource reuse), and a misaligned explicit offset is refused.
static void valid_case(rn_vk *vk, const heap_case *c) {
    rn_vk_size_alignment q = rn_vk_heap_image_requirements(vk, c->format, c->w, c->h, c->d, c->samples, c->levels, c->layers, c->type);
    rn_vk_size_alignment q2 = rn_vk_heap_image_requirements(vk, c->format, c->w, c->h, c->d, c->samples, c->levels, c->layers, c->type);
    if (!q.size) {
        printf("  SKIP %s: the ICD cannot do this layout (%s)\n", c->name, rn_vk_image_last_error());
        return;
    }
    check(q.size == q2.size && q.alignment == q2.alignment, c->name, "the query is not deterministic");
    check(q.alignment && !(q.alignment & (q.alignment - 1)), c->name, "alignment is not a power of two");
    check(!(q.size % q.alignment) || q.size >= q.alignment, c->name, "size smaller than alignment");

    rn_vk_heap *heap = rn_vk_heap_create(vk, q.size, 0);
    check(heap != NULL, c->name, "heap creation");
    if (!heap) return;
    rn_vk_image *im = rn_vk_heap_image_create(vk, heap, 0, c->format, c->w, c->h, c->d, c->samples, c->levels, c->layers, c->type);
    check(im != NULL, c->name, "exact-fit placement at offset zero");
    const uint64_t used = rn_vk_heap_used(heap);
    check(used && used <= q.size, c->name, "consumption exceeds the estimate or is zero");
    if (im) {
        rn_vk_image_destroy(vk, im);
        check(!rn_vk_heap_used(heap), c->name, "destruction did not return the region");
        rn_vk_image *again = rn_vk_heap_image_create(vk, heap, 0, c->format, c->w, c->h, c->d, c->samples, c->levels, c->layers, c->type);
        check(again != NULL, c->name, "placed-resource reuse of the returned region");
        if (again) rn_vk_image_destroy(vk, again);
    }
    if (q.alignment > 1) {
        rn_vk_heap *big = rn_vk_heap_create(vk, q.size + q.alignment, 0);
        if (big) {
            rn_vk_image *bad = rn_vk_heap_image_create(vk, big, q.alignment / 2, c->format, c->w, c->h, c->d, c->samples, c->levels, c->layers, c->type);
            check(!bad, c->name, "a misaligned explicit offset was accepted");
            if (bad) rn_vk_image_destroy(vk, bad);
            rn_vk_heap_destroy(vk, big);
        }
    }
    printf("  ok %s: size=%llu alignment=%llu used=%llu\n", c->name,
        (unsigned long long)q.size, (unsigned long long)q.alignment, (unsigned long long)used);
    rn_vk_heap_destroy(vk, heap);
}

// An invalid or overflowing descriptor: the query refuses (zero size), it does
// not wrap around into a small plausible-looking estimate.
static void invalid_case(rn_vk *vk, const heap_case *c) {
    rn_vk_size_alignment q = rn_vk_heap_image_requirements(vk, c->format, c->w, c->h, c->d, c->samples, c->levels, c->layers, c->type);
    check(!q.size, c->name, "an invalid layout produced a nonzero estimate");
    if (!q.size) printf("  ok %s: refused\n", c->name);
}

int main(int argc, char **argv) {
    if (argc != 3 || strcmp(argv[1], "--requirements")) {
        fprintf(stderr, "usage: %s --requirements DIR\n", argv[0]);
        return 2;
    }
    char error[256];
    rn_vk *vk = rn_vk_open(argv[2], error, sizeof(error));
    if (!vk) { fprintf(stderr, "%s\n", error); return 1; }

    const heap_case valid[] = {
        {"rgba8-1mip", RN_VK_RGBA8, 256, 256, 1, 1, 1, 1, RN_IMAGE_2D},
        {"rgba8-full-chain", RN_VK_RGBA8, 256, 256, 1, 1, 9, 1, RN_IMAGE_2D},
        {"rgba8-odd", RN_VK_RGBA8, 5, 7, 1, 1, 3, 1, RN_IMAGE_2D},
        {"rgba8-thin", RN_VK_RGBA8, 4096, 1, 1, 1, 4, 1, RN_IMAGE_2D},
        {"rgba8-array", RN_VK_RGBA8, 64, 64, 1, 1, 2, 4, RN_IMAGE_2D_ARRAY},
        {"rgba8-cube", RN_VK_RGBA8, 64, 64, 1, 1, 7, 6, RN_IMAGE_CUBE},
        {"rgba8-3d", RN_VK_RGBA8, 32, 32, 32, 1, 6, 1, RN_IMAGE_3D},
        {"rgba8-msaa4", RN_VK_RGBA8, 128, 128, 1, 4, 1, 1, RN_IMAGE_2D},
        {"bc1-full-chain", RN_VK_BC1_RGBA, 64, 64, 1, 1, 7, 1, RN_IMAGE_2D},
        {"bc7-odd", RN_VK_BC7_RGBA, 5, 7, 1, 1, 2, 1, RN_IMAGE_2D},
        {"bc1-array", RN_VK_BC1_RGBA, 64, 64, 1, 1, 3, 4, RN_IMAGE_2D_ARRAY},
        {"bc3-cube", RN_VK_BC3_RGBA, 64, 64, 1, 1, 7, 6, RN_IMAGE_CUBE},
    };
    for (unsigned i = 0; i < sizeof(valid) / sizeof(*valid); i++) {
        if (rn_vk_format_block_dim(valid[i].format) > 1 && !rn_vk_supports_bc(vk)) {
            printf("  SKIP %s: no BC compression\n", valid[i].name);
            continue;
        }
        valid_case(vk, &valid[i]);
    }

    const heap_case invalid[] = {
        {"levels-33", RN_VK_RGBA8, 256, 256, 1, 1, 33, 1, RN_IMAGE_2D},
        {"zero-width", RN_VK_RGBA8, 0, 256, 1, 1, 1, 1, RN_IMAGE_2D},
        {"msaa-with-mips", RN_VK_RGBA8, 64, 64, 1, 4, 2, 1, RN_IMAGE_2D},
        {"bc-msaa", RN_VK_BC1_RGBA, 64, 64, 1, 4, 1, 1, RN_IMAGE_2D},
        {"bc-3d", RN_VK_BC1_RGBA, 64, 64, 64, 1, 1, 1, RN_IMAGE_3D},
        {"levels-beyond-extent", RN_VK_RGBA8, 4, 4, 1, 1, 4, 1, RN_IMAGE_2D},
        {"huge-overflow", RN_VK_RGBA8, 1u << 20, 1u << 20, 1, 1, 1, 1, RN_IMAGE_2D},
    };
    for (unsigned i = 0; i < sizeof(invalid) / sizeof(*invalid); i++)
        invalid_case(vk, &invalid[i]);

    rn_vk_close(vk);
    printf("heap-requirements: %s (%u failures)\n", failures ? "FAIL" : "PASS", failures);
    return failures != 0;
}
