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
// Open an H.264 Main or HEVC Main stream.
int rn_gva_vcn_open_codec(rn_gva_vcn **out, const char *icd_dir, rn_vk_venc_codec_t codec,
                         uint32_t width, uint32_t height, uint32_t fps_num, uint32_t fps_den, uint32_t qp);
void rn_gva_vcn_close(rn_gva_vcn *stream);
// Set the constant QP for the next frame. The caller serializes all operations.
int rn_gva_vcn_set_qp(rn_gva_vcn *stream, uint32_t qp);
// Accept 420v, 420f and 2vuy IOSurfaces, plus BGRA when Vulkan color conversion
// is available. Output is synchronous Annex B with parameter sets on IDRs.
// Restart on backend failure. Rejected input does not advance the reference chain.
int rn_gva_vcn_encode(rn_gva_vcn *stream, IOSurfaceRef input, int64_t pts, bool idr,
                      rn_vk_venc_frame_out_t *packet);
#endif
