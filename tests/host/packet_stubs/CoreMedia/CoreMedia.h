// SPDX-License-Identifier: BSD-3-Clause
// Two discontiguous ranges of caller-owned memory. Only for rn_video_packet_test.
#pragma once
#include <string.h>

enum { kCMBlockBufferNoErr = 0 };
typedef struct {
    const void *first, *second;
    size_t split, size;
    int reads;
} TestBlock;
typedef TestBlock *CMBlockBufferRef;

static inline int CMBlockBufferCopyDataBytes(CMBlockBufferRef b, size_t offset, size_t size, void *dst) {
    ++b->reads;
    if (offset || size != b->size || b->split > size) return -1;
    memcpy(dst, b->first, b->split);
    if (size > b->split) memcpy((unsigned char *)dst + b->split, b->second, size - b->split);
    return 0;
}
