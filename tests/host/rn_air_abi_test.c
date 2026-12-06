// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026 Helemen7 and RedNavi contributors
// Compile-time ABI contract checks for RedNaviMTL/rn_air.h.
// Replaces manual struct-size and offset assertions previously kept in prose.

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include "rn_air.h"

_Static_assert(RN_AIR_MAX_BINDINGS == 64, "AIR ABI requires 64 binding slots");
_Static_assert(sizeof(rn_air_binding) == 60, "rn_air_binding ABI size mismatch");
_Static_assert(offsetof(rn_air_binding, kind) == 12, "rn_air_binding.kind offset mismatch");
_Static_assert(offsetof(rn_air_binding, lod_min) == 52, "rn_air_binding.lod_min offset mismatch");
_Static_assert(offsetof(rn_air_kernel_info, bindings) == 4, "rn_air_kernel_info.bindings offset mismatch");
_Static_assert(offsetof(rn_air_kernel_info, local_size) == 0xf04, "rn_air_kernel_info.local_size offset mismatch");
_Static_assert(offsetof(rn_air_kernel_info, dispatch_push_bytes) == 0xf1c, "rn_air_kernel_info.dispatch_push_bytes offset mismatch");
_Static_assert(offsetof(rn_air_kernel_info, set) == 0xf20, "rn_air_kernel_info.set offset mismatch");
_Static_assert(offsetof(rn_air_kernel_info, render_target_locations) == 0xf28, "rn_air_kernel_info.render_target_locations offset mismatch");
_Static_assert(offsetof(rn_air_kernel_info, required_subgroup_size) == 3920, "AIR v2 reflection boundary mismatch");
_Static_assert(sizeof(rn_air_kernel_info) == 3928, "AIR v3 reflection struct size mismatch");
_Static_assert(sizeof(rn_air_abi_layout) == 23u * sizeof(uint32_t), "rn_air_abi_layout field count mismatch");

_Static_assert(RN_AIR_BUFFER == 0, "RN_AIR_BUFFER enum value changed");
_Static_assert(RN_AIR_TEXTURE == 1, "RN_AIR_TEXTURE enum value changed");
_Static_assert(RN_AIR_STORAGE_IMAGE == 2, "RN_AIR_STORAGE_IMAGE enum value changed");
_Static_assert(RN_AIR_SAMPLER == 3, "RN_AIR_SAMPLER enum value changed");
_Static_assert(RN_AIR_STATIC_SAMPLER == 4, "RN_AIR_STATIC_SAMPLER enum value changed");
_Static_assert(RN_AIR_COLOR_INPUT == 6, "RN_AIR_COLOR_INPUT enum value changed");
_Static_assert(RN_AIR_THREADGROUP_BUFFER == 7, "RN_AIR_THREADGROUP_BUFFER enum value changed");
_Static_assert(RN_AIR_UNIFORM_BUFFER == 10, "RN_AIR_UNIFORM_BUFFER enum value changed");

int main(void) {
    printf("rn_air_abi_test: OK (bindings=%d, binding_bytes=%zu, kernel_info_bytes=%zu)\n",
           RN_AIR_MAX_BINDINGS, sizeof(rn_air_binding), sizeof(rn_air_kernel_info));
    return 0;
}
