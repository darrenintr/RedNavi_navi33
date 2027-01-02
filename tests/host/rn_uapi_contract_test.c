// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026 Helemen7 and RedNavi contributors

#include <stddef.h>
#include "rn_uapi.h"

// Published v15 selector numbers, sizes and offsets, independent of the
// header used to compile this test. Optional selectors extend the interface.
_Static_assert(RN_UAPI_VERSION == 15, "Review the wire assertions when changing versions");
_Static_assert(RN_UC_INFO == 0 && RN_UC_BO_CREATE == 1 && RN_UC_BO_FREE == 2, "INFO/BO selectors");
_Static_assert(RN_UC_SUBMIT == 3 && RN_UC_BO_WAIT == 4 && RN_UC_DIAG == 5, "Submit/diagnostic selectors");
_Static_assert(RN_UC_WAIT_SEQ == 6 && RN_UC_VA_MAP == 7 && RN_UC_VA_UNMAP == 8, "Wait/VA selectors");
_Static_assert(RN_UC_QUEUE_RESET == 9 && RN_UC_INFO_QUERY == 10, "Reset/DRM query selectors");
_Static_assert(RN_UC_SYNCOBJ_CREATE == 11 && RN_UC_SYNCOBJ_DESTROY == 12 &&
               RN_UC_SYNCOBJ_WAIT == 13 && RN_UC_SYNCOBJ_RESET == 14 &&
               RN_UC_SYNCOBJ_SIGNAL == 15 && RN_UC_SYNCOBJ_QUERY == 16 &&
               RN_UC_SYNCOBJ_TRANSFER == 17, "Syncobj selectors");
_Static_assert(RN_UC_VRAM_PEEK == 18 && RN_UC_PRESENT == 19 && RN_UC_FB_OVERRIDE == 20, "Display/VRAM selectors");
_Static_assert(RN_UC_NATIVE_COMPUTE == 21 && RN_UC_COMPUTE_CAPS == 22 && RN_UC_IRQ_STATE == 23, "Compute selectors");
_Static_assert(RN_UC_DCN_ACQUIRE == 24 && RN_UC_DCN_FINISH == 25 && RN_UC_BO_IMPORT_HOST == 26 &&
               RN_UC_DCN_LAB == 27 && RN_UC_SHARED_SURFACE == 28 && RN_UC_BO_USERPTR == 29, "Surface and host BO selectors");
_Static_assert(RN_UC_CAPS == 30 && RN_UC_BO_EXPORT == 31 && RN_UC_BO_IMPORT == 32 &&
               RN_UC_SYNCOBJ_EXPORT == 33 && RN_UC_SYNCOBJ_IMPORT == 34 &&
               RN_UC_SYNCOBJ_EXPORT_FENCE == 35 && RN_UC_SYNCOBJ_IMPORT_FENCE == 36, "Capability and sharing selectors");
_Static_assert(RN_UC_SMU_TELEMETRY == 37 && RN_UC_SMU_DPM_SET == 38, "SMU selectors");
_Static_assert(RN_CAP_GPU_CLOCK == 1 && RN_CAP_PRT == 2 && RN_CAP_SHARE == 4 &&
               RN_CAP_SMU_TELEMETRY == 8 && RN_CAP_SMU_DPM_SET == 16 &&
               RN_CAP_DISPLAY_ROLE == 32 && RN_CAP_DISPLAY_ROLE_ENFORCED == 64 &&
               RN_CAP_SHARED_SURFACE == 128 && RN_CAP_DCN_ASYNC_FENCE == 256 &&
               RN_CAP_VA_MTYPE_UC == 512 && RN_CAP_COMPUTE_CHAIN == 1024 &&
               RN_CAP_SDMA == 2048, "Capability bits");
_Static_assert(RN_SUBMIT_GFX == 1 && RN_SUBMIT_VCN == 2 && RN_SUBMIT_SDMA == 4, "Submit ring flags");
_Static_assert(RN_VA_MAP_PRT == 1 && RN_VA_MAP_REPLACE == 2 &&
               RN_VA_MAP_CLEAR == 4 && RN_VA_MAP_MTYPE_UC == 8, "VA map flags");
_Static_assert(RN_CAP_DCN_DAMAGE == 65536u && RN_DCN_DAMAGE_LIMIT == 1024u, "DCN comparison contract");
_Static_assert(sizeof(struct rn_uc_dcn_lease) == 16 && sizeof(struct rn_uc_dcn_comparison) == 24 &&
               sizeof(struct rn_uc_dcn_finish) == 24, "DCN lease layouts");
_Static_assert(RN_DCN_FINISH_ABORT == 0 && RN_DCN_FINISH_READY == 1 &&
               RN_DCN_FINISH_PENDING_GPU == 2, "DCN finish states");
_Static_assert(RN_SHARED_SURFACE_GRANT_TAG == ((1ull << 62) | (1ull << 61)), "Hardened shared-surface grant tag");
_Static_assert(RN_SHARED_SURF_FLAG_CONSUMER_ACTIVE == 1, "Shared-surface consumer-active flag");
_Static_assert(RN_INFO_SCANOUT_THIRD_SLOT == 1, "INFO request flag");

#define CHECK_LAYOUT(type, bytes, field, offset) \
    _Static_assert(sizeof(struct type) == bytes, #type " wire size"); \
    _Static_assert(offsetof(struct type, field) == offset, #type "." #field " wire offset")

CHECK_LAYOUT(rn_uc_info_request, 4, flags, 0);
CHECK_LAYOUT(rn_uc_info, 120, version, 0);
CHECK_LAYOUT(rn_uc_info, 120, fb_surfaces, 112);
CHECK_LAYOUT(rn_uc_caps, 32, reserved, 8);
_Static_assert(RN_UC_RESIDENCY == 39 && RN_CAP_RESIDENCY == 32768 && RN_BO_MOVABLE == 4, "Residency ABI");
CHECK_LAYOUT(rn_uc_residency, 528, handles, 16);
CHECK_LAYOUT(rn_uc_residency_result, 48, limit_bytes, 40);
CHECK_LAYOUT(drm_amdgpu_info, 32, query, 12);
CHECK_LAYOUT(drm_amdgpu_info, 32, query_fw.fw_type, 16);
CHECK_LAYOUT(rn_uc_bo_create, 16, flags, 8);
CHECK_LAYOUT(rn_uc_bo_info, 24, gpu_va, 8);
CHECK_LAYOUT(rn_uc_bo_userptr, 24, size, 8);
CHECK_LAYOUT(rn_uc_bo_import_result, 304, meta.umd_metadata, 48);
CHECK_LAYOUT(rn_uc_va_map, 32, offset, 16);
CHECK_LAYOUT(rn_uc_va_unmap, 16, size, 8);
CHECK_LAYOUT(drm_amdgpu_cs_chunk_syncobj_ref, 16, point, 8);
CHECK_LAYOUT(rn_uc_submit, 328, in, 24);
CHECK_LAYOUT(rn_uc_submit, 328, out, 152);
CHECK_LAYOUT(rn_uc_submit, 328, chain_va, 280);
CHECK_LAYOUT(rn_uc_submit, 328, ib_count, 316);
CHECK_LAYOUT(rn_uc_wait_seq_result, 16, status, 8);
CHECK_LAYOUT(rn_uc_syncobj_wait, 208, points, 80);
CHECK_LAYOUT(rn_uc_syncobj_array, 200, points, 72);
CHECK_LAYOUT(rn_uc_syncobj_transfer, 32, src_point, 8);
CHECK_LAYOUT(rn_uc_syncobj_fence_import, 24, fence, 8);
CHECK_LAYOUT(rn_uc_shared_surface_req, 32, iosurface_seed, 28);
CHECK_LAYOUT(rn_uc_shared_surface_resp, 16, generation, 8);
CHECK_LAYOUT(rn_uc_shared_surface_req_v2, 48, backing_addr, 32);
CHECK_LAYOUT(rn_uc_shared_surface_req_v2, 48, backing_bytes, 40);
CHECK_LAYOUT(rn_uc_shared_surface_resp_v2, 32, import_token, 16);
CHECK_LAYOUT(rn_uc_shared_surface_resp_v2, 32, flags, 24);
CHECK_LAYOUT(rn_uc_dcn_acquire, 16, width, 4);
CHECK_LAYOUT(rn_uc_dcn_lease, 16, surface, 8);
CHECK_LAYOUT(rn_uc_smu_telemetry_req, 8, pad, 4);
CHECK_LAYOUT(rn_uc_smu_telemetry, 220, gov_transitions, 218);
_Static_assert(RN_INFO_QUERY_RESET_STATE == 0x524E0001u, "Reset-state additive query ID");
CHECK_LAYOUT(rn_uc_reset_state, 16, vram_lost, 12);
CHECK_LAYOUT(rn_uc_smu_dpm_set_req, 16, min_mhz, 4);
CHECK_LAYOUT(rn_uc_smu_dpm_set_resp, 32, quarantined, 24);

int main(void)
{
    return 0;
}
