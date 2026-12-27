// SPDX-License-Identifier: BSD-3-Clause
#pragma once
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// In-process decoder registration only. The caller controls process admission,
// invokes this outside Metal enumeration and the loader lock, and keeps the
// dylib loaded for the lifetime of VideoToolbox. Zero leaves system selection
// unchanged. Nonzero bits correspond to RN_VDEC_MASK_* in rn_vk_video.h.
__attribute__((visibility("default"))) uint32_t RedNaviVTRegisterDecoders(void);

#ifdef __cplusplus
}
#endif
