// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026 Helemen7 and RedNavi contributors
//
// In-process VideoToolbox bridge for RedNavi VCN 4.0 hardware video decode.
// Installed inside non-WindowServer processes (browsers, media tools) when the
// shared rn_vk device has an active VK_QUEUE_VIDEO_DECODE_BIT_KHR queue.
// Rebinds public <VideoToolbox/VideoToolbox.h> GOT slots so browsers get VCN
// hardware decode over the already-open RADV VkDevice with zero extra VMIDs.
#ifndef REDNAVI_RN_VT_BRIDGE_H
#define REDNAVI_RN_VT_BRIDGE_H

#include "rn_vk.h"

#ifdef __cplusplus
extern "C" {
#endif

// Install the VideoToolbox bridge backed by the shared rn_vk device.
// Safe to call multiple times (idempotent). No-op in WindowServer, when
// RN_VIDEO_DISABLE=1 or RN_VT_BRIDGE_DISABLE=1, or when VCN decode is absent.
// Returns 1 if hardware VideoToolbox bridging is active, 0 otherwise.
int rn_vt_bridge_install(rn_vk *vk);

// Returns non-zero if the VideoToolbox bridge is installed and active.
int rn_vt_bridge_active(void);

#ifdef __cplusplus
}
#endif

#endif
