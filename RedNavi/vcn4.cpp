// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026 Helemen7 and RedNavi contributors
//
// The VCN 4.0.4 of the Navi 33 (RX 7600): start, the unified queue and stop.
//
// The order of the register writes follows what Linux does for a VCN 4.0 without dynamic power gating
// (vcn_v4_0_start, vcn_v4_0_mc_resume, vcn_v4_0_disable_static_power_gating, vcn_v4_0_stop); the register
// names and fields are the ones of the AMD vcn_4_0_0 headers (vcn_regs.h). Linux itself runs this card with
// dynamic power gating, so this path is the one a Linux booted with the power gating flags cleared takes.
// Two things differ on purpose: the write pointer goes through the register and not through a doorbell (so
// the doorbell range of the NBIO stays as it is), and the clock gating registers are left alone, as Linux
// leaves them on this card (AMD_CG_SUPPORT_VCN_MGCG).
//
// On the RX 7600 that path stops at the VCPU: the PSP owns the VCPU control register and the first cache
// window on this part, and the driver's writes to them do not take (measured 2026-11-26: VCPU_CNTL stayed
// 0x1ff00000, the cache window read back 0). rn_vcn4_dpg_prepare and rn_vcn4_dpg_finish follow the start
// Linux really uses here, vcn_v4_0_start_dpg_mode with the indirect register list the PSP applies. On the
// RX 7600 this reached step 16 with matching fence values and decoded H.264/HEVC reference frames. Everything is reached only with the boot-arg rednavi_navi33_vcn=1.

#include <IOKit/IOLib.h>      // before compat headers: their min() macro breaks libkern.h
#include <IOKit/IOLocks.h>
#include "vcn4.h"
#include "navi33_vcn.h"
#include "vcn_regs.h"
#include "nbio_regs.h"

#include <string.h>

// Values Linux keeps in amdgpu_vcn.h rather than in the register headers.
#define RN_UVD_STATUS_BUSY            0x00000004u   // UVD_STATUS__UVD_BUSY
#define RN_UVD_STATUS_IDLE            0x00000002u   // UVD_STATUS__IDLE
#define RN_UVD_PGFSM_STATUS_MASK      0x3F3FFFFFu   // the gates vcn_v4_0_disable_static_power_gating waits for

static IOLock *gVcnLock = nullptr;

int rn_vcn4_lock_init(void) {
    if (!gVcnLock) gVcnLock = IOLockAlloc();
    return gVcnLock ? 0 : -ENOMEM;
}

void rn_vcn4_lock_free(void) {
    if (gVcnLock) {
        IOLockFree(gVcnLock);
        gVcnLock = nullptr;
    }
}

// WREG32_P of Linux: the bits of `mask` are kept, the others become `val`.
#define VCN_WREG32_P(reg, val, mask) do { \
        const u32 o_ = adev->reg_offset[RN_VCN_HWIP][0][reg##_BASE_IDX] + (reg); \
        rn_wreg32(adev, o_, (rn_rreg32(adev, o_) & (mask)) | ((val) & ~(mask))); \
    } while (0)

// The write pointer reaches the firmware through the doorbell when the ring has one
// (vcn_v4_0_unified_ring_set_wptr), and through its register otherwise.
// Each commit is padded with NO_OP to 64 dwords, the align_mask of the ring on Linux: the pointer
// registers keep bits 4 to 22 only (UVD_RB_WPTR__RB_WPTR_MASK), so an unpadded pointer is dropped.
static inline void vcn4_commit_wptr(struct rn_device *adev, struct rn_vcn4_ring *ring) {
    while (ring->wptr & 63u) {
        ring->ring_cpu[ring->wptr] = rn_navi33::vcn::kCmdNoOp;
        ring->wptr = (ring->wptr + 1u) & (ring->ring_dwords - 1u);
    }
    __sync_synchronize();
    if (ring->doorbell_cpu) { *ring->doorbell_cpu = ring->wptr; __sync_synchronize(); }
    else WREG32_SOC15(RN_VCN, 0, regUVD_RB_WPTR, ring->wptr);
}

static inline void vcn4_ring_write_dw(struct rn_vcn4_ring *ring, u32 dw) {
    ring->ring_cpu[ring->wptr] = dw;
    ring->wptr = (ring->wptr + 1u) & (ring->ring_dwords - 1u);
}

static u32 vcn4_ring_free_dwords(struct rn_device *adev, const struct rn_vcn4_ring *ring) {
    const u32 rptr = RREG32_SOC15(RN_VCN, 0, regUVD_RB_RPTR) & (ring->ring_dwords - 1u);
    if (ring->wptr >= rptr)
        return (ring->ring_dwords - 1u) - (ring->wptr - rptr);
    return (rptr - ring->wptr) - 1u;
}

// vcn_v4_0_disable_clock_gating of Linux, the branch without AMD_CG_SUPPORT_VCN_MGCG: every clock of the
// block runs while the VCPU is started.
static void vcn4_disable_clock_gating(struct rn_device *adev, struct rn_vcn4_result *res) {
    res->trace[0] = RREG32_SOC15(RN_VCN, 0, regUVD_CGC_GATE);
    u32 data = RREG32_SOC15(RN_VCN, 0, regUVD_CGC_CTRL);
    res->trace[1] = data;
    data &= ~UVD_CGC_CTRL__DYN_CLOCK_MODE_MASK;
    data |= 1u << UVD_CGC_CTRL__CLK_GATE_DLY_TIMER__SHIFT;
    data |= 4u << UVD_CGC_CTRL__CLK_OFF_DELAY__SHIFT;
    WREG32_SOC15(RN_VCN, 0, regUVD_CGC_CTRL, data);

    data = RREG32_SOC15(RN_VCN, 0, regUVD_CGC_GATE);
    data &= ~(UVD_CGC_GATE__SYS_MASK | UVD_CGC_GATE__UDEC_MASK | UVD_CGC_GATE__MPEG2_MASK | UVD_CGC_GATE__REGS_MASK | UVD_CGC_GATE__RBC_MASK | UVD_CGC_GATE__LMI_MC_MASK | UVD_CGC_GATE__LMI_UMC_MASK | UVD_CGC_GATE__IDCT_MASK | UVD_CGC_GATE__MPRD_MASK | UVD_CGC_GATE__MPC_MASK | UVD_CGC_GATE__LBSI_MASK | UVD_CGC_GATE__LRBBM_MASK | UVD_CGC_GATE__UDEC_RE_MASK | UVD_CGC_GATE__UDEC_CM_MASK | UVD_CGC_GATE__UDEC_IT_MASK | UVD_CGC_GATE__UDEC_DB_MASK | UVD_CGC_GATE__UDEC_MP_MASK | UVD_CGC_GATE__WCB_MASK | UVD_CGC_GATE__VCPU_MASK | UVD_CGC_GATE__MMSCH_MASK);
    WREG32_SOC15(RN_VCN, 0, regUVD_CGC_GATE, data);
    for (u32 i = 0; i < 100; ++i) {
        if (RREG32_SOC15(RN_VCN, 0, regUVD_CGC_GATE) == 0u) break;
        IOSleep(1);
    }

    data = RREG32_SOC15(RN_VCN, 0, regUVD_CGC_CTRL);
    data &= ~(UVD_CGC_CTRL__UDEC_RE_MODE_MASK | UVD_CGC_CTRL__UDEC_CM_MODE_MASK | UVD_CGC_CTRL__UDEC_IT_MODE_MASK | UVD_CGC_CTRL__UDEC_DB_MODE_MASK | UVD_CGC_CTRL__UDEC_MP_MODE_MASK | UVD_CGC_CTRL__SYS_MODE_MASK | UVD_CGC_CTRL__UDEC_MODE_MASK | UVD_CGC_CTRL__MPEG2_MODE_MASK | UVD_CGC_CTRL__REGS_MODE_MASK | UVD_CGC_CTRL__RBC_MODE_MASK | UVD_CGC_CTRL__LMI_MC_MODE_MASK | UVD_CGC_CTRL__LMI_UMC_MODE_MASK | UVD_CGC_CTRL__IDCT_MODE_MASK | UVD_CGC_CTRL__MPRD_MODE_MASK | UVD_CGC_CTRL__MPC_MODE_MASK | UVD_CGC_CTRL__LBSI_MODE_MASK | UVD_CGC_CTRL__LRBBM_MODE_MASK | UVD_CGC_CTRL__WCB_MODE_MASK | UVD_CGC_CTRL__VCPU_MODE_MASK | UVD_CGC_CTRL__MMSCH_MODE_MASK);
    WREG32_SOC15(RN_VCN, 0, regUVD_CGC_CTRL, data);

    data = RREG32_SOC15(RN_VCN, 0, regUVD_SUVD_CGC_GATE);
    data |= (UVD_SUVD_CGC_GATE__SRE_MASK | UVD_SUVD_CGC_GATE__SIT_MASK | UVD_SUVD_CGC_GATE__SMP_MASK | UVD_SUVD_CGC_GATE__SCM_MASK | UVD_SUVD_CGC_GATE__SDB_MASK | UVD_SUVD_CGC_GATE__SRE_H264_MASK | UVD_SUVD_CGC_GATE__SRE_HEVC_MASK | UVD_SUVD_CGC_GATE__SIT_H264_MASK | UVD_SUVD_CGC_GATE__SIT_HEVC_MASK | UVD_SUVD_CGC_GATE__SCM_H264_MASK | UVD_SUVD_CGC_GATE__SCM_HEVC_MASK | UVD_SUVD_CGC_GATE__SDB_H264_MASK | UVD_SUVD_CGC_GATE__SDB_HEVC_MASK | UVD_SUVD_CGC_GATE__SCLR_MASK | UVD_SUVD_CGC_GATE__UVD_SC_MASK | UVD_SUVD_CGC_GATE__ENT_MASK | UVD_SUVD_CGC_GATE__SIT_HEVC_DEC_MASK | UVD_SUVD_CGC_GATE__SIT_HEVC_ENC_MASK | UVD_SUVD_CGC_GATE__SITE_MASK | UVD_SUVD_CGC_GATE__SRE_VP9_MASK | UVD_SUVD_CGC_GATE__SCM_VP9_MASK | UVD_SUVD_CGC_GATE__SIT_VP9_DEC_MASK | UVD_SUVD_CGC_GATE__SDB_VP9_MASK | UVD_SUVD_CGC_GATE__IME_HEVC_MASK);
    WREG32_SOC15(RN_VCN, 0, regUVD_SUVD_CGC_GATE, data);

    data = RREG32_SOC15(RN_VCN, 0, regUVD_SUVD_CGC_CTRL);
    data &= ~(UVD_SUVD_CGC_CTRL__SRE_MODE_MASK | UVD_SUVD_CGC_CTRL__SIT_MODE_MASK | UVD_SUVD_CGC_CTRL__SMP_MODE_MASK | UVD_SUVD_CGC_CTRL__SCM_MODE_MASK | UVD_SUVD_CGC_CTRL__SDB_MODE_MASK | UVD_SUVD_CGC_CTRL__SCLR_MODE_MASK | UVD_SUVD_CGC_CTRL__UVD_SC_MODE_MASK | UVD_SUVD_CGC_CTRL__ENT_MODE_MASK | UVD_SUVD_CGC_CTRL__IME_MODE_MASK | UVD_SUVD_CGC_CTRL__SITE_MODE_MASK);
    WREG32_SOC15(RN_VCN, 0, regUVD_SUVD_CGC_CTRL, data);

    res->trace[2] = RREG32_SOC15(RN_VCN, 0, regUVD_CGC_GATE);
    res->trace[3] = RREG32_SOC15(RN_VCN, 0, regUVD_CGC_CTRL);
    res->trace[15] = RREG32_SOC15(RN_VCN, 0, regUVD_SUVD_CGC_GATE);
}

void rn_vcn4_diag(struct rn_device *adev, u32 out[6]) {
    if (!adev || !out) return;
    if (!adev->reg_offset[RN_VCN_HWIP][0][1]) {
        memset(out, 0, 6 * sizeof(u32));
        return;
    }
    out[0] = RREG32_SOC15(RN_VCN, 0, regUVD_STATUS);
    out[1] = RREG32_SOC15(RN_VCN, 0, regUVD_POWER_STATUS);
    out[2] = RREG32_SOC15(RN_VCN, 0, regUVD_VCPU_CNTL);
    out[3] = RREG32_SOC15(RN_VCN, 0, regUVD_RB_RPTR);
    out[4] = RREG32_SOC15(RN_VCN, 0, regUVD_RB_WPTR);
    out[5] = RREG32_SOC15(RN_VCN, 0, regUVD_PGFSM_STATUS);
}

// The unified ring and the two start-up tests, shared by both starts. `base` is the step the ring
// programming counts as; the ring test and the fence test are base + 1 and base + 2.
static int vcn4_ring_bringup(struct rn_device *adev, struct rn_vcn4_ring *ring, struct rn_vcn4_result *res, u32 base) {
    rn_navi33::vcn::FwSharedVcn4 *shared = static_cast<rn_navi33::vcn::FwSharedVcn4 *>(ring->shared_cpu);
    res->step = base;
    if (ring->doorbell_cpu) {
        // nbio_v4_3_vcn_doorbell_range, instance 0: eight doorbells from the even one below the ring's.
        u32 range = RREG32_SOC15(RN_NBIO, 0, regS2A_DOORBELL_ENTRY_4_CTRL);
        range &= ~(0x00000001u | 0x0000003Eu | 0x0001FF80u | 0x01FE0000u | 0xF0000000u);
        range |= 0x1u | (0x4u << 1) | (((ring->doorbell_index & ~7u) << 7) & 0x0001FF80u) | (8u << 17) | (0x4u << 28);
        WREG32_SOC15(RN_NBIO, 0, regS2A_DOORBELL_ENTRY_4_CTRL, range);
        res->trace[14] = RREG32_SOC15(RN_NBIO, 0, regS2A_DOORBELL_ENTRY_4_CTRL);
    } else {
        WREG32_SOC15(RN_VCN, 0, regVCN_RB1_DB_CTRL, 0);
    }
    WREG32_SOC15(RN_VCN, 0, regUVD_RB_BASE_LO, lower_32_bits(ring->ring_gpu_va));
    WREG32_SOC15(RN_VCN, 0, regUVD_RB_BASE_HI, upper_32_bits(ring->ring_gpu_va));
    WREG32_SOC15(RN_VCN, 0, regUVD_RB_SIZE, ring->ring_dwords);
    WREG32_SOC15(RN_VCN, 0, regVCN_RB_ENABLE, RREG32_SOC15(RN_VCN, 0, regVCN_RB_ENABLE) & ~VCN_RB_ENABLE__RB1_EN_MASK);
    shared->sq.queue_mode |= rn_navi33::vcn::kFwQueueRingReset;
    __sync_synchronize();
    WREG32_SOC15(RN_VCN, 0, regUVD_RB_RPTR, 0);
    WREG32_SOC15(RN_VCN, 0, regUVD_RB_WPTR, 0);
    WREG32_SOC15(RN_VCN, 0, regUVD_RB_WPTR, RREG32_SOC15(RN_VCN, 0, regUVD_RB_RPTR));
    ring->wptr = RREG32_SOC15(RN_VCN, 0, regUVD_RB_WPTR) & (ring->ring_dwords - 1u);
    WREG32_SOC15(RN_VCN, 0, regVCN_RB_ENABLE, RREG32_SOC15(RN_VCN, 0, regVCN_RB_ENABLE) | VCN_RB_ENABLE__RB1_EN_MASK);
    shared->sq.queue_mode &= static_cast<uint8_t>(~(rn_navi33::vcn::kFwQueueRingReset | rn_navi33::vcn::kFwQueueDpgHoldOff));
    __sync_synchronize();
    if (ring->doorbell_cpu) {
        WREG32_SOC15(RN_VCN, 0, regVCN_RB1_DB_CTRL,
                     (ring->doorbell_index << VCN_RB1_DB_CTRL__OFFSET__SHIFT) | VCN_RB1_DB_CTRL__EN_MASK);
        res->trace[15] = RREG32_SOC15(RN_VCN, 0, regVCN_RB1_DB_CTRL);
    }
    (void)RREG32_SOC15(RN_VCN, 0, regUVD_STATUS);

    // 8. The ring test of Linux (amdgpu_vcn_enc_ring_test_ring): an END packet, and the read pointer moves.
    res->step = base + 1u;
    const u32 rptr0 = RREG32_SOC15(RN_VCN, 0, regUVD_RB_RPTR);
    vcn4_ring_write_dw(ring, rn_navi33::vcn::kCmdEnd);
    __sync_synchronize();
    vcn4_commit_wptr(adev, ring);
    bool moved = false;
    for (u32 i = 0; i < 1000; ++i) {
        res->rptr_after = RREG32_SOC15(RN_VCN, 0, regUVD_RB_RPTR);
        if (res->rptr_after != rptr0) { moved = true; break; }
        IOSleep(1);
    }
    res->wptr_after = RREG32_SOC15(RN_VCN, 0, regUVD_RB_WPTR);
    res->vcn_status_after = RREG32_SOC15(RN_VCN, 0, regUVD_STATUS);
    if (!moved) return -EIO;

    // 9. The fence a job ends with: the firmware writes the dword it is told to.
    res->step = base + 2u;
    const u32 magic = 0x56434E34u; // "VCN4"
    res->test_fence_expected = magic;
    if (!ring->test_fence_cpu || !ring->test_fence_gpu_va) return -EINVAL;
    *ring->test_fence_cpu = 0u;
    __sync_synchronize();
    u32 pkt[8];
    const u32 ndw = rn_navi33::vcn::buildFenceOnlyTest(pkt, 8u, ring->test_fence_gpu_va, magic);
    for (u32 i = 0; i < ndw; ++i) vcn4_ring_write_dw(ring, pkt[i]);
    __sync_synchronize();
    vcn4_commit_wptr(adev, ring);
    bool fenceOk = false;
    for (u32 i = 0; i < 1000; ++i) {
        __sync_synchronize();
        res->test_fence_observed = *ring->test_fence_cpu;
        if (res->test_fence_observed == magic) { fenceOk = true; break; }
        IOSleep(1);
    }
    res->rptr_after = RREG32_SOC15(RN_VCN, 0, regUVD_RB_RPTR);
    res->wptr_after = RREG32_SOC15(RN_VCN, 0, regUVD_RB_WPTR);
    res->vcn_status_after = RREG32_SOC15(RN_VCN, 0, regUVD_STATUS);
    if (!fenceOk) return -EIO;

    ring->active = 1;
    res->ok = 1;
    return 0;
}

int rn_vcn4_start(struct rn_device *adev, struct rn_vcn4_ring *ring, struct rn_vcn4_result *res) {
    if (!adev || !ring || !res) return -EINVAL;
    memset(res, 0, sizeof(*res));
    ring->active = 0;

    if (!adev->reg_offset[RN_VCN_HWIP][0][1] ||
        !ring->ring_cpu || !ring->shared_cpu || !ring->ring_gpu_va || !ring->shared_gpu_va ||
        !ring->state_gpu_va || !ring->stack_bytes || !ring->context_bytes ||
        !ring->fw_tmr_mc || !ring->fw_cache_bytes || (ring->fw_cache_bytes & 4095u) ||
        !ring->shared_bytes || (ring->shared_bytes & 4095u) ||
        ring->ring_bytes < rn_navi33::vcn::kUnifiedRingBytes ||
        (ring->ring_bytes & (ring->ring_bytes - 1u)) != 0u) {
        return -EINVAL;
    }
    ring->ring_dwords = ring->ring_bytes / 4u;
    ring->wptr = 0;

    // 1. The registers before anything is written. A block that is still gated answers 0 or all ones.
    res->step = 1;
    res->power_status_before = RREG32_SOC15(RN_VCN, 0, regUVD_POWER_STATUS);
    res->vcn_status_before = RREG32_SOC15(RN_VCN, 0, regUVD_STATUS);
    res->rptr_before = RREG32_SOC15(RN_VCN, 0, regUVD_RB_RPTR);
    res->pgfsm_status = RREG32_SOC15(RN_VCN, 0, regUVD_PGFSM_STATUS);
    if (res->power_status_before == 0xffffffffu && res->vcn_status_before == 0xffffffffu) return -ENODEV;

    memset(const_cast<u32 *>(ring->ring_cpu), 0, ring->ring_bytes);
    memset(ring->shared_cpu, 0, ring->shared_bytes);
    rn_navi33::vcn::FwSharedVcn4 *shared = static_cast<rn_navi33::vcn::FwSharedVcn4 *>(ring->shared_cpu);
    rn_navi33::vcn::initFwShared(*shared);
    __sync_synchronize();

    // 2. Every static power gate open (the branch Linux takes without AMD_PG_SUPPORT_VCN), then the status
    //    register reports all of them on.
    res->step = 2;
    WREG32_SOC15(RN_VCN, 0, regUVD_PGFSM_CONFIG,
                 (1u << UVD_PGFSM_CONFIG__UVDM_PWR_CONFIG__SHIFT) | (1u << UVD_PGFSM_CONFIG__UVDS_PWR_CONFIG__SHIFT) |
                 (1u << UVD_PGFSM_CONFIG__UVDLM_PWR_CONFIG__SHIFT) | (1u << UVD_PGFSM_CONFIG__UVDF_PWR_CONFIG__SHIFT) |
                 (1u << UVD_PGFSM_CONFIG__UVDTC_PWR_CONFIG__SHIFT) | (1u << UVD_PGFSM_CONFIG__UVDB_PWR_CONFIG__SHIFT) |
                 (1u << UVD_PGFSM_CONFIG__UVDTA_PWR_CONFIG__SHIFT) | (1u << UVD_PGFSM_CONFIG__UVDTD_PWR_CONFIG__SHIFT) |
                 (1u << UVD_PGFSM_CONFIG__UVDTE_PWR_CONFIG__SHIFT) | (1u << UVD_PGFSM_CONFIG__UVDE_PWR_CONFIG__SHIFT) |
                 (1u << UVD_PGFSM_CONFIG__UVDAB_PWR_CONFIG__SHIFT) | (1u << UVD_PGFSM_CONFIG__UVDTB_PWR_CONFIG__SHIFT) |
                 (1u << UVD_PGFSM_CONFIG__UVDNA_PWR_CONFIG__SHIFT) | (1u << UVD_PGFSM_CONFIG__UVDNB_PWR_CONFIG__SHIFT));
    bool gatesOpen = false;
    for (u32 i = 0; i < 200; ++i) {
        res->pgfsm_status = RREG32_SOC15(RN_VCN, 0, regUVD_PGFSM_STATUS);
        if ((res->pgfsm_status & RN_UVD_PGFSM_STATUS_MASK) == 0u) { gatesOpen = true; break; }
        IOSleep(1);
    }
    if (!gatesOpen) return -ETIMEDOUT;
    WREG32_SOC15(RN_VCN, 0, regUVD_POWER_STATUS, RREG32_SOC15(RN_VCN, 0, regUVD_POWER_STATUS) & ~0x103u);
    res->trace[13] = RREG32_SOC15(RN_VCN, 0, regUVD_POWER_STATUS);

    // 3. Busy, the VCPU's clock, no interrupts yet, the memory interface out of reset, the multiplexers.
    res->step = 3;
    WREG32_SOC15(RN_VCN, 0, regUVD_STATUS, RREG32_SOC15(RN_VCN, 0, regUVD_STATUS) | RN_UVD_STATUS_BUSY);
    res->trace[14] = RREG32_SOC15(RN_VCN, 0, regUVD_STATUS);
    vcn4_disable_clock_gating(adev, res);
    res->trace[4] = RREG32_SOC15(RN_VCN, 0, regUVD_VCPU_CNTL);
    VCN_WREG32_P(regUVD_VCPU_CNTL, UVD_VCPU_CNTL__CLK_EN_MASK, ~UVD_VCPU_CNTL__CLK_EN_MASK);
    res->trace[5] = RREG32_SOC15(RN_VCN, 0, regUVD_VCPU_CNTL);
    VCN_WREG32_P(regUVD_MASTINT_EN, 0u, ~UVD_MASTINT_EN__VCPU_EN_MASK);
    VCN_WREG32_P(regUVD_LMI_CTRL2, 0u, ~UVD_LMI_CTRL2__STALL_ARB_UMC_MASK);
    WREG32_SOC15(RN_VCN, 0, regUVD_SOFT_RESET, RREG32_SOC15(RN_VCN, 0, regUVD_SOFT_RESET) &
                 ~(UVD_SOFT_RESET__LMI_SOFT_RESET_MASK | UVD_SOFT_RESET__LMI_UMC_SOFT_RESET_MASK));
    WREG32_SOC15(RN_VCN, 0, regUVD_LMI_CTRL, RREG32_SOC15(RN_VCN, 0, regUVD_LMI_CTRL) |
                 UVD_LMI_CTRL__WRITE_CLEAN_TIMER_EN_MASK | UVD_LMI_CTRL__MASK_MC_URGENT_MASK |
                 UVD_LMI_CTRL__DATA_COHERENCY_EN_MASK | UVD_LMI_CTRL__VCPU_DATA_COHERENCY_EN_MASK);
    res->trace[6] = RREG32_SOC15(RN_VCN, 0, regUVD_SOFT_RESET);
    res->trace[7] = RREG32_SOC15(RN_VCN, 0, regUVD_LMI_CTRL);
    WREG32_SOC15(RN_VCN, 0, regUVD_MPC_CNTL, (RREG32_SOC15(RN_VCN, 0, regUVD_MPC_CNTL) & ~UVD_MPC_CNTL__REPLACEMENT_MODE_MASK) |
                 (0x2u << UVD_MPC_CNTL__REPLACEMENT_MODE__SHIFT));
    WREG32_SOC15(RN_VCN, 0, regUVD_MPC_SET_MUXA0,
                 (0x1u << UVD_MPC_SET_MUXA0__VARA_1__SHIFT) | (0x2u << UVD_MPC_SET_MUXA0__VARA_2__SHIFT) |
                 (0x3u << UVD_MPC_SET_MUXA0__VARA_3__SHIFT) | (0x4u << UVD_MPC_SET_MUXA0__VARA_4__SHIFT));
    WREG32_SOC15(RN_VCN, 0, regUVD_MPC_SET_MUXB0,
                 (0x1u << UVD_MPC_SET_MUXB0__VARB_1__SHIFT) | (0x2u << UVD_MPC_SET_MUXB0__VARB_2__SHIFT) |
                 (0x3u << UVD_MPC_SET_MUXB0__VARB_3__SHIFT) | (0x4u << UVD_MPC_SET_MUXB0__VARB_4__SHIFT));
    WREG32_SOC15(RN_VCN, 0, regUVD_MPC_SET_MUX,
                 (0x0u << UVD_MPC_SET_MUX__SET_0__SHIFT) | (0x1u << UVD_MPC_SET_MUX__SET_1__SHIFT) |
                 (0x2u << UVD_MPC_SET_MUX__SET_2__SHIFT));

    // 4. The windows of the VCPU: the firmware where the PSP put it, the stack, the context, and the shared
    //    page outside the cache.
    res->step = 4;
    WREG32_SOC15(RN_VCN, 0, regUVD_LMI_VCPU_CACHE_64BIT_BAR_LOW, lower_32_bits(ring->fw_tmr_mc));
    WREG32_SOC15(RN_VCN, 0, regUVD_LMI_VCPU_CACHE_64BIT_BAR_HIGH, upper_32_bits(ring->fw_tmr_mc));
    WREG32_SOC15(RN_VCN, 0, regUVD_VCPU_CACHE_OFFSET0, 0);
    WREG32_SOC15(RN_VCN, 0, regUVD_VCPU_CACHE_SIZE0, ring->fw_cache_bytes);
    WREG32_SOC15(RN_VCN, 0, regUVD_LMI_VCPU_CACHE1_64BIT_BAR_LOW, lower_32_bits(ring->state_gpu_va));
    WREG32_SOC15(RN_VCN, 0, regUVD_LMI_VCPU_CACHE1_64BIT_BAR_HIGH, upper_32_bits(ring->state_gpu_va));
    WREG32_SOC15(RN_VCN, 0, regUVD_VCPU_CACHE_OFFSET1, 0);
    WREG32_SOC15(RN_VCN, 0, regUVD_VCPU_CACHE_SIZE1, ring->stack_bytes);
    const u64 context = ring->state_gpu_va + ring->stack_bytes;
    WREG32_SOC15(RN_VCN, 0, regUVD_LMI_VCPU_CACHE2_64BIT_BAR_LOW, lower_32_bits(context));
    WREG32_SOC15(RN_VCN, 0, regUVD_LMI_VCPU_CACHE2_64BIT_BAR_HIGH, upper_32_bits(context));
    WREG32_SOC15(RN_VCN, 0, regUVD_VCPU_CACHE_OFFSET2, 0);
    WREG32_SOC15(RN_VCN, 0, regUVD_VCPU_CACHE_SIZE2, ring->context_bytes);
    WREG32_SOC15(RN_VCN, 0, regUVD_LMI_VCPU_NC0_64BIT_BAR_LOW, lower_32_bits(ring->shared_gpu_va));
    WREG32_SOC15(RN_VCN, 0, regUVD_LMI_VCPU_NC0_64BIT_BAR_HIGH, upper_32_bits(ring->shared_gpu_va));
    WREG32_SOC15(RN_VCN, 0, regUVD_VCPU_NONCACHE_OFFSET0, 0);
    WREG32_SOC15(RN_VCN, 0, regUVD_VCPU_NONCACHE_SIZE0, ring->shared_bytes);

    res->trace[8] = RREG32_SOC15(RN_VCN, 0, regUVD_LMI_VCPU_CACHE_64BIT_BAR_LOW);
    res->trace[9] = RREG32_SOC15(RN_VCN, 0, regUVD_LMI_VCPU_CACHE_64BIT_BAR_HIGH);
    res->trace[10] = RREG32_SOC15(RN_VCN, 0, regUVD_VCPU_CACHE_SIZE0);

    // 5. The tiling register and the VCPU's access to the registers.
    res->step = 5;
    WREG32_SOC15(RN_VCN, 0, regUVD_GFX10_ADDR_CONFIG, ring->gb_addr_config);
    VCN_WREG32_P(regUVD_RB_ARB_CTRL, 0u, ~UVD_RB_ARB_CTRL__VCPU_DIS_MASK);

    // 6. The VCPU out of reset; the firmware answers with bit 1 of the status. Linux resets the VCPU again
    //    when it stays silent for a second, ten times; three are enough to tell here.
    res->step = 6;
    VCN_WREG32_P(regUVD_VCPU_CNTL, 0u, ~UVD_VCPU_CNTL__BLK_RST_MASK);
    res->trace[11] = RREG32_SOC15(RN_VCN, 0, regUVD_VCPU_CNTL);
    bool reported = false;
    for (u32 attempt = 0; attempt < 3 && !reported; ++attempt) {
        for (u32 i = 0; i < 100; ++i) {
            res->vcn_status_after = RREG32_SOC15(RN_VCN, 0, regUVD_STATUS);
            if (res->vcn_status_after & RN_UVD_STATUS_IDLE) { reported = true; break; }
            IOSleep(10);
        }
        if (reported) break;
        VCN_WREG32_P(regUVD_VCPU_CNTL, UVD_VCPU_CNTL__BLK_RST_MASK, ~UVD_VCPU_CNTL__BLK_RST_MASK);
        IOSleep(10);
        VCN_WREG32_P(regUVD_VCPU_CNTL, 0u, ~UVD_VCPU_CNTL__BLK_RST_MASK);
        IOSleep(10);
        res->vcpu_resets++;
    }
    res->vcpu_cntl = RREG32_SOC15(RN_VCN, 0, regUVD_VCPU_CNTL);
    res->power_status_after = RREG32_SOC15(RN_VCN, 0, regUVD_POWER_STATUS);
    res->trace[12] = RREG32_SOC15(RN_VCN, 0, regUVD_LMI_STATUS);
    if (!reported) return -ETIMEDOUT;

    // 7. Interrupts of the VCPU on, the busy mark off, and the unified ring: disabled while its registers
    //    are written, with the firmware told to reset its side of the queue.
    res->step = 7;
    VCN_WREG32_P(regUVD_MASTINT_EN, UVD_MASTINT_EN__VCPU_EN_MASK, ~UVD_MASTINT_EN__VCPU_EN_MASK);
    VCN_WREG32_P(regUVD_STATUS, 0u, ~(2u << UVD_STATUS__VCPU_REPORT__SHIFT));
    return vcn4_ring_bringup(adev, ring, res, 7u);
}

// Fields the DPG start needs that the generated header does not carry (AMD vcn_4_0_0_sh_mask.h).
#define RN_UVD_VCPU_CNTL_PRB_TIMEOUT_VAL_SHIFT      0x14
#define RN_UVD_LMI_CTRL_REQ_MODE_MASK               0x00000200u
#define RN_UVD_LMI_CTRL_CRC_RESET_MASK              0x00004000u
#define RN_UVD_LMI_CTRL_WRITE_CLEAN_TIMER_SHIFT     0x0
#define RN_UVD_LMI_CTRL2_RE_OFLD_MIF_WR_REQ_NUM_SHIFT 0x11

// SOC15_DPG_MODE_OFFSET of Linux for the first instance.
#define VCN_DPG_PUT(reg, value) do { \
        if (n + 2u > cap) return -ENOSPC; \
        ring->sram_cpu[n++] = rn_navi33::vcn::dpgInternalOffset(adev->reg_offset[RN_VCN_HWIP][0][reg##_BASE_IDX] + (reg)); \
        ring->sram_cpu[n++] = (value); \
    } while (0)

int rn_vcn4_dpg_prepare(struct rn_device *adev, struct rn_vcn4_ring *ring, struct rn_vcn4_result *res) {
    if (!adev || !ring || !res) return -EINVAL;
    memset(res, 0, sizeof(*res));
    ring->active = 0;
    ring->sram_bytes = 0;
    if (!adev->reg_offset[RN_VCN_HWIP][0][1] ||
        !ring->ring_cpu || !ring->shared_cpu || !ring->ring_gpu_va || !ring->shared_gpu_va ||
        !ring->state_gpu_va || !ring->stack_bytes || !ring->context_bytes ||
        !ring->shared_bytes || (ring->shared_bytes & 4095u) ||
        !ring->sram_cpu || !ring->sram_gpu_va || ring->sram_capacity < 512u ||
        ring->ring_bytes < rn_navi33::vcn::kUnifiedRingBytes ||
        (ring->ring_bytes & (ring->ring_bytes - 1u)) != 0u) {
        return -EINVAL;
    }
    ring->ring_dwords = ring->ring_bytes / 4u;
    ring->wptr = 0;

    res->step = 11;
    res->power_status_before = RREG32_SOC15(RN_VCN, 0, regUVD_POWER_STATUS);
    res->vcn_status_before = RREG32_SOC15(RN_VCN, 0, regUVD_STATUS);
    res->rptr_before = RREG32_SOC15(RN_VCN, 0, regUVD_RB_RPTR);
    res->pgfsm_status = RREG32_SOC15(RN_VCN, 0, regUVD_PGFSM_STATUS);

    memset(const_cast<u32 *>(ring->ring_cpu), 0, ring->ring_bytes);
    memset(ring->shared_cpu, 0, ring->shared_bytes);
    rn_navi33::vcn::initFwShared(*static_cast<rn_navi33::vcn::FwSharedVcn4 *>(ring->shared_cpu));
    __sync_synchronize();

    // The register anti-hang mechanism off, then dynamic power gating on.
    res->step = 12;
    VCN_WREG32_P(regUVD_POWER_STATUS, 1u, ~UVD_POWER_STATUS__UVD_POWER_STATUS_MASK);
    WREG32_SOC15(RN_VCN, 0, regUVD_POWER_STATUS, RREG32_SOC15(RN_VCN, 0, regUVD_POWER_STATUS) |
                 UVD_POWER_STATUS__UVD_PG_MODE_MASK | UVD_POWER_STATUS__UVD_PG_EN_MASK);
    res->trace[0] = RREG32_SOC15(RN_VCN, 0, regUVD_POWER_STATUS);

    // The list, in the order of vcn_v4_0_start_dpg_mode. The clock gating entries are left out as Linux
    // leaves them out on this card (AMD_CG_SUPPORT_VCN_MGCG), and so are the RAS ones. The first cache
    // window and the base of the second are zero in the list: the PSP knows where it put the firmware.
    res->step = 13;
    const u32 cap = ring->sram_capacity / 4u;
    u32 n = 0;
    memset(ring->sram_cpu, 0, ring->sram_capacity);
    const u32 vcpu = 0xFFu << RN_UVD_VCPU_CNTL_PRB_TIMEOUT_VAL_SHIFT;
    VCN_DPG_PUT(regUVD_VCPU_CNTL, vcpu | UVD_VCPU_CNTL__CLK_EN_MASK | UVD_VCPU_CNTL__BLK_RST_MASK);
    VCN_DPG_PUT(regUVD_MASTINT_EN, 0u);
    VCN_DPG_PUT(regUVD_LMI_CTRL, UVD_LMI_CTRL__WRITE_CLEAN_TIMER_EN_MASK | RN_UVD_LMI_CTRL_REQ_MODE_MASK |
                RN_UVD_LMI_CTRL_CRC_RESET_MASK | UVD_LMI_CTRL__MASK_MC_URGENT_MASK |
                UVD_LMI_CTRL__DATA_COHERENCY_EN_MASK | UVD_LMI_CTRL__VCPU_DATA_COHERENCY_EN_MASK |
                (8u << RN_UVD_LMI_CTRL_WRITE_CLEAN_TIMER_SHIFT) | 0x00100000u);
    VCN_DPG_PUT(regUVD_MPC_CNTL, 0x2u << UVD_MPC_CNTL__REPLACEMENT_MODE__SHIFT);
    VCN_DPG_PUT(regUVD_MPC_SET_MUXA0,
                (0x1u << UVD_MPC_SET_MUXA0__VARA_1__SHIFT) | (0x2u << UVD_MPC_SET_MUXA0__VARA_2__SHIFT) |
                (0x3u << UVD_MPC_SET_MUXA0__VARA_3__SHIFT) | (0x4u << UVD_MPC_SET_MUXA0__VARA_4__SHIFT));
    VCN_DPG_PUT(regUVD_MPC_SET_MUXB0,
                (0x1u << UVD_MPC_SET_MUXB0__VARB_1__SHIFT) | (0x2u << UVD_MPC_SET_MUXB0__VARB_2__SHIFT) |
                (0x3u << UVD_MPC_SET_MUXB0__VARB_3__SHIFT) | (0x4u << UVD_MPC_SET_MUXB0__VARB_4__SHIFT));
    VCN_DPG_PUT(regUVD_MPC_SET_MUX,
                (0x0u << UVD_MPC_SET_MUX__SET_0__SHIFT) | (0x1u << UVD_MPC_SET_MUX__SET_1__SHIFT) |
                (0x2u << UVD_MPC_SET_MUX__SET_2__SHIFT));
    // vcn_v4_0_mc_resume_dpg_mode, indirect, firmware loaded by the PSP.
    VCN_DPG_PUT(regUVD_LMI_VCPU_CACHE_64BIT_BAR_LOW, 0u);
    VCN_DPG_PUT(regUVD_LMI_VCPU_CACHE_64BIT_BAR_HIGH, 0u);
    VCN_DPG_PUT(regUVD_VCPU_CACHE_OFFSET0, 0u);
    VCN_DPG_PUT(regUVD_VCPU_CACHE_SIZE0, 0u);
    VCN_DPG_PUT(regUVD_LMI_VCPU_CACHE1_64BIT_BAR_LOW, 0u);
    VCN_DPG_PUT(regUVD_LMI_VCPU_CACHE1_64BIT_BAR_HIGH, 0u);
    VCN_DPG_PUT(regUVD_VCPU_CACHE_OFFSET1, 0u);
    VCN_DPG_PUT(regUVD_VCPU_CACHE_SIZE1, ring->stack_bytes);
    const u64 context = ring->state_gpu_va + ring->stack_bytes;
    VCN_DPG_PUT(regUVD_LMI_VCPU_CACHE2_64BIT_BAR_LOW, lower_32_bits(context));
    VCN_DPG_PUT(regUVD_LMI_VCPU_CACHE2_64BIT_BAR_HIGH, upper_32_bits(context));
    VCN_DPG_PUT(regUVD_VCPU_CACHE_OFFSET2, 0u);
    VCN_DPG_PUT(regUVD_VCPU_CACHE_SIZE2, ring->context_bytes);
    VCN_DPG_PUT(regUVD_LMI_VCPU_NC0_64BIT_BAR_LOW, lower_32_bits(ring->shared_gpu_va));
    VCN_DPG_PUT(regUVD_LMI_VCPU_NC0_64BIT_BAR_HIGH, upper_32_bits(ring->shared_gpu_va));
    VCN_DPG_PUT(regUVD_VCPU_NONCACHE_OFFSET0, 0u);
    VCN_DPG_PUT(regUVD_VCPU_NONCACHE_SIZE0, ring->shared_bytes);
    VCN_DPG_PUT(regUVD_GFX10_ADDR_CONFIG, ring->gb_addr_config);
    // The VCPU out of reset, the memory interface, the interrupt of the VCPU.
    VCN_DPG_PUT(regUVD_VCPU_CNTL, vcpu | UVD_VCPU_CNTL__CLK_EN_MASK);
    VCN_DPG_PUT(regUVD_LMI_CTRL2, 0x1fu << RN_UVD_LMI_CTRL2_RE_OFLD_MIF_WR_REQ_NUM_SHIFT);
    VCN_DPG_PUT(regUVD_MASTINT_EN, UVD_MASTINT_EN__VCPU_EN_MASK);
    __sync_synchronize();
    ring->sram_bytes = n * 4u;
    res->trace[1] = ring->sram_bytes;
    return 0;
}

int rn_vcn4_dpg_finish(struct rn_device *adev, struct rn_vcn4_ring *ring, struct rn_vcn4_result *res) {
    if (!adev || !ring || !res || !ring->sram_bytes) return -EINVAL;
    res->trace[2] = RREG32_SOC15(RN_VCN, 0, regUVD_POWER_STATUS);
    res->trace[3] = RREG32_SOC15(RN_VCN, 0, regUVD_STATUS);
    const int rc = vcn4_ring_bringup(adev, ring, res, 14u);
    res->power_status_after = RREG32_SOC15(RN_VCN, 0, regUVD_POWER_STATUS);
    res->vcpu_cntl = RREG32_SOC15(RN_VCN, 0, regUVD_VCPU_CNTL);
    res->trace[4] = RREG32_SOC15(RN_VCN, 0, regUVD_LMI_VCPU_CACHE_64BIT_BAR_LOW);
    res->trace[5] = RREG32_SOC15(RN_VCN, 0, regUVD_LMI_VCPU_CACHE_64BIT_BAR_HIGH);
    res->trace[6] = RREG32_SOC15(RN_VCN, 0, regUVD_VCPU_CACHE_SIZE0);
    res->trace[7] = RREG32_SOC15(RN_VCN, 0, regUVD_LMI_VCPU_CACHE2_64BIT_BAR_LOW);
    res->trace[8] = RREG32_SOC15(RN_VCN, 0, regUVD_LMI_STATUS);
    res->trace[9] = RREG32_SOC15(RN_VCN, 0, regUVD_LMI_CTRL);
    res->trace[10] = RREG32_SOC15(RN_VCN, 0, regUVD_PGFSM_STATUS);
    res->trace[11] = RREG32_SOC15(RN_VCN, 0, regVCN_RB_ENABLE);
    res->trace[12] = RREG32_SOC15(RN_VCN, 0, regUVD_RB_BASE_LO);
    res->trace[13] = RREG32_SOC15(RN_VCN, 0, regUVD_MASTINT_EN);
    return rc;
}

int rn_vcn4_submit_ib_ex(struct rn_device *adev, struct rn_vcn4_ring *ring,
                         u64 ib_va, u32 ib_dwords, u64 fence_gpu_va, u32 fence_seq, u32 vmid, int emit_trap) {
    if (!adev || !ring || !ring->active || !ring->ring_cpu) return -ENODEV;
    if (!ib_va || !ib_dwords || (ib_va & 3ull) || !fence_gpu_va || (fence_gpu_va & 3ull))
        return -EINVAL;

    // Emit VCN_ENC_CMD_TRAP when the Navi 33 OSSSYS IH owner is active so VCN
    // fence waiters wake immediately on SOC21_IH_CLIENTID_VCN (0x10 / 0x77)
    // instead of sleeping on the polling timer.
    u32 pkt[16];
    const u32 ndw = rn_navi33::vcn::buildUnifiedJob(
        pkt, 16u, vmid, ib_va, ib_dwords, fence_gpu_va, fence_seq, emit_trap != 0);
    if (!ndw) return -EINVAL;

    if (gVcnLock) IOLockLock(gVcnLock);
    // Bounded wait for ring space (~1 s max) before reporting -EAGAIN.
    bool space = false;
    for (u32 tries = 0; tries < 1000; ++tries) {
        if (vcn4_ring_free_dwords(adev, ring) >= 64u) {
            space = true;
            break;
        }
        if (tries < 50) IODelay(20);
        else IOSleep(1);
    }
    if (!space) {
        if (gVcnLock) IOLockUnlock(gVcnLock);
        return -EAGAIN;
    }

    for (u32 i = 0; i < ndw; ++i) vcn4_ring_write_dw(ring, pkt[i]);
    __sync_synchronize();
    vcn4_commit_wptr(adev, ring);

    if (gVcnLock) IOLockUnlock(gVcnLock);
    return 0;
}

int rn_vcn4_submit_ib(struct rn_device *adev, struct rn_vcn4_ring *ring,
                      u64 ib_va, u32 ib_dwords, u64 fence_gpu_va, u32 fence_seq, u32 vmid) {
    return rn_vcn4_submit_ib_ex(adev, ring, ib_va, ib_dwords, fence_gpu_va, fence_seq, vmid, 0);
}

int rn_vcn4_soft_reset(struct rn_device *adev, struct rn_vcn4_ring *ring) {
    if (!adev || !ring || !ring->ring_cpu || !ring->shared_cpu) return -ENODEV;
    if (gVcnLock) IOLockLock(gVcnLock);
    rn_navi33::vcn::FwSharedVcn4 *shared = static_cast<rn_navi33::vcn::FwSharedVcn4 *>(ring->shared_cpu);
    // Signal FW_QUEUE_RING_RESET, reset ring pointers, and re-arm unified ring.
    shared->sq.queue_mode |= rn_navi33::vcn::kFwQueueRingReset;
    __sync_synchronize();
    WREG32_SOC15(RN_VCN, 0, regVCN_RB_ENABLE,
                 RREG32_SOC15(RN_VCN, 0, regVCN_RB_ENABLE) & ~VCN_RB_ENABLE__RB1_EN_MASK);
    WREG32_SOC15(RN_VCN, 0, regUVD_RB_RPTR, 0);
    WREG32_SOC15(RN_VCN, 0, regUVD_RB_WPTR, 0);
    ring->wptr = 0;
    for (u32 i = 0; i < ring->ring_dwords; ++i) ring->ring_cpu[i] = rn_navi33::vcn::kCmdNoOp;
    __sync_synchronize();
    WREG32_SOC15(RN_VCN, 0, regVCN_RB_ENABLE,
                 RREG32_SOC15(RN_VCN, 0, regVCN_RB_ENABLE) | VCN_RB_ENABLE__RB1_EN_MASK);
    shared->sq.queue_mode &= static_cast<uint8_t>(~rn_navi33::vcn::kFwQueueRingReset);
    __sync_synchronize();
    // Verify the VCPU resumes processing via a fence-only test packet.
    int rc = 0;
    if (ring->test_fence_cpu && ring->test_fence_gpu_va) {
        const u32 seq = 0x52535401u;
        *ring->test_fence_cpu = 0;
        u32 pkt[8];
        const u32 ndw = rn_navi33::vcn::buildFenceOnlyTest(pkt, 8u, ring->test_fence_gpu_va, seq);
        for (u32 i = 0; i < ndw; ++i) vcn4_ring_write_dw(ring, pkt[i]);
        __sync_synchronize();
        vcn4_commit_wptr(adev, ring);
        bool ok = false;
        for (u32 i = 0; i < 500; ++i) {
            if (*ring->test_fence_cpu == seq) { ok = true; break; }
            IOSleep(1);
        }
        ring->active = ok ? 1 : 0;
        rc = ok ? 0 : -ETIMEDOUT;
    }
    if (gVcnLock) IOLockUnlock(gVcnLock);
    return rc;
}

// The end of vcn_v4_0_stop without its waits for an idle memory interface: the kext is going away, the VCPU
// is stopped where it is. The power gates stay open.
void rn_vcn4_stop(struct rn_device *adev, struct rn_vcn4_ring *ring) {
    if (!adev || !ring) return;
    if (gVcnLock) IOLockLock(gVcnLock);
    if (ring->active && adev->reg_offset[RN_VCN_HWIP][0][1]) {
        VCN_WREG32_P(regUVD_LMI_CTRL2, UVD_LMI_CTRL2__STALL_ARB_UMC_MASK, ~UVD_LMI_CTRL2__STALL_ARB_UMC_MASK);
        VCN_WREG32_P(regUVD_RB_ARB_CTRL, UVD_RB_ARB_CTRL__VCPU_DIS_MASK, ~UVD_RB_ARB_CTRL__VCPU_DIS_MASK);
        VCN_WREG32_P(regUVD_VCPU_CNTL, UVD_VCPU_CNTL__BLK_RST_MASK, ~UVD_VCPU_CNTL__BLK_RST_MASK);
        VCN_WREG32_P(regUVD_VCPU_CNTL, 0u, ~UVD_VCPU_CNTL__CLK_EN_MASK);
        WREG32_SOC15(RN_VCN, 0, regUVD_SOFT_RESET, RREG32_SOC15(RN_VCN, 0, regUVD_SOFT_RESET) | UVD_SOFT_RESET__LMI_UMC_SOFT_RESET_MASK);
        WREG32_SOC15(RN_VCN, 0, regUVD_SOFT_RESET, RREG32_SOC15(RN_VCN, 0, regUVD_SOFT_RESET) | UVD_SOFT_RESET__LMI_SOFT_RESET_MASK);
        WREG32_SOC15(RN_VCN, 0, regUVD_STATUS, 0);
    }
    ring->active = 0;
    if (gVcnLock) IOLockUnlock(gVcnLock);
}
