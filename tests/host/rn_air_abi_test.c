// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026 Helemen7 and RedNavi contributors
// Compile-time ABI contract checks for RedNaviMTL/rn_air.h.
// Replaces manual struct-size and offset assertions previously kept in prose.

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include "rn_air.h"
#include "rn_vk.h"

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
_Static_assert(RN_AIR_HEAP_MARKER == 25, "RN_AIR_HEAP_MARKER enum value changed");
_Static_assert(RN_AIR_PUSH_FIELD == 26, "RN_AIR_PUSH_FIELD enum value changed");
_Static_assert(RN_AIR_STATIC_PUSH_SAMPLER == 28, "RN_AIR_STATIC_PUSH_SAMPLER enum value changed");
_Static_assert(RN_AIR_VERTEX_ATTR == 29, "RN_AIR_VERTEX_ATTR enum value changed");
_Static_assert(RN_PUSH_LOC_ARG_TABLE_BIT == 0x80000000u, "RN_PUSH_LOC_ARG_TABLE_BIT changed");
_Static_assert(RN_PUSH_ARGUMENT_TABLE_ADDR == 25, "RN_PUSH_ARGUMENT_TABLE_ADDR changed");
_Static_assert(RN_PUSH_CONSTEXPR_SAMPLER == 45, "RN_PUSH_CONSTEXPR_SAMPLER changed");
_Static_assert(RN_PUSH_CONSTANT_DATA_ADDR == 50, "RN_PUSH_CONSTANT_DATA_ADDR changed");
_Static_assert(RN_PUSH_TEXTURE_SIZE == 51, "RN_PUSH_TEXTURE_SIZE changed");
_Static_assert(RN_PUSH_ZERO_ADDR == 52, "RN_PUSH_ZERO_ADDR changed");
_Static_assert(RN_PUSH_SLOT_BOUNDS == 53, "RN_PUSH_SLOT_BOUNDS changed");
_Static_assert(RN_PUSH_TAIL_WORD == 54, "RN_PUSH_TAIL_WORD changed");
_Static_assert(sizeof(rn_air_identity_constants) == 8u * sizeof(uint32_t), "rn_air_identity_constants size mismatch");
_Static_assert(RN_AIR_VK_TILE_IMAGE == (1u << 14), "RN_AIR_VK_TILE_IMAGE bit changed");
_Static_assert(RN_AIR_VK_FEEDBACK_LOOP == (1u << 15), "RN_AIR_VK_FEEDBACK_LOOP bit changed");
_Static_assert(RN_AIR_VK_LINE_RASTER == (1u << 16), "RN_AIR_VK_LINE_RASTER bit changed");
_Static_assert(RN_AIR_VK_PIPELINE_ROBUSTNESS == (1u << 17), "RN_AIR_VK_PIPELINE_ROBUSTNESS bit changed");
_Static_assert(RN_AIR_VK_COOP_MATRIX == (1u << 18), "RN_AIR_VK_COOP_MATRIX bit changed");
_Static_assert(RN_AIR_VK_ALL_FEATURES == ((1u << 19) - 1u), "RN_AIR_VK_ALL_FEATURES mask mismatch");
_Static_assert(offsetof(rn_air_tess_result, info) >= offsetof(rn_air_tess_result, push_bytes), "tess_result layout mismatch");
_Static_assert(offsetof(rn_air_mesh_result, info) >= offsetof(rn_air_mesh_result, push_bytes), "mesh_result layout mismatch");
_Static_assert(offsetof(rn_air_tile_result, info) >= offsetof(rn_air_tile_result, uses_heap), "tile_result layout mismatch");

int main(void) {
    /* Verify push-slot collection deduplicates, respects stage/class limits, and ignores non-slot fields. */
    const rn_vk_push_field fields[] = {
        {RN_PUSH_ARGUMENT_TABLE_ADDR, 0, 0, 8},
        {RN_PUSH_SLOT_GUEST_BASE, 8 | RN_PUSH_LOC_ARG_TABLE_BIT, (0u << 24) | (0u << 16) | 3u, 8},
        {RN_PUSH_SLOT_BOUNDS, 16 | RN_PUSH_LOC_ARG_TABLE_BIT, (0u << 24) | (0u << 16) | 3u, 8},
        {RN_PUSH_SLOT_GUEST_BASE, 24, (1u << 24) | (1u << 16) | 40u, 8},
        {RN_PUSH_TEXTURE_SIZE, 32, (1u << 24) | (1u << 16) | 40u, 4},
        {RN_PUSH_SLOT_GUEST_BASE, 36, (2u << 24) | (1u << 16) | 2u, 8},
        {RN_PUSH_SLOT_GUEST_BASE, 44, (0u << 24) | (0u << 16) | 32u, 8}, /* out of range buffer slot */
        {RN_PUSH_SLOT_GUEST_BASE, 52, (2u << 24) | (1u << 16) | 16u, 8}, /* out of range sampler slot */
        {RN_PUSH_ZERO_ADDR, 60, 0, 8},
        {RN_PUSH_SLOT_GUEST_BASE, 68, (1u << 24) | (3u << 16) | 127u, 8}, /* mesh texture slot 127 */
    };
    rn_vk_push_slot slots[RN_VK_MAX_PUSH_SLOTS];
    const unsigned n = rn_vk_collect_push_slots(sizeof(fields) / sizeof(fields[0]), fields, slots, RN_VK_MAX_PUSH_SLOTS);
    if (n != 4u ||
        slots[0].slot_class != 0u || slots[0].stage != 0u || slots[0].slot_index != 3u ||
        slots[1].slot_class != 1u || slots[1].stage != 1u || slots[1].slot_index != 40u ||
        slots[2].slot_class != 2u || slots[2].stage != 1u || slots[2].slot_index != 2u ||
        slots[3].slot_class != 1u || slots[3].stage != 3u || slots[3].slot_index != 127u) {
        fprintf(stderr, "rn_air_abi_test: FAIL push slot collection (n=%u)\n", n);
        return 1;
    }
    printf("rn_air_abi_test: OK (bindings=%d, binding_bytes=%zu, kernel_info_bytes=%zu, identity_bytes=%zu, push_slots=%u)\n",
           RN_AIR_MAX_BINDINGS, sizeof(rn_air_binding), sizeof(rn_air_kernel_info), sizeof(rn_air_identity_constants), n);
    return 0;
}
