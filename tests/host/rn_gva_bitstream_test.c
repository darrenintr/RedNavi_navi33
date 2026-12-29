// SPDX-License-Identifier: BSD-3-Clause
#include "rn_gva_bitstream.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>

static const uint8_t au[] = {
    0x00, 0x00, 0x00, 0x01, 0x09, 0xf0, 0x00, 0x00,
    0x01, 0x65, 0x88, 0x84, 0x00, 0x00, 0x03, 0x01
};
enum { MAX_CAPACITY = sizeof(au) + 1 };

static void check_write(uint32_t capacity, uint32_t start, size_t length) {
    // Compare both canaries and every untouched byte against a modulo copy.
    uint8_t guarded[MAX_CAPACITY + 2], expected[sizeof(guarded)];
    memset(guarded, 0xa5, sizeof(guarded));
    memcpy(expected, guarded, sizeof(expected));
    for (size_t i = 0; i < length; ++i)
        expected[1 + (start + i) % capacity] = au[i];

    uint32_t end = UINT32_MAX, bits = UINT32_MAX;
    assert(rn_gva_write_access_unit(guarded + 1, capacity, start, au, length,
                                    &end, &bits) == 0);
    assert(end == (start + length) % capacity);
    assert(bits == length * 8u);
    assert(memcmp(guarded, expected, sizeof(guarded)) == 0);
}

static void test_failures(void) {
    uint8_t guarded[10], before[sizeof(guarded)];
    uint8_t *ring = guarded + 1;
    uint32_t end, bits;
    const struct failure {
        uint8_t *ring;
        uint32_t capacity, start;
        const uint8_t *src;
        size_t length;
        uint32_t *end_out, *bits_out;
        int error;
    } cases[] = {
        { NULL, 8, 6, au,   3, &end, &bits, -EINVAL },
        { ring, 8, 6, NULL, 3, &end, &bits, -EINVAL },
        { ring, 8, 6, au,   3, NULL, &bits, -EINVAL },
        { ring, 8, 6, au,   3, &end, NULL,  -EINVAL },
        { ring, 8, 6, au,   0, &end, &bits, -EINVAL },
        { ring, 0, 0, au,   1, &end, &bits, -EINVAL },
        { ring, 8, 8, au,   1, &end, &bits, -EINVAL },
        { ring, 8, UINT32_MAX, au, 1, &end, &bits, -EINVAL },
        { ring, 1, 0, au,   1, &end, &bits, -ENOSPC },
        { ring, 8, 6, au,   8, &end, &bits, -ENOSPC },
        { ring, 8, 6, au,   9, &end, &bits, -ENOSPC },
        // Oversized arguments must be rejected before accessing either array.
        { ring, 8, 6, au, UINT32_MAX / 8u, &end, &bits, -ENOSPC },
        { ring, UINT32_MAX, 6, au, UINT32_MAX / 8u + 1u, &end, &bits, -EOVERFLOW },
        { ring, UINT32_MAX, UINT32_MAX - 1u, au, 2, &end, &bits, -EOVERFLOW },
#if SIZE_MAX > UINT32_MAX
        // A premature cast to uint32_t would turn this into a one-byte write.
        { ring, 8, 6, au, (size_t)UINT32_MAX + 2u, &end, &bits, -EOVERFLOW },
#endif
        { ring, 8, 6, au, SIZE_MAX, &end, &bits, -EOVERFLOW }
    };

    memset(guarded, 0x5a, sizeof(guarded));
    memcpy(before, guarded, sizeof(before));
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); ++i) {
        const struct failure *c = &cases[i];
        end = ~c->start;
        bits = UINT32_MAX;
        assert(rn_gva_write_access_unit(c->ring, c->capacity, c->start, c->src,
                                        c->length, c->end_out, c->bits_out) == c->error);
        if (c->end_out) assert(end == c->start);
        if (c->bits_out) assert(bits == 0);
        assert(memcmp(guarded, before, sizeof(guarded)) == 0);
    }
}

int main(void) {
    // All small writes, including exact-end, split and capacity - 1 cases.
    for (uint32_t capacity = 2; capacity <= MAX_CAPACITY; ++capacity)
        for (uint32_t start = 0; start < capacity; ++start)
            for (size_t length = 1; length < capacity; ++length)
                check_write(capacity, start, length);

    test_failures();
    puts("rn_gva_bitstream_test: PASS");
    return 0;
}
