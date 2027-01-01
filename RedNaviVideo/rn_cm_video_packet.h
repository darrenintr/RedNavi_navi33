// SPDX-License-Identifier: BSD-3-Clause
#pragma once

#include "rn_vk_video.h"
#include <CoreMedia/CoreMedia.h>
#include <errno.h>

// Retaining a CMBlockBuffer cannot pin externally owned bytes. Gather all
// segments directly into the final padded allocation while the caller owns them.
static inline int rn_cm_video_packet(rn_vk_video_ctx_t *ctx, CMBlockBufferRef block, size_t size,
                                     rn_vk_video_packet_t **out, const uint8_t **data) {
    if (data) *data = NULL;
    uint8_t *bytes;
    int rc = rn_vk_video_packet_alloc(ctx, size, out, &bytes);
    if (rc < 0) return rc;
    if (CMBlockBufferCopyDataBytes(block, 0, size, bytes) != kCMBlockBufferNoErr) {
        rn_vk_video_packet_release(ctx, *out);
        *out = NULL;
        return -EIO;
    }
    if (data) *data = bytes;
    return 0;
}
