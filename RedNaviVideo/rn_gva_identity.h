// SPDX-License-Identifier: BSD-3-Clause
#pragma once
#include <stdint.h>
#ifndef __cplusplus
#include <stdbool.h>
#endif

// Shared by the accelerator and the VA vendor bundle. This is the AMD
// renderer family, not a PCI ID or a Metal registry ID.
#define RN_GVA_RENDERER 0x01020000u
#define RN_GVA_NAME "RedNaviVADriver"
#define RN_GVA_CODEC "AMDVCN4"

// A separate, explicit bring-up switch. The legacy bit-7 report must never
// overlap this one. In particular its HEVC metadata is for a different ABI.
static inline bool rn_gva_can_publish(uint32_t request, uint32_t accel_flags, uint32_t device,
                                      bool compute_ok, uint32_t ready, uint32_t major,
                                      uint32_t expected, uint32_t observed) {
    return request == 1 && !(accel_flags & 128u) && device == 0x7480 &&
           compute_ok && ready == 1 && major == 4 && expected && expected == observed;
}
