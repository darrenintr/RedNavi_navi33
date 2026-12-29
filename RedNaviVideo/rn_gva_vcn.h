// SPDX-License-Identifier: BSD-3-Clause
// Internal VADriver input adapter. The caller serializes each stream and
// provides private packet storage before committing bytes to the VA pool.
#ifndef REDNAVI_GVA_VCN_H
#define REDNAVI_GVA_VCN_H
#include <IOSurface/IOSurface.h>
#include "rn_vk_video_encode.h"

typedef struct rn_gva_vcn rn_gva_vcn;

int rn_gva_vcn_open(rn_gva_vcn **out, const char *icd_dir, uint32_t width, uint32_t height,
                    uint32_t fps_num, uint32_t fps_den, uint32_t qp);
void rn_gva_vcn_close(rn_gva_vcn *stream);
// Synchronous Annex B, including SPS/PPS for IDRs. Restart on backend
// failure. A rejected input surface does not advance the reference chain.
int rn_gva_vcn_encode(rn_gva_vcn *stream, IOSurfaceRef input, int64_t pts, bool idr,
                      rn_vk_venc_frame_out_t *packet);
#endif
