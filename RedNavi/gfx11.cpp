// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026 Helemen7 and RedNavi contributors

#include <IOKit/IOLib.h>      // before the compat headers: their min() macro breaks libkern.h
#include "gfx11.h"
#include "gfx11_csb.h"

#include <string.h>

#include <linux/delay.h>
#include "rn/hooks.h"      // rn_now_ns(): the monotonic clock of the compat layer
#include "gc_regs.h"
#include "mes_v11_api_def.h"
#include "navi33_vm_invalidate.h"
#include "osssys_regs.h"
#include "nbio_regs.h"
#include "mmhub_regs.h"
#include "navi33_irq_owner.h"
#include "navi33_irq_eop.h"
#include "navi33_sdma_queue.h"
#include "navi33_gfx_cg.h"

// The retained gc_regs.h values match the already exercised Navi32 v3_0_3
// address layout. GC11.0.2 uses gfxhub_v3_0 and the gc_11_0_0 offsets below
// (Linux v6.12 gfx_v11_0.c/gfxhub_v3_0.c include that header). CP, RLC, MES
// and all field masks agree; only these GCMC/GCVM addresses differ. Resolve
// the named register before adding VMID strides, never by subtracting from
// an already combined MMIO address, where unrelated IPs can overlap.
static u32 nativeGcRegister(u32 reg) {
    if (reg == regGCMC_VM_AGP_BASE) return 0x167cu;
    if (reg == regGCMC_VM_AGP_BOT) return 0x167bu;
    if (reg == regGCMC_VM_AGP_TOP) return 0x167au;
    if (reg == regGCMC_VM_FB_LOCATION_BASE) return 0x1678u;
    if (reg == regGCMC_VM_FB_LOCATION_TOP) return 0x1679u;
    if (reg == regGCMC_VM_MX_L1_TLB_CNTL) return 0x167fu;
    if (reg == regGCMC_VM_SYSTEM_APERTURE_HIGH_ADDR) return 0x167eu;
    if (reg == regGCMC_VM_SYSTEM_APERTURE_LOW_ADDR) return 0x167du;
    if (reg == regGCVM_CONTEXT0_CNTL) return 0x1688u;
    if (reg == regGCVM_CONTEXT0_PAGE_TABLE_BASE_ADDR_HI32) return 0x16f4u;
    if (reg == regGCVM_CONTEXT0_PAGE_TABLE_BASE_ADDR_LO32) return 0x16f3u;
    if (reg == regGCVM_CONTEXT0_PAGE_TABLE_END_ADDR_HI32) return 0x1734u;
    if (reg == regGCVM_CONTEXT0_PAGE_TABLE_END_ADDR_LO32) return 0x1733u;
    if (reg == regGCVM_CONTEXT0_PAGE_TABLE_START_ADDR_HI32) return 0x1714u;
    if (reg == regGCVM_CONTEXT0_PAGE_TABLE_START_ADDR_LO32) return 0x1713u;
    if (reg == regGCVM_CONTEXT1_CNTL) return 0x1689u;
    if (reg == regGCVM_CONTEXT1_PAGE_TABLE_BASE_ADDR_HI32) return 0x16f6u;
    if (reg == regGCVM_CONTEXT1_PAGE_TABLE_BASE_ADDR_LO32) return 0x16f5u;
    if (reg == regGCVM_CONTEXT1_PAGE_TABLE_END_ADDR_HI32) return 0x1736u;
    if (reg == regGCVM_CONTEXT1_PAGE_TABLE_END_ADDR_LO32) return 0x1735u;
    if (reg == regGCVM_CONTEXT1_PAGE_TABLE_START_ADDR_HI32) return 0x1716u;
    if (reg == regGCVM_CONTEXT1_PAGE_TABLE_START_ADDR_LO32) return 0x1715u;
    if (reg == regGCVM_INVALIDATE_ENG17_ACK) return 0x16ceu;
    if (reg == regGCVM_INVALIDATE_ENG17_ADDR_RANGE_HI32) return 0x16f2u;
    if (reg == regGCVM_INVALIDATE_ENG17_ADDR_RANGE_LO32) return 0x16f1u;
    if (reg == regGCVM_INVALIDATE_ENG17_REQ) return 0x16bcu;
    if (reg == regGCVM_INVALIDATE_ENG17_SEM) return 0x16aau;
    if (reg == regGCVM_L2_CNTL) return 0x15bcu;
    if (reg == regGCVM_L2_CNTL2) return 0x15bdu;
    if (reg == regGCVM_L2_CNTL3) return 0x15beu;
    if (reg == regGCVM_L2_CNTL4) return 0x15d4u;
    if (reg == regGCVM_L2_CNTL5) return 0x15dau;
    if (reg == regGCVM_L2_CONTEXT1_IDENTITY_APERTURE_HIGH_ADDR_HI32) return 0x15d1u;
    if (reg == regGCVM_L2_CONTEXT1_IDENTITY_APERTURE_HIGH_ADDR_LO32) return 0x15d0u;
    if (reg == regGCVM_L2_CONTEXT1_IDENTITY_APERTURE_LOW_ADDR_HI32) return 0x15cfu;
    if (reg == regGCVM_L2_CONTEXT1_IDENTITY_APERTURE_LOW_ADDR_LO32) return 0x15ceu;
    if (reg == regGCVM_L2_CONTEXT_IDENTITY_PHYSICAL_OFFSET_HI32) return 0x15d3u;
    if (reg == regGCVM_L2_CONTEXT_IDENTITY_PHYSICAL_OFFSET_LO32) return 0x15d2u;
    if (reg == regGCVM_L2_PROTECTION_FAULT_ADDR_HI32) return 0x15cau;
    if (reg == regGCVM_L2_PROTECTION_FAULT_ADDR_LO32) return 0x15c9u;
    if (reg == regGCVM_L2_PROTECTION_FAULT_CNTL) return 0x15c4u;
    if (reg == regGCVM_L2_PROTECTION_FAULT_CNTL2) return 0x15c5u;
    if (reg == regGCVM_L2_PROTECTION_FAULT_DEFAULT_ADDR_HI32) return 0x15ccu;
    if (reg == regGCVM_L2_PROTECTION_FAULT_DEFAULT_ADDR_LO32) return 0x15cbu;
    if (reg == regGCVM_L2_PROTECTION_FAULT_STATUS) return 0x15c8u;
    return reg;
}

static u32 gfxSoc15Offset(struct rn_device *adev, u32 ip, u32 inst,
                         u32 baseIndex, u32 reg) {
    if (ip == RN_GC_HWIP && baseIndex == 0u &&
        adev->gfxhub_variant == RN_GFXHUB_NAVI33_V3_0)
        reg = nativeGcRegister(reg);
    return adev->reg_offset[ip][inst][baseIndex] + reg;
}

// Scope the translation to this GC implementation. Other drivers, discovery
// reads, PSP and MMHUB retain their own register maps.
#undef RREG32_SOC15
#undef WREG32_SOC15
#undef SOC15_REG_OFFSET
#define SOC15_REG_OFFSET(ip, inst, reg) gfxSoc15Offset(adev, ip##_HWIP, inst, reg##_BASE_IDX, reg)
#define RREG32_SOC15(ip, inst, reg) rn_rreg32(adev, gfxSoc15Offset(adev, ip##_HWIP, inst, reg##_BASE_IDX, reg))
#define WREG32_SOC15(ip, inst, reg, value) rn_wreg32(adev, gfxSoc15Offset(adev, ip##_HWIP, inst, reg##_BASE_IDX, reg), value)

// Native MES memory has one explicit backing and a separately supplied GPU
// mapping. Every offset below is relative to that retained allocation. Legacy
// non-MES paths continue to use rn_vram_* with actual VRAM offsets.
static rn_mes::Workspace gMesMemory;
static rn_mes::Error gMesMemoryError = rn_mes::Error::Ok;
static bool gMappedUsesMes = false;
static u32 mesVramRead(void *context, rn_mes::VramOffset offset) {
    return rn_vram_rd32(static_cast<rn_device *>(context), offset.value);
}
static void mesVramWrite(void *context, rn_mes::VramOffset offset, u32 value) {
    rn_vram_wr32(static_cast<rn_device *>(context), offset.value, value);
}
static inline u32 mesRd32(struct rn_device *adev, u64 off) {
    u32 value = 0;
    if (gMesMemoryError != rn_mes::Error::Ok) return value;
    gMesMemoryError = gMesMemory.read32(off, &value, mesVramRead, adev);
    return value;
}
static inline void mesWr32(struct rn_device *adev, u64 off, u32 v) {
    if (gMesMemoryError != rn_mes::Error::Ok) return;
    gMesMemoryError = gMesMemory.write32(off, v, mesVramWrite, adev);
}
static inline void mesWriteRingDwords(struct rn_device *adev, u64 offset, u32 mask,
                                      u32 wptr, const u32 *packet, u32 count) {
    if (gMesMemoryError != rn_mes::Error::Ok) return;
    if (gMesMemory.tryWriteHostRing(offset, mask + 1u, wptr, packet, count)) return;
    for (u32 i = 0; i < count; ++i)
        mesWr32(adev, offset + ((wptr + i) & mask) * 4, packet[i]);
}
static u64 mesGpuAddress(u64 off, u64 bytes = 4, u64 alignment = 4) {
    rn_mes::Region region;
    if (gMesMemoryError != rn_mes::Error::Ok) return 0;
    gMesMemoryError = gMesMemory.region(off, bytes, alignment, &region);
    return region.gpu.value;
}
static bool mesQueue(u64 block, u32 bytes, rn_mes::Queue *queue) {
    if (gMesMemoryError != rn_mes::Error::Ok) return false;
    gMesMemoryError = gMesMemory.queue(block, bytes, queue);
    return gMesMemoryError == rn_mes::Error::Ok;
}


namespace {

// SDMA packet header: op in bits 7:0, sub_op in bits 15:8 (sdma_v6_0_pkt_open.h).
const u32 kSdmaOpWrite = 2, kSdmaSubopWriteLinear = 0;

inline u32 sdmaReg(struct rn_device *adev, u32 reg, u32 baseIdx) {
    return adev->reg_offset[RN_GC_HWIP][0][baseIdx] + reg;
}

}

// Note: the reg argument must reach RREG32_SOC15 unexpanded (it pastes reg##_BASE_IDX), so these are used directly below.
#define SDR(r) rn_rreg32(adev, sdmaReg(adev, r, r##_BASE_IDX))
#define SDW(r, v) rn_wreg32(adev, sdmaReg(adev, r, r##_BASE_IDX), (v))

extern "C" {

// The absolute offset of a register of the hub, the way the MES needs it.
// The firmware writes the offset it is given into the register file of the
// hub, so it has to be the offset of the register in the whole aperture:
// the base of the segment from the IP discovery plus the offset inside it.
// Linux hands the firmware the same value (SOC15_REG_OFFSET), and the units
// are dwords (soc15_common.h multiplies the offset by four, and
// gfx_v11_0_rreg32 reads ports[hwip].base + (reg << 2)). On this card the
// request register of invalidate engine 17 is at 0x1260 + 0x16bc = 0x291c.
u32 rn_navi33_gc_offset(struct rn_device *adev, u32 baseIdx, u32 reg) {
    if (!adev) return 0;
    return gfxSoc15Offset(adev, RN_GC_HWIP, 0, baseIdx, reg);
}

void rn_gart_clear(struct rn_device *adev, const struct rn_gmc *gmc) {
    const u64 pages = ((gmc->gart_end - gmc->gart_start) >> 12) + 1;
    for (u64 o = 0; o < pages * 8; o += 4) rn_vram_wr32(adev, gmc->pt_vram_offset + o, 0);   // every PTE invalid
}

static IOLock *gFlushLock;              // invalidation engine 17 is one request/acknowledge register pair: one flush at a time

// Invalidates the TLBs of every VMID in `mask` (bit n = VMID n) through engine 17, the one Linux uses for flushes done by register (amdgpu_gmc_flush_gpu_tlb).
static u32 gFlushFailures, gFlushLastAck;   // flushes whose acknowledge never came, and the last acknowledge register read
// Linux writes this request from the GFX firmware once the KIQ or the MES runs (amdgpu_gmc_fw_reg_write_reg_wait) and skips the
// GFXHUB entirely while the GFX is off (gmc_v11_0_flush_gpu_tlb). A request written by the CPU is not acknowledged on Navi33, so every
// step of it is recorded: the semaphore says whether the engine was busy, the request read back says whether the write was taken, and
// the acknowledge says whether the invalidation ran.
static int flushVmids(struct rn_device *adev, u32 mask, struct rn_gart_flush_result *out) {
    if (gFlushLock) IOLockLock(gFlushLock);
    if (out) memset(out, 0, sizeof(*out));
    u32 req = 0;                                                             // gfxhub_v3_0_3_get_invalidate_req(flush type 0)
    req = REG_SET_FIELD(req, GCVM_INVALIDATE_ENG17_REQ, PER_VMID_INVALIDATE_REQ, mask);
    req = REG_SET_FIELD(req, GCVM_INVALIDATE_ENG17_REQ, FLUSH_TYPE, 0);
    req = REG_SET_FIELD(req, GCVM_INVALIDATE_ENG17_REQ, INVALIDATE_L2_PTES, 1);
    req = REG_SET_FIELD(req, GCVM_INVALIDATE_ENG17_REQ, INVALIDATE_L2_PDE0, 1);
    req = REG_SET_FIELD(req, GCVM_INVALIDATE_ENG17_REQ, INVALIDATE_L2_PDE1, 1);
    req = REG_SET_FIELD(req, GCVM_INVALIDATE_ENG17_REQ, INVALIDATE_L2_PDE2, 1);
    req = REG_SET_FIELD(req, GCVM_INVALIDATE_ENG17_REQ, INVALIDATE_L1_PTES, 1);
    req = REG_SET_FIELD(req, GCVM_INVALIDATE_ENG17_REQ, CLEAR_PROTECTION_FAULT_STATUS_ADDR, 0);
    if (out) {
        out->semBefore = RREG32_SOC15(RN_GC, 0, regGCVM_INVALIDATE_ENG17_SEM);
        out->ackBefore = RREG32_SOC15(RN_GC, 0, regGCVM_INVALIDATE_ENG17_ACK);
        out->cpStatBefore = RREG32_SOC15(RN_GC, 0, regCP_STAT);
        out->rangeLo = RREG32_SOC15(RN_GC, 0, regGCVM_INVALIDATE_ENG17_ADDR_RANGE_LO32);
        out->rangeHi = RREG32_SOC15(RN_GC, 0, regGCVM_INVALIDATE_ENG17_ADDR_RANGE_HI32);
    }
    WREG32_SOC15(RN_GC, 0, regGCVM_INVALIDATE_ENG17_REQ, req);
    if (out) {
        out->reqWritten = req;
        out->reqReadback = RREG32_SOC15(RN_GC, 0, regGCVM_INVALIDATE_ENG17_REQ);
    }
    int rc = -1;
    u32 polls = 0;
    // The engine takes the request and works on it while the command processor
    // is busy, so the acknowledge, the engine semaphore and the command
    // processor are watched together over the whole window. Linux waits
    // adev->usec_timeout (100 ms); the window is longer here because the
    // answer to "does it ever finish" is worth more than the boot time.
    const u64 startNs = rn_now_ns();
    const u64 windowNs = 800ull * 1000000ull;
    const u64 sampleNs = 100ull * 1000000ull;
    u64 nextSampleNs = startNs;
    while (rn_now_ns() - startNs < windowNs) {
        gFlushLastAck = RREG32_SOC15(RN_GC, 0, regGCVM_INVALIDATE_ENG17_ACK);
        ++polls;
        const u64 nowNs = rn_now_ns();
        if (out && out->sampleCount < RN_GART_FLUSH_SAMPLES && nowNs >= nextSampleNs) {
            const u32 n = out->sampleCount++;
            out->cpStatSamples[n] = RREG32_SOC15(RN_GC, 0, regCP_STAT);
            out->ackSamples[n] = gFlushLastAck;
            out->semSamples[n] = RREG32_SOC15(RN_GC, 0, regGCVM_INVALIDATE_ENG17_SEM);
            out->sampleElapsedUs[n] = (u32)((nowNs - startNs) / 1000ull);
            nextSampleNs += sampleNs;
        }
        if ((gFlushLastAck & mask) == mask) { rc = 0; break; }
        udelay(1);
    }
    if (rc) gFlushFailures++;
    // The engine acknowledged but a changed PTE was still used on hardware (gart-dynamic test): also do what rn_gfxhub_enable does to
    // start from empty caches, pulse the L1 TLB and L2 cache invalidation in GCVM_L2_CNTL2.
    u32 tmp = RREG32_SOC15(RN_GC, 0, regGCVM_L2_CNTL2);
    tmp = REG_SET_FIELD(tmp, GCVM_L2_CNTL2, INVALIDATE_ALL_L1_TLBS, 1);
    tmp = REG_SET_FIELD(tmp, GCVM_L2_CNTL2, INVALIDATE_L2_CACHE, 1);
    WREG32_SOC15(RN_GC, 0, regGCVM_L2_CNTL2, tmp);
    if (out) out->globalInvalidated = 1;
    udelay(100);
    if (out) {
        out->l2Cntl2After = RREG32_SOC15(RN_GC, 0, regGCVM_L2_CNTL2);
        out->l2Cntl2Cleared = (out->l2Cntl2After & 3u) == 0u ? 1u : 0u;
        out->semAfter = RREG32_SOC15(RN_GC, 0, regGCVM_INVALIDATE_ENG17_SEM);
        out->ackLast = gFlushLastAck;
        out->polls = polls;
        out->rc = rc;
        out->cpStatAfter = RREG32_SOC15(RN_GC, 0, regCP_STAT);
        out->elapsedUs = (u32)((rn_now_ns() - startNs) / 1000ull);
    }
    if (gFlushLock) IOLockUnlock(gFlushLock);
    return rc;
}

void rn_gart_prepare_invalidation(struct rn_device *adev) {
    // Linux gfxhub_v3_0_program_invalidation() programs all 18 engines.
    // RedNavi currently reserves engine 17 for register-driven VM flushes,
    // so at minimum initialize that engine's full 48-bit address range
    // before its first request.
    WREG32_SOC15(RN_GC, 0, regGCVM_INVALIDATE_ENG17_ADDR_RANGE_LO32,
                 0xffffffffu);
    WREG32_SOC15(RN_GC, 0, regGCVM_INVALIDATE_ENG17_ADDR_RANGE_HI32,
                 0x1fu);
}

int rn_gart_flush(struct rn_device *adev) { return flushVmids(adev, 1, nullptr); }

int rn_gart_flush_ex(struct rn_device *adev, u32 mask, struct rn_gart_flush_result *out) {
    return flushVmids(adev, mask, out);
}

// The global invalidation of the GFXHUB: the whole L1 TLB and the L2 cache, the
// same bits Linux writes when it enables the hub (gfxhub_v3_0_init_cache_regs).
// The per VMID request of the invalidate engine is a different path: on Navi33
// it takes the engine and never comes back, and the translation unit stays busy
// for good (the command processor reports UTCL2IU_BUSY from then on). The global
// invalidation is what a page table that was just written needs, and the hub
// answers it from the CPU.
int rn_gart_invalidate_global(struct rn_device *adev, struct rn_gart_flush_result *out) {
    if (out) memset(out, 0, sizeof(*out));
    u32 tmp = RREG32_SOC15(RN_GC, 0, regGCVM_L2_CNTL2);
    tmp = REG_SET_FIELD(tmp, GCVM_L2_CNTL2, INVALIDATE_ALL_L1_TLBS, 1);
    tmp = REG_SET_FIELD(tmp, GCVM_L2_CNTL2, INVALIDATE_L2_CACHE, 1);
    if (out) {
        out->cpStatBefore = RREG32_SOC15(RN_GC, 0, regCP_STAT);
        out->ackBefore = RREG32_SOC15(RN_GC, 0, regGCVM_INVALIDATE_ENG17_ACK);
        out->semBefore = RREG32_SOC15(RN_GC, 0, regGCVM_INVALIDATE_ENG17_SEM);
    }
    WREG32_SOC15(RN_GC, 0, regGCVM_L2_CNTL2, tmp);
    const u64 startNs = rn_now_ns();
    for (u32 i = 0; i < 10000u; i++) {          // up to ~10 ms for the bits to clear
        if ((RREG32_SOC15(RN_GC, 0, regGCVM_L2_CNTL2) & 3u) == 0u) break;
        udelay(1);
    }
    if (out) {
        out->globalInvalidated = 1;
        out->l2Cntl2After = RREG32_SOC15(RN_GC, 0, regGCVM_L2_CNTL2);
        out->l2Cntl2Cleared = (out->l2Cntl2After & 3u) == 0u ? 1u : 0u;
        out->ackLast = RREG32_SOC15(RN_GC, 0, regGCVM_INVALIDATE_ENG17_ACK);
        out->semAfter = RREG32_SOC15(RN_GC, 0, regGCVM_INVALIDATE_ENG17_SEM);
        out->cpStatAfter = RREG32_SOC15(RN_GC, 0, regCP_STAT);
        out->elapsedUs = (u32)((rn_now_ns() - startNs) / 1000ull);
    }
    return 0;
}

// gfx_v11_0_cp_gfx_enable(adev, false): the command processor is halted (the ME
// and the PFP) and then waited for. Linux does this before it touches the GC,
// and it is the only way the GC gets quiet enough for an invalidation to
// finish.
u32 rn_cp_halt(struct rn_device *adev, u32 timeoutUs, u32 *cpStatOut) {
    u32 tmp = RREG32_SOC15(RN_GC, 0, regCP_ME_CNTL);
    tmp = REG_SET_FIELD(tmp, CP_ME_CNTL, ME_HALT, 1);
    tmp = REG_SET_FIELD(tmp, CP_ME_CNTL, PFP_HALT, 1);
    WREG32_SOC15(RN_GC, 0, regCP_ME_CNTL, tmp);
    const u64 startNs = rn_now_ns();
    u32 elapsedUs = 0;
    u32 stat = 0xffffffffu;
    for (u32 i = 0; i < timeoutUs; i++) {
        stat = RREG32_SOC15(RN_GC, 0, regCP_STAT);
        if (stat == 0) break;
        udelay(1);
    }
    elapsedUs = (u32)((rn_now_ns() - startNs) / 1000ull);
    if (cpStatOut) *cpStatOut = stat;
    return stat == 0 ? elapsedUs : 0xffffffffu;
}

// gfx_v11_0_cp_gfx_enable(adev, true): let the command processor run again.
void rn_cp_unhalt(struct rn_device *adev) {
    u32 tmp = RREG32_SOC15(RN_GC, 0, regCP_ME_CNTL);
    tmp = REG_SET_FIELD(tmp, CP_ME_CNTL, ME_HALT, 0);
    tmp = REG_SET_FIELD(tmp, CP_ME_CNTL, PFP_HALT, 0);
    WREG32_SOC15(RN_GC, 0, regCP_ME_CNTL, tmp);
}

// Reads back the registers that rn_gfxhub_enable programs, so that a later failure can be told apart from a hub that never answered.
void rn_gfxhub_read_state(struct rn_device *adev, struct rn_gfxhub_state *out) {
    if (!out) return;
    out->context0Cntl = RREG32_SOC15(RN_GC, 0, regGCVM_CONTEXT0_CNTL);
    out->l1TlbCntl = RREG32_SOC15(RN_GC, 0, regGCMC_VM_MX_L1_TLB_CNTL);
    out->l2Cntl = RREG32_SOC15(RN_GC, 0, regGCVM_L2_CNTL);
    out->ptBaseLo = RREG32_SOC15(RN_GC, 0, regGCVM_CONTEXT0_PAGE_TABLE_BASE_ADDR_LO32);
    out->ptBaseHi = RREG32_SOC15(RN_GC, 0, regGCVM_CONTEXT0_PAGE_TABLE_BASE_ADDR_HI32);
    out->faultStatus = RREG32_SOC15(RN_GC, 0, regGCVM_L2_PROTECTION_FAULT_STATUS);
}

int rn_gart_update_page(struct rn_device *adev, const struct rn_gmc *gmc, u32 page, u64 bus) {
    if (bus) {
        rn_gart_map_page(adev, gmc, page, bus);
    } else {
        const u64 slot = gmc->pt_vram_offset + (u64)page * 8;
        rn_vram_wr32(adev, slot, 0); rn_vram_wr32(adev, slot + 4, 0);
    }
    return rn_gart_flush(adev);
}

u64 rn_vram_pte(u64 vram_offset) {            // a page of local VRAM at that offset (not the MC address: the PTE of a user address space takes the offset): valid, readable, writeable, executable, not system, not snooped, MTYPE_NC (0, Linux's default for local memory on GC 11)
    return (vram_offset & 0x0000FFFFFFFFF000ull) | 0x1ull | 0x10ull | 0x20ull | 0x40ull;
}

u64 rn_vram_pte_frag(u64 vram_offset, u32 frag) {
    return rn_vram_pte(vram_offset) | ((static_cast<u64>(frag) & 0x1full) << 7);
}

u64 rn_prt_pte(void) {                        // the PTE of an unbacked range (Linux AMDGPU_VM_PAGE_PRT; the bit numbers are amdgpu_vm.h's): gmc_v11_0_get_vm_pte sets PRT|SNOOPED|LOG|SYSTEM and clears VALID on top of flags 0, amdgpu_vm_pte_update_flags adds nothing for an entry that already carries PRT (the EXECUTABLE workaround needs VALID and PRT both clear, and the no-retry fixup needs the NORETRY mask), and gmc_v11 has no set_prt. The GPU reads the range as zero and drops writes to it. Read from the Linux sources, never run here.
    return (1ull << 51) | (1ull << 55) | (1ull << 1) | (1ull << 2);
}

bool rn_gpu_clock_counter(struct rn_device *adev, u64 *out) {
    // gfx_v11_0_get_gpu_clock_counter, non-SRIOV path (gfx_v11_0.c): SMUIO regGOLDEN_TSC_COUNT_UPPER/LOWER at dword offsets 0x2d/0x2e, BASE_IDX 1
    // (smuio_13_0_6_offset.h, the header gfx_v11_0.c includes for SMUIO below IP 15.0.0, which the Navi 33's SMUIO is). Read the upper, the lower, the upper
    // again; when the upper changed between the two reads the lower is read once more, so the pair is consistent. The answer is lower | upper << 32.
    // Read from the Linux sources, never run here.
    if (!adev || !out) return false;
    const u32 base = adev->reg_offset[RN_SMUIO_HWIP][0][1];
    if (!base) return false;
    const u64 hiPre = rn_rreg32(adev, base + 0x2d);
    u64 lo = rn_rreg32(adev, base + 0x2e);
    const u64 hiAfter = rn_rreg32(adev, base + 0x2d);
    if (hiPre != hiAfter) lo = rn_rreg32(adev, base + 0x2e);
    *out = lo | (hiAfter << 32);
    return true;
}

u64 rn_system_pte(u64 bus, bool read_only) {
    const u64 kMtypeUc = 3ull;
    const u64 executable = 1ull << 4, writable = 1ull << 6;
    const u64 access = read_only ? 0 : executable | writable;
    return (bus & 0x0000FFFFFFFFF000ull) | 0x1ull | 0x2ull | 0x4ull | 0x20ull | access | (kMtypeUc << 48);
}

// A page of system memory that a program's data lives in (the IOSurfaces the compositor samples and renders into): the same as above with MTYPE_NC (0), what Linux maps GTT buffers
// with by default, so the GPU's caches can hold the data (it stays coherent through SNOOPED). With MTYPE_UC every texel fetch is an uncached read over PCIe; measured 2026-11-08, a
// compositor pass took 3 to 5 ms. The GART (the MES ring, kernel structures) keeps MTYPE_UC.
u64 rn_system_pte_nc(u64 bus, bool read_only) {
    const u64 executable = 1ull << 4, writable = 1ull << 6;
    const u64 access = read_only ? 0 : executable | writable;
    return (bus & 0x0000FFFFFFFFF000ull) | 0x1ull | 0x2ull | 0x4ull | 0x20ull | access;
}

void rn_gart_map_page(struct rn_device *adev, const struct rn_gmc *gmc, u32 page, u64 bus) {
    // The PTE Linux writes for a GTT page: amdgpu_ttm_tt_pte_flags = amdgpu_ttm_tt_pde_flags (VALID | SYSTEM, plus SNOOPED for cached memory) | gart_pte_flags
    // (gmc_v11_0_gart_init: AMDGPU_PTE_MTYPE_NV10(MTYPE_UC) | AMDGPU_PTE_EXECUTABLE) | READABLE | WRITEABLE. Address in bits 47:12. EXECUTABLE matters: the command
    // processor fetching an indirect buffer, or the shader array fetching instructions, from a page without it takes a permission fault. MTYPE_UC is 3 (navi10_enum.h,
    // the enum that holds MTYPE_UC next to MTYPE_C_RW_US and the other cache-policy values; MTYPE_NC/WC/CC 0/1/2 are the TCC_MTYPE enum): bits 50:48 of the PTE.
    const u64 pte = rn_system_pte(bus);
    const u64 slot = gmc->pt_vram_offset + (u64)page * 8;
    rn_vram_wr32(adev, slot, lower_32_bits(pte));
    rn_vram_wr32(adev, slot + 4, upper_32_bits(pte));
}

#define VMR(reg, off) (gfxSoc15Offset(adev, RN_GC_HWIP, 0, reg##_BASE_IDX, reg) + (off))
// The same for the second memory hub: the MMHUB keeps its own register map, and the contexts of its user VMIDs sit at the same strides as the ones of the GFXHUB.
#define MMR(reg, off) (gfxSoc15Offset(adev, RN_MMHUB_HWIP, 0, reg##_BASE_IDX, reg) + (off))

// The user VMIDs (1 and up, the ones the MES does not own): a page table each in VRAM. Linux's setup_vmid_config (gmc_v11_0: amdgpu_vm_adjust_size(256 TB, 9, 3, 48))
// gives them PAGE_TABLE_DEPTH 3 and PAGE_TABLE_BLOCK_SIZE 0 over the 48-bit space: three directory levels of 512 entries (PDB2, PDB1, PDB0) above 512-entry page tables.
void rn_vm_enable_contexts(struct rn_device *adev, u64 startVa, u64 endVa, u32 depth, u32 firstVmid, u32 lastVmid) {
    u32 tmp = RREG32_SOC15(RN_GC, 0, regCP_DEBUG);                           // gfxhub_v3_0_set_fault_enable_default(true): the CP keeps going after a fault, faults go to the default page
    tmp = REG_SET_FIELD(tmp, CP_DEBUG, CPG_UTCL1_ERROR_HALT_DISABLE, 1);
    WREG32_SOC15(RN_GC, 0, regCP_DEBUG, tmp);
    tmp = RREG32_SOC15(RN_GC, 0, regGCVM_L2_PROTECTION_FAULT_CNTL);
    tmp = REG_SET_FIELD(tmp, GCVM_L2_PROTECTION_FAULT_CNTL, RANGE_PROTECTION_FAULT_ENABLE_DEFAULT, 1);
    tmp = REG_SET_FIELD(tmp, GCVM_L2_PROTECTION_FAULT_CNTL, PDE0_PROTECTION_FAULT_ENABLE_DEFAULT, 1);
    tmp = REG_SET_FIELD(tmp, GCVM_L2_PROTECTION_FAULT_CNTL, PDE1_PROTECTION_FAULT_ENABLE_DEFAULT, 1);
    tmp = REG_SET_FIELD(tmp, GCVM_L2_PROTECTION_FAULT_CNTL, PDE2_PROTECTION_FAULT_ENABLE_DEFAULT, 1);
    tmp = REG_SET_FIELD(tmp, GCVM_L2_PROTECTION_FAULT_CNTL, TRANSLATE_FURTHER_PROTECTION_FAULT_ENABLE_DEFAULT, 1);
    tmp = REG_SET_FIELD(tmp, GCVM_L2_PROTECTION_FAULT_CNTL, NACK_PROTECTION_FAULT_ENABLE_DEFAULT, 1);
    tmp = REG_SET_FIELD(tmp, GCVM_L2_PROTECTION_FAULT_CNTL, DUMMY_PAGE_PROTECTION_FAULT_ENABLE_DEFAULT, 1);
    tmp = REG_SET_FIELD(tmp, GCVM_L2_PROTECTION_FAULT_CNTL, VALID_PROTECTION_FAULT_ENABLE_DEFAULT, 1);
    tmp = REG_SET_FIELD(tmp, GCVM_L2_PROTECTION_FAULT_CNTL, READ_PROTECTION_FAULT_ENABLE_DEFAULT, 1);
    tmp = REG_SET_FIELD(tmp, GCVM_L2_PROTECTION_FAULT_CNTL, WRITE_PROTECTION_FAULT_ENABLE_DEFAULT, 1);
    tmp = REG_SET_FIELD(tmp, GCVM_L2_PROTECTION_FAULT_CNTL, EXECUTE_PROTECTION_FAULT_ENABLE_DEFAULT, 1);
    tmp = REG_SET_FIELD(tmp, GCVM_L2_PROTECTION_FAULT_CNTL, CRASH_ON_NO_RETRY_FAULT, 0);
    tmp = REG_SET_FIELD(tmp, GCVM_L2_PROTECTION_FAULT_CNTL, CRASH_ON_RETRY_FAULT, 0);
    WREG32_SOC15(RN_GC, 0, regGCVM_L2_PROTECTION_FAULT_CNTL, tmp);
    for (u32 vmid = firstVmid; vmid <= lastVmid; vmid++) {
        const u32 c = vmid - 1, a = 2 * (vmid - 1);                          // ctx_distance 1, ctx_addr_distance 2 (LO32 and HI32)
        tmp = rn_rreg32(adev, VMR(regGCVM_CONTEXT1_CNTL, c));
        tmp = REG_SET_FIELD(tmp, GCVM_CONTEXT1_CNTL, ENABLE_CONTEXT, 1);
        tmp = REG_SET_FIELD(tmp, GCVM_CONTEXT1_CNTL, PAGE_TABLE_DEPTH, depth);
        tmp = REG_SET_FIELD(tmp, GCVM_CONTEXT1_CNTL, RANGE_PROTECTION_FAULT_ENABLE_DEFAULT, 1);
        tmp = REG_SET_FIELD(tmp, GCVM_CONTEXT1_CNTL, DUMMY_PAGE_PROTECTION_FAULT_ENABLE_DEFAULT, 1);
        tmp = REG_SET_FIELD(tmp, GCVM_CONTEXT1_CNTL, PDE0_PROTECTION_FAULT_ENABLE_DEFAULT, 1);
        tmp = REG_SET_FIELD(tmp, GCVM_CONTEXT1_CNTL, VALID_PROTECTION_FAULT_ENABLE_DEFAULT, 1);
        tmp = REG_SET_FIELD(tmp, GCVM_CONTEXT1_CNTL, READ_PROTECTION_FAULT_ENABLE_DEFAULT, 1);
        tmp = REG_SET_FIELD(tmp, GCVM_CONTEXT1_CNTL, WRITE_PROTECTION_FAULT_ENABLE_DEFAULT, 1);
        tmp = REG_SET_FIELD(tmp, GCVM_CONTEXT1_CNTL, EXECUTE_PROTECTION_FAULT_ENABLE_DEFAULT, 1);
        tmp = REG_SET_FIELD(tmp, GCVM_CONTEXT1_CNTL, PAGE_TABLE_BLOCK_SIZE, 0);
        tmp = REG_SET_FIELD(tmp, GCVM_CONTEXT1_CNTL, RETRY_PERMISSION_OR_INVALID_PAGE_FAULT, 0);   // no retry: a fault must not stall the L2 (no fault interrupt handler yet)
        rn_wreg32(adev, VMR(regGCVM_CONTEXT1_CNTL, c), tmp);
        rn_wreg32(adev, VMR(regGCVM_CONTEXT1_PAGE_TABLE_START_ADDR_LO32, a), (u32)(startVa >> 12));
        rn_wreg32(adev, VMR(regGCVM_CONTEXT1_PAGE_TABLE_START_ADDR_HI32, a), (u32)(startVa >> 44));
        rn_wreg32(adev, VMR(regGCVM_CONTEXT1_PAGE_TABLE_END_ADDR_LO32, a), (u32)(endVa >> 12));
        rn_wreg32(adev, VMR(regGCVM_CONTEXT1_PAGE_TABLE_END_ADDR_HI32, a), (u32)(endVa >> 44));
        rn_wreg32(adev, VMR(regGCVM_CONTEXT1_PAGE_TABLE_BASE_ADDR_LO32, a), 0);
        rn_wreg32(adev, VMR(regGCVM_CONTEXT1_PAGE_TABLE_BASE_ADDR_HI32, a), 0);
    }
    WREG32_SOC15(RN_GC, 0, regGCVM_INVALIDATE_ENG17_ADDR_RANGE_LO32, 0xffffffffu);   // gfxhub_v3_0_program_invalidation: an invalidation covers the whole address range
    WREG32_SOC15(RN_GC, 0, regGCVM_INVALIDATE_ENG17_ADDR_RANGE_HI32, 0x1f);
}

// Points VMID `vmid` at a page table in VRAM (valid bit set, as VMID 0's base), or at nothing (tableVramOffset 0), then drops what the TLBs held for it.
int rn_vm_bind(struct rn_device *adev, u32 vmid, u64 tableVramOffset) {
    const u32 a = 2 * (vmid - 1);
    const u64 base = tableVramOffset ? (tableVramOffset | 1ull) : 0;
    rn_wreg32(adev, VMR(regGCVM_CONTEXT1_PAGE_TABLE_BASE_ADDR_LO32, a), lower_32_bits(base));
    rn_wreg32(adev, VMR(regGCVM_CONTEXT1_PAGE_TABLE_BASE_ADDR_HI32, a), upper_32_bits(base));
    return flushVmids(adev, 1u << vmid, nullptr);
}

void rn_vm_write_pte(struct rn_device *adev, u64 tableVramOffset, u32 index, u64 pte) {
    rn_vram_wr32(adev, tableVramOffset + (u64)index * 8, lower_32_bits(pte));
    rn_vram_wr32(adev, tableVramOffset + (u64)index * 8 + 4, upper_32_bits(pte));
}

int rn_vm_flush(struct rn_device *adev, u32 vmid) { return flushVmids(adev, 1u << vmid, nullptr); }

void rn_vm_flush_stats(u32 out[2]) { out[0] = gFlushFailures; out[1] = gFlushLastAck; }

u64 rn_gart_read_pte(struct rn_device *adev, const struct rn_gmc *gmc, u32 page) {
    const u64 slot = gmc->pt_vram_offset + (u64)page * 8;
    return (u64)rn_vram_rd32(adev, slot) | ((u64)rn_vram_rd32(adev, slot + 4) << 32);
}

// GCVM_L2_PROTECTION_FAULT_STATUS keeps the first fault until this clears it (gmc_v11_0_process_interrupt).
void rn_vm_clear_fault(struct rn_device *adev) {
    u32 tmp = RREG32_SOC15(RN_GC, 0, regGCVM_L2_PROTECTION_FAULT_CNTL);
    WREG32_SOC15(RN_GC, 0, regGCVM_L2_PROTECTION_FAULT_CNTL, REG_SET_FIELD(tmp, GCVM_L2_PROTECTION_FAULT_CNTL, CLEAR_PROTECTION_FAULT_STATUS_ADDR, 1));
    WREG32_SOC15(RN_GC, 0, regGCVM_L2_PROTECTION_FAULT_CNTL, REG_SET_FIELD(tmp, GCVM_L2_PROTECTION_FAULT_CNTL, CLEAR_PROTECTION_FAULT_STATUS_ADDR, 0));
}

// MMVM_L2_PROTECTION_FAULT_STATUS of the second memory hub keeps the first fault until this clears it, the way the first hub does: the same bit of the same kind of register, the
// control of the fault of the hub (checkpoint 0.0.96). Without it the status of the fault of 0.0.93 stays on the card and every fault after it looks like that one.
void rn_mmhub_clear_fault(struct rn_device *adev) {
    u32 tmp = RREG32_SOC15(RN_MMHUB, 0, regMMVM_L2_PROTECTION_FAULT_CNTL);
    WREG32_SOC15(RN_MMHUB, 0, regMMVM_L2_PROTECTION_FAULT_CNTL, REG_SET_FIELD(tmp, MMVM_L2_PROTECTION_FAULT_CNTL, CLEAR_PROTECTION_FAULT_STATUS_ADDR, 1));
    WREG32_SOC15(RN_MMHUB, 0, regMMVM_L2_PROTECTION_FAULT_CNTL, REG_SET_FIELD(tmp, MMVM_L2_PROTECTION_FAULT_CNTL, CLEAR_PROTECTION_FAULT_STATUS_ADDR, 0));
}

void rn_gart_unmap_page(struct rn_device *adev, const struct rn_gmc *gmc, u32 page) {
    const u64 slot = gmc->pt_vram_offset + (u64)page * 8;
    rn_vram_wr32(adev, slot, 0);
    rn_vram_wr32(adev, slot + 4, 0);
}

// A GART page that points at VRAM: VALID | EXECUTABLE | READABLE | WRITEABLE, no SYSTEM bit, the address is the MC address of the VRAM page.
void rn_gart_map_vram_page(struct rn_device *adev, const struct rn_gmc *gmc, u32 page, u64 mc) {
    const u64 pte = (mc & 0x0000FFFFFFFFF000ull) | 0x1ull | 0x10ull | 0x20ull | 0x40ull;
    const u64 slot = gmc->pt_vram_offset + (u64)page * 8;
    rn_vram_wr32(adev, slot, lower_32_bits(pte));
    rn_vram_wr32(adev, slot + 4, upper_32_bits(pte));
}

void rn_gfxhub_enable(struct rn_device *adev, const struct rn_gmc *gmc) {
    u32 tmp;

    // init_gart_aperture_regs: the VMID 0 page table (physical VRAM offset | valid) and the GART range in 4 KB pages
    u64 pt_base = gmc->pt_vram_offset | 1ull;
    WREG32_SOC15(RN_GC, 0, regGCVM_CONTEXT0_PAGE_TABLE_BASE_ADDR_LO32, lower_32_bits(pt_base));
    WREG32_SOC15(RN_GC, 0, regGCVM_CONTEXT0_PAGE_TABLE_BASE_ADDR_HI32, upper_32_bits(pt_base));
    WREG32_SOC15(RN_GC, 0, regGCVM_CONTEXT0_PAGE_TABLE_START_ADDR_LO32, (u32)(gmc->gart_start >> 12));
    WREG32_SOC15(RN_GC, 0, regGCVM_CONTEXT0_PAGE_TABLE_START_ADDR_HI32, (u32)(gmc->gart_start >> 44));
    WREG32_SOC15(RN_GC, 0, regGCVM_CONTEXT0_PAGE_TABLE_END_ADDR_LO32, (u32)(gmc->gart_end >> 12));
    WREG32_SOC15(RN_GC, 0, regGCVM_CONTEXT0_PAGE_TABLE_END_ADDR_HI32, (u32)(gmc->gart_end >> 44));

    // init_system_aperture_regs: AGP off (start above end), the system aperture covers VRAM
    const u64 agp_start = 0xFFFFFFFFFFFFull, agp_end = 0;
    WREG32_SOC15(RN_GC, 0, regGCMC_VM_AGP_BASE, 0);
    WREG32_SOC15(RN_GC, 0, regGCMC_VM_AGP_BOT, (u32)(agp_start >> 24));
    WREG32_SOC15(RN_GC, 0, regGCMC_VM_AGP_TOP, (u32)(agp_end >> 24));
    WREG32_SOC15(RN_GC, 0, regGCMC_VM_SYSTEM_APERTURE_LOW_ADDR, (u32)(min(gmc->fb_start, agp_start) >> 18));
    WREG32_SOC15(RN_GC, 0, regGCMC_VM_SYSTEM_APERTURE_HIGH_ADDR, (u32)(max(gmc->fb_end, agp_end) >> 18));
    WREG32_SOC15(RN_GC, 0, regGCMC_VM_SYSTEM_APERTURE_DEFAULT_ADDR_LSB, (u32)(gmc->scratch_vram_offset >> 12));
    WREG32_SOC15(RN_GC, 0, regGCMC_VM_SYSTEM_APERTURE_DEFAULT_ADDR_MSB, (u32)(gmc->scratch_vram_offset >> 44));
    WREG32_SOC15(RN_GC, 0, regGCVM_L2_PROTECTION_FAULT_DEFAULT_ADDR_LO32, (u32)(gmc->dummy_vram_offset >> 12));
    WREG32_SOC15(RN_GC, 0, regGCVM_L2_PROTECTION_FAULT_DEFAULT_ADDR_HI32, (u32)(gmc->dummy_vram_offset >> 44));
    tmp = RREG32_SOC15(RN_GC, 0, regGCVM_L2_PROTECTION_FAULT_CNTL2);
    tmp = REG_SET_FIELD(tmp, GCVM_L2_PROTECTION_FAULT_CNTL2, ACTIVE_PAGE_MIGRATION_PTE_READ_RETRY, 1);
    tmp = REG_SET_FIELD(tmp, GCVM_L2_PROTECTION_FAULT_CNTL2, ENABLE_RETRY_FAULT_INTERRUPT, 1);
    WREG32_SOC15(RN_GC, 0, regGCVM_L2_PROTECTION_FAULT_CNTL2, tmp);

    // init_tlb_regs
    tmp = RREG32_SOC15(RN_GC, 0, regGCMC_VM_MX_L1_TLB_CNTL);
    tmp = REG_SET_FIELD(tmp, GCMC_VM_MX_L1_TLB_CNTL, ENABLE_L1_TLB, 1);
    tmp = REG_SET_FIELD(tmp, GCMC_VM_MX_L1_TLB_CNTL, SYSTEM_ACCESS_MODE, 3);
    tmp = REG_SET_FIELD(tmp, GCMC_VM_MX_L1_TLB_CNTL, ENABLE_ADVANCED_DRIVER_MODEL, 1);
    tmp = REG_SET_FIELD(tmp, GCMC_VM_MX_L1_TLB_CNTL, SYSTEM_APERTURE_UNMAPPED_ACCESS, 0);
    tmp = REG_SET_FIELD(tmp, GCMC_VM_MX_L1_TLB_CNTL, ECO_BITS, 0);
    tmp = REG_SET_FIELD(tmp, GCMC_VM_MX_L1_TLB_CNTL, MTYPE, 3);              // MTYPE_UC
    WREG32_SOC15(RN_GC, 0, regGCMC_VM_MX_L1_TLB_CNTL, tmp);

    // init_cache_regs (no translate_further: bank select 9, big-K fragment 6)
    tmp = RREG32_SOC15(RN_GC, 0, regGCVM_L2_CNTL);
    tmp = REG_SET_FIELD(tmp, GCVM_L2_CNTL, ENABLE_L2_CACHE, 1);
    tmp = REG_SET_FIELD(tmp, GCVM_L2_CNTL, ENABLE_L2_FRAGMENT_PROCESSING, 0);
    tmp = REG_SET_FIELD(tmp, GCVM_L2_CNTL, ENABLE_DEFAULT_PAGE_OUT_TO_SYSTEM_MEMORY, 1);
    tmp = REG_SET_FIELD(tmp, GCVM_L2_CNTL, L2_PDE0_CACHE_TAG_GENERATION_MODE, 0);
    tmp = REG_SET_FIELD(tmp, GCVM_L2_CNTL, PDE_FAULT_CLASSIFICATION, 0);
    tmp = REG_SET_FIELD(tmp, GCVM_L2_CNTL, CONTEXT1_IDENTITY_ACCESS_MODE, 1);
    tmp = REG_SET_FIELD(tmp, GCVM_L2_CNTL, IDENTITY_MODE_FRAGMENT_SIZE, 0);
    WREG32_SOC15(RN_GC, 0, regGCVM_L2_CNTL, tmp);
    tmp = RREG32_SOC15(RN_GC, 0, regGCVM_L2_CNTL2);
    tmp = REG_SET_FIELD(tmp, GCVM_L2_CNTL2, INVALIDATE_ALL_L1_TLBS, 1);
    tmp = REG_SET_FIELD(tmp, GCVM_L2_CNTL2, INVALIDATE_L2_CACHE, 1);
    WREG32_SOC15(RN_GC, 0, regGCVM_L2_CNTL2, tmp);
    // Linux gmc_v11_0_set_gfxhub_funcs: GC11.0.2 -> gfxhub_v3_0;
    // GC11.0.3 -> gfxhub_v3_0_3. The v3_0 default differs in L2_CNTL3.
    // Existing Navi32 behaviour remains 0x80100007. This alone does NOT
    // make the rest of M4 (MMHUB, firmware, MES) safe on Navi33.
    tmp = adev->gfxhub_variant == RN_GFXHUB_NAVI33_V3_0 ?
        regGCVM_L2_CNTL3_DEFAULT : 0x80100007u;
    tmp = REG_SET_FIELD(tmp, GCVM_L2_CNTL3, BANK_SELECT, 9);
    tmp = REG_SET_FIELD(tmp, GCVM_L2_CNTL3, L2_CACHE_BIGK_FRAGMENT_SIZE, 6);
    WREG32_SOC15(RN_GC, 0, regGCVM_L2_CNTL3, tmp);
    tmp = 0x000000c1u;
    tmp = REG_SET_FIELD(tmp, GCVM_L2_CNTL4, VMC_TAP_PDE_REQUEST_PHYSICAL, 0);
    tmp = REG_SET_FIELD(tmp, GCVM_L2_CNTL4, VMC_TAP_PTE_REQUEST_PHYSICAL, 0);
    WREG32_SOC15(RN_GC, 0, regGCVM_L2_CNTL4, tmp);
    tmp = 0x00003fe0u;
    tmp = REG_SET_FIELD(tmp, GCVM_L2_CNTL5, L2_CACHE_SMALLK_FRAGMENT_SIZE, 0);
    WREG32_SOC15(RN_GC, 0, regGCVM_L2_CNTL5, tmp);

    // enable_system_domain (VMID 0, single level)
    tmp = RREG32_SOC15(RN_GC, 0, regGCVM_CONTEXT0_CNTL);
    tmp = REG_SET_FIELD(tmp, GCVM_CONTEXT0_CNTL, ENABLE_CONTEXT, 1);
    tmp = REG_SET_FIELD(tmp, GCVM_CONTEXT0_CNTL, PAGE_TABLE_DEPTH, 0);
    tmp = REG_SET_FIELD(tmp, GCVM_CONTEXT0_CNTL, RETRY_PERMISSION_OR_INVALID_PAGE_FAULT, 0);
    WREG32_SOC15(RN_GC, 0, regGCVM_CONTEXT0_CNTL, tmp);

    // disable_identity_aperture
    WREG32_SOC15(RN_GC, 0, regGCVM_L2_CONTEXT1_IDENTITY_APERTURE_LOW_ADDR_LO32, 0xFFFFFFFF);
    WREG32_SOC15(RN_GC, 0, regGCVM_L2_CONTEXT1_IDENTITY_APERTURE_LOW_ADDR_HI32, 0x0000000F);
    WREG32_SOC15(RN_GC, 0, regGCVM_L2_CONTEXT1_IDENTITY_APERTURE_HIGH_ADDR_LO32, 0);
    WREG32_SOC15(RN_GC, 0, regGCVM_L2_CONTEXT1_IDENTITY_APERTURE_HIGH_ADDR_HI32, 0);
    WREG32_SOC15(RN_GC, 0, regGCVM_L2_CONTEXT_IDENTITY_PHYSICAL_OFFSET_LO32, 0);
    WREG32_SOC15(RN_GC, 0, regGCVM_L2_CONTEXT_IDENTITY_PHYSICAL_OFFSET_HI32, 0);
}

// mmhub_v3_0_2_gart_enable (Linux mmhub_v3_0.c), the second memory hub. Linux programs it right after the gfxhub (gmc_v11_0_gart_enable) with the same page table and the same
// GART range; the MES, the SDMA and the multimedia engines reach memory through it. Until now only the gfxhub knew about the GART window, so an access to host memory from a
// client of the mmhub had no translation. The registers that Linux fills from compile-time defaults (L2_CNTL3/4/5) are read-modify-written from their reset value here,
// since the default header is not in the sources used; the fields set are the same ones.
void rn_mmhub_enable(struct rn_device *adev, const struct rn_gmc *gmc) {
    u32 tmp;
    // init_gart_aperture_regs
    const u64 pt_base = gmc->pt_vram_offset | 1ull;
    WREG32_SOC15(RN_MMHUB, 0, regMMVM_CONTEXT0_PAGE_TABLE_BASE_ADDR_LO32, lower_32_bits(pt_base));
    WREG32_SOC15(RN_MMHUB, 0, regMMVM_CONTEXT0_PAGE_TABLE_BASE_ADDR_HI32, upper_32_bits(pt_base));
    WREG32_SOC15(RN_MMHUB, 0, regMMVM_CONTEXT0_PAGE_TABLE_START_ADDR_LO32, (u32)(gmc->gart_start >> 12));
    WREG32_SOC15(RN_MMHUB, 0, regMMVM_CONTEXT0_PAGE_TABLE_START_ADDR_HI32, (u32)(gmc->gart_start >> 44));
    WREG32_SOC15(RN_MMHUB, 0, regMMVM_CONTEXT0_PAGE_TABLE_END_ADDR_LO32, (u32)(gmc->gart_end >> 12));
    WREG32_SOC15(RN_MMHUB, 0, regMMVM_CONTEXT0_PAGE_TABLE_END_ADDR_HI32, (u32)(gmc->gart_end >> 44));
    // init_system_aperture_regs (the same values as the gfxhub's)
    const u64 agp_start = 0xFFFFFFFFFFFFull, agp_end = 0;
    WREG32_SOC15(RN_MMHUB, 0, regMMMC_VM_AGP_BASE, 0);
    WREG32_SOC15(RN_MMHUB, 0, regMMMC_VM_AGP_BOT, (u32)(agp_start >> 24));
    WREG32_SOC15(RN_MMHUB, 0, regMMMC_VM_AGP_TOP, (u32)(agp_end >> 24));
    WREG32_SOC15(RN_MMHUB, 0, regMMMC_VM_SYSTEM_APERTURE_LOW_ADDR, (u32)(min(gmc->fb_start, agp_start) >> 18));
    WREG32_SOC15(RN_MMHUB, 0, regMMMC_VM_SYSTEM_APERTURE_HIGH_ADDR, (u32)(max(gmc->fb_end, agp_end) >> 18));
    WREG32_SOC15(RN_MMHUB, 0, regMMMC_VM_SYSTEM_APERTURE_DEFAULT_ADDR_LSB, (u32)(gmc->scratch_vram_offset >> 12));
    WREG32_SOC15(RN_MMHUB, 0, regMMMC_VM_SYSTEM_APERTURE_DEFAULT_ADDR_MSB, (u32)(gmc->scratch_vram_offset >> 44));
    WREG32_SOC15(RN_MMHUB, 0, regMMVM_L2_PROTECTION_FAULT_DEFAULT_ADDR_LO32, (u32)(gmc->dummy_vram_offset >> 12));
    WREG32_SOC15(RN_MMHUB, 0, regMMVM_L2_PROTECTION_FAULT_DEFAULT_ADDR_HI32, (u32)(gmc->dummy_vram_offset >> 44));
    tmp = RREG32_SOC15(RN_MMHUB, 0, regMMVM_L2_PROTECTION_FAULT_CNTL2);
    tmp = REG_SET_FIELD(tmp, MMVM_L2_PROTECTION_FAULT_CNTL2, ACTIVE_PAGE_MIGRATION_PTE_READ_RETRY, 1);
    WREG32_SOC15(RN_MMHUB, 0, regMMVM_L2_PROTECTION_FAULT_CNTL2, tmp);
    // init_tlb_regs
    tmp = RREG32_SOC15(RN_MMHUB, 0, regMMMC_VM_MX_L1_TLB_CNTL);
    tmp = REG_SET_FIELD(tmp, MMMC_VM_MX_L1_TLB_CNTL, ENABLE_L1_TLB, 1);
    tmp = REG_SET_FIELD(tmp, MMMC_VM_MX_L1_TLB_CNTL, SYSTEM_ACCESS_MODE, 3);
    tmp = REG_SET_FIELD(tmp, MMMC_VM_MX_L1_TLB_CNTL, ENABLE_ADVANCED_DRIVER_MODEL, 1);
    tmp = REG_SET_FIELD(tmp, MMMC_VM_MX_L1_TLB_CNTL, SYSTEM_APERTURE_UNMAPPED_ACCESS, 0);
    tmp = REG_SET_FIELD(tmp, MMMC_VM_MX_L1_TLB_CNTL, ECO_BITS, 0);
    tmp = REG_SET_FIELD(tmp, MMMC_VM_MX_L1_TLB_CNTL, MTYPE, 3);              // MTYPE_UC
    WREG32_SOC15(RN_MMHUB, 0, regMMMC_VM_MX_L1_TLB_CNTL, tmp);
    // mmhub_v3_0_2_init_cache_regs (no translate_further: bank select 9,
    // big-K fragment 6). Navi33 is MMHUB 3.0.2; these offsets must never be
    // taken from mmhub_3_0_0_offset.h.
    tmp = RREG32_SOC15(RN_MMHUB, 0, regMMVM_L2_CNTL);
    tmp = REG_SET_FIELD(tmp, MMVM_L2_CNTL, ENABLE_L2_CACHE, 1);
    tmp = REG_SET_FIELD(tmp, MMVM_L2_CNTL, ENABLE_L2_FRAGMENT_PROCESSING, 0);
    tmp = REG_SET_FIELD(tmp, MMVM_L2_CNTL, ENABLE_DEFAULT_PAGE_OUT_TO_SYSTEM_MEMORY, 1);
    tmp = REG_SET_FIELD(tmp, MMVM_L2_CNTL, L2_PDE0_CACHE_TAG_GENERATION_MODE, 0);
    tmp = REG_SET_FIELD(tmp, MMVM_L2_CNTL, PDE_FAULT_CLASSIFICATION, 0);
    tmp = REG_SET_FIELD(tmp, MMVM_L2_CNTL, CONTEXT1_IDENTITY_ACCESS_MODE, 1);
    tmp = REG_SET_FIELD(tmp, MMVM_L2_CNTL, IDENTITY_MODE_FRAGMENT_SIZE, 0);
    WREG32_SOC15(RN_MMHUB, 0, regMMVM_L2_CNTL, tmp);
    tmp = RREG32_SOC15(RN_MMHUB, 0, regMMVM_L2_CNTL2);
    tmp = REG_SET_FIELD(tmp, MMVM_L2_CNTL2, INVALIDATE_ALL_L1_TLBS, 1);
    tmp = REG_SET_FIELD(tmp, MMVM_L2_CNTL2, INVALIDATE_L2_CACHE, 1);
    WREG32_SOC15(RN_MMHUB, 0, regMMVM_L2_CNTL2, tmp);
    tmp = 0x80100007u; // regMMVM_L2_CNTL3_DEFAULT in mmhub_v3_0_2.c
    tmp = REG_SET_FIELD(tmp, MMVM_L2_CNTL3, BANK_SELECT, 9);
    tmp = REG_SET_FIELD(tmp, MMVM_L2_CNTL3, L2_CACHE_BIGK_FRAGMENT_SIZE, 6);
    WREG32_SOC15(RN_MMHUB, 0, regMMVM_L2_CNTL3, tmp);
    tmp = 0x000000c1u; // regMMVM_L2_CNTL4_DEFAULT
    tmp = REG_SET_FIELD(tmp, MMVM_L2_CNTL4, VMC_TAP_PDE_REQUEST_PHYSICAL, 0);
    tmp = REG_SET_FIELD(tmp, MMVM_L2_CNTL4, VMC_TAP_PTE_REQUEST_PHYSICAL, 0);
    WREG32_SOC15(RN_MMHUB, 0, regMMVM_L2_CNTL4, tmp);
    tmp = 0x00003fe0u; // regMMVM_L2_CNTL5_DEFAULT
    tmp = REG_SET_FIELD(tmp, MMVM_L2_CNTL5, L2_CACHE_SMALLK_FRAGMENT_SIZE, 0);
    WREG32_SOC15(RN_MMHUB, 0, regMMVM_L2_CNTL5, tmp);
    // enable_system_domain (VMID 0, single level)
    tmp = RREG32_SOC15(RN_MMHUB, 0, regMMVM_CONTEXT0_CNTL);
    tmp = REG_SET_FIELD(tmp, MMVM_CONTEXT0_CNTL, ENABLE_CONTEXT, 1);
    tmp = REG_SET_FIELD(tmp, MMVM_CONTEXT0_CNTL, PAGE_TABLE_DEPTH, 0);
    tmp = REG_SET_FIELD(tmp, MMVM_CONTEXT0_CNTL, RETRY_PERMISSION_OR_INVALID_PAGE_FAULT, 0);
    WREG32_SOC15(RN_MMHUB, 0, regMMVM_CONTEXT0_CNTL, tmp);
    // disable_identity_aperture
    WREG32_SOC15(RN_MMHUB, 0, regMMVM_L2_CONTEXT1_IDENTITY_APERTURE_LOW_ADDR_LO32, 0xFFFFFFFF);
    WREG32_SOC15(RN_MMHUB, 0, regMMVM_L2_CONTEXT1_IDENTITY_APERTURE_LOW_ADDR_HI32, 0x0000000F);
    WREG32_SOC15(RN_MMHUB, 0, regMMVM_L2_CONTEXT1_IDENTITY_APERTURE_HIGH_ADDR_LO32, 0);
    WREG32_SOC15(RN_MMHUB, 0, regMMVM_L2_CONTEXT1_IDENTITY_APERTURE_HIGH_ADDR_HI32, 0);
    WREG32_SOC15(RN_MMHUB, 0, regMMVM_L2_CONTEXT_IDENTITY_PHYSICAL_OFFSET_LO32, 0);
    WREG32_SOC15(RN_MMHUB, 0, regMMVM_L2_CONTEXT_IDENTITY_PHYSICAL_OFFSET_HI32, 0);
}

// The user VMIDs on the second memory hub: the page table contexts of the
// GFXHUB, one for the MMHUB as well.
//
// Linux programs both hubs for every VMID: gfxhub_v3_0_setup_vm_pt_regs and
// mmhub_v3_0_setup_vm_pt_regs are the same function for the two hubs, and
// amdgpu_gc_set_user_gpu_addr walks the hubs of the device. The reason is
// the path of the write: the command processor reaches memory through the
// MMHUB, so the write of the fence of a job (the RELEASE_MEM packet) belongs
// to the context of the MMHUB of that job's VMID. Without it the write
// cannot be translated: the card answers with a fault of the virtual memory
// (client 0x12), the fence never reaches the page and the wait for it ends
// on the timeout (checkpoint 0.0.92).
//
// The strides are the ones of the register map: the control of a context is
// one dword after the one before it, the page table base, the start and the
// end of the range are two dwords each (the mmhub_3_0_2 headers).
void rn_mmhub_enable_user_contexts(struct rn_device *adev, u64 startVa, u64 endVa, u32 depth, u32 firstVmid, u32 lastVmid) {
    for (u32 vmid = firstVmid; vmid <= lastVmid; vmid++) {
        const u32 c = vmid - 1, a = 2 * (vmid - 1);      // ctx_distance 1, ctx_addr_distance 2 (LO32 and HI32)
        u32 tmp = rn_rreg32(adev, MMR(regMMVM_CONTEXT1_CNTL, c));
        tmp = REG_SET_FIELD(tmp, MMVM_CONTEXT1_CNTL, ENABLE_CONTEXT, 1);
        tmp = REG_SET_FIELD(tmp, MMVM_CONTEXT1_CNTL, PAGE_TABLE_DEPTH, depth);
        tmp = REG_SET_FIELD(tmp, MMVM_CONTEXT1_CNTL, RANGE_PROTECTION_FAULT_ENABLE_DEFAULT, 1);
        tmp = REG_SET_FIELD(tmp, MMVM_CONTEXT1_CNTL, DUMMY_PAGE_PROTECTION_FAULT_ENABLE_DEFAULT, 1);
        tmp = REG_SET_FIELD(tmp, MMVM_CONTEXT1_CNTL, PDE0_PROTECTION_FAULT_ENABLE_DEFAULT, 1);
        tmp = REG_SET_FIELD(tmp, MMVM_CONTEXT1_CNTL, VALID_PROTECTION_FAULT_ENABLE_DEFAULT, 1);
        tmp = REG_SET_FIELD(tmp, MMVM_CONTEXT1_CNTL, READ_PROTECTION_FAULT_ENABLE_DEFAULT, 1);
        tmp = REG_SET_FIELD(tmp, MMVM_CONTEXT1_CNTL, WRITE_PROTECTION_FAULT_ENABLE_DEFAULT, 1);
        tmp = REG_SET_FIELD(tmp, MMVM_CONTEXT1_CNTL, EXECUTE_PROTECTION_FAULT_ENABLE_DEFAULT, 1);
        tmp = REG_SET_FIELD(tmp, MMVM_CONTEXT1_CNTL, PAGE_TABLE_BLOCK_SIZE, 0);
        tmp = REG_SET_FIELD(tmp, MMVM_CONTEXT1_CNTL, RETRY_PERMISSION_OR_INVALID_PAGE_FAULT, 0);   // no retry: a fault must not stall the L2
        rn_wreg32(adev, MMR(regMMVM_CONTEXT1_CNTL, c), tmp);
        rn_wreg32(adev, MMR(regMMVM_CONTEXT1_PAGE_TABLE_START_ADDR_LO32, a), (u32)(startVa >> 12));
        rn_wreg32(adev, MMR(regMMVM_CONTEXT1_PAGE_TABLE_START_ADDR_HI32, a), (u32)(startVa >> 44));
        rn_wreg32(adev, MMR(regMMVM_CONTEXT1_PAGE_TABLE_END_ADDR_LO32, a), (u32)(endVa >> 12));
        rn_wreg32(adev, MMR(regMMVM_CONTEXT1_PAGE_TABLE_END_ADDR_HI32, a), (u32)(endVa >> 44));
        rn_wreg32(adev, MMR(regMMVM_CONTEXT1_PAGE_TABLE_BASE_ADDR_LO32, a), 0);
        rn_wreg32(adev, MMR(regMMVM_CONTEXT1_PAGE_TABLE_BASE_ADDR_HI32, a), 0);
    }
}

// What the last invalidation of the second memory hub did: whether the
// request went to the firmware, whether the acknowledge came, and what the
// acknowledge register held. The telemetry of the hub publishes it
// (checkpoint 0.0.93).
struct MmhubInvalidateState {
    u32 sent, ackOk, ack, apiStatus, reqAfter, sem;
};
static MmhubInvalidateState gMmhubInvalidate;

// What the second memory hub says about a user VMID: the page table base of
// its context, the control of the context, and the fault each of the two
// hubs latched (the GFXHUB for the engines, the MMHUB for the command
// processor). The fault of the MMHUB is what a job of a connection produced
// before the context of the MMHUB existed (checkpoint 0.0.92). The last
// three words are the invalidation of the hub (checkpoint 0.0.93).
void rn_mmhub_vm_state(struct rn_device *adev, u32 vmid, u32 out[15]) {
    const u32 c = vmid - 1, a = 2 * (vmid - 1);
    out[0] = rn_rreg32(adev, MMR(regMMVM_CONTEXT1_PAGE_TABLE_BASE_ADDR_LO32, a));
    out[1] = rn_rreg32(adev, MMR(regMMVM_CONTEXT1_PAGE_TABLE_BASE_ADDR_HI32, a));
    out[2] = rn_rreg32(adev, MMR(regMMVM_CONTEXT1_CNTL, c));
    out[3] = RREG32_SOC15(RN_MMHUB, 0, regMMVM_L2_PROTECTION_FAULT_STATUS);
    out[4] = RREG32_SOC15(RN_MMHUB, 0, regMMVM_L2_PROTECTION_FAULT_ADDR_LO32);
    out[5] = RREG32_SOC15(RN_MMHUB, 0, regMMVM_L2_PROTECTION_FAULT_ADDR_HI32);
    out[6] = RREG32_SOC15(RN_GC, 0, regGCVM_L2_PROTECTION_FAULT_STATUS);
    out[7] = RREG32_SOC15(RN_GC, 0, regGCVM_L2_PROTECTION_FAULT_ADDR_LO32);
    out[8] = RREG32_SOC15(RN_GC, 0, regGCVM_L2_PROTECTION_FAULT_ADDR_HI32);
    out[9] = gMmhubInvalidate.sent;
    out[10] = gMmhubInvalidate.ackOk;
    out[11] = gMmhubInvalidate.ack;
    out[12] = gMmhubInvalidate.apiStatus;
    out[13] = gMmhubInvalidate.reqAfter;
    out[14] = gMmhubInvalidate.sem;
}

// The registers rn_mmhub_enable changes, for a before/after look: context 0 control, TLB control, L2 control, page table base, start and end.
static u32 gMmhubFlushFailures, gMmhubFlushLastAck, gMmhubFlushLastSem;

void rn_mmhub_prepare_invalidation(struct rn_device *adev) {
    // Linux mmhub_v3_0_program_invalidation() programs the full address
    // range for every engine. P7 only owns engine 17, the GART engine.
    WREG32_SOC15(RN_MMHUB, 0, regMMVM_INVALIDATE_ENG17_ADDR_RANGE_LO32,
                 0xffffffffu);
    WREG32_SOC15(RN_MMHUB, 0, regMMVM_INVALIDATE_ENG17_ADDR_RANGE_HI32,
                 0x1fu);
}

static int mmhubFlushVmid(struct rn_device *adev, u32 vmid, u32 *outReq, u32 *outAck, u32 *outSem) {
    // Mirrors the bare-metal path in Linux gmc_v11_0_flush_gpu_tlb() for
    // MMHUB0: acquire MMVM_INVALIDATE_ENG17_SEM, write ENG17_REQ for the VMID,
    // wait for ENG17_ACK bit (1u << vmid), release ENG17_SEM with 0, and pulse
    // private L2 invalidation (CID2 bit 25). MMHUB 3.0.2 ignores ENG17_REQ
    // writes when ENG17_SEM is not held, so both VMID 0 (GART) and user VMIDs
    // 1..15 must use this semaphore-guarded path.
    if (!adev || vmid > 15u) return -3;
    if (gFlushLock) IOLockLock(gFlushLock);

    int rc = -2; // semaphore timeout
    bool semHeld = false;
    u32 lastSem = 0, lastAck = 0, req = 0;
    for (int i = 0; i < 10000; ++i) {
        lastSem = RREG32_SOC15(RN_MMHUB, 0, regMMVM_INVALIDATE_ENG17_SEM);
        if (lastSem & 1u) {
            semHeld = true;
            break;
        }
        udelay(1);
    }

    if (semHeld) {
        req = REG_SET_FIELD(req, MMVM_INVALIDATE_ENG17_REQ,
                            PER_VMID_INVALIDATE_REQ, 1u << vmid);
        req = REG_SET_FIELD(req, MMVM_INVALIDATE_ENG17_REQ,
                            FLUSH_TYPE, 0u);
        req = REG_SET_FIELD(req, MMVM_INVALIDATE_ENG17_REQ,
                            INVALIDATE_L2_PTES, 1u);
        req = REG_SET_FIELD(req, MMVM_INVALIDATE_ENG17_REQ,
                            INVALIDATE_L2_PDE0, 1u);
        req = REG_SET_FIELD(req, MMVM_INVALIDATE_ENG17_REQ,
                            INVALIDATE_L2_PDE1, 1u);
        req = REG_SET_FIELD(req, MMVM_INVALIDATE_ENG17_REQ,
                            INVALIDATE_L2_PDE2, 1u);
        req = REG_SET_FIELD(req, MMVM_INVALIDATE_ENG17_REQ,
                            INVALIDATE_L1_PTES, 1u);
        req = REG_SET_FIELD(req, MMVM_INVALIDATE_ENG17_REQ,
                            CLEAR_PROTECTION_FAULT_STATUS_ADDR, 0u);

        WREG32_SOC15(RN_MMHUB, 0, regMMVM_INVALIDATE_ENG17_REQ, req);
        rc = -1; // ACK timeout
        for (int i = 0; i < 10000; ++i) {
            lastAck = RREG32_SOC15(RN_MMHUB, 0, regMMVM_INVALIDATE_ENG17_ACK);
            if (lastAck & (1u << vmid)) {
                rc = 0;
                break;
            }
            udelay(1);
        }

        // Linux's bare-metal MMHUB path releases the semaphore with zero.
        WREG32_SOC15(RN_MMHUB, 0, regMMVM_INVALIDATE_ENG17_SEM, 0u);

        // gmc_v11_0 also performs the MMHUB private invalidation by toggling
        // reserved bit 25 and reading it back to serialize the operation.
        u32 priv = RREG32_SOC15(
            RN_MMHUB, 0, regMMVM_L2_BANK_SELECT_RESERVED_CID2);
        priv |= 1u << 25;
        WREG32_SOC15(RN_MMHUB, 0,
                     regMMVM_L2_BANK_SELECT_RESERVED_CID2, priv);
        (void)RREG32_SOC15(
            RN_MMHUB, 0, regMMVM_L2_BANK_SELECT_RESERVED_CID2);
    }

    if (outReq) *outReq = req;
    if (outAck) *outAck = lastAck;
    if (outSem) *outSem = lastSem;
    if (gFlushLock) IOLockUnlock(gFlushLock);
    return rc;
}

int rn_mmhub_gart_flush(struct rn_device *adev) {
    u32 ack = 0, sem = 0;
    const int rc = mmhubFlushVmid(adev, 0u, nullptr, &ack, &sem);
    gMmhubFlushLastAck = ack;
    gMmhubFlushLastSem = sem;
    if (rc) ++gMmhubFlushFailures;
    return rc;
}

void rn_mmhub_flush_stats(u32 out[3]) {
    out[0] = gMmhubFlushFailures;
    out[1] = gMmhubFlushLastAck;
    out[2] = gMmhubFlushLastSem;
}

void rn_mmhub_state(struct rn_device *adev, u32 out[8]) {
    out[0] = RREG32_SOC15(RN_MMHUB, 0, regMMVM_CONTEXT0_CNTL);
    out[1] = RREG32_SOC15(RN_MMHUB, 0, regMMMC_VM_MX_L1_TLB_CNTL);
    out[2] = RREG32_SOC15(RN_MMHUB, 0, regMMVM_L2_CNTL);
    out[3] = RREG32_SOC15(RN_MMHUB, 0, regMMVM_CONTEXT0_PAGE_TABLE_BASE_ADDR_LO32);
    out[4] = RREG32_SOC15(RN_MMHUB, 0, regMMVM_CONTEXT0_PAGE_TABLE_START_ADDR_LO32);
    out[5] = RREG32_SOC15(RN_MMHUB, 0, regMMVM_CONTEXT0_PAGE_TABLE_END_ADDR_LO32);
    out[6] = RREG32_SOC15(RN_MMHUB, 0, regMMVM_L2_PROTECTION_FAULT_STATUS);
    out[7] = RREG32_SOC15(RN_MMHUB, 0, regMMVM_L2_PROTECTION_FAULT_ADDR_LO32);
}

void rn_sdma0_test(struct rn_device *adev, u64 vaBase, u64 ringOff, u32 ringBytes, u64 targetOff, struct rn_sdma_result *res) {
    memset(res, 0, sizeof(*res));
    const u64 ringMc = vaBase + ringOff;
    const u64 rptrOff = ringOff + 0x1000, wptrOff = ringOff + 0x1008;      // pointer shadows after the ring page
    const u64 targetMc = vaBase + targetOff;
    u32 tmp;

    for (u32 o = 0; o < ringBytes; o += 4) rn_vram_wr32(adev, ringOff + o, 0);
    rn_vram_wr32(adev, rptrOff, 0); rn_vram_wr32(adev, rptrOff + 4, 0);
    rn_vram_wr32(adev, wptrOff, 0); rn_vram_wr32(adev, wptrOff + 4, 0);
    rn_vram_wr32(adev, targetOff, 0xCAFEDEADu);
    res->pre_value = rn_vram_rd32(adev, targetOff);
    res->step = 1;

    // the packet: WRITE_LINEAR of one dword, as sdma_v6_0_ring_test_ring
    const u32 pkt[5] = {kSdmaOpWrite | (kSdmaSubopWriteLinear << 8), lower_32_bits(targetMc), upper_32_bits(targetMc), 0, 0xDEADBEEFu};
    for (u32 i = 0; i < 5; i++) rn_vram_wr32(adev, ringOff + i * 4, pkt[i]);

    // sdma_v6_0_gfx_resume_instance, instance 0, no doorbell
    SDW(regSDMA0_SEM_WAIT_FAIL_TIMER_CNTL, 0);
    u32 rbBufsz = 0;
    while ((4u << rbBufsz) < ringBytes) rbBufsz++;                          // order_base_2(ring_size / 4)
    u32 rbCntl = SDR(regSDMA0_QUEUE0_RB_CNTL);
    rbCntl = REG_SET_FIELD(rbCntl, SDMA0_QUEUE0_RB_CNTL, RB_SIZE, rbBufsz);
    rbCntl = REG_SET_FIELD(rbCntl, SDMA0_QUEUE0_RB_CNTL, RB_PRIV, 1);
    SDW(regSDMA0_QUEUE0_RB_CNTL, rbCntl);
    SDW(regSDMA0_QUEUE0_RB_RPTR, 0);
    SDW(regSDMA0_QUEUE0_RB_RPTR_HI, 0);
    SDW(regSDMA0_QUEUE0_RB_WPTR, 0);
    SDW(regSDMA0_QUEUE0_RB_WPTR_HI, 0);
    SDW(regSDMA0_QUEUE0_RB_WPTR_POLL_ADDR_LO, lower_32_bits(vaBase + wptrOff));
    SDW(regSDMA0_QUEUE0_RB_WPTR_POLL_ADDR_HI, upper_32_bits(vaBase + wptrOff));
    SDW(regSDMA0_QUEUE0_RB_RPTR_ADDR_HI, upper_32_bits(vaBase + rptrOff));
    SDW(regSDMA0_QUEUE0_RB_RPTR_ADDR_LO, lower_32_bits(vaBase + rptrOff) & 0xFFFFFFFCu);
    rbCntl = REG_SET_FIELD(rbCntl, SDMA0_QUEUE0_RB_CNTL, RPTR_WRITEBACK_ENABLE, 1);
    rbCntl = REG_SET_FIELD(rbCntl, SDMA0_QUEUE0_RB_CNTL, WPTR_POLL_ENABLE, 0);
    rbCntl = REG_SET_FIELD(rbCntl, SDMA0_QUEUE0_RB_CNTL, F32_WPTR_POLL_ENABLE, 1);
    SDW(regSDMA0_QUEUE0_RB_BASE, (u32)(ringMc >> 8));
    SDW(regSDMA0_QUEUE0_RB_BASE_HI, (u32)(ringMc >> 40));
    SDW(regSDMA0_QUEUE0_MINOR_PTR_UPDATE, 1);
    SDW(regSDMA0_QUEUE0_RB_WPTR, 0);
    SDW(regSDMA0_QUEUE0_RB_WPTR_HI, 0);
    tmp = SDR(regSDMA0_QUEUE0_DOORBELL);
    tmp = REG_SET_FIELD(tmp, SDMA0_QUEUE0_DOORBELL, ENABLE, 0);
    SDW(regSDMA0_QUEUE0_DOORBELL, tmp);
    SDW(regSDMA0_QUEUE0_MINOR_PTR_UPDATE, 0);
    tmp = SDR(regSDMA0_UTCL1_CNTL);
    tmp = REG_SET_FIELD(tmp, SDMA0_UTCL1_CNTL, RESP_MODE, 3);
    tmp = REG_SET_FIELD(tmp, SDMA0_UTCL1_CNTL, REDO_DELAY, 9);
    SDW(regSDMA0_UTCL1_CNTL, tmp);
    res->step = 2;

    tmp = SDR(regSDMA0_F32_CNTL);                                           // unhalt the engine
    tmp = REG_SET_FIELD(tmp, SDMA0_F32_CNTL, HALT, 0);
    tmp = REG_SET_FIELD(tmp, SDMA0_F32_CNTL, TH1_RESET, 0);
    SDW(regSDMA0_F32_CNTL, tmp);
    rbCntl = REG_SET_FIELD(rbCntl, SDMA0_QUEUE0_RB_CNTL, RB_ENABLE, 1);
    SDW(regSDMA0_QUEUE0_RB_CNTL, rbCntl);
    u32 ibCntl = SDR(regSDMA0_QUEUE0_IB_CNTL);
    ibCntl = REG_SET_FIELD(ibCntl, SDMA0_QUEUE0_IB_CNTL, IB_ENABLE, 1);
    SDW(regSDMA0_QUEUE0_IB_CNTL, ibCntl);
    res->step = 3;

    // With F32_WPTR_POLL_ENABLE the SDMA firmware polls the wptr shadow in memory (the doorbell path of sdma_v6_0_ring_set_wptr
    // stores wptr << 2 there before ringing), so the shadow is written as well as the register.
    rn_vram_wr32(adev, wptrOff, 5u << 2);
    rn_vram_wr32(adev, wptrOff + 4, 0);
    SDW(regSDMA0_QUEUE0_RB_WPTR, 5u << 2);                                  // 5 dwords, wptr in bytes
    SDW(regSDMA0_QUEUE0_RB_WPTR_HI, 0);
    res->step = 4;

    for (int i = 0; i < 2000; i++) {                                        // up to 2 s
        res->value = rn_vram_rd32(adev, targetOff);
        if (res->value == 0xDEADBEEFu) { res->ok = 1; break; }
        msleep(1);
    }
    res->rptr = SDR(regSDMA0_QUEUE0_RB_RPTR);
    res->wptr = SDR(regSDMA0_QUEUE0_RB_WPTR);
    res->f32_cntl = SDR(regSDMA0_F32_CNTL);
    res->rb_cntl = SDR(regSDMA0_QUEUE0_RB_CNTL);
    res->fault_status = RREG32_SOC15(RN_GC, 0, regGCVM_L2_PROTECTION_FAULT_STATUS);
    res->fault_addr_lo = RREG32_SOC15(RN_GC, 0, regGCVM_L2_PROTECTION_FAULT_ADDR_LO32);
    res->fault_addr_hi = RREG32_SOC15(RN_GC, 0, regGCVM_L2_PROTECTION_FAULT_ADDR_HI32);
    res->sdma_status = SDR(regSDMA0_STATUS_REG);
    res->sdma_status1 = SDR(regSDMA0_STATUS1_REG);
    res->ctx_status = SDR(regSDMA0_QUEUE0_CONTEXT_STATUS);
    res->version = SDR(regSDMA0_VERSION);
    res->cntl = SDR(regSDMA0_CNTL);
    res->power_cntl = SDR(regSDMA0_POWER_CNTL);
    res->checksum = SDR(regSDMA0_UCODE_CHECKSUM);
    res->freeze = SDR(regSDMA0_FREEZE);
    res->chicken = SDR(regSDMA0_CHICKEN_BITS);
    res->program = SDR(regSDMA0_PROGRAM);
    res->ring0 = rn_vram_rd32(adev, ringOff);
    res->ring3 = rn_vram_rd32(adev, ringOff + 12);
    res->rptr_shadow = rn_vram_rd32(adev, rptrOff);
    res->wptr_shadow = rn_vram_rd32(adev, wptrOff);
    res->step = 5;
}

// soc21_grbm_select: pick the ME / pipe / VMID / queue that the per-queue registers below refer to.
static void grbmSelect(struct rn_device *adev, u32 me, u32 pipe, u32 vmid, u32 queue) {
    u32 t = REG_SET_FIELD(0, GRBM_GFX_CNTL, PIPEID, pipe);
    t = REG_SET_FIELD(t, GRBM_GFX_CNTL, MEID, me);
    t = REG_SET_FIELD(t, GRBM_GFX_CNTL, VMID, vmid);
    t = REG_SET_FIELD(t, GRBM_GFX_CNTL, QUEUEID, queue);
    WREG32_SOC15(RN_GC, 0, regGRBM_GFX_CNTL, t);
}

#define RN_PACKET3(op, n) ((3u << 30) | (((n) & 0x3FFFu) << 16) | (((op) & 0xFFu) << 8))
#define RN_PACKET3_NOP 0x10u
#define RN_PACKET3_SET_UCONFIG_REG 0x79u
#define RN_PACKET3_SET_UCONFIG_REG_START 0x0000c000u

// Firmware PCs are supplied by the verified payload headers, not by a
// graphics-ring side effect. This is also used by the unchanged Navi32 test.
static void configureCpRs64(struct rn_device *adev, const struct rn_cp_start *pc) {
    u32 tmp;
    // gfx_v11_0_config_gfx_rs64: the entry point of each RS64 processor, then a reset pulse of its pipes
    for (u32 pipe = 0; pipe < 2; pipe++) {
        grbmSelect(adev, 0, pipe, 0, 0);
        WREG32_SOC15(RN_GC, 0, regCP_PFP_PRGRM_CNTR_START, (pc->pfp_hi << 30) | (pc->pfp_lo >> 2));
        WREG32_SOC15(RN_GC, 0, regCP_PFP_PRGRM_CNTR_START_HI, pc->pfp_hi >> 2);
    }
    grbmSelect(adev, 0, 0, 0, 0);
    tmp = RREG32_SOC15(RN_GC, 0, regCP_ME_CNTL);
    tmp = REG_SET_FIELD(tmp, CP_ME_CNTL, PFP_PIPE0_RESET, 1);
    tmp = REG_SET_FIELD(tmp, CP_ME_CNTL, PFP_PIPE1_RESET, 1);
    WREG32_SOC15(RN_GC, 0, regCP_ME_CNTL, tmp);
    tmp = REG_SET_FIELD(tmp, CP_ME_CNTL, PFP_PIPE0_RESET, 0);
    tmp = REG_SET_FIELD(tmp, CP_ME_CNTL, PFP_PIPE1_RESET, 0);
    WREG32_SOC15(RN_GC, 0, regCP_ME_CNTL, tmp);
    for (u32 pipe = 0; pipe < 2; pipe++) {
        grbmSelect(adev, 0, pipe, 0, 0);
        WREG32_SOC15(RN_GC, 0, regCP_ME_PRGRM_CNTR_START, (pc->me_hi << 30) | (pc->me_lo >> 2));
        WREG32_SOC15(RN_GC, 0, regCP_ME_PRGRM_CNTR_START_HI, pc->me_hi >> 2);
    }
    grbmSelect(adev, 0, 0, 0, 0);
    tmp = RREG32_SOC15(RN_GC, 0, regCP_ME_CNTL);
    tmp = REG_SET_FIELD(tmp, CP_ME_CNTL, ME_PIPE0_RESET, 1);
    tmp = REG_SET_FIELD(tmp, CP_ME_CNTL, ME_PIPE1_RESET, 1);
    WREG32_SOC15(RN_GC, 0, regCP_ME_CNTL, tmp);
    tmp = REG_SET_FIELD(tmp, CP_ME_CNTL, ME_PIPE0_RESET, 0);
    tmp = REG_SET_FIELD(tmp, CP_ME_CNTL, ME_PIPE1_RESET, 0);
    WREG32_SOC15(RN_GC, 0, regCP_ME_CNTL, tmp);
    for (u32 pipe = 0; pipe < 4; pipe++) {
        grbmSelect(adev, 1, pipe, 0, 0);
        WREG32_SOC15(RN_GC, 0, regCP_MEC_RS64_PRGRM_CNTR_START, (pc->mec_lo >> 2) | (pc->mec_hi << 30));
        WREG32_SOC15(RN_GC, 0, regCP_MEC_RS64_PRGRM_CNTR_START_HI, pc->mec_hi >> 2);
    }
    grbmSelect(adev, 0, 0, 0, 0);
    tmp = RREG32_SOC15(RN_GC, 0, regCP_MEC_RS64_CNTL);
    tmp = REG_SET_FIELD(tmp, CP_MEC_RS64_CNTL, MEC_PIPE0_RESET, 1);
    tmp = REG_SET_FIELD(tmp, CP_MEC_RS64_CNTL, MEC_PIPE1_RESET, 1);
    tmp = REG_SET_FIELD(tmp, CP_MEC_RS64_CNTL, MEC_PIPE2_RESET, 1);
    tmp = REG_SET_FIELD(tmp, CP_MEC_RS64_CNTL, MEC_PIPE3_RESET, 1);
    WREG32_SOC15(RN_GC, 0, regCP_MEC_RS64_CNTL, tmp);
    tmp = REG_SET_FIELD(tmp, CP_MEC_RS64_CNTL, MEC_PIPE0_RESET, 0);
    tmp = REG_SET_FIELD(tmp, CP_MEC_RS64_CNTL, MEC_PIPE1_RESET, 0);
    tmp = REG_SET_FIELD(tmp, CP_MEC_RS64_CNTL, MEC_PIPE2_RESET, 0);
    tmp = REG_SET_FIELD(tmp, CP_MEC_RS64_CNTL, MEC_PIPE3_RESET, 0);
    WREG32_SOC15(RN_GC, 0, regCP_MEC_RS64_CNTL, tmp);
}

void rn_gfx_ring_test(struct rn_device *adev, u64 vaBase, u64 ringOff, u32 ringBytes, const struct rn_cp_start *pc,
                      struct rn_gfx_result *res) {
    memset(res, 0, sizeof(*res));
    const u64 ringVa = vaBase + ringOff;
    const u64 rptrOff = ringOff + 0x1000, wptrOff = ringOff + 0x1008;      // pointer shadows after the ring page
    u32 tmp;
    res->me_cntl_before = RREG32_SOC15(RN_GC, 0, regCP_ME_CNTL);
    res->cp_stat_before = RREG32_SOC15(RN_GC, 0, regCP_STAT);

    configureCpRs64(adev, pc);
    res->step = 1;

    // the packet of ring_test_ring: SET_UCONFIG_REG SCRATCH_REG0 = 0xDEADBEEF, padded with a NOP packet to 8 dwords
    const u32 scratchDw = 0xc000u + 0x40u;                                   // regSCRATCH_REG0 is at GC base 1 (0xa000) + 0x2040
    const u32 pkt[8] = {RN_PACKET3(RN_PACKET3_SET_UCONFIG_REG, 1), scratchDw - RN_PACKET3_SET_UCONFIG_REG_START, 0xDEADBEEFu,
                        RN_PACKET3(RN_PACKET3_NOP, 3), 0, 0, 0, 0};
    for (u32 o = 0; o < ringBytes; o += 4) rn_vram_wr32(adev, ringOff + o, 0);
    for (u32 i = 0; i < 8; i++) rn_vram_wr32(adev, ringOff + i * 4, pkt[i]);
    rn_vram_wr32(adev, rptrOff, 0); rn_vram_wr32(adev, rptrOff + 4, 0);
    rn_vram_wr32(adev, wptrOff, 0); rn_vram_wr32(adev, wptrOff + 4, 0);
    WREG32_SOC15(RN_GC, 0, regSCRATCH_REG0, 0xCAFEDEADu);

    // The gfx queue of GC 11 is a hardware queue (CP_GFX_HQD_*) that Linux fills from an in-memory MQD (gfx_v11_0_gfx_mqd_init);
    // the legacy CP_RB0_* registers are not what the CP runs, and with CP_GFX_MQD_BASE_ADDR at 0 the CP reads the MQD at address 0
    // when it starts and faults (CPG, GCVM_L2_PROTECTION_FAULT_STATUS 0xd32, seen on hardware). So the same values go straight
    // into the HQD registers, and a zeroed MQD page stands behind it.
    const u64 mqdVa = vaBase + ringOff + 0x2000;
    for (u32 o = 0; o < 0x1000; o += 4) rn_vram_wr32(adev, ringOff + 0x2000 + o, 0);
    grbmSelect(adev, 0, 0, 0, 0);
    WREG32_SOC15(RN_GC, 0, regCP_GFX_HQD_ACTIVE, 0);
    WREG32_SOC15(RN_GC, 0, regCP_GFX_MQD_BASE_ADDR, lower_32_bits(mqdVa) & 0xfffffffcu);
    WREG32_SOC15(RN_GC, 0, regCP_GFX_MQD_BASE_ADDR_HI, upper_32_bits(mqdVa));
    tmp = regCP_GFX_MQD_CONTROL_DEFAULT;
    tmp = REG_SET_FIELD(tmp, CP_GFX_MQD_CONTROL, VMID, 0);
    tmp = REG_SET_FIELD(tmp, CP_GFX_MQD_CONTROL, PRIV_STATE, 1);
    tmp = REG_SET_FIELD(tmp, CP_GFX_MQD_CONTROL, CACHE_POLICY, 0);
    WREG32_SOC15(RN_GC, 0, regCP_GFX_MQD_CONTROL, tmp);
    WREG32_SOC15(RN_GC, 0, regCP_GFX_HQD_VMID, 0);
    tmp = regCP_GFX_HQD_QUANTUM_DEFAULT;
    tmp = REG_SET_FIELD(tmp, CP_GFX_HQD_QUANTUM, QUANTUM_EN, 1);
    WREG32_SOC15(RN_GC, 0, regCP_GFX_HQD_QUANTUM, tmp);
    WREG32_SOC15(RN_GC, 0, regCP_GFX_HQD_BASE, lower_32_bits(ringVa >> 8));
    WREG32_SOC15(RN_GC, 0, regCP_GFX_HQD_BASE_HI, upper_32_bits(ringVa >> 8));
    WREG32_SOC15(RN_GC, 0, regCP_GFX_HQD_RPTR_ADDR, lower_32_bits(vaBase + rptrOff) & 0xfffffffcu);
    WREG32_SOC15(RN_GC, 0, regCP_GFX_HQD_RPTR_ADDR_HI, upper_32_bits(vaBase + rptrOff) & 0xFFFFu);
    WREG32_SOC15(RN_GC, 0, regCP_RB_WPTR_POLL_ADDR_LO, lower_32_bits(vaBase + wptrOff) & 0xfffffffcu);
    WREG32_SOC15(RN_GC, 0, regCP_RB_WPTR_POLL_ADDR_HI, upper_32_bits(vaBase + wptrOff) & 0xFFFFu);
    u32 qOrder = 0;
    while ((4u << qOrder) < ringBytes) qOrder++;                             // order_base_2(queue_size / 4)
    tmp = regCP_GFX_HQD_CNTL_DEFAULT;
    tmp = REG_SET_FIELD(tmp, CP_GFX_HQD_CNTL, RB_BUFSZ, qOrder - 1);
    tmp = REG_SET_FIELD(tmp, CP_GFX_HQD_CNTL, RB_BLKSZ, qOrder - 3);
    tmp = REG_SET_FIELD(tmp, CP_GFX_HQD_CNTL, KMD_QUEUE, 1);
    WREG32_SOC15(RN_GC, 0, regCP_GFX_HQD_CNTL, tmp);
    tmp = RREG32_SOC15(RN_GC, 0, regCP_RB_DOORBELL_CONTROL);                 // no doorbell: the wptr register is written directly
    tmp = REG_SET_FIELD(tmp, CP_RB_DOORBELL_CONTROL, DOORBELL_EN, 0);
    WREG32_SOC15(RN_GC, 0, regCP_RB_DOORBELL_CONTROL, tmp);
    WREG32_SOC15(RN_GC, 0, regCP_GFX_HQD_RPTR, regCP_GFX_HQD_RPTR_DEFAULT);
    WREG32_SOC15(RN_GC, 0, regCP_GFX_HQD_WPTR, 0);
    WREG32_SOC15(RN_GC, 0, regCP_GFX_HQD_WPTR_HI, 0);
    WREG32_SOC15(RN_GC, 0, regCP_GFX_HQD_ACTIVE, 1);
    res->step = 2;

    // gfx_v11_0_cp_gfx_start, without the clear state: MAX_CONTEXT, DEVICE_ID, then unhalt PFP and ME
    WREG32_SOC15(RN_GC, 0, regCP_MAX_CONTEXT, 7);
    WREG32_SOC15(RN_GC, 0, regCP_DEVICE_ID, 1);
    tmp = RREG32_SOC15(RN_GC, 0, regCP_ME_CNTL);
    tmp = REG_SET_FIELD(tmp, CP_ME_CNTL, ME_HALT, 0);
    tmp = REG_SET_FIELD(tmp, CP_ME_CNTL, PFP_HALT, 0);
    tmp &= ~0x01000000u;   // bit 24 (reset default 1) reads 0 on Linux after its bring-up
    WREG32_SOC15(RN_GC, 0, regCP_ME_CNTL, tmp);
    res->me_cntl_imm = RREG32_SOC15(RN_GC, 0, regCP_ME_CNTL);
    mdelay(10);
    res->me_cntl_10ms = RREG32_SOC15(RN_GC, 0, regCP_ME_CNTL);
    res->rb0_cntl_rd = RREG32_SOC15(RN_GC, 0, regCP_GFX_HQD_CNTL);
    res->rb0_base_rd = RREG32_SOC15(RN_GC, 0, regCP_GFX_HQD_BASE);
    res->rb0_base_hi_rd = RREG32_SOC15(RN_GC, 0, regCP_GFX_MQD_BASE_ADDR);
    res->rb_active_rd = RREG32_SOC15(RN_GC, 0, regCP_GFX_HQD_ACTIVE);
    res->max_ctx_rd = RREG32_SOC15(RN_GC, 0, regCP_MAX_CONTEXT);
    res->device_id_rd = RREG32_SOC15(RN_GC, 0, regCP_DEVICE_ID);
    res->pfp_pc_rd = RREG32_SOC15(RN_GC, 0, regCP_PFP_PRGRM_CNTR_START);
    res->me_pc_rd = RREG32_SOC15(RN_GC, 0, regCP_ME_PRGRM_CNTR_START);
    for (int i = 0; i < 1000; i++) {                                         // CP_STAT reads 0 once the CP is idle and up
        if (RREG32_SOC15(RN_GC, 0, regCP_STAT) == 0) break;
        udelay(1);
    }
    res->step = 3;

    rn_vram_wr32(adev, wptrOff, 8);                                          // the polled shadow as well as the register
    WREG32_SOC15(RN_GC, 0, regCP_GFX_HQD_WPTR, 8);                           // 8 dwords
    WREG32_SOC15(RN_GC, 0, regCP_GFX_HQD_WPTR_HI, 0);
    res->step = 4;
    static const u32 sampleDelayMs[8] = {0, 1, 1, 3, 5, 10, 30, 50};        // cumulative: 0, 1, 2, 5, 10, 20, 50, 100 ms
    for (u32 i = 0; i < 8; i++) {
        if (sampleDelayMs[i]) msleep(sampleDelayMs[i]);
        res->trace[i][0] = RREG32_SOC15(RN_GC, 0, regCP_ME_CNTL);
        res->trace[i][1] = RREG32_SOC15(RN_GC, 0, regCP_STAT);
        res->trace[i][2] = RREG32_SOC15(RN_GC, 0, regCP_GFX_HQD_RPTR);
    }
    res->fault_status = RREG32_SOC15(RN_GC, 0, regGCVM_L2_PROTECTION_FAULT_STATUS);
    res->fault_addr_lo = RREG32_SOC15(RN_GC, 0, regGCVM_L2_PROTECTION_FAULT_ADDR_LO32);
    res->fault_addr_hi = RREG32_SOC15(RN_GC, 0, regGCVM_L2_PROTECTION_FAULT_ADDR_HI32);
    for (int i = 0; i < 2000; i++) {                                         // up to 2 s
        res->scratch = RREG32_SOC15(RN_GC, 0, regSCRATCH_REG0);
        if (res->scratch == 0xDEADBEEFu) { res->ok = 1; break; }
        msleep(1);
    }
    res->me_cntl = RREG32_SOC15(RN_GC, 0, regCP_ME_CNTL);
    res->cp_stat = RREG32_SOC15(RN_GC, 0, regCP_STAT);
    res->rptr = RREG32_SOC15(RN_GC, 0, regCP_GFX_HQD_RPTR);
    res->wptr = RREG32_SOC15(RN_GC, 0, regCP_GFX_HQD_WPTR);
    res->rptr_shadow = rn_vram_rd32(adev, rptrOff);
    res->ring0 = rn_vram_rd32(adev, ringOff);
}

static bool gMapped;                    // the compute queue in use was mapped through the KIQ (rn_kiq_map_compute)
static u32 gMappedWptr;
static u32 gRingFullWaits;           // submits that found the mapped ring without room and had to wait for the command processor
static u64 gMappedRingOff = 0;       // ringOff of the last mapped submit: the block that holds the rptr and wptr words (+0x1000, +0x1008)
static u64 gMappedRingAt = 0;        // where the mapped queue's ring data starts inside its block (kRingAt for a queue the MES mapped, 0 for the older KIQ-mapped one)
static u32 gMappedRingBytes = 0;     // its ring size, 0: the caller's
static u32 gMappedPipe = 0;
static u32 gMappedQueue = 3;           // queue index (ME 1, pipe 0) of the mapped queue: 3 through the KIQ, 4 through the MES
static const u32 kMappedDoorbellDword = 8;
static u32 gMappedDoorbell = kMappedDoorbellDword;   // doorbell dword of the mapped queue: 8 through the KIQ, in the user queue range (26..276) for a MES process queue
static IOLock *gSubmitLock;             // one writer at a time on the compute ring, its wptr and the doorbell (user clients, the watch timer)
static IOLock *gGfxSubmitLock;          // one writer at a time on the graphics ring, its wptr, last VMID and doorbell
static IOLock *gSdmaSubmitLock;         // one writer at a time on the SDMA ring, its wptr, fence seq and doorbell
static IOLock *gMesLock;                // leaf lock serializing mesSendLate() access to gMesCtx and the scheduler ring
static IOLock *gSafeModeLock;           // leaf lock guarding refcounted RLC safe-mode transitions
static u32 gSafeModeDepth;
static u32 gComputeWptr;                // running write pointer of the compute queue, in dwords
static bool gNavi33IrqOwned = false;     // the driver owns the interrupt of the compute queue: the fence of a job asks for it
static volatile u8 *gDoorbellBase;      // mapped doorbell BAR, or null for plain register submission
static u32 gDoorbellDword;              // the compute queue's doorbell, in dwords

void rn_set_doorbell(volatile void *base, u32 dwordIndex) {
    gDoorbellBase = static_cast<volatile u8 *>(base);
    gDoorbellDword = dwordIndex;
}

void rn_doorbell_aperture_enable(struct rn_device *adev, int writeS2a, u32 before[3]) {
    u32 tmp = RREG32_SOC15(RN_NBIO, 0, regRCC_DEV0_EPF0_RCC_DOORBELL_APER_EN);   // nbio_v4_3_enable_doorbell_aperture
    before[0] = tmp;
    before[1] = RREG32_SOC15(RN_NBIO, 0, regS2A_DOORBELL_ENTRY_0_CTRL);
    before[2] = RREG32_SOC15(RN_NBIO, 0, regS2A_DOORBELL_ENTRY_3_CTRL);
    if (!(tmp & RCC_DEV0_EPF0_RCC_DOORBELL_APER_EN__BIF_DOORBELL_APER_EN_MASK)) {
        tmp = REG_SET_FIELD(tmp, RCC_DEV0_EPF0_RCC_DOORBELL_APER_EN, BIF_DOORBELL_APER_EN, 1);
        WREG32_SOC15(RN_NBIO, 0, regRCC_DEV0_EPF0_RCC_DOORBELL_APER_EN, tmp);
    }
    if (writeS2a) {
        WREG32_SOC15(RN_NBIO, 0, regS2A_DOORBELL_ENTRY_0_CTRL, 0x30000007);      // nbio_v4_3_gc_doorbell_init
        WREG32_SOC15(RN_NBIO, 0, regS2A_DOORBELL_ENTRY_3_CTRL, 0x3000000d);
    }
}

// The doorbell steering registers as they are now: the aperture enable and the two S2A entries.
void rn_doorbell_steering(struct rn_device *adev, u32 out[3]) {
    if (!out) return;
    out[0] = RREG32_SOC15(RN_NBIO, 0, regRCC_DEV0_EPF0_RCC_DOORBELL_APER_EN);
    out[1] = RREG32_SOC15(RN_NBIO, 0, regS2A_DOORBELL_ENTRY_0_CTRL);
    out[2] = RREG32_SOC15(RN_NBIO, 0, regS2A_DOORBELL_ENTRY_3_CTRL);
}

// Tells the compute queue (selected by grbmSelect) that the ring now ends at wptr dwords.
static void computeSubmit(struct rn_device *adev, u64 wptrShadowOff, u32 wptr) {
    gComputeWptr = wptr;
    if (gDoorbellBase) {
        *reinterpret_cast<volatile u64 *>(gDoorbellBase + gDoorbellDword * 4) = wptr;     // the doorbell carries the wptr
        return;
    }
    rn_vram_wr32(adev, wptrShadowOff, wptr);                                 // the polled shadow as well as the register
    WREG32_SOC15(RN_GC, 0, regCP_HQD_PQ_WPTR_LO, wptr);
    WREG32_SOC15(RN_GC, 0, regCP_HQD_PQ_WPTR_HI, 0);
}

// What gfx_v11_0_hw_init does between the memory hub and the CP resume and RedNavi had skipped (gfx_v11_0_init_golden_registers, gfx_v11_0_constants_init
// with gfx_v11_0_init_compute_vmid and gfx_v11_0_init_gds_vmid, gfx_v11_0_cp_set_doorbell_range, gfx_v11_0_enable_gui_idle_interrupt(false)).
// Values for GC 11.0.3 and the Navi 10 style doorbell map; DEFAULT_SH_MEM_CONFIG = ADDRESS_MODE_64 (0) | ALIGNMENT_MODE_UNALIGNED (3 << 2) | prefetch (3 << 14).
void rn_gfx_constants_init(struct rn_device *adev) {
    u32 tmp;
    // gfx_v11_0_constants_init: the register read timeout, so that a read of a block that does not answer ends instead of hanging whoever polls it
    tmp = RREG32_SOC15(RN_GC, 0, regGRBM_CNTL);
    tmp = REG_SET_FIELD(tmp, GRBM_CNTL, READ_TIMEOUT, 0xff);
    WREG32_SOC15(RN_GC, 0, regGRBM_CNTL, tmp);
    // golden_settings_gc_11_0: TCP_CNTL bit 29
    tmp = RREG32_SOC15(RN_GC, 0, regTCP_CNTL);
    tmp = (tmp & ~0x20000000u) | 0x20000000u;
    WREG32_SOC15(RN_GC, 0, regTCP_CNTL, tmp);
    tmp = RREG32_SOC15(RN_GC, 0, regDB_RING_CONTROL);
    tmp = REG_SET_FIELD(tmp, DB_RING_CONTROL, COUNTER_CONTROL, 0);           // two gfx pipes
    WREG32_SOC15(RN_GC, 0, regDB_RING_CONTROL, tmp);
    const u32 shMemConfig = (0u << 0) | (3u << 2) | (3u << 14);
    for (u32 vmid = 0; vmid < 16; vmid++) {                                  // for_each_vmid_and_zero
        grbmSelect(adev, 0, 0, vmid, 0);
        WREG32_SOC15(RN_GC, 0, regSH_MEM_CONFIG, shMemConfig);
        if (vmid != 0) {
            tmp = REG_SET_FIELD(0, SH_MEM_BASES, PRIVATE_BASE, 0x1000u);     // private_aperture_start >> 48
            tmp = REG_SET_FIELD(tmp, SH_MEM_BASES, SHARED_BASE, 0x2000u);    // shared_aperture_start >> 48
            WREG32_SOC15(RN_GC, 0, regSH_MEM_BASES, tmp);
        }
    }
    // gfx_v11_0_init_compute_vmid: the KFD VMIDs (8 to 15) with LDS at 0x1 and scratch at 0x2 and the trap on
    for (u32 vmid = 8; vmid < 16; vmid++) {
        grbmSelect(adev, 0, 0, vmid, 0);
        WREG32_SOC15(RN_GC, 0, regSH_MEM_CONFIG, shMemConfig);
        WREG32_SOC15(RN_GC, 0, regSH_MEM_BASES, (1u << 16) | 2u);
        tmp = RREG32_SOC15(RN_GC, 0, regSPI_GDBG_PER_VMID_CNTL);
        tmp = REG_SET_FIELD(tmp, SPI_GDBG_PER_VMID_CNTL, TRAP_EN, 1);
        WREG32_SOC15(RN_GC, 0, regSPI_GDBG_PER_VMID_CNTL, tmp);
    }
    grbmSelect(adev, 0, 0, 0, 0);
    for (u32 vmid = 8; vmid < 16; vmid++) {                                  // no GDS, GWS or OA for them
        rn_wreg32(adev, adev->reg_offset[RN_GC_HWIP][0][regGDS_VMID0_BASE_BASE_IDX] + regGDS_VMID0_BASE + 2 * vmid, 0);
        rn_wreg32(adev, adev->reg_offset[RN_GC_HWIP][0][regGDS_VMID0_SIZE_BASE_IDX] + regGDS_VMID0_SIZE + 2 * vmid, 0);
        rn_wreg32(adev, adev->reg_offset[RN_GC_HWIP][0][regGDS_GWS_VMID0_BASE_IDX] + regGDS_GWS_VMID0 + vmid, 0);
        rn_wreg32(adev, adev->reg_offset[RN_GC_HWIP][0][regGDS_OA_VMID0_BASE_IDX] + regGDS_OA_VMID0 + vmid, 0);
    }
    // gfx_v11_0_cp_set_doorbell_range: AMDGPU_NAVI10_DOORBELL_GFX_RING0 0x8b and GFX_USERQUEUE_END 0xff for the graphics queues, KIQ 0 to USERQUEUE_END 0x8a for compute
    WREG32_SOC15(RN_GC, 0, regCP_RB_DOORBELL_RANGE_LOWER, (0x8bu * 2) << 2);
    WREG32_SOC15(RN_GC, 0, regCP_RB_DOORBELL_RANGE_UPPER, (0xffu * 2) << 2);
    WREG32_SOC15(RN_GC, 0, regCP_MEC_DOORBELL_RANGE_LOWER, 0);
    WREG32_SOC15(RN_GC, 0, regCP_MEC_DOORBELL_RANGE_UPPER, (0x8au * 2) << 2);
    // gfx_v11_0_rlc_resume, PSP load type: the RLC save/restore machine on (gfx_v11_0_rlc_enable_srm). The clear state buffer (gfx_v11_0_init_csb) is not done.
    tmp = RREG32_SOC15(RN_GC, 0, regRLC_SRM_CNTL);
    tmp |= RLC_SRM_CNTL__AUTO_INCR_ADDR_MASK;
    tmp |= RLC_SRM_CNTL__SRM_ENABLE_MASK;
    WREG32_SOC15(RN_GC, 0, regRLC_SRM_CNTL, tmp);
    // gfx_v11_0_enable_gui_idle_interrupt(false) on the two graphics pipes
    for (int ring = 0; ring < 2; ring++) {
        tmp = ring == 0 ? RREG32_SOC15(RN_GC, 0, regCP_INT_CNTL_RING0) : RREG32_SOC15(RN_GC, 0, regCP_INT_CNTL_RING1);
        tmp = ring == 0 ? REG_SET_FIELD(tmp, CP_INT_CNTL_RING0, CNTX_BUSY_INT_ENABLE, 0) : REG_SET_FIELD(tmp, CP_INT_CNTL_RING0, CNTX_BUSY_INT_ENABLE, 0);
        tmp = ring == 0 ? REG_SET_FIELD(tmp, CP_INT_CNTL_RING0, CNTX_EMPTY_INT_ENABLE, 0) : REG_SET_FIELD(tmp, CP_INT_CNTL_RING0, CNTX_EMPTY_INT_ENABLE, 0);
        tmp = ring == 0 ? REG_SET_FIELD(tmp, CP_INT_CNTL_RING0, CMP_BUSY_INT_ENABLE, 0) : REG_SET_FIELD(tmp, CP_INT_CNTL_RING0, CMP_BUSY_INT_ENABLE, 0);
        tmp = ring == 0 ? REG_SET_FIELD(tmp, CP_INT_CNTL_RING0, GFX_IDLE_INT_ENABLE, 0) : REG_SET_FIELD(tmp, CP_INT_CNTL_RING0, GFX_IDLE_INT_ENABLE, 0);
        if (ring == 0) WREG32_SOC15(RN_GC, 0, regCP_INT_CNTL_RING0, tmp); else WREG32_SOC15(RN_GC, 0, regCP_INT_CNTL_RING1, tmp);
    }
    // gfx_v11_0_cp_resume with amdgpu_async_gfx_ring: gfx_v11_0_cp_compute_enable(true) then gfx_v11_0_cp_gfx_enable(true), before the MES KIQ init.
    rn_mec_enable(adev);
    tmp = RREG32_SOC15(RN_GC, 0, regCP_ME_CNTL);
    tmp = REG_SET_FIELD(tmp, CP_ME_CNTL, ME_HALT, 0);
    tmp = REG_SET_FIELD(tmp, CP_ME_CNTL, PFP_HALT, 0);
    tmp = REG_SET_FIELD(tmp, CP_ME_CNTL, CE_HALT, 0);
    WREG32_SOC15(RN_GC, 0, regCP_ME_CNTL, tmp);
    udelay(50);
}

// gfx_v11_0_cp_compute_enable(true): the four MEC pipes out of reset and active, ucode cache valid, MEC running.
void rn_mec_enable(struct rn_device *adev) {
    u32 tmp;
    tmp = RREG32_SOC15(RN_GC, 0, regCP_MEC_RS64_CNTL);
    tmp = REG_SET_FIELD(tmp, CP_MEC_RS64_CNTL, MEC_INVALIDATE_ICACHE, 0);
    tmp = REG_SET_FIELD(tmp, CP_MEC_RS64_CNTL, MEC_PIPE0_RESET, 0);
    tmp = REG_SET_FIELD(tmp, CP_MEC_RS64_CNTL, MEC_PIPE1_RESET, 0);
    tmp = REG_SET_FIELD(tmp, CP_MEC_RS64_CNTL, MEC_PIPE2_RESET, 0);
    tmp = REG_SET_FIELD(tmp, CP_MEC_RS64_CNTL, MEC_PIPE3_RESET, 0);
    tmp = REG_SET_FIELD(tmp, CP_MEC_RS64_CNTL, MEC_PIPE0_ACTIVE, 1);
    tmp = REG_SET_FIELD(tmp, CP_MEC_RS64_CNTL, MEC_PIPE1_ACTIVE, 1);
    tmp = REG_SET_FIELD(tmp, CP_MEC_RS64_CNTL, MEC_PIPE2_ACTIVE, 1);
    tmp = REG_SET_FIELD(tmp, CP_MEC_RS64_CNTL, MEC_PIPE3_ACTIVE, 1);
    tmp = REG_SET_FIELD(tmp, CP_MEC_RS64_CNTL, MEC_HALT, 0);
    WREG32_SOC15(RN_GC, 0, regCP_MEC_RS64_CNTL, tmp);
    udelay(50);
}

void rn_compute_ring_test(struct rn_device *adev, u64 vaBase, u64 ringOff, u32 ringBytes, struct rn_compute_result *res) {
    memset(res, 0, sizeof(*res));
    const u64 ringVa = vaBase + ringOff;
    const u64 rptrOff = ringOff + 0x1000, wptrOff = ringOff + 0x1008, mqdOff = ringOff + 0x2000, eopOff = ringOff + 0x4000;
    u32 tmp;

    rn_mec_enable(adev);
    res->step = 1;

    // the packet: SET_UCONFIG_REG SCRATCH_REG0 = 0xDEADBEEF (a compute ring is tested with it too), padded to 8 dwords
    const u32 scratchDw = 0xc000u + 0x40u;
    const u32 pkt[8] = {RN_PACKET3(RN_PACKET3_SET_UCONFIG_REG, 1), scratchDw - RN_PACKET3_SET_UCONFIG_REG_START, 0xDEADBEEFu,
                        RN_PACKET3(RN_PACKET3_NOP, 3), 0, 0, 0, 0};
    for (u32 o = 0; o < ringBytes; o += 4) rn_vram_wr32(adev, ringOff + o, 0);
    for (u32 i = 0; i < 8; i++) rn_vram_wr32(adev, ringOff + i * 4, pkt[i]);
    for (u32 o = 0; o < 0x1000; o += 4) rn_vram_wr32(adev, mqdOff + o, 0);
    for (u32 o = 0; o < 2048; o += 4) rn_vram_wr32(adev, eopOff + o, 0);
    rn_vram_wr32(adev, rptrOff, 0); rn_vram_wr32(adev, rptrOff + 4, 0);
    rn_vram_wr32(adev, wptrOff, 0); rn_vram_wr32(adev, wptrOff + 4, 0);
    WREG32_SOC15(RN_GC, 0, regSCRATCH_REG0, 0xBADC0DE0u);

    // gfx_v11_0_compute_mqd_init values, written like gfx_v11_0_kiq_init_register
    grbmSelect(adev, 1, 0, 0, 2);
    tmp = RREG32_SOC15(RN_GC, 0, regCP_PQ_WPTR_POLL_CNTL);                    // wptr polling on unless there is a doorbell
    tmp = REG_SET_FIELD(tmp, CP_PQ_WPTR_POLL_CNTL, EN, gDoorbellBase ? 0 : 1);
    WREG32_SOC15(RN_GC, 0, regCP_PQ_WPTR_POLL_CNTL, tmp);
    WREG32_SOC15(RN_GC, 0, regCP_HQD_ACTIVE, 0);
    const u64 eopBase = (vaBase + eopOff) >> 8;
    WREG32_SOC15(RN_GC, 0, regCP_HQD_EOP_BASE_ADDR, lower_32_bits(eopBase));
    WREG32_SOC15(RN_GC, 0, regCP_HQD_EOP_BASE_ADDR_HI, upper_32_bits(eopBase));
    tmp = regCP_HQD_EOP_CONTROL_DEFAULT;
    tmp = REG_SET_FIELD(tmp, CP_HQD_EOP_CONTROL, EOP_SIZE, 8);               // order_base_2(GFX11_MEC_HPD_SIZE 2048 / 4) - 1
    WREG32_SOC15(RN_GC, 0, regCP_HQD_EOP_CONTROL, tmp);
    tmp = regCP_HQD_PQ_DOORBELL_CONTROL_DEFAULT;                             // gfx_v11_0_compute_mqd_init
    if (gDoorbellBase) {
        tmp = REG_SET_FIELD(tmp, CP_HQD_PQ_DOORBELL_CONTROL, DOORBELL_OFFSET, gDoorbellDword);
        tmp = REG_SET_FIELD(tmp, CP_HQD_PQ_DOORBELL_CONTROL, DOORBELL_EN, 1);
        tmp = REG_SET_FIELD(tmp, CP_HQD_PQ_DOORBELL_CONTROL, DOORBELL_SOURCE, 0);
        tmp = REG_SET_FIELD(tmp, CP_HQD_PQ_DOORBELL_CONTROL, DOORBELL_HIT, 0);
        WREG32_SOC15(RN_GC, 0, regCP_MEC_DOORBELL_RANGE_LOWER, 0);          // kiq << 2 * 2 bytes = 0
        WREG32_SOC15(RN_GC, 0, regCP_MEC_DOORBELL_RANGE_UPPER, 0x8A * 2 * 4); // userqueue_end * 2 << 2
    }
    WREG32_SOC15(RN_GC, 0, regCP_HQD_PQ_DOORBELL_CONTROL, tmp);
    WREG32_SOC15(RN_GC, 0, regCP_MQD_BASE_ADDR, lower_32_bits(vaBase + mqdOff) & 0xfffffffcu);
    WREG32_SOC15(RN_GC, 0, regCP_MQD_BASE_ADDR_HI, upper_32_bits(vaBase + mqdOff));
    tmp = regCP_MQD_CONTROL_DEFAULT;
    tmp = REG_SET_FIELD(tmp, CP_MQD_CONTROL, VMID, 0);
    WREG32_SOC15(RN_GC, 0, regCP_MQD_CONTROL, tmp);
    WREG32_SOC15(RN_GC, 0, regCP_HQD_PQ_BASE, lower_32_bits(ringVa >> 8));
    WREG32_SOC15(RN_GC, 0, regCP_HQD_PQ_BASE_HI, upper_32_bits(ringVa >> 8));
    u32 qOrder = 0;
    while ((4u << qOrder) < ringBytes) qOrder++;                             // order_base_2(queue_size / 4)
    tmp = regCP_HQD_PQ_CONTROL_DEFAULT;
    tmp = REG_SET_FIELD(tmp, CP_HQD_PQ_CONTROL, QUEUE_SIZE, qOrder - 1);
    tmp = REG_SET_FIELD(tmp, CP_HQD_PQ_CONTROL, RPTR_BLOCK_SIZE, 9);         // order_base_2(4096 / 4) - 1
    tmp = REG_SET_FIELD(tmp, CP_HQD_PQ_CONTROL, UNORD_DISPATCH, 1);
    tmp = REG_SET_FIELD(tmp, CP_HQD_PQ_CONTROL, TUNNEL_DISPATCH, 1);   // Linux's compute MQD reads back with it set (allow_tunneling), docs/COMPAT.md
    tmp = REG_SET_FIELD(tmp, CP_HQD_PQ_CONTROL, PRIV_STATE, 1);
    tmp = REG_SET_FIELD(tmp, CP_HQD_PQ_CONTROL, KMD_QUEUE, 1);
    WREG32_SOC15(RN_GC, 0, regCP_HQD_PQ_CONTROL, tmp);
    WREG32_SOC15(RN_GC, 0, regCP_HQD_PQ_RPTR_REPORT_ADDR, lower_32_bits(vaBase + rptrOff) & 0xfffffffcu);
    WREG32_SOC15(RN_GC, 0, regCP_HQD_PQ_RPTR_REPORT_ADDR_HI, upper_32_bits(vaBase + rptrOff) & 0xFFFFu);
    WREG32_SOC15(RN_GC, 0, regCP_HQD_PQ_WPTR_POLL_ADDR, lower_32_bits(vaBase + wptrOff) & 0xfffffffcu);
    WREG32_SOC15(RN_GC, 0, regCP_HQD_PQ_WPTR_POLL_ADDR_HI, upper_32_bits(vaBase + wptrOff) & 0xFFFFu);
    WREG32_SOC15(RN_GC, 0, regCP_HQD_PQ_RPTR, 0);
    WREG32_SOC15(RN_GC, 0, regCP_HQD_PQ_WPTR_LO, 0);
    WREG32_SOC15(RN_GC, 0, regCP_HQD_PQ_WPTR_HI, 0);
    WREG32_SOC15(RN_GC, 0, regCP_HQD_VMID, 0);
    tmp = regCP_HQD_PERSISTENT_STATE_DEFAULT;
    tmp = REG_SET_FIELD(tmp, CP_HQD_PERSISTENT_STATE, PRELOAD_SIZE, 0x55);
    WREG32_SOC15(RN_GC, 0, regCP_HQD_PERSISTENT_STATE, tmp);
    // The memory image of the queue (v11_compute_mqd, 512 dwords): the firmware of the MEC saves the queue state here and restores it when
    // the queue is switched back in, so with an empty page the queue came back empty after some idle time. These are the values of
    // gfx_v11_0_compute_mqd_init, the same that went into the registers above; offsets are those of struct v11_compute_mqd.
    {
        u32 doorbellCtl = regCP_HQD_PQ_DOORBELL_CONTROL_DEFAULT;
        if (gDoorbellBase) {
            doorbellCtl = REG_SET_FIELD(doorbellCtl, CP_HQD_PQ_DOORBELL_CONTROL, DOORBELL_OFFSET, gDoorbellDword);
            doorbellCtl = REG_SET_FIELD(doorbellCtl, CP_HQD_PQ_DOORBELL_CONTROL, DOORBELL_EN, 1);
        }
        u32 eopCtl = regCP_HQD_EOP_CONTROL_DEFAULT;
        eopCtl = REG_SET_FIELD(eopCtl, CP_HQD_EOP_CONTROL, EOP_SIZE, 8);
        u32 mqdCtl = regCP_MQD_CONTROL_DEFAULT;
        mqdCtl = REG_SET_FIELD(mqdCtl, CP_MQD_CONTROL, VMID, 0);
        u32 pqCtl = regCP_HQD_PQ_CONTROL_DEFAULT;
        pqCtl = REG_SET_FIELD(pqCtl, CP_HQD_PQ_CONTROL, QUEUE_SIZE, qOrder - 1);
        pqCtl = REG_SET_FIELD(pqCtl, CP_HQD_PQ_CONTROL, RPTR_BLOCK_SIZE, 9);
        pqCtl = REG_SET_FIELD(pqCtl, CP_HQD_PQ_CONTROL, UNORD_DISPATCH, 1);
        pqCtl = REG_SET_FIELD(pqCtl, CP_HQD_PQ_CONTROL, TUNNEL_DISPATCH, 1);   // Linux's compute MQD reads back with it set (allow_tunneling), docs/COMPAT.md
        pqCtl = REG_SET_FIELD(pqCtl, CP_HQD_PQ_CONTROL, PRIV_STATE, 1);
        pqCtl = REG_SET_FIELD(pqCtl, CP_HQD_PQ_CONTROL, KMD_QUEUE, 1);
        u32 persist = regCP_HQD_PERSISTENT_STATE_DEFAULT;
        persist = REG_SET_FIELD(persist, CP_HQD_PERSISTENT_STATE, PRELOAD_SIZE, 0x55);
        u32 ibCtl = regCP_HQD_IB_CONTROL_DEFAULT;
        ibCtl = REG_SET_FIELD(ibCtl, CP_HQD_IB_CONTROL, MIN_IB_AVAIL_SIZE, 3);
        u32 quantum = 0;
        quantum = REG_SET_FIELD(quantum, CP_HQD_QUANTUM, QUANTUM_EN, 1);
        quantum = REG_SET_FIELD(quantum, CP_HQD_QUANTUM, QUANTUM_SCALE, 1);
        quantum = REG_SET_FIELD(quantum, CP_HQD_QUANTUM, QUANTUM_DURATION, 1);
        struct { u32 dw; u32 v; } mqd[] = {
            {0, 0xC0310800u}, {11, 1}, {23, 0xffffffffu}, {24, 0xffffffffu}, {26, 0xffffffffu}, {27, 0xffffffffu}, {32, 7},
            {165, lower_32_bits(eopBase)}, {166, upper_32_bits(eopBase)}, {167, eopCtl}, {143, doorbellCtl},
            {128, lower_32_bits(vaBase + mqdOff) & 0xfffffffcu}, {129, upper_32_bits(vaBase + mqdOff)}, {162, mqdCtl},
            {136, lower_32_bits(ringVa >> 8)}, {137, upper_32_bits(ringVa >> 8)}, {145, pqCtl},
            {139, lower_32_bits(vaBase + rptrOff) & 0xfffffffcu}, {140, upper_32_bits(vaBase + rptrOff) & 0xFFFFu},
            {141, lower_32_bits(vaBase + wptrOff) & 0xfffffffcu}, {142, upper_32_bits(vaBase + wptrOff) & 0xFFFFu},
            {132, persist}, {149, ibCtl}, {135, quantum}, {130, 1},
        };
        for (u32 i = 0; i < sizeof(mqd) / sizeof(mqd[0]); i++) rn_vram_wr32(adev, mqdOff + mqd[i].dw * 4, mqd[i].v);
    }
    WREG32_SOC15(RN_GC, 0, regCP_HQD_ACTIVE, 1);
    if (gDoorbellBase) {                                                     // CP_PQ_STATUS.DOORBELL_ENABLE after the queue is active
        tmp = RREG32_SOC15(RN_GC, 0, regCP_PQ_STATUS);
        tmp = REG_SET_FIELD(tmp, CP_PQ_STATUS, DOORBELL_ENABLE, 1);
        WREG32_SOC15(RN_GC, 0, regCP_PQ_STATUS, tmp);
    }
    res->active_rd = RREG32_SOC15(RN_GC, 0, regCP_HQD_ACTIVE);
    res->pq_control_rd = RREG32_SOC15(RN_GC, 0, regCP_HQD_PQ_CONTROL);
    res->mqd_base_rd = RREG32_SOC15(RN_GC, 0, regCP_MQD_BASE_ADDR);
    res->step = 2;

    computeSubmit(adev, wptrOff, 8);                                         // 8 dwords
    res->step = 3;
    static const u32 sampleDelayMs[8] = {0, 1, 1, 3, 5, 10, 30, 50};        // cumulative: 0, 1, 2, 5, 10, 20, 50, 100 ms
    for (u32 i = 0; i < 8; i++) {
        if (sampleDelayMs[i]) msleep(sampleDelayMs[i]);
        res->trace[i][0] = RREG32_SOC15(RN_GC, 0, regCP_MEC_RS64_CNTL);
        res->trace[i][1] = RREG32_SOC15(RN_GC, 0, regCP_HQD_ACTIVE);
        res->trace[i][2] = RREG32_SOC15(RN_GC, 0, regCP_HQD_PQ_RPTR);
    }
    for (int i = 0; i < 2000; i++) {                                         // up to 2 s
        res->scratch = RREG32_SOC15(RN_GC, 0, regSCRATCH_REG0);
        if (res->scratch == 0xDEADBEEFu) { res->ok = 1; break; }
        msleep(1);
    }
    res->rptr = RREG32_SOC15(RN_GC, 0, regCP_HQD_PQ_RPTR);
    res->wptr = RREG32_SOC15(RN_GC, 0, regCP_HQD_PQ_WPTR_LO);
    res->fault_status = RREG32_SOC15(RN_GC, 0, regGCVM_L2_PROTECTION_FAULT_STATUS);
    res->fault_addr_lo = RREG32_SOC15(RN_GC, 0, regGCVM_L2_PROTECTION_FAULT_ADDR_LO32);
    res->fault_addr_hi = RREG32_SOC15(RN_GC, 0, regGCVM_L2_PROTECTION_FAULT_ADDR_HI32);
    res->rptr_shadow = rn_vram_rd32(adev, rptrOff);
    res->ring0 = rn_vram_rd32(adev, ringOff);
    grbmSelect(adev, 0, 0, 0, 0);
}

#define RN_PACKET3_SET_SH_REG 0x76u
#define RN_PACKET3_SET_SH_REG_START 0x00002c00u
#define RN_PACKET3_DISPATCH_DIRECT 0x15u
#define RN_PACKET3_RELEASE_MEM 0x49u
#define RN_CACHE_FLUSH_AND_INV_TS_EVENT 0x14u

// Compute state registers (gc_11_0_x_offset.h, all in GC segment 0): the SET_SH_REG offset is the register's absolute dword minus 0x2c00.
#define RN_COMPUTE_START_X 0x1ba4u
#define RN_COMPUTE_NUM_THREAD_X 0x1ba7u
#define RN_COMPUTE_PGM_LO 0x1bacu
#define RN_COMPUTE_PGM_RSRC1 0x1bb2u
#define RN_COMPUTE_RESOURCE_LIMITS 0x1bb5u
#define RN_COMPUTE_PGM_RSRC3 0x1bc8u

void rn_compute_dispatch_test(struct rn_device *adev, u64 vaBase, u64 ringOff, u64 shaderOff, u64 fenceOff, u64 targetOff, u64 targetVaOverride,
                              volatile u32 *hostTarget, u32 intSel, int (*waitDone)(void *, u32), void *waitCtx, struct rn_dispatch_result *res) {
    memset(res, 0, sizeof(*res));
    const u64 shaderVa = vaBase + shaderOff, fenceVa = vaBase + fenceOff;
    const u64 wptrOff = ringOff + 0x1008;
    const u32 gcBase = adev->reg_offset[RN_GC_HWIP][0][0];
    #define SHREG(reg) (gcBase + (reg) - RN_PACKET3_SET_SH_REG_START)

    // the shader: s_endpgm (GFX11 SOPP opcode 48) alone, or a store of one dword followed by s_endpgm; s_code_end padding up to 256 bytes
    u32 code[16];
    u32 nc = 0;
    if (targetOff || hostTarget) {
        const u64 targetVa = hostTarget ? targetVaOverride : vaBase + targetOff;
        code[nc++] = 0xBE8000FFu; code[nc++] = lower_32_bits(targetVa);     // s_mov_b32 s0, <address low>
        code[nc++] = 0xBE8100FFu; code[nc++] = upper_32_bits(targetVa);     // s_mov_b32 s1, <address high>
        code[nc++] = 0x7E020280u;                                           // v_mov_b32 v1, 0           (offset)
        code[nc++] = 0x7E0402FFu; code[nc++] = 0x600DC0DEu;                 // v_mov_b32 v2, 0x600DC0DE  (data)
        code[nc++] = 0xDC6A0000u; code[nc++] = 0x00000201u;                 // global_store_b32 v1, v2, s[0:1]
        code[nc++] = 0xBC7C0000u;                                           // s_waitcnt_vscnt null, 0x0
        if (hostTarget) { *hostTarget = 0xDEAD0000u; res->target_before = *hostTarget; }
        else { rn_vram_wr32(adev, targetOff, 0xDEAD0000u); res->target_before = rn_vram_rd32(adev, targetOff); }
    }
    code[nc++] = 0xBFB00000u;                                               // s_endpgm
    for (u32 i = 0; i < nc; i++) rn_vram_wr32(adev, shaderOff + i * 4, code[i]);
    for (u32 o = nc * 4; o < 256; o += 4) rn_vram_wr32(adev, shaderOff + o, 0xBF9F0000u);
    rn_vram_wr32(adev, fenceOff, 0x0BADF00Du);
    res->fence_before = rn_vram_rd32(adev, fenceOff);

    u32 ring[64];
    u32 n = 0;
    ring[n++] = RN_PACKET3(RN_PACKET3_SET_SH_REG, 2); ring[n++] = SHREG(RN_COMPUTE_PGM_LO);
    ring[n++] = lower_32_bits(shaderVa >> 8); ring[n++] = upper_32_bits(shaderVa >> 8);
    ring[n++] = RN_PACKET3(RN_PACKET3_SET_SH_REG, 2); ring[n++] = SHREG(RN_COMPUTE_PGM_RSRC1);
    ring[n++] = 0x002C0000u;                                                 // float mode 0xc0, DX10_CLAMP
    ring[n++] = 0x00000080u;                                                 // TGID_X_EN
    ring[n++] = RN_PACKET3(RN_PACKET3_SET_SH_REG, 1); ring[n++] = SHREG(RN_COMPUTE_PGM_RSRC3); ring[n++] = 0;
    ring[n++] = RN_PACKET3(RN_PACKET3_SET_SH_REG, 3); ring[n++] = SHREG(RN_COMPUTE_START_X);
    ring[n++] = 0; ring[n++] = 0; ring[n++] = 0;
    ring[n++] = RN_PACKET3(RN_PACKET3_SET_SH_REG, 3); ring[n++] = SHREG(RN_COMPUTE_NUM_THREAD_X);
    ring[n++] = 1; ring[n++] = 1; ring[n++] = 1;
    ring[n++] = RN_PACKET3(RN_PACKET3_SET_SH_REG, 6); ring[n++] = SHREG(RN_COMPUTE_RESOURCE_LIMITS);
    ring[n++] = 0;                                                           // RESOURCE_LIMITS
    ring[n++] = 0xFFFFFFFFu;                                                 // STATIC_THREAD_MGMT_SE0
    ring[n++] = 0xFFFFFFFFu;                                                 // STATIC_THREAD_MGMT_SE1
    ring[n++] = 0;                                                           // TMPRING_SIZE
    ring[n++] = 0xFFFFFFFFu;                                                 // STATIC_THREAD_MGMT_SE2
    ring[n++] = 0xFFFFFFFFu;                                                 // STATIC_THREAD_MGMT_SE3
    ring[n++] = RN_PACKET3(RN_PACKET3_DISPATCH_DIRECT, 3);
    ring[n++] = 1; ring[n++] = 1; ring[n++] = 1;
    ring[n++] = 0x00000001u | 0x00000004u | 0x00000040u | 0x00008000u;      // COMPUTE_SHADER_EN | FORCE_START_AT_000 | ORDER_MODE | CS_W32_EN
    // RELEASE_MEM as gfx_v11_0_ring_emit_fence: flush, then write a 32-bit value to the fence address
    ring[n++] = RN_PACKET3(RN_PACKET3_RELEASE_MEM, 6);
    ring[n++] = (1u << 22) | (1u << 21) | (1u << 13) | (1u << 12) | (3u << 25) | RN_CACHE_FLUSH_AND_INV_TS_EVENT | (5u << 8);
    ring[n++] = (1u << 29) | (intSel << 24);                                 // DATA_SEL 1: 32-bit data; INT_SEL 2: interrupt once the write is confirmed
    ring[n++] = lower_32_bits(fenceVa); ring[n++] = upper_32_bits(fenceVa);
    ring[n++] = 0xF00DF00Du; ring[n++] = 0; ring[n++] = 0;
    while (((8 + n) & 7) != 0) { ring[n++] = RN_PACKET3(RN_PACKET3_NOP, 0); ring[n++] = 0; }   // the ring already holds 8 dwords
    res->step = 1;

    const u32 start = 8;                                                     // after the SCRATCH_REG0 packet of the first test
    for (u32 i = 0; i < n; i++) rn_vram_wr32(adev, ringOff + (start + i) * 4, ring[i]);
    grbmSelect(adev, 1, 0, 0, 2);
    computeSubmit(adev, wptrOff, start + n);
    res->step = 2;
    if (waitDone) {                                                          // no fence polling: the caller waits for the interrupt
        waitDone(waitCtx, 1500);
        res->fence = rn_vram_rd32(adev, fenceOff);
        res->ok = res->fence == 0xF00DF00Du;
    } else {
        static const u32 sampleDelayMs[6] = {0, 1, 4, 15, 80, 400};          // cumulative: 0, 1, 5, 20, 100, 500 ms
        for (u32 i = 0; i < 6; i++) {
            if (sampleDelayMs[i]) msleep(sampleDelayMs[i]);
            res->trace[i][0] = RREG32_SOC15(RN_GC, 0, regCP_HQD_PQ_RPTR);
            res->trace[i][1] = rn_vram_rd32(adev, fenceOff);
        }
        for (int i = 0; i < 1500; i++) {                                     // up to 1.5 s more
            res->fence = rn_vram_rd32(adev, fenceOff);
            if (res->fence == 0xF00DF00Du) { res->ok = 1; break; }
            msleep(1);
        }
    }
    res->rptr = RREG32_SOC15(RN_GC, 0, regCP_HQD_PQ_RPTR);
    res->wptr = RREG32_SOC15(RN_GC, 0, regCP_HQD_PQ_WPTR_LO);
    res->active = RREG32_SOC15(RN_GC, 0, regCP_HQD_ACTIVE);
    res->scratch = RREG32_SOC15(RN_GC, 0, regSCRATCH_REG0);
    if (hostTarget) res->target = *hostTarget;
    else if (targetOff) res->target = rn_vram_rd32(adev, targetOff);
    res->fault_status = RREG32_SOC15(RN_GC, 0, regGCVM_L2_PROTECTION_FAULT_STATUS);
    res->fault_addr_lo = RREG32_SOC15(RN_GC, 0, regGCVM_L2_PROTECTION_FAULT_ADDR_LO32);
    res->fault_addr_hi = RREG32_SOC15(RN_GC, 0, regGCVM_L2_PROTECTION_FAULT_ADDR_HI32);
    grbmSelect(adev, 0, 0, 0, 0);
    #undef SHREG
}

void rn_ih_enable(struct rn_device *adev, u64 vaBase, u64 ringOff, u32 ringBytes, u64 wptrShadowOff, int msi) {
    u32 tmp;
    for (u32 o = 0; o < ringBytes; o += 4) rn_vram_wr32(adev, ringOff + o, 0);
    rn_vram_wr32(adev, wptrShadowOff, 0); rn_vram_wr32(adev, wptrShadowOff + 4, 0);

    // ih_v6_0_toggle_interrupts(false): ring and interrupts off, pointers to 0
    tmp = RREG32_SOC15(RN_OSSSYS, 0, regIH_RB_CNTL);
    tmp = REG_SET_FIELD(tmp, IH_RB_CNTL, RB_ENABLE, 0);
    tmp = REG_SET_FIELD(tmp, IH_RB_CNTL, ENABLE_INTR, 0);
    WREG32_SOC15(RN_OSSSYS, 0, regIH_RB_CNTL, tmp);
    WREG32_SOC15(RN_OSSSYS, 0, regIH_RB_RPTR, 0);
    WREG32_SOC15(RN_OSSSYS, 0, regIH_RB_WPTR, 0);

    // nbio_v4_3_ih_control: no dummy read (there is no MSI and no system dummy page here), and the ring is in VRAM, so non-snooped
    WREG32_SOC15(RN_NBIO, 0, regBIF_BX0_INTERRUPT_CNTL2, 0);
    tmp = RREG32_SOC15(RN_NBIO, 0, regBIF_BX0_INTERRUPT_CNTL);
    tmp = REG_SET_FIELD(tmp, BIF_BX0_INTERRUPT_CNTL, IH_DUMMY_RD_OVERRIDE, 1);
    tmp = REG_SET_FIELD(tmp, BIF_BX0_INTERRUPT_CNTL, IH_DUMMY_RD_EN, 0);
    tmp = REG_SET_FIELD(tmp, BIF_BX0_INTERRUPT_CNTL, IH_REQ_NONSNOOP_EN, 1);
    WREG32_SOC15(RN_NBIO, 0, regBIF_BX0_INTERRUPT_CNTL, tmp);

    // ih_v6_0_enable_ring
    const u64 ringVa = vaBase + ringOff;
    WREG32_SOC15(RN_OSSSYS, 0, regIH_RB_BASE, lower_32_bits(ringVa >> 8));
    WREG32_SOC15(RN_OSSSYS, 0, regIH_RB_BASE_HI, upper_32_bits(ringVa >> 8) & 0xff);
    u32 order = 0;
    while ((4u << order) < ringBytes) order++;                               // order_base_2(ring_size / 4)
    tmp = RREG32_SOC15(RN_OSSSYS, 0, regIH_RB_CNTL);
    tmp = REG_SET_FIELD(tmp, IH_RB_CNTL, MC_SPACE, 4);
    tmp = REG_SET_FIELD(tmp, IH_RB_CNTL, WPTR_OVERFLOW_CLEAR, 1);
    tmp = REG_SET_FIELD(tmp, IH_RB_CNTL, WPTR_OVERFLOW_ENABLE, 1);
    tmp = REG_SET_FIELD(tmp, IH_RB_CNTL, RB_SIZE, order);
    tmp = REG_SET_FIELD(tmp, IH_RB_CNTL, WPTR_WRITEBACK_ENABLE, 1);
    tmp = REG_SET_FIELD(tmp, IH_RB_CNTL, MC_SNOOP, 0);                       // VRAM
    tmp = REG_SET_FIELD(tmp, IH_RB_CNTL, MC_RO, 0);
    tmp = REG_SET_FIELD(tmp, IH_RB_CNTL, MC_VMID, 0);
    tmp = REG_SET_FIELD(tmp, IH_RB_CNTL, RPTR_REARM, msi ? 1 : 0);
    WREG32_SOC15(RN_OSSSYS, 0, regIH_RB_CNTL, tmp);
    WREG32_SOC15(RN_OSSSYS, 0, regIH_RB_WPTR_ADDR_LO, lower_32_bits(vaBase + wptrShadowOff));
    WREG32_SOC15(RN_OSSSYS, 0, regIH_RB_WPTR_ADDR_HI, upper_32_bits(vaBase + wptrShadowOff) & 0xFFFFu);
    WREG32_SOC15(RN_OSSSYS, 0, regIH_RB_WPTR, 0);
    WREG32_SOC15(RN_OSSSYS, 0, regIH_RB_RPTR, 0);
    WREG32_SOC15(RN_OSSSYS, 0, regIH_DOORBELL_RPTR, 0);                      // no doorbell for the read pointer

    // ih_v6_0_toggle_interrupts(true): clear the overflow bit by pulsing it, then enable the ring and the interrupts
    tmp = RREG32_SOC15(RN_OSSSYS, 0, regIH_RB_CNTL);
    tmp = REG_SET_FIELD(tmp, IH_RB_CNTL, RB_ENABLE, 1);
    tmp = REG_SET_FIELD(tmp, IH_RB_CNTL, WPTR_OVERFLOW_CLEAR, 0);
    WREG32_SOC15(RN_OSSSYS, 0, regIH_RB_CNTL, tmp);
    tmp = REG_SET_FIELD(tmp, IH_RB_CNTL, WPTR_OVERFLOW_CLEAR, 1);
    WREG32_SOC15(RN_OSSSYS, 0, regIH_RB_CNTL, tmp);
    tmp = REG_SET_FIELD(tmp, IH_RB_CNTL, WPTR_OVERFLOW_CLEAR, 0);
    tmp = REG_SET_FIELD(tmp, IH_RB_CNTL, ENABLE_INTR, 1);
    WREG32_SOC15(RN_OSSSYS, 0, regIH_RB_CNTL, tmp);

    // gfx_v11_0_set_compute_eop_interrupt_state: the end-of-pipe timestamp interrupt of MEC 1 pipe 0 (the queue under test)
    tmp = RREG32_SOC15(RN_GC, 0, regCP_ME1_PIPE0_INT_CNTL);
    tmp = REG_SET_FIELD(tmp, CP_ME1_PIPE0_INT_CNTL, TIME_STAMP_INT_ENABLE, 1);
    WREG32_SOC15(RN_GC, 0, regCP_ME1_PIPE0_INT_CNTL, tmp);
}

u32 rn_ih_ack(struct rn_device *adev, u32 ringBytes) {
    const u32 wptr = RREG32_SOC15(RN_OSSSYS, 0, regIH_RB_WPTR);
    WREG32_SOC15(RN_OSSSYS, 0, regIH_RB_RPTR, wptr & (ringBytes - 1));
    return wptr;
}

void rn_ih_read(struct rn_device *adev, u64 ringOff, u64 wptrShadowOff, struct rn_ih_result *res) {
    memset(res, 0, sizeof(*res));
    res->rb_cntl_rd = RREG32_SOC15(RN_OSSSYS, 0, regIH_RB_CNTL);
    res->wptr_reg = RREG32_SOC15(RN_OSSSYS, 0, regIH_RB_WPTR);
    res->rptr_reg = RREG32_SOC15(RN_OSSSYS, 0, regIH_RB_RPTR);
    res->base_rd = RREG32_SOC15(RN_OSSSYS, 0, regIH_RB_BASE);
    res->cp_int_rd = RREG32_SOC15(RN_GC, 0, regCP_ME1_PIPE0_INT_CNTL);
    res->wptr_shadow = rn_vram_rd32(adev, wptrShadowOff);
    for (u32 i = 0; i < 16; i++) res->entry[i] = rn_vram_rd32(adev, ringOff + i * 4);
}

// The interrupt owner of the compute queue on Navi 33 (checkpoint 0.0.74).
//
// The card raises the end-of-pipe interrupt of the compute pipe when the
// queue has finished a job. Linux enables it in CP_ME1_PIPE0_INT_CNTL
// (gfx_v11_0_set_compute_eop_interrupt_state) and reads the entry out of the
// interrupt handler ring of the OSSSYS block (ih_v6_0_enable_ring,
// amdgpu_ih_decode_iv_helper). The ring is in the GART window here, so the
// card writes its entries into host memory and the driver reads them through
// its own mapping.
int rn_navi33_irq_owner_enable(struct rn_device *adev, u64 ringVa, u32 ringBytes, u64 wptrShadowVa, int rearm,
                               struct rn_navi33_irq_result *out) {
    if (!adev || !out) return -EINVAL;
    memset(out, 0, sizeof(*out));
    // The owner is programmed again from here: until the machinery of the
    // queue is armed, the fence of a job asks for no interrupt.
    gNavi33IrqOwned = false;
    if (adev->gfxhub_variant != RN_GFXHUB_NAVI33_V3_0) {
        out->error = RN_NAVI33_IRQ_WRONG_ASIC;
        return -ENODEV;
    }
    if (ringBytes < rn_navi33::irq_owner::kEntryBytes || (ringBytes & (ringBytes - 1u))) {
        out->error = RN_NAVI33_IRQ_BAD_RING;
        return -EINVAL;
    }
    u32 tmp;

    // Off first: the ring and the interrupts (ih_v6_0_toggle_interrupts(false)).
    tmp = RREG32_SOC15(RN_OSSSYS, 0, regIH_RB_CNTL);
    tmp = REG_SET_FIELD(tmp, IH_RB_CNTL, RB_ENABLE, 0);
    tmp = REG_SET_FIELD(tmp, IH_RB_CNTL, ENABLE_INTR, 0);
    WREG32_SOC15(RN_OSSSYS, 0, regIH_RB_CNTL, tmp);
    WREG32_SOC15(RN_OSSSYS, 0, regIH_RB_WPTR, 0);
    WREG32_SOC15(RN_OSSSYS, 0, regIH_RB_RPTR, 0);

    // nbio_v4_3_ih_control: the dummy read is switched off (this driver has no
    // dummy page for it; Linux reads one when the interrupt is not
    // message-signalled), and the ring is in host memory, so the requests may
    // snoop, as they do in Linux.
    WREG32_SOC15(RN_NBIO, 0, regBIF_BX0_INTERRUPT_CNTL2, 0);
    tmp = RREG32_SOC15(RN_NBIO, 0, regBIF_BX0_INTERRUPT_CNTL);
    tmp = REG_SET_FIELD(tmp, BIF_BX0_INTERRUPT_CNTL, IH_DUMMY_RD_OVERRIDE, 1);
    tmp = REG_SET_FIELD(tmp, BIF_BX0_INTERRUPT_CNTL, IH_DUMMY_RD_EN, 0);
    tmp = REG_SET_FIELD(tmp, BIF_BX0_INTERRUPT_CNTL, IH_REQ_NONSNOOP_EN, 0);
    WREG32_SOC15(RN_NBIO, 0, regBIF_BX0_INTERRUPT_CNTL, tmp);

    // ih_v6_0_enable_ring: the ring in the address space of the card, the write pointer written back to memory.
    WREG32_SOC15(RN_OSSSYS, 0, regIH_RB_BASE, (u32)(ringVa >> 8));
    WREG32_SOC15(RN_OSSSYS, 0, regIH_RB_BASE_HI, (u32)((ringVa >> 40) & 0xffu));
    u32 order = 0;
    while ((4u << order) < ringBytes) order++;
    tmp = RREG32_SOC15(RN_OSSSYS, 0, regIH_RB_CNTL);
    tmp = REG_SET_FIELD(tmp, IH_RB_CNTL, MC_SPACE, 4);
    tmp = REG_SET_FIELD(tmp, IH_RB_CNTL, WPTR_OVERFLOW_CLEAR, 1);
    tmp = REG_SET_FIELD(tmp, IH_RB_CNTL, WPTR_OVERFLOW_ENABLE, 1);
    tmp = REG_SET_FIELD(tmp, IH_RB_CNTL, RB_SIZE, order);
    tmp = REG_SET_FIELD(tmp, IH_RB_CNTL, WPTR_WRITEBACK_ENABLE, 1);
    tmp = REG_SET_FIELD(tmp, IH_RB_CNTL, MC_SNOOP, 1);     // the ring is in host memory
    tmp = REG_SET_FIELD(tmp, IH_RB_CNTL, MC_RO, 0);
    tmp = REG_SET_FIELD(tmp, IH_RB_CNTL, MC_VMID, 0);
    tmp = REG_SET_FIELD(tmp, IH_RB_CNTL, RPTR_REARM, rearm ? 1 : 0);   // no doorbell for the read pointer here: it re-arms
    WREG32_SOC15(RN_OSSSYS, 0, regIH_RB_CNTL, tmp);
    WREG32_SOC15(RN_OSSSYS, 0, regIH_RB_WPTR_ADDR_LO, lower_32_bits(wptrShadowVa));
    WREG32_SOC15(RN_OSSSYS, 0, regIH_RB_WPTR_ADDR_HI, upper_32_bits(wptrShadowVa) & 0xFFFFu);
    WREG32_SOC15(RN_OSSSYS, 0, regIH_RB_WPTR, 0);
    WREG32_SOC15(RN_OSSSYS, 0, regIH_RB_RPTR, 0);
    WREG32_SOC15(RN_OSSSYS, 0, regIH_DOORBELL_RPTR, 0);   // no doorbell for the read pointer

    // ih_v6_0_toggle_interrupts(true): clear the overflow bit by pulsing it, then enable the ring and the interrupts.
    tmp = RREG32_SOC15(RN_OSSSYS, 0, regIH_RB_CNTL);
    tmp = REG_SET_FIELD(tmp, IH_RB_CNTL, RB_ENABLE, 1);
    tmp = REG_SET_FIELD(tmp, IH_RB_CNTL, WPTR_OVERFLOW_CLEAR, 0);
    WREG32_SOC15(RN_OSSSYS, 0, regIH_RB_CNTL, tmp);
    tmp = REG_SET_FIELD(tmp, IH_RB_CNTL, WPTR_OVERFLOW_CLEAR, 1);
    WREG32_SOC15(RN_OSSSYS, 0, regIH_RB_CNTL, tmp);
    tmp = REG_SET_FIELD(tmp, IH_RB_CNTL, WPTR_OVERFLOW_CLEAR, 0);
    tmp = REG_SET_FIELD(tmp, IH_RB_CNTL, ENABLE_INTR, 1);
    WREG32_SOC15(RN_OSSSYS, 0, regIH_RB_CNTL, tmp);

    // gfx_v11_0_set_compute_eop_interrupt_state: the end-of-pipe interrupt of MEC 1 pipe 0, the pipe the native path mapped.
    tmp = RREG32_SOC15(RN_GC, 0, regCP_ME1_PIPE0_INT_CNTL);
    tmp = REG_SET_FIELD(tmp, CP_ME1_PIPE0_INT_CNTL, TIME_STAMP_INT_ENABLE, 1);
    tmp = REG_SET_FIELD(tmp, CP_ME1_PIPE0_INT_CNTL, GENERIC0_INT_ENABLE, 1);
    WREG32_SOC15(RN_GC, 0, regCP_ME1_PIPE0_INT_CNTL, tmp);

    out->ih_rb_cntl = RREG32_SOC15(RN_OSSSYS, 0, regIH_RB_CNTL);
    out->ih_base_lo = RREG32_SOC15(RN_OSSSYS, 0, regIH_RB_BASE);
    out->ih_base_hi = RREG32_SOC15(RN_OSSSYS, 0, regIH_RB_BASE_HI);
    out->ih_wptr = RREG32_SOC15(RN_OSSSYS, 0, regIH_RB_WPTR);
    out->ih_rptr = RREG32_SOC15(RN_OSSSYS, 0, regIH_RB_RPTR);
    out->me_int_cntl = RREG32_SOC15(RN_GC, 0, regCP_ME1_PIPE0_INT_CNTL);
    return 0;
}

// The entries the card wrote into the ring since the last call. The write
// pointer comes from the word the card writes back (Linux reads the same
// word first and only falls back to the register when the ring overflowed).
u32 rn_navi33_irq_drain(struct rn_device *adev, const volatile u32 *ring, const volatile u32 *wptrShadow,
                        u32 ringBytes, struct rn_navi33_irq_result *state) {
    if (!adev || !ring || !wptrShadow || !state) return 0;
    if (ringBytes < rn_navi33::irq_owner::kEntryBytes || (ringBytes & (ringBytes - 1u))) return 0;
    u32 wptr = *wptrShadow;
    if (wptr & IH_RB_WPTR__RB_OVERFLOW_MASK) {
        state->overflow++;                                        // the card overran the ring
        wptr = RREG32_SOC15(RN_OSSSYS, 0, regIH_RB_WPTR);
    }
    wptr &= ~IH_RB_WPTR__RB_OVERFLOW_MASK;
    const u32 mask = ringBytes - 1u;
    u32 rptr = state->processed & mask;
    u32 count = 0;
    state->dcn_hpd_mask = 0u;
    state->dcn_vupdate_pipe_mask = 0u;
    state->dcn_vstartup_pipe_mask = 0u;
    state->dcn_pflip_pipe_mask = 0u;
    while (rptr != (wptr & mask)) {
        const volatile u32 *entry = ring + (rptr >> 2);
        const u32 dw0 = entry[0];
        const u32 client = dw0 & 0xffu;
        const u32 src = (dw0 >> 8) & 0xffu;
        state->last_client = client;
        state->last_src = src;
        state->last_ring_id = (dw0 >> 16) & 0xffu;
        state->last_data0 = entry[4];
        if (state->entries == 0) {
            for (u32 i = 0; i < 8; i++) state->first_words[i] = entry[i];   // what the card wrote, word by word
        }
        state->entries++;
        switch (client) {
        case rn_navi33::irq_owner::kDcnClientId: state->cli_dcn++; break; // the DCN display block (0x04)
        case rn_navi33::irq_owner::kGfxBlockClientId: state->cli_gfx++; break; // the GFX/SDMA block (0x0A)
        case rn_navi33::irq_owner::kVcnClientId: state->cli_vcn++; break; // the VCN 4.0.4 block (0x10)
        case 0x12u: state->cli_vmc++; break;    // the virtual memory controller
        case rn_navi33::irq_owner::kGfxClientId: state->cli_cp++; break; // the command processor (0x14)
        default: state->cli_other++; break;
        }
        const int dcnPipe = rn_navi33::irq_owner::dcnPipeForSource(client, src);
        switch (rn_navi33::irq_owner::classify(client, src)) {
        case rn_navi33::irq_owner::Source::EopInterrupt:
            state->eop_entries++;
            break;
        case rn_navi33::irq_owner::Source::VcnTrap:
            state->vcn_trap_entries++;
            break;
        case rn_navi33::irq_owner::Source::SdmaTrap:
            state->sdma_trap_entries++;
            break;
        case rn_navi33::irq_owner::Source::DcnOtg0VUpdateNoLock:
            state->dcn_vupdate_entries++;
            state->dcn_pipe_vupdate_entries[0]++;
            state->dcn_vupdate_pipe_mask |= 1u;
            break;
        case rn_navi33::irq_owner::Source::DcnOtg0VStartup:
            state->dcn_vstartup_entries++;
            state->dcn_pipe_vstartup_entries[0]++;
            state->dcn_vstartup_pipe_mask |= 1u;
            break;
        case rn_navi33::irq_owner::Source::DcnOtgPipeVUpdateNoLock:
            if (dcnPipe >= 0 && dcnPipe < 4) {
                state->dcn_pipe_vupdate_entries[dcnPipe]++;
                state->dcn_vupdate_pipe_mask |= (1u << dcnPipe);
            }
            break;
        case rn_navi33::irq_owner::Source::DcnOtgPipeVStartup:
            if (dcnPipe >= 0 && dcnPipe < 4) {
                state->dcn_pipe_vstartup_entries[dcnPipe]++;
                state->dcn_vstartup_pipe_mask |= (1u << dcnPipe);
            }
            break;
        case rn_navi33::irq_owner::Source::DcnHubpFlip:
            state->dcn_pflip_entries++;
            if (dcnPipe >= 0 && dcnPipe < 4) {
                state->dcn_pipe_pflip_entries[dcnPipe]++;
                state->dcn_pflip_pipe_mask |= (1u << dcnPipe);
            }
            break;
        case rn_navi33::irq_owner::Source::DcnHpd:
            state->dcn_hpd_entries++;
            state->dcn_hpd_mask |= (1u << (entry[4] & 7u));
            break;
        case rn_navi33::irq_owner::Source::Unknown:
        default:
            state->other_entries++;
            break;
        }
        rptr = (rptr + rn_navi33::irq_owner::kEntryBytes) & mask;
        count++;
        if (count > ringBytes / rn_navi33::irq_owner::kEntryBytes) break;   // a pointer that does not come back: stop
    }
    state->processed = rptr;
    state->ih_wptr = wptr;
    if (count) {
        // Acknowledge the entries: the read pointer re-arms the next interrupt.
        WREG32_SOC15(RN_OSSSYS, 0, regIH_RB_RPTR, rptr);
        state->ih_rptr = rptr;
    }
    return count;
}

void rn_sdma0_run(struct rn_device *adev, u64 vaBase, u64 ringOff, u32 ringBytes, const u32 *pkt, u32 dwords, struct rn_sdma_run_result *res) {
    memset(res, 0, sizeof(*res));
    const u64 ringMc = vaBase + ringOff;
    const u64 rptrOff = ringOff + 0x1000, wptrOff = ringOff + 0x1008;
    u32 tmp;

    tmp = SDR(regSDMA0_QUEUE0_RB_CNTL);                                     // stop the queue before it is reprogrammed
    tmp = REG_SET_FIELD(tmp, SDMA0_QUEUE0_RB_CNTL, RB_ENABLE, 0);
    SDW(regSDMA0_QUEUE0_RB_CNTL, tmp);
    for (u32 o = 0; o < ringBytes; o += 4) rn_vram_wr32(adev, ringOff + o, 0);
    for (u32 i = 0; i < dwords; i++) rn_vram_wr32(adev, ringOff + i * 4, pkt[i]);
    rn_vram_wr32(adev, rptrOff, 0); rn_vram_wr32(adev, rptrOff + 4, 0);
    rn_vram_wr32(adev, wptrOff, 0); rn_vram_wr32(adev, wptrOff + 4, 0);

    SDW(regSDMA0_SEM_WAIT_FAIL_TIMER_CNTL, 0);
    u32 rbBufsz = 0;
    while ((4u << rbBufsz) < ringBytes) rbBufsz++;
    u32 rbCntl = SDR(regSDMA0_QUEUE0_RB_CNTL);
    rbCntl = REG_SET_FIELD(rbCntl, SDMA0_QUEUE0_RB_CNTL, RB_SIZE, rbBufsz);
    rbCntl = REG_SET_FIELD(rbCntl, SDMA0_QUEUE0_RB_CNTL, RB_PRIV, 1);
    SDW(regSDMA0_QUEUE0_RB_CNTL, rbCntl);
    SDW(regSDMA0_QUEUE0_RB_RPTR, 0);
    SDW(regSDMA0_QUEUE0_RB_RPTR_HI, 0);
    SDW(regSDMA0_QUEUE0_RB_WPTR, 0);
    SDW(regSDMA0_QUEUE0_RB_WPTR_HI, 0);
    SDW(regSDMA0_QUEUE0_RB_WPTR_POLL_ADDR_LO, lower_32_bits(vaBase + wptrOff));
    SDW(regSDMA0_QUEUE0_RB_WPTR_POLL_ADDR_HI, upper_32_bits(vaBase + wptrOff));
    SDW(regSDMA0_QUEUE0_RB_RPTR_ADDR_HI, upper_32_bits(vaBase + rptrOff));
    SDW(regSDMA0_QUEUE0_RB_RPTR_ADDR_LO, lower_32_bits(vaBase + rptrOff) & 0xFFFFFFFCu);
    rbCntl = REG_SET_FIELD(rbCntl, SDMA0_QUEUE0_RB_CNTL, RPTR_WRITEBACK_ENABLE, 1);
    rbCntl = REG_SET_FIELD(rbCntl, SDMA0_QUEUE0_RB_CNTL, WPTR_POLL_ENABLE, 0);
    rbCntl = REG_SET_FIELD(rbCntl, SDMA0_QUEUE0_RB_CNTL, F32_WPTR_POLL_ENABLE, 1);
    SDW(regSDMA0_QUEUE0_RB_BASE, (u32)(ringMc >> 8));
    SDW(regSDMA0_QUEUE0_RB_BASE_HI, (u32)(ringMc >> 40));
    SDW(regSDMA0_QUEUE0_MINOR_PTR_UPDATE, 1);
    SDW(regSDMA0_QUEUE0_RB_WPTR, 0);
    SDW(regSDMA0_QUEUE0_RB_WPTR_HI, 0);
    tmp = SDR(regSDMA0_QUEUE0_DOORBELL);
    tmp = REG_SET_FIELD(tmp, SDMA0_QUEUE0_DOORBELL, ENABLE, 0);
    SDW(regSDMA0_QUEUE0_DOORBELL, tmp);
    SDW(regSDMA0_QUEUE0_MINOR_PTR_UPDATE, 0);
    tmp = SDR(regSDMA0_F32_CNTL);
    tmp = REG_SET_FIELD(tmp, SDMA0_F32_CNTL, HALT, 0);
    tmp = REG_SET_FIELD(tmp, SDMA0_F32_CNTL, TH1_RESET, 0);
    SDW(regSDMA0_F32_CNTL, tmp);
    rbCntl = REG_SET_FIELD(rbCntl, SDMA0_QUEUE0_RB_CNTL, RB_ENABLE, 1);
    SDW(regSDMA0_QUEUE0_RB_CNTL, rbCntl);

    rn_vram_wr32(adev, wptrOff, dwords << 2);
    SDW(regSDMA0_QUEUE0_RB_WPTR, dwords << 2);
    SDW(regSDMA0_QUEUE0_RB_WPTR_HI, 0);
    for (int i = 0; i < 2000; i++) {
        res->rptr = SDR(regSDMA0_QUEUE0_RB_RPTR);
        if (res->rptr == (dwords << 2)) { res->ok = 1; break; }
        msleep(1);
    }
    res->wptr = SDR(regSDMA0_QUEUE0_RB_WPTR);
    res->rptr_shadow = rn_vram_rd32(adev, rptrOff);
    res->fault_status = RREG32_SOC15(RN_GC, 0, regGCVM_L2_PROTECTION_FAULT_STATUS);
    res->fault_addr_lo = RREG32_SOC15(RN_GC, 0, regGCVM_L2_PROTECTION_FAULT_ADDR_LO32);
    res->fault_addr_hi = RREG32_SOC15(RN_GC, 0, regGCVM_L2_PROTECTION_FAULT_ADDR_HI32);
}

// The addresses a SET_SH_REG packet names for the compute state, the same
// ones rn_build_dispatch_ib writes. A program that builds its own command
// buffer needs them: the register map belongs to the chip, not to the driver.
void rn_compute_state_addresses(struct rn_device *adev, u32 out[6]) {
    const u32 gcBase = adev->reg_offset[RN_GC_HWIP][0][0];
    #define SHREG(reg) (gcBase + (reg) - RN_PACKET3_SET_SH_REG_START)
    out[0] = SHREG(RN_COMPUTE_PGM_LO);
    out[1] = SHREG(RN_COMPUTE_PGM_RSRC1);
    out[2] = SHREG(RN_COMPUTE_PGM_RSRC3);
    out[3] = SHREG(RN_COMPUTE_START_X);
    out[4] = SHREG(RN_COMPUTE_NUM_THREAD_X);
    out[5] = SHREG(RN_COMPUTE_RESOURCE_LIMITS);
    #undef SHREG
}

u32 rn_build_dispatch_ib(struct rn_device *adev, u32 *ring, u64 shaderVa) {
    u32 addr[6];
    rn_compute_state_addresses(adev, addr);
    u32 n = 0;
    ring[n++] = RN_PACKET3(RN_PACKET3_SET_SH_REG, 2); ring[n++] = addr[0];
    ring[n++] = lower_32_bits(shaderVa >> 8); ring[n++] = upper_32_bits(shaderVa >> 8);
    ring[n++] = RN_PACKET3(RN_PACKET3_SET_SH_REG, 2); ring[n++] = addr[1];
    ring[n++] = 0x002C0000u; ring[n++] = 0x00000080u;
    ring[n++] = RN_PACKET3(RN_PACKET3_SET_SH_REG, 1); ring[n++] = addr[2]; ring[n++] = 0;
    ring[n++] = RN_PACKET3(RN_PACKET3_SET_SH_REG, 3); ring[n++] = addr[3];
    ring[n++] = 0; ring[n++] = 0; ring[n++] = 0;
    ring[n++] = RN_PACKET3(RN_PACKET3_SET_SH_REG, 3); ring[n++] = addr[4];
    ring[n++] = 1; ring[n++] = 1; ring[n++] = 1;
    ring[n++] = RN_PACKET3(RN_PACKET3_SET_SH_REG, 6); ring[n++] = addr[5];
    ring[n++] = 0; ring[n++] = 0xFFFFFFFFu; ring[n++] = 0xFFFFFFFFu; ring[n++] = 0; ring[n++] = 0xFFFFFFFFu; ring[n++] = 0xFFFFFFFFu;
    ring[n++] = RN_PACKET3(RN_PACKET3_DISPATCH_DIRECT, 3);
    ring[n++] = 1; ring[n++] = 1; ring[n++] = 1;
    ring[n++] = 0x00000001u | 0x00000004u | 0x00000040u | 0x00008000u;
    return n;
}

int rn_compute_lock_init(void) {
    if (!gSubmitLock) gSubmitLock = IOLockAlloc();
    if (!gGfxSubmitLock) gGfxSubmitLock = IOLockAlloc();
    if (!gSdmaSubmitLock) gSdmaSubmitLock = IOLockAlloc();
    if (!gMesLock) gMesLock = IOLockAlloc();
    if (!gSafeModeLock) gSafeModeLock = IOLockAlloc();
    if (!gFlushLock) gFlushLock = IOLockAlloc();
    return gSubmitLock && gGfxSubmitLock && gSdmaSubmitLock && gMesLock && gSafeModeLock && gFlushLock ? 0 : -ENOMEM;
}

void rn_compute_lock_free(void) {
    if (gSubmitLock) { IOLockFree(gSubmitLock); gSubmitLock = nullptr; }
    if (gGfxSubmitLock) { IOLockFree(gGfxSubmitLock); gGfxSubmitLock = nullptr; }
    if (gSdmaSubmitLock) { IOLockFree(gSdmaSubmitLock); gSdmaSubmitLock = nullptr; }
    if (gMesLock) { IOLockFree(gMesLock); gMesLock = nullptr; }
    if (gSafeModeLock) { IOLockFree(gSafeModeLock); gSafeModeLock = nullptr; }
    if (gFlushLock) { IOLockFree(gFlushLock); gFlushLock = nullptr; }
}

static int computeSubmitLocked(struct rn_device *adev, u64 vaBase, u64 ringOff, u32 ringBytes, const struct rn_gfx_ib *ibs, u32 count, u64 fenceVa, u32 fenceValue, u32 vmid) {
    (void)vaBase;
    if (!ibs || count == 0u || count > 4u) return -EINVAL;
    const u32 mask = ringBytes / 4 - 1;
    const u64 wptrOff = ringOff + 0x1008;
    u32 pk[40];
    u32 n = 0;
    // gfx_v11_0_ring_emit_ib_compute: INDIRECT_BUFFER, address (dword aligned), upper 16 bits, size | VALID | VMID << 24
    for (u32 i = 0; i < count; i++) {
        pk[n++] = RN_PACKET3(0x3Fu, 2);
        pk[n++] = lower_32_bits(ibs[i].va) & 0xfffffffcu;
        pk[n++] = upper_32_bits(ibs[i].va) & 0xFFFFu;
        pk[n++] = (1u << 23) | (ibs[i].dwords & 0xFFFFFu) | ((vmid & 0xFu) << 24);
    }
    pk[n++] = RN_PACKET3(RN_PACKET3_RELEASE_MEM, 6);
    pk[n++] = (1u << 22) | (1u << 21) | (1u << 13) | (1u << 12) | (3u << 25) | RN_CACHE_FLUSH_AND_INV_TS_EVENT | (5u << 8);
    // DATA_SEL 1: the 32-bit value. INT_SEL: Linux asks for the interrupt in
    // every driver fence (amdgpu_fence.c: flags | AMDGPU_FENCE_FLAG_INT), and
    // gfx_v11_0_ring_emit_fence puts INT_SEL 2 into the packet, "send
    // interrupt after write confirm". The card then raises the end-of-pipe
    // interrupt of the pipe. Without the owner the fence asks for nothing, as
    // it always did.
    pk[n++] = (1u << 29) | (rn_navi33::irq_owner::releaseMemIntSel(gNavi33IrqOwned) << 24);
    pk[n++] = lower_32_bits(fenceVa); pk[n++] = upper_32_bits(fenceVa);
    pk[n++] = fenceValue; pk[n++] = 0; pk[n++] = 0;
    // Pad to a multiple of 8 dwords with one NOP packet. (The earlier loop added two dwords at a time to an odd count, never reached a
    // multiple of 8, and ran off the end of pk[]: the kernel stack overflow of 2026-10-30.)
    u32 pad = (8u - (n & 7u)) & 7u;
    if (pad == 1) pad = 9;
    if (pad) {
        pk[n++] = RN_PACKET3(RN_PACKET3_NOP, pad - 2);
        for (u32 i = 1; i < pad; i++) pk[n++] = 0;
    }
    if (n + gComputeWptr - gComputeWptr > mask) return -1;
    if (gMapped) {
        if (!gDoorbellBase) return -ENODEV;
        if (gMappedUsesMes && ringOff != rn_mes::kComputeBlock) return -EINVAL;
        if (gMappedUsesMes && (!gMesMemory.valid() ||
            gMesMemoryError != rn_mes::Error::Ok)) return -EIO;
        auto read = [&](u64 offset) -> u32 {
            return gMappedUsesMes ? mesRd32(adev, offset) : rn_vram_rd32(adev, offset);
        };
        auto write = [&](u64 offset, u32 value) {
            if (gMappedUsesMes) mesWr32(adev, offset, value);
            else rn_vram_wr32(adev, offset, value);
        };
        const u32 w = gMappedWptr;
        const u32 mmask = gMappedRingBytes ? gMappedRingBytes / 4 - 1 : mask;
        const u64 data = ringOff + gMappedRingAt;
        gMappedRingOff = ringOff;
        // Room in the ring. The rptr write-back word holds the read position modulo the ring size (measured 2026-11-01: it wraps while the
        // wptr counts on), so "used" is (w - rptr) & mmask. The ring is never filled completely: a full ring would look empty.
        if (n > mmask) return -EINVAL;
        u32 spins = 0, rptr = read(ringOff + 0x1000);
        if (gMappedUsesMes && gMesMemoryError != rn_mes::Error::Ok) return -EIO;
        while (n > mmask - ((w - rptr) & mmask)) {
            if (spins++ == 0) __atomic_fetch_add(&gRingFullWaits, 1u, __ATOMIC_RELAXED);
            if (spins > 200000) return -EAGAIN;                                 // about 2 s without the read position moving: the queue is not draining; nothing was written
            udelay(10);
            const u32 now = read(ringOff + 0x1000);
            if (gMappedUsesMes && gMesMemoryError != rn_mes::Error::Ok) return -EIO;
            if (now != rptr) { rptr = now; spins = 1; }                         // the queue is working through a long backlog (a stress test: 2.3 s per 32 submits): not stuck
        }
        if (gMappedUsesMes) mesWriteRingDwords(adev, data, mmask, w, pk, n);
        else for (u32 i = 0; i < n; i++) write(data + ((w + i) & mmask) * 4, pk[i]);
        write(wptrOff, w + n); write(wptrOff + 4, 0);          // the write-back word of the wptr, as mesRingSubmit keeps it
        (void)read(data + (((w + n - 1) & mmask) * 4));                    // the ring writes must have landed before the kick
        if (gMappedUsesMes && gMesMemoryError != rn_mes::Error::Ok) return -EIO;
        __sync_synchronize();
        rn_hdp_flush(adev);
        *reinterpret_cast<volatile u64 *>(gDoorbellBase + gMappedDoorbell * 4) = w + n;
        gMappedWptr = w + n;
        return 0;
    }
    const u32 w = gComputeWptr;
    for (u32 i = 0; i < n; i++) rn_vram_wr32(adev, ringOff + ((w + i) & mask) * 4, pk[i]);
    grbmSelect(adev, 1, 0, 0, 2);
    computeSubmit(adev, wptrOff, w + n);
    grbmSelect(adev, 0, 0, 0, 0);
    return 0;
}

int rn_compute_submit_chain(struct rn_device *adev, u64 vaBase, u64 ringOff, u32 ringBytes, const struct rn_gfx_ib *ibs, u32 count, u64 fenceVa, u32 fenceValue, u32 vmid) {
    if (gSubmitLock) IOLockLock(gSubmitLock);                                // slot reservation, packet writes, flush and doorbell are one critical section
    const int rc = computeSubmitLocked(adev, vaBase, ringOff, ringBytes, ibs, count, fenceVa, fenceValue, vmid);
    if (gSubmitLock) IOLockUnlock(gSubmitLock);
    return rc;
}

int rn_compute_submit_ib(struct rn_device *adev, u64 vaBase, u64 ringOff, u32 ringBytes, u64 ibVa, u32 ibDwords, u64 fenceVa, u32 fenceValue, u32 vmid) {
    const struct rn_gfx_ib one = {ibVa, ibDwords};
    return rn_compute_submit_chain(adev, vaBase, ringOff, ringBytes, &one, 1u, fenceVa, fenceValue, vmid);
}

void rn_gc_safe_mode(struct rn_device *adev, int enter) {
    if (gSafeModeLock) IOLockLock(gSafeModeLock);
    if (!enter) {
        if (gSafeModeDepth > 0) gSafeModeDepth--;
        if (gSafeModeDepth == 0) WREG32_SOC15(RN_GC, 0, regRLC_SAFE_MODE, RLC_SAFE_MODE__CMD_MASK);
        if (gSafeModeLock) IOLockUnlock(gSafeModeLock);
        return;
    }
    if (gSafeModeDepth++ == 0) {
        WREG32_SOC15(RN_GC, 0, regRLC_SAFE_MODE, RLC_SAFE_MODE__CMD_MASK | (1u << RLC_SAFE_MODE__MESSAGE__SHIFT));
        for (int i = 0; i < 100000; i++) {                                       // the RLC clears CMD when the GC is awake
            if (!(RREG32_SOC15(RN_GC, 0, regRLC_SAFE_MODE) & RLC_SAFE_MODE__CMD_MASK)) break;
            udelay(1);
        }
    }
    if (gSafeModeLock) IOLockUnlock(gSafeModeLock);
}

void rn_compute_diag(struct rn_device *adev, u32 out[11]) {
    grbmSelect(adev, 1, gMapped ? gMappedPipe : 0, 0, gMapped ? gMappedQueue : 2);
    out[0] = RREG32_SOC15(RN_GC, 0, regCP_HQD_PQ_RPTR);
    out[1] = RREG32_SOC15(RN_GC, 0, regCP_HQD_PQ_WPTR_LO);
    out[2] = RREG32_SOC15(RN_GC, 0, regCP_HQD_ACTIVE);
    grbmSelect(adev, 0, 0, 0, 0);
    out[3] = RREG32_SOC15(RN_GC, 0, regCP_STAT);
    out[4] = RREG32_SOC15(RN_GC, 0, regGCVM_L2_PROTECTION_FAULT_STATUS);
    out[5] = RREG32_SOC15(RN_GC, 0, regGCVM_L2_PROTECTION_FAULT_ADDR_LO32);
    out[6] = RREG32_SOC15(RN_GC, 0, regGCVM_L2_PROTECTION_FAULT_ADDR_HI32);
    out[7] = gComputeWptr;
    out[8] = rn_rreg32(adev, adev->reg_offset[RN_GC_HWIP][0][0] + 0x35);                  // SDMA0_VERSION
    out[9] = rn_rreg32(adev, adev->reg_offset[RN_GC_HWIP][0][0] + 0xda4);                 // GRBM_STATUS
    out[10] = rn_rreg32(adev, adev->reg_offset[RN_GC_HWIP][0][1] + 0x4e6b);               // RLC_GPM_STAT
}

void rn_compute_ring_state(struct rn_device *adev, u32 out[4]) {
    if (gSubmitLock) IOLockLock(gSubmitLock);
    out[0] = gMapped ? (gMappedUsesMes ? mesRd32(adev, gMappedRingOff + 0x1000) : rn_vram_rd32(adev, gMappedRingOff + 0x1000)) : 0;       // rptr write-back word of the mapped queue
    out[1] = gMapped ? (gMappedUsesMes ? mesRd32(adev, gMappedRingOff + 0x1008) : rn_vram_rd32(adev, gMappedRingOff + 0x1008)) : 0;       // wptr word
    out[2] = gMappedWptr;
    out[3] = __atomic_load_n(&gRingFullWaits, __ATOMIC_RELAXED);
    if (gSubmitLock) IOLockUnlock(gSubmitLock);
}

void rn_compute_diag2(struct rn_device *adev, u32 out[8]) {
    grbmSelect(adev, 1, gMapped ? gMappedPipe : 0, 0, gMapped ? gMappedQueue : 2);
    out[0] = RREG32_SOC15(RN_GC, 0, regCP_HQD_PQ_DOORBELL_CONTROL);
    out[1] = RREG32_SOC15(RN_GC, 0, regCP_PQ_STATUS);
    out[2] = RREG32_SOC15(RN_GC, 0, regCP_MEC_DOORBELL_RANGE_LOWER);
    out[3] = RREG32_SOC15(RN_GC, 0, regCP_MEC_DOORBELL_RANGE_UPPER);
    out[4] = RREG32_SOC15(RN_NBIO, 0, regRCC_DEV0_EPF0_RCC_DOORBELL_APER_EN);
    out[5] = RREG32_SOC15(RN_GC, 0, regCP_HQD_PQ_BASE);
    out[6] = RREG32_SOC15(RN_GC, 0, regCP_HQD_PQ_CONTROL);
    out[7] = RREG32_SOC15(RN_GC, 0, regCP_MQD_BASE_ADDR);
    grbmSelect(adev, 0, 0, 0, 0);
}

// MQD image for a compute queue (struct v11_compute_mqd, offsets in dwords), as gfx_v11_0_compute_mqd_init fills it.
static void writeComputeMqdImage(struct rn_device *adev, const rn_mes::Queue &queue,
                                 u32 doorbellDword, bool mesQueue, bool workspaceMemory) {
    const u32 ringBytes = static_cast<u32>(queue.ring.bytes);
    const u64 ringOff = queue.ring.offset, mqdOff = queue.mqd.offset;
    const u64 eopOff = queue.eop.offset, rptrOff = queue.rptr.offset, wptrOff = queue.wptr.offset;
    const u64 ringVa = queue.ring.gpu.value, rptrVa = queue.rptr.gpu.value;
    const u64 wptrVa = queue.wptr.gpu.value, eopBase = queue.eop.gpu.value >> 8;
    auto write = [&](u64 off, u32 value) {
        if (workspaceMemory) mesWr32(adev, off, value);
        else rn_vram_wr32(adev, off, value);
    };
    auto read = [&](u64 off) -> u32 {
        return workspaceMemory ? mesRd32(adev, off) : rn_vram_rd32(adev, off);
    };
    u32 qOrder = 0;
    while ((4u << qOrder) < ringBytes) qOrder++;
    u32 doorbellCtl = regCP_HQD_PQ_DOORBELL_CONTROL_DEFAULT;
    doorbellCtl = REG_SET_FIELD(doorbellCtl, CP_HQD_PQ_DOORBELL_CONTROL, DOORBELL_OFFSET, doorbellDword);
    doorbellCtl = REG_SET_FIELD(doorbellCtl, CP_HQD_PQ_DOORBELL_CONTROL, DOORBELL_EN, 1);
    u32 eopCtl = regCP_HQD_EOP_CONTROL_DEFAULT;
    eopCtl = REG_SET_FIELD(eopCtl, CP_HQD_EOP_CONTROL, EOP_SIZE, 8);
    u32 mqdCtl = regCP_MQD_CONTROL_DEFAULT;
    mqdCtl = REG_SET_FIELD(mqdCtl, CP_MQD_CONTROL, VMID, 0);
    u32 pqCtl = regCP_HQD_PQ_CONTROL_DEFAULT;
    pqCtl = REG_SET_FIELD(pqCtl, CP_HQD_PQ_CONTROL, QUEUE_SIZE, qOrder - 1);
    pqCtl = REG_SET_FIELD(pqCtl, CP_HQD_PQ_CONTROL, RPTR_BLOCK_SIZE, mesQueue ? 0 : 9);   // mes_v11_0_mqd_init ends up with 0 here
    pqCtl = REG_SET_FIELD(pqCtl, CP_HQD_PQ_CONTROL, UNORD_DISPATCH, 1);
    pqCtl = REG_SET_FIELD(pqCtl, CP_HQD_PQ_CONTROL, TUNNEL_DISPATCH, mesQueue ? 0 : 1);
    pqCtl = REG_SET_FIELD(pqCtl, CP_HQD_PQ_CONTROL, PRIV_STATE, 1);
    pqCtl = REG_SET_FIELD(pqCtl, CP_HQD_PQ_CONTROL, KMD_QUEUE, 1);
    if (mesQueue) pqCtl = REG_SET_FIELD(pqCtl, CP_HQD_PQ_CONTROL, NO_UPDATE_RPTR, 1);
    u32 persist = regCP_HQD_PERSISTENT_STATE_DEFAULT;
    persist = REG_SET_FIELD(persist, CP_HQD_PERSISTENT_STATE, PRELOAD_SIZE, 0x55);
    u32 ibCtl = regCP_HQD_IB_CONTROL_DEFAULT;
    ibCtl = REG_SET_FIELD(ibCtl, CP_HQD_IB_CONTROL, MIN_IB_AVAIL_SIZE, 3);
    const u32 quantum = regCP_HQD_QUANTUM_DEFAULT;                           // Linux's compute MQD has the quantum at 0, not enabled
    for (u32 o = 0; o < 512 * 4; o += 4) write(mqdOff + o, 0);
    for (u32 o = 0; o < ringBytes; o += 4) write(ringOff + o, 0);
    for (u32 o = 0; o < 2048; o += 4) write(eopOff + o, 0);
    write(rptrOff, 0); write(rptrOff + 4, 0);
    write(wptrOff, 0); write(wptrOff + 4, 0);
    struct { u32 dw; u32 v; } mqd[] = {
        {0, 0xC0310800u}, {11, 1}, {23, 0xffffffffu}, {24, 0xffffffffu}, {26, 0xffffffffu}, {27, 0xffffffffu}, {32, 7},
        {165, lower_32_bits(eopBase)}, {166, upper_32_bits(eopBase)}, {167, eopCtl}, {143, doorbellCtl},
        {128, lower_32_bits(queue.mqd.gpu.value) & 0xfffffffcu}, {129, upper_32_bits(queue.mqd.gpu.value)}, {162, mqdCtl},
        {136, lower_32_bits(ringVa >> 8)}, {137, upper_32_bits(ringVa >> 8)}, {145, pqCtl},
        {139, lower_32_bits(rptrVa) & 0xfffffffcu}, {140, upper_32_bits(rptrVa) & 0xFFFFu},
        {141, lower_32_bits(wptrVa) & 0xfffffffcu}, {142, upper_32_bits(wptrVa) & 0xFFFFu},
        {132, persist}, {149, ibCtl}, {135, quantum}, {130, 1},
        {133, mesQueue ? 0u : 2u}, {134, mesQueue ? 0u : 15u},   // cp_hqd_pipe_priority and cp_hqd_queue_priority: Linux's kernel compute queues carry 2 and 15
    };
    for (u32 i = 0; i < sizeof(mqd) / sizeof(mqd[0]); i++) write(mqdOff + mqd[i].dw * 4, mqd[i].v);
    (void)read(mqdOff + 511 * 4);        // the MQD, ring and EOP writes are posted through the register path: make sure they have landed
    (void)read(eopOff + 2044);
    __sync_synchronize();
}

// Legacy direct-KIQ path: actual VRAM offsets, kept separate from MES memory.
static void writeComputeMqd(struct rn_device *adev, u64 vaBase, u64 ringOff, u32 ringBytes,
                            u64 mqdOff, u64 eopOff, u32 doorbellDword,
                            bool mesQueue = false, u64 ringAt = 0) {
    const rn_mes::Queue queue{
        {ringOff + ringAt, ringBytes, rn_mes::GpuVa(vaBase + ringOff + ringAt)},
        {ringOff + 0x1000, 8, rn_mes::GpuVa(vaBase + ringOff + 0x1000)},
        {ringOff + 0x1008, 8, rn_mes::GpuVa(vaBase + ringOff + 0x1008)},
        {mqdOff, 2048, rn_mes::GpuVa(vaBase + mqdOff)},
        {eopOff, 2048, rn_mes::GpuVa(vaBase + eopOff)}
    };
    writeComputeMqdImage(adev, queue, doorbellDword, mesQueue, false);
}

static bool writeMesComputeMqd(struct rn_device *adev, u64 block, u32 ringBytes,
                               u32 doorbellDword, bool isMesQueue) {
    rn_mes::Queue queue;
    if (!mesQueue(block, ringBytes, &queue)) return false;
    writeComputeMqdImage(adev, queue, doorbellDword, isMesQueue, true);
    return gMesMemoryError == rn_mes::Error::Ok;
}

// The end-of-pipe buffer of the compute queue, and the fetcher that fills
// it. Set when the driver arms the machinery.
static volatile u32 *gNavi33EopCpu = nullptr;
static u64 gNavi33EopVa = 0;
static u32 gNavi33EopBytes = 0;

// Arms the end-of-pipe machinery of the compute queue: the buffer the card
// writes its end-of-pipe entries to, and the fetcher that writes them.
//
// The card raises the end-of-pipe interrupt of the compute pipe when the
// queue has finished a job, but only when the queue has a buffer for those
// entries and the fetcher that fills it. Linux gives every queue a buffer of
// its own (mes_v11_0_allocate_eop_buf) and starts the fetcher when it loads
// the queue (amdgpu_amdkfd_gfx_v11.c: "Start the EOP fetcher"). This driver
// keeps the buffer out of the workspace of the firmware, which has
// structures of its own there, and writes the address, the size and the
// state of the fetcher into the queue context as well, so that a load of the
// context by the firmware keeps them.
int rn_navi33_irq_eop_arm(struct rn_device *adev, u64 eop_va, volatile u32 *eop_cpu,
                          u32 eop_bytes, struct rn_navi33_irq_result *out) {
    if (!adev || !out || !eop_va || !eop_cpu || eop_bytes < 8) return -EINVAL;
    if (!gMapped) return -ENODEV;
    rn_mes::Queue queue;
    const bool mes = gMappedUsesMes && mesQueue(gMappedRingOff, rn_mes::kComputeRingBytes, &queue);
    const u64 mqdOff = mes ? queue.mqd.offset : (gMappedRingOff + 0x2000);
    const u64 eopBase = eop_va >> 8;
    const u32 eopCtl = rn_navi33::irq_eop::eopControl(eop_bytes, regCP_HQD_EOP_CONTROL_DEFAULT);
    grbmSelect(adev, 1, gMappedPipe, 0, gMappedQueue);
    // The state of the fetcher of the queue, and the bit that starts it.
    const u32 rptr = RREG32_SOC15(RN_GC, 0, regCP_HQD_EOP_RPTR);
    const u32 started = rn_navi33::irq_eop::startFetcher(rptr);
    // The queue context carries the address of the buffer, the size of the
    // entries and the state of the fetcher, so that the firmware loads a
    // queue whose end-of-pipe machinery is armed.
    if (mes) {
        mesWr32(adev, mqdOff + 165 * 4, lower_32_bits(eopBase));
        mesWr32(adev, mqdOff + 166 * 4, upper_32_bits(eopBase));
        mesWr32(adev, mqdOff + 167 * 4, eopCtl);
        mesWr32(adev, mqdOff + 168 * 4, started);
    } else {
        rn_vram_wr32(adev, mqdOff + 165 * 4, lower_32_bits(eopBase));
        rn_vram_wr32(adev, mqdOff + 166 * 4, upper_32_bits(eopBase));
        rn_vram_wr32(adev, mqdOff + 167 * 4, eopCtl);
        rn_vram_wr32(adev, mqdOff + 168 * 4, started);
    }
    WREG32_SOC15(RN_GC, 0, regCP_HQD_EOP_BASE_ADDR, lower_32_bits(eopBase));
    WREG32_SOC15(RN_GC, 0, regCP_HQD_EOP_BASE_ADDR_HI, upper_32_bits(eopBase));
    WREG32_SOC15(RN_GC, 0, regCP_HQD_EOP_CONTROL, eopCtl);
    WREG32_SOC15(RN_GC, 0, regCP_HQD_EOP_RPTR, started);
    out->eop_base_lo = lower_32_bits(eopBase);
    out->eop_base_hi = upper_32_bits(eopBase);
    out->eop_control = eopCtl;
    out->eop_fetch = RREG32_SOC15(RN_GC, 0, regCP_HQD_EOP_RPTR);
    out->eop_wptr = RREG32_SOC15(RN_GC, 0, regCP_HQD_EOP_WPTR);
    out->eop_rptr = RREG32_SOC15(RN_GC, 0, regCP_HQD_EOP_RPTR);
    out->eop_armed = 1;
    grbmSelect(adev, 0, 0, 0, 0);
    gNavi33EopCpu = eop_cpu;
    gNavi33EopVa = eop_va;
    gNavi33EopBytes = eop_bytes;
    // The ring of the interrupt handler is programmed and the machinery of the
    // queue is armed: from here the fence of a job asks for the interrupt.
    gNavi33IrqOwned = true;
    return 0;
}

// What the compute queue wrote into its end-of-pipe buffer. The CP puts the
// timestamp of every job that finishes into that buffer, and the end-of-pipe
// write pointer says how many it wrote. When the buffer stays empty, the
// fetcher that fills it never ran, and no interrupt can come from it: the
// end-of-pipe interrupt of the pipe follows the write.
int rn_navi33_irq_eop_state(struct rn_device *adev, struct rn_navi33_irq_result *out) {
    if (!adev || !out) return -EINVAL;
    if (!gMapped) return -ENODEV;
    if (gNavi33EopCpu) {
        // The buffer the driver armed: the card writes its end-of-pipe
        // entries there. The first entry lands at the dword the write
        // pointer started at, which is 8: the words before it are the ones
        // the queue wrote before the driver gave it a buffer of its own.
        for (u32 i = 0; i < 8; i++) out->eop_buf[i] = gNavi33EopCpu[i];
        for (u32 i = 0; i < 8; i++) out->eop_buf_hi[i] = gNavi33EopCpu[8 + i];
    } else {
        u64 eopOff = gMappedRingOff + 0x4000;          // the queue block: the end-of-pipe buffer at +0x4000
        bool mes = false;
        rn_mes::Queue queue;
        if (gMappedUsesMes && mesQueue(gMappedRingOff, rn_mes::kComputeRingBytes, &queue)) {
            eopOff = queue.eop.offset;
            mes = true;
        }
        for (u32 i = 0; i < 8; i++)
            out->eop_buf[i] = mes ? mesRd32(adev, eopOff + i * 4) : rn_vram_rd32(adev, eopOff + i * 4);
        for (u32 i = 0; i < 8; i++)
            out->eop_buf_hi[i] = mes ? mesRd32(adev, eopOff + (8 + i) * 4) : rn_vram_rd32(adev, eopOff + (8 + i) * 4);
    }
    grbmSelect(adev, 1, gMappedPipe, 0, gMappedQueue);
    out->eop_wptr = RREG32_SOC15(RN_GC, 0, regCP_HQD_EOP_WPTR);
    out->eop_rptr = RREG32_SOC15(RN_GC, 0, regCP_HQD_EOP_RPTR);
    out->eop_events = RREG32_SOC15(RN_GC, 0, regCP_HQD_EOP_EVENTS);
    out->eop_me_int = RREG32_SOC15(RN_GC, 0, regCP_ME1_PIPE0_INT_CNTL);
    // The registers of the queue, read again: where the card writes its
    // end-of-pipe entries, and whether the firmware changed them behind the
    // back of the driver.
    out->eop_hw_base_lo = RREG32_SOC15(RN_GC, 0, regCP_HQD_EOP_BASE_ADDR);
    out->eop_hw_base_hi = RREG32_SOC15(RN_GC, 0, regCP_HQD_EOP_BASE_ADDR_HI);
    out->eop_hw_control = RREG32_SOC15(RN_GC, 0, regCP_HQD_EOP_CONTROL);
    grbmSelect(adev, 0, 0, 0, 0);
    // The last fault of the memory controller. The card reports faults of
    // the virtual memory as interrupts of the client 0x12, and the address
    // of the fault says which page it could not reach.
    out->fault_status = RREG32_SOC15(RN_GC, 0, regGCVM_L2_PROTECTION_FAULT_STATUS);
    out->fault_addr_lo = RREG32_SOC15(RN_GC, 0, regGCVM_L2_PROTECTION_FAULT_ADDR_LO32);
    out->fault_addr_hi = RREG32_SOC15(RN_GC, 0, regGCVM_L2_PROTECTION_FAULT_ADDR_HI32);
    return 0;
}

// gfx_v11_0_kiq_init_register: copy the MQD values into the CP_HQD_* registers of the queue selected by grbmSelect and activate it.
static void programHqdFromMqd(struct rn_device *adev, u64 vaBase, u64 ringOff, u32 ringBytes, u64 mqdOff, u64 eopOff, u32 doorbellDword) {
    const u64 ringVa = vaBase + ringOff, rptrOff = ringOff + 0x1000, wptrOff = ringOff + 0x1008;
    const u64 eopBase = (vaBase + eopOff) >> 8;
    u32 qOrder = 0;
    while ((4u << qOrder) < ringBytes) qOrder++;
    u32 tmp;
    tmp = RREG32_SOC15(RN_GC, 0, regCP_PQ_WPTR_POLL_CNTL);
    tmp = REG_SET_FIELD(tmp, CP_PQ_WPTR_POLL_CNTL, EN, 0);
    WREG32_SOC15(RN_GC, 0, regCP_PQ_WPTR_POLL_CNTL, tmp);
    WREG32_SOC15(RN_GC, 0, regCP_HQD_ACTIVE, 0);
    WREG32_SOC15(RN_GC, 0, regCP_HQD_EOP_BASE_ADDR, lower_32_bits(eopBase));
    WREG32_SOC15(RN_GC, 0, regCP_HQD_EOP_BASE_ADDR_HI, upper_32_bits(eopBase));
    tmp = regCP_HQD_EOP_CONTROL_DEFAULT;
    tmp = REG_SET_FIELD(tmp, CP_HQD_EOP_CONTROL, EOP_SIZE, 8);
    WREG32_SOC15(RN_GC, 0, regCP_HQD_EOP_CONTROL, tmp);
    tmp = regCP_HQD_PQ_DOORBELL_CONTROL_DEFAULT;
    tmp = REG_SET_FIELD(tmp, CP_HQD_PQ_DOORBELL_CONTROL, DOORBELL_OFFSET, doorbellDword);
    tmp = REG_SET_FIELD(tmp, CP_HQD_PQ_DOORBELL_CONTROL, DOORBELL_EN, 1);
    WREG32_SOC15(RN_GC, 0, regCP_MEC_DOORBELL_RANGE_LOWER, 0);
    WREG32_SOC15(RN_GC, 0, regCP_MEC_DOORBELL_RANGE_UPPER, 0x8A * 2 * 4);
    WREG32_SOC15(RN_GC, 0, regCP_HQD_PQ_DOORBELL_CONTROL, tmp);
    WREG32_SOC15(RN_GC, 0, regCP_MQD_BASE_ADDR, lower_32_bits(vaBase + mqdOff) & 0xfffffffcu);
    WREG32_SOC15(RN_GC, 0, regCP_MQD_BASE_ADDR_HI, upper_32_bits(vaBase + mqdOff));
    tmp = regCP_MQD_CONTROL_DEFAULT;
    tmp = REG_SET_FIELD(tmp, CP_MQD_CONTROL, VMID, 0);
    WREG32_SOC15(RN_GC, 0, regCP_MQD_CONTROL, tmp);
    WREG32_SOC15(RN_GC, 0, regCP_HQD_PQ_BASE, lower_32_bits(ringVa >> 8));
    WREG32_SOC15(RN_GC, 0, regCP_HQD_PQ_BASE_HI, upper_32_bits(ringVa >> 8));
    tmp = regCP_HQD_PQ_CONTROL_DEFAULT;
    tmp = REG_SET_FIELD(tmp, CP_HQD_PQ_CONTROL, QUEUE_SIZE, qOrder - 1);
    tmp = REG_SET_FIELD(tmp, CP_HQD_PQ_CONTROL, RPTR_BLOCK_SIZE, 9);
    tmp = REG_SET_FIELD(tmp, CP_HQD_PQ_CONTROL, UNORD_DISPATCH, 1);
    tmp = REG_SET_FIELD(tmp, CP_HQD_PQ_CONTROL, TUNNEL_DISPATCH, 1);   // Linux's compute MQD reads back with it set (allow_tunneling), docs/COMPAT.md
    tmp = REG_SET_FIELD(tmp, CP_HQD_PQ_CONTROL, PRIV_STATE, 1);
    tmp = REG_SET_FIELD(tmp, CP_HQD_PQ_CONTROL, KMD_QUEUE, 1);
    WREG32_SOC15(RN_GC, 0, regCP_HQD_PQ_CONTROL, tmp);
    WREG32_SOC15(RN_GC, 0, regCP_HQD_PQ_RPTR_REPORT_ADDR, lower_32_bits(vaBase + rptrOff) & 0xfffffffcu);
    WREG32_SOC15(RN_GC, 0, regCP_HQD_PQ_RPTR_REPORT_ADDR_HI, upper_32_bits(vaBase + rptrOff) & 0xFFFFu);
    WREG32_SOC15(RN_GC, 0, regCP_HQD_PQ_WPTR_POLL_ADDR, lower_32_bits(vaBase + wptrOff) & 0xfffffffcu);
    WREG32_SOC15(RN_GC, 0, regCP_HQD_PQ_WPTR_POLL_ADDR_HI, upper_32_bits(vaBase + wptrOff) & 0xFFFFu);
    WREG32_SOC15(RN_GC, 0, regCP_HQD_PQ_RPTR, 0);
    WREG32_SOC15(RN_GC, 0, regCP_HQD_PQ_WPTR_LO, 0);
    WREG32_SOC15(RN_GC, 0, regCP_HQD_PQ_WPTR_HI, 0);
    WREG32_SOC15(RN_GC, 0, regCP_HQD_VMID, 0);
    tmp = regCP_HQD_PERSISTENT_STATE_DEFAULT;
    tmp = REG_SET_FIELD(tmp, CP_HQD_PERSISTENT_STATE, PRELOAD_SIZE, 0x55);
    WREG32_SOC15(RN_GC, 0, regCP_HQD_PERSISTENT_STATE, tmp);
    WREG32_SOC15(RN_GC, 0, regCP_HQD_ACTIVE, 1);
    tmp = RREG32_SOC15(RN_GC, 0, regCP_PQ_STATUS);
    tmp = REG_SET_FIELD(tmp, CP_PQ_STATUS, DOORBELL_ENABLE, 1);
    WREG32_SOC15(RN_GC, 0, regCP_PQ_STATUS, tmp);
}

// Read-only look at the MES: CP_MES_CNTL, and per pipe (MEID 3) the instruction pointer twice, the trap registers and a scratch GP register.
// out: [0] CP_MES_CNTL, then per pipe 0 and 1: instr_pntr, instr_pntr 10 ms later, mepc, mcause, mbadaddr, gp0, gp3 (7 values each).
void rn_mes_state(struct rn_device *adev, u32 out[15]) {
    out[0] = RREG32_SOC15(RN_GC, 0, regCP_MES_CNTL);
    for (u32 pipe = 0; pipe < 2; pipe++) {
        u32 *o = out + 1 + pipe * 7;
        grbmSelect(adev, 3, pipe, 0, 0);
        o[0] = RREG32_SOC15(RN_GC, 0, regCP_MES_INSTR_PNTR);
        msleep(10);
        o[1] = RREG32_SOC15(RN_GC, 0, regCP_MES_INSTR_PNTR);
        o[2] = RREG32_SOC15(RN_GC, 0, regCP_MES_MEPC_LO);
        o[3] = RREG32_SOC15(RN_GC, 0, regCP_MES_MCAUSE_LO);
        o[4] = RREG32_SOC15(RN_GC, 0, regCP_MES_MBADADDR_LO);
        o[5] = RREG32_SOC15(RN_GC, 0, regCP_MES_GP0_LO);
        o[6] = RREG32_SOC15(RN_GC, 0, regCP_MES_GP3_LO);
        grbmSelect(adev, 0, 0, 0, 0);
    }
}


// ---- MES (mes_v11_0.c). On GFX11 the KIQ is the second MES pipe (ME 3, pipe 1, firmware mes1) and the scheduler is the first (ME 3,
// pipe 0, firmware mes_2). Both are halted after the PSP has loaded their images; the steps below follow mes_v11_0_kiq_hw_init and
// mes_v11_0_hw_init, with a progress callback before each so that the last one that ran is known if the machine stops.
// Native GFX11 ring sizes (amdgpu_ring_init: max_dw 1024 times sched_hw_submission: 8 for the MES scheduler, 256 for the KIQ, here a quarter of Linux's 1 MB; 2 for compute rings).
static const u32 kKiqRingBytes = rn_mes::kKiqRingBytes;
static const u32 kSchedRingBytes = rn_mes::kSchedulerRingBytes;
static const u32 kKcqRingBytes = rn_mes::kComputeRingBytes;
static const u64 kRingAt = rn_mes::kRingAt;        // a MES queue block: rptr +0x1000, wptr +0x1008, MQD +0x2000, EOP +0x4000, ring data from +0x5000
// The MES working area. The event log Linux gives the firmware is AMDGPU_MES_LOG_BUFFER_SIZE (0x4000) followed by the MSCRATCH area (0x40000): 0x44000 in all, as the
// size of the debugfs amdgpu_mes_event_log of the same card shows (713728 bytes of text at 82 per 32 of data). The firmware writes into the scratch area while the log is on; an
// area of 0x8000 was too small, the writes ran past it (a GCVM fault on the page after the host buffer, and in VRAM mode over the GART page table behind it).
static const u64 kMesAreaBytes = rn_mes::kClearBytes;   // kiq 0x00000, scheduler 0x20000, shared 0x30000, queue 0x40000, log 0x50000 (0x44000), dbgext 0x94000
static const u32 kMesDbStart = 1024;      // mes->db_start_dw_offset: the page after the kernel doorbells (amdgpu_doorbell_create_kernel_doorbells)
static const u32 kMesKiqDoorbell = 0x0C << 1, kMesSchedDoorbell = 0x0B << 1;      // AMDGPU_NAVI10_DOORBELL_MES_RING1/0, in dwords

// mes_v11_0_queue_init_register: one MES queue into the HQD registers of (ME 3, pipe).
static void mesQueueInitRegister(struct rn_device *adev, const rn_mes::Queue &queue,
                                  u32 pipe, u32 doorbellDword) {
    const u64 ringVa = queue.ring.gpu.value;
    const u32 ringBytes = static_cast<u32>(queue.ring.bytes);
    u32 qOrder = 0;
    while ((4u << qOrder) < ringBytes) qOrder++;
    grbmSelect(adev, 3, pipe, 0, 0);
    WREG32_SOC15(RN_GC, 0, regCP_HQD_VMID, 0);
    u32 tmp = RREG32_SOC15(RN_GC, 0, regCP_HQD_PQ_DOORBELL_CONTROL);
    tmp = REG_SET_FIELD(tmp, CP_HQD_PQ_DOORBELL_CONTROL, DOORBELL_EN, 0);
    WREG32_SOC15(RN_GC, 0, regCP_HQD_PQ_DOORBELL_CONTROL, tmp);
    WREG32_SOC15(RN_GC, 0, regCP_MQD_BASE_ADDR, lower_32_bits(queue.mqd.gpu.value) & 0xfffffffcu);
    WREG32_SOC15(RN_GC, 0, regCP_MQD_BASE_ADDR_HI, upper_32_bits(queue.mqd.gpu.value));
    WREG32_SOC15(RN_GC, 0, regCP_MQD_CONTROL, 0);
    WREG32_SOC15(RN_GC, 0, regCP_HQD_PQ_BASE, lower_32_bits(ringVa >> 8));
    WREG32_SOC15(RN_GC, 0, regCP_HQD_PQ_BASE_HI, upper_32_bits(ringVa >> 8));
    WREG32_SOC15(RN_GC, 0, regCP_HQD_PQ_RPTR_REPORT_ADDR, lower_32_bits(queue.rptr.gpu.value) & 0xfffffffcu);
    WREG32_SOC15(RN_GC, 0, regCP_HQD_PQ_RPTR_REPORT_ADDR_HI, upper_32_bits(queue.rptr.gpu.value) & 0xFFFFu);
    tmp = regCP_HQD_PQ_CONTROL_DEFAULT;
    tmp = REG_SET_FIELD(tmp, CP_HQD_PQ_CONTROL, QUEUE_SIZE, qOrder - 1);
    tmp = REG_SET_FIELD(tmp, CP_HQD_PQ_CONTROL, RPTR_BLOCK_SIZE, 0);
    tmp = REG_SET_FIELD(tmp, CP_HQD_PQ_CONTROL, UNORD_DISPATCH, 1);
    tmp = REG_SET_FIELD(tmp, CP_HQD_PQ_CONTROL, TUNNEL_DISPATCH, 0);
    tmp = REG_SET_FIELD(tmp, CP_HQD_PQ_CONTROL, PRIV_STATE, 1);
    tmp = REG_SET_FIELD(tmp, CP_HQD_PQ_CONTROL, KMD_QUEUE, 1);
    tmp = REG_SET_FIELD(tmp, CP_HQD_PQ_CONTROL, NO_UPDATE_RPTR, 1);
    WREG32_SOC15(RN_GC, 0, regCP_HQD_PQ_CONTROL, tmp);
    WREG32_SOC15(RN_GC, 0, regCP_HQD_PQ_WPTR_POLL_ADDR, lower_32_bits(queue.wptr.gpu.value) & 0xfffffff8u);
    WREG32_SOC15(RN_GC, 0, regCP_HQD_PQ_WPTR_POLL_ADDR_HI, upper_32_bits(queue.wptr.gpu.value) & 0xFFFFu);
    tmp = 0;
    tmp = REG_SET_FIELD(tmp, CP_HQD_PQ_DOORBELL_CONTROL, DOORBELL_OFFSET, doorbellDword);
    tmp = REG_SET_FIELD(tmp, CP_HQD_PQ_DOORBELL_CONTROL, DOORBELL_EN, 1);
    WREG32_SOC15(RN_GC, 0, regCP_HQD_PQ_DOORBELL_CONTROL, tmp);
    tmp = regCP_HQD_PERSISTENT_STATE_DEFAULT;
    tmp = REG_SET_FIELD(tmp, CP_HQD_PERSISTENT_STATE, PRELOAD_SIZE, 0x55);
    WREG32_SOC15(RN_GC, 0, regCP_HQD_PERSISTENT_STATE, tmp);
    WREG32_SOC15(RN_GC, 0, regCP_HQD_ACTIVE, 1);
    grbmSelect(adev, 0, 0, 0, 0);
}

// soc21_flush_hdp / nbio_v4_3: the HDP flush is a write of 0 to BIF_BX_PF0_HDP_MEM_COHERENCY_FLUSH_CNTL (NBIO segment 2, dword 0xf7; KFD_MMIO_REMAP_HDP_MEM_FLUSH_CNTL is
// offset 0 of its remap page, which for a native function is the register itself), read back to know it is done. It pushes CPU writes that went through the HDP (BAR0 VRAM
// writes) to memory; for host memory behind the GART the ordering that matters is the CPU's own store order (the barrier before it), but Linux does both before a kick.
void rn_hdp_flush(struct rn_device *adev) {
    const u32 reg = adev->reg_offset[RN_NBIO_HWIP][0][2] + 0xf7;
    rn_wreg32(adev, reg, 0);
    (void)rn_rreg32(adev, reg);
}

// Append one 64-dword API frame (or any dword run) to a MES ring at the monitonic write pointer, publish the pointer and ring the doorbell.
// The packets go in back to back and amdgpu_ring_commit pads the commit to the ring's align_mask with the ring's nop: the MES KIQ ring is gfx_v11_0_ring_funcs_kiq (align_mask
// 0xff, nop PACKET3(NOP, 0x3FFF) = 0xFFFF1000), the MES scheduler ring is mes_v11_0_ring_funcs (align_mask 1, nop 0). A zero dword in the middle of a PM4 stream is a type 0 header,
// which is what the KIQ ring used to get after its 7 dword MAP_QUEUES.
static const u32 kKiqNop = 0xFFFF1000u;
static bool mesRingSubmit(struct rn_device *adev, u64 ringOff, u32 ringBytes, u32 alignMask, u32 nop, u64 wptrShadowOff, u32 doorbellDword, u64 *wptr, const u32 *dw, u32 n) {
    rn_mes::Queue queue;
    if (!wptr || !dw || !n || !gDoorbellBase ||
        !mesQueue(ringOff, ringBytes, &queue) || wptrShadowOff != queue.wptr.offset ||
        n >= ringBytes / 4) return false;
    const u32 ringDwords = ringBytes / 4;
    const u64 data = ringOff + kRingAt;
    for (u32 i = 0; i < n; i++) mesWr32(adev, data + ((*wptr + i) % ringDwords) * 4, dw[i]);
    u64 next = *wptr + n;
    for (u32 pad = alignMask + 1 - (next & alignMask); pad && pad <= alignMask; pad--, next++)
        mesWr32(adev, data + (next % ringDwords) * 4, nop);
    mesWr32(adev, wptrShadowOff, lower_32_bits(next));
    mesWr32(adev, wptrShadowOff + 4, upper_32_bits(next));
    // The ring is written through MM_INDEX/MM_DATA, the doorbell goes straight through the doorbell BAR: the two paths are not ordered, so the firmware can see the
    // doorbell and read a ring that does not hold the packets yet. Linux writes its rings in host memory and flushes the HDP before the doorbell. A read through the
    // register path after the writes cannot complete before they have.
    (void)mesRd32(adev, data + (((next - 1) % ringDwords) * 4));
    (void)mesRd32(adev, wptrShadowOff + 4);
    if (gMesMemoryError != rn_mes::Error::Ok) return false;
    __sync_synchronize();
    rn_hdp_flush(adev);
    *reinterpret_cast<volatile u64 *>(gDoorbellBase + doorbellDword * 4) = next;
    *wptr = next;
    return true;
}

static void mesPcSample(struct rn_device *adev, u32 pipe, u32 *pc, u32 *pc10) {
    grbmSelect(adev, 3, pipe, 0, 0);
    *pc = RREG32_SOC15(RN_GC, 0, regCP_MES_INSTR_PNTR);
    msleep(10);
    *pc10 = RREG32_SOC15(RN_GC, 0, regCP_MES_INSTR_PNTR);
    grbmSelect(adev, 0, 0, 0, 0);
}

// Every active HQD of ME 1: up to 8 entries of {pipe * 8 + queue, doorbell control, rptr, wptr}, then the count in out[32].
void rn_scan_hqds(struct rn_device *adev, u32 out[33]) {
    u32 n = 0;
    memset(out, 0, 33 * sizeof(u32));
    for (u32 pipe = 0; pipe < 4; pipe++)
        for (u32 q = 0; q < 8; q++) {
            grbmSelect(adev, 1, pipe, 0, q);
            if (!(RREG32_SOC15(RN_GC, 0, regCP_HQD_ACTIVE) & 1u)) continue;
            if (n < 8) {
                out[n * 4] = pipe * 8 + q;
                out[n * 4 + 1] = RREG32_SOC15(RN_GC, 0, regCP_HQD_PQ_DOORBELL_CONTROL);
                out[n * 4 + 2] = RREG32_SOC15(RN_GC, 0, regCP_HQD_PQ_RPTR);
                out[n * 4 + 3] = RREG32_SOC15(RN_GC, 0, regCP_HQD_PQ_WPTR_LO);
            }
            n++;
        }
    grbmSelect(adev, 0, 0, 0, 0);
    out[32] = n;
}

// CP_MES_DOORBELL_CONTROL1..6 as seen from each MES pipe (they may be banked per pipe): out[0..5] pipe 0, out[6..11] pipe 1.
void rn_mes_doorbell_regs(struct rn_device *adev, u32 out[12]) {
    for (u32 pipe = 0; pipe < 2; pipe++) {
        grbmSelect(adev, 3, pipe, 0, 0);
        out[pipe * 6 + 0] = RREG32_SOC15(RN_GC, 0, regCP_MES_DOORBELL_CONTROL1);
        out[pipe * 6 + 1] = RREG32_SOC15(RN_GC, 0, regCP_MES_DOORBELL_CONTROL2);
        out[pipe * 6 + 2] = RREG32_SOC15(RN_GC, 0, regCP_MES_DOORBELL_CONTROL3);
        out[pipe * 6 + 3] = RREG32_SOC15(RN_GC, 0, regCP_MES_DOORBELL_CONTROL4);
        out[pipe * 6 + 4] = RREG32_SOC15(RN_GC, 0, regCP_MES_DOORBELL_CONTROL5);
        out[pipe * 6 + 5] = RREG32_SOC15(RN_GC, 0, regCP_MES_DOORBELL_CONTROL6);
    }
    grbmSelect(adev, 0, 0, 0, 0);
}

// amdgpu_ring_test_helper on the KIQ ring (gfx_v11_0_ring_test_ring): SCRATCH_REG0 is set to 0xCAFEDEAD, a WRITE_DATA with write confirm puts 0xDEADBEEF in it
// through the ring, and the register is read back. Returns the register and the KIQ pipe's program counter afterwards.
static void mesKiqRingTest(struct rn_device *adev, u64 kiqOff, u64 *kiqWptr, u32 *scratch, u32 *pc) {
    WREG32_SOC15(RN_GC, 0, regSCRATCH_REG0, 0xCAFEDEADu);
    u32 pk[8];
    pk[0] = RN_PACKET3(0x37u, 3);                                                 // WRITE_DATA
    pk[1] = 1u << 16;                                                             // write confirm, destination register
    pk[2] = 0xa000u + regSCRATCH_REG0;                                            // SCRATCH_REG0, absolute dword
    pk[3] = 0;
    pk[4] = 0xDEADBEEFu;
    pk[5] = RN_PACKET3(0x10u, 1); pk[6] = 0; pk[7] = 0;                           // NOP to the 8-dword boundary
    if (!mesRingSubmit(adev, kiqOff, kKiqRingBytes, 0xff, kKiqNop, kiqOff + 0x1008, kMesKiqDoorbell, kiqWptr, pk, 5)) {
        *scratch = 0; *pc = 0;
        return;
    }
    for (int i = 0; i < 100; i++) {
        if (RREG32_SOC15(RN_GC, 0, regSCRATCH_REG0) == 0xDEADBEEFu) break;
        msleep(1);
    }
    *scratch = RREG32_SOC15(RN_GC, 0, regSCRATCH_REG0);
    grbmSelect(adev, 3, 1, 0, 0);
    *pc = RREG32_SOC15(RN_GC, 0, regCP_MES_INSTR_PNTR);
    grbmSelect(adev, 0, 0, 0, 0);
}

// What rn_mes_start leaves for later scheduler frames (a reset, then a re-map): where the scheduler ring and the completion words are, how far the ring has been
// written, the last completion number used, and the legacy queue that was mapped.
static struct {
    bool valid;
    u64 schedOff, qOff, ringFenceOff, apiStatusOff, schedWptr, kiqWptr;
    u32 seq, doorbell, pipe, queue, schedVersion;
    u32 schedRptr;              // how far the firmware had read the scheduler ring when the MES came up
} gMesCtx;

// The steps of one scheduler frame. A failure has to name the step that
// failed: the guards, the two frames that go into the ring, the fence the
// scheduler answers with, and how far it read.
struct MesSendDetail {
    u32 ctxValid, memValid, frameSubmitted, querySubmitted;
    u32 seq, fenceBefore, fenceAfter, polls;
};

// One scheduler frame after boot, as the sendFrame of rn_mes_start does it: the frame, then QUERY_SCHEDULER_STATUS whose fence proves the scheduler got through it.
static bool mesSendLate(struct rn_device *adev, void *frame, u32 statusDwordOff, u32 *apiStatus, MesSendDetail *detail = nullptr) {
    if (apiStatus) *apiStatus = 0;
    if (detail) memset(detail, 0, sizeof(*detail));
    // Leaf lock: callers arrive holding different outer locks (boLock, queueLock,
    // per-engine submit locks, or none). Protect gMesCtx.seq/schedWptr and the
    // shared apiStatusOff/ringFenceOff mailbox words from interleaved updates.
    if (gMesLock) IOLockLock(gMesLock);
    bool ok = false;
    if (detail) {
        detail->ctxValid = gMesCtx.valid ? 1u : 0u;
        detail->memValid = gMesMemory.valid() ? 1u : 0u;
    }
    if (gMesCtx.valid && frame && apiStatus && statusDwordOff <= API_FRAME_SIZE_IN_DWORDS - 4 &&
        gDoorbellBase && gMesMemoryError == rn_mes::Error::Ok && gMesMemory.valid()) {
        u32 *f = static_cast<u32 *>(frame);
        const u64 stAddr = mesGpuAddress(gMesCtx.apiStatusOff, 8, 8);
        f[statusDwordOff] = lower_32_bits(stAddr); f[statusDwordOff + 1] = upper_32_bits(stAddr);
        f[statusDwordOff + 2] = 1; f[statusDwordOff + 3] = 0;
        mesWr32(adev, gMesCtx.apiStatusOff, 0); mesWr32(adev, gMesCtx.apiStatusOff + 4, 0);
        if (detail) detail->fenceBefore = mesRd32(adev, gMesCtx.ringFenceOff);
        const u32 seq = ++gMesCtx.seq;
        if (detail) detail->seq = seq;
        union MESAPI__QUERY_MES_STATUS q;
        memset(&q, 0, sizeof(q));
        q.header.type = MES_API_TYPE_SCHEDULER;
        q.header.opcode = MES_SCH_API_QUERY_SCHEDULER_STATUS;
        q.header.dwsize = API_FRAME_SIZE_IN_DWORDS;
        q.api_status.api_completion_fence_addr = mesGpuAddress(gMesCtx.ringFenceOff, 8, 8);
        q.api_status.api_completion_fence_value = seq;
        const bool frameSent = mesRingSubmit(adev, gMesCtx.schedOff, kSchedRingBytes, 1, 0, gMesCtx.schedOff + 0x1008, kMesSchedDoorbell, &gMesCtx.schedWptr, f, API_FRAME_SIZE_IN_DWORDS);
        const bool querySent = frameSent && mesRingSubmit(adev, gMesCtx.schedOff, kSchedRingBytes, 1, 0, gMesCtx.schedOff + 0x1008, kMesSchedDoorbell, &gMesCtx.schedWptr, reinterpret_cast<const u32 *>(&q), API_FRAME_SIZE_IN_DWORDS);
        if (detail) {
            detail->frameSubmitted = frameSent ? 1u : 0u;
            detail->querySubmitted = querySent ? 1u : 0u;
        }
        if (frameSent && querySent) {
            __atomic_thread_fence(__ATOMIC_ACQUIRE);
            // Poll at 2 us for the first 200 us, then 10 us up to 2 ms, then 1 ms up to 2 s
            // so routine MES VM invalidations complete in single-digit microseconds.
            for (int i = 0; i < 2278; i++) {
                const u32 fence = mesRd32(adev, gMesCtx.ringFenceOff);
                if (gMesMemoryError != rn_mes::Error::Ok) break;
                if (fence >= seq) break;
                if (i < 100) udelay(2);
                else if (i < 280) udelay(10);
                else msleep(1);
                if (detail) detail->polls = (u32)(i + 1);
            }
            *apiStatus = mesRd32(adev, gMesCtx.apiStatusOff);
            const u32 fence = mesRd32(adev, gMesCtx.ringFenceOff);
            if (detail) detail->fenceAfter = fence;
            ok = gMesMemoryError == rn_mes::Error::Ok && fence >= seq && *apiStatus != 0;
        }
    }
    if (gMesLock) IOLockUnlock(gMesLock);
    return ok;
}

// Asks the GFX firmware to invalidate the TLB of one VMID, the way Linux
// does it once the MES runs: gmc_v11_0_flush_gpu_tlb() hands the request to
// amdgpu_gmc_fw_reg_write_reg_wait(), which becomes
// amdgpu_mes_reg_write_reg_wait() and a MESAPI__MISC frame that writes the
// request and waits for the acknowledge. The CPU path is the one Linux uses
// before the KIQ and the MES exist; on Navi 33 it takes the translation unit
// of the hub and never gives it back (0.0.59), so the firmware path is the
// one this probe measures.
int rn_navi33_vm_invalidate_probe(struct rn_device *adev, u32 vmid, struct rn_navi33_vm_invalidate_result *out) {
    if (!adev || !out || vmid > 15) return 2;
    memset(out, 0, sizeof(*out));
    out->vmid = vmid;
    out->request = rn_navi33::vm_invalidate::request(vmid);
    // The frame carries the absolute offsets of the request and of the
    // acknowledge, the way Linux hands them to the firmware.
    const u32 reqOffset = rn_navi33_gc_offset(adev, regGCVM_INVALIDATE_ENG17_REQ_BASE_IDX, regGCVM_INVALIDATE_ENG17_REQ);
    const u32 ackOffset = rn_navi33_gc_offset(adev, regGCVM_INVALIDATE_ENG17_ACK_BASE_IDX, regGCVM_INVALIDATE_ENG17_ACK);
    out->reqOffset = reqOffset;
    out->ackOffset = ackOffset;
    out->semBefore = RREG32_SOC15(RN_GC, 0, regGCVM_INVALIDATE_ENG17_SEM);
    out->ackBefore = RREG32_SOC15(RN_GC, 0, regGCVM_INVALIDATE_ENG17_ACK);
    out->cpStatBefore = RREG32_SOC15(RN_GC, 0, regCP_STAT);
    out->rangeLo = RREG32_SOC15(RN_GC, 0, regGCVM_INVALIDATE_ENG17_ADDR_RANGE_LO32);
    out->rangeHi = RREG32_SOC15(RN_GC, 0, regGCVM_INVALIDATE_ENG17_ADDR_RANGE_HI32);
    out->reqBefore = RREG32_SOC15(RN_GC, 0, regGCVM_INVALIDATE_ENG17_REQ);
    out->schedRptrBefore = gMesCtx.schedRptr;
    union MESAPI__MISC frame;
    memset(&frame, 0, sizeof(frame));
    rn_navi33::vm_invalidate::fillFrame(&frame, vmid, reqOffset, ackOffset);
    u32 status = 0;
    MesSendDetail detail;
    out->sent = mesSendLate(adev, &frame, rn_navi33::vm_invalidate::kApiStatusDword, &status, &detail) ? 1u : 0u;
    out->apiStatus = status;
    out->ctxValid = detail.ctxValid;
    out->memValid = detail.memValid;
    out->frameSubmitted = detail.frameSubmitted;
    out->querySubmitted = detail.querySubmitted;
    out->seq = detail.seq;
    out->fenceBefore = detail.fenceBefore;
    out->fenceAfter = detail.fenceAfter;
    out->polls = detail.polls;
    out->semAfter = RREG32_SOC15(RN_GC, 0, regGCVM_INVALIDATE_ENG17_SEM);
    out->ackAfter = RREG32_SOC15(RN_GC, 0, regGCVM_INVALIDATE_ENG17_ACK);
    out->cpStatAfter = RREG32_SOC15(RN_GC, 0, regCP_STAT);
    out->reqAfter = RREG32_SOC15(RN_GC, 0, regGCVM_INVALIDATE_ENG17_REQ);
    out->ackOk = (out->ackAfter & (1u << vmid)) ? 1u : 0u;
    // How far the firmware got: the read pointer of the scheduler ring and the
    // program counter of the pipe that runs it. One selection of the pipe,
    // after the attempt, the way mesStart reads them.
    grbmSelect(adev, 3, 0, 0, 0);
    out->schedRptrAfter = RREG32_SOC15(RN_GC, 0, regCP_HQD_PQ_RPTR);
    out->mesPc = RREG32_SOC15(RN_GC, 0, regCP_MES_INSTR_PNTR);
    grbmSelect(adev, 0, 0, 0, 0);
    // The first words of the MES event log: what the firmware wrote down itself.
    for (u32 i = 0; i < 8; i++) out->log[i] = mesRd32(adev, rn_mes::kEventLog + i * 4);
    return (out->sent && out->ackOk) ? 0 : 1;
}

static int rn_navi33_gc_vm_invalidate_fast(struct rn_device *adev, u32 vmid) {
    if (!adev || vmid > 15u) return 2;
    const u32 reqOffset = rn_navi33_gc_offset(adev, regGCVM_INVALIDATE_ENG17_REQ_BASE_IDX, regGCVM_INVALIDATE_ENG17_REQ);
    const u32 ackOffset = rn_navi33_gc_offset(adev, regGCVM_INVALIDATE_ENG17_ACK_BASE_IDX, regGCVM_INVALIDATE_ENG17_ACK);
    union MESAPI__MISC frame;
    memset(&frame, 0, sizeof(frame));
    rn_navi33::vm_invalidate::fillFrame(&frame, vmid, reqOffset, ackOffset);
    u32 status = 0;
    const bool sent = mesSendLate(adev, &frame, rn_navi33::vm_invalidate::kApiStatusDword, &status, nullptr);
    const u32 ackAfter = RREG32_SOC15(RN_GC, 0, regGCVM_INVALIDATE_ENG17_ACK);
    return (sent && ((ackAfter & (1u << vmid)) != 0u)) ? 0 : 1;
}

int rn_navi33_vm_invalidate_fast(struct rn_device *adev, u32 vmid) {
    if (!adev || vmid < 1u || vmid > 15u) return 2;
    const bool gcOk = rn_navi33_gc_vm_invalidate_fast(adev, vmid) == 0;
    u32 req = 0, ack = 0, sem = 0;
    const int mmRc = mmhubFlushVmid(adev, vmid, &req, &ack, &sem);
    gMmhubInvalidate.sent = (sem & 1u) ? 1u : 0u;
    gMmhubInvalidate.ackOk = (mmRc == 0) ? 1u : 0u;
    gMmhubInvalidate.ack = ack;
    gMmhubInvalidate.apiStatus = (mmRc == 0) ? 1u : 0u;
    gMmhubInvalidate.sem = (ack & MMVM_INVALIDATE_ENG17_ACK__SEMAPHORE_MASK) ? 1u : 0u;
    return (gcOk && mmRc == 0) ? 0 : 1;
}

// Asks the GFX firmware to invalidate the TLB of one VMID on the second
// memory hub. Linux invalidates both hubs of a device: amdgpu_gpu_set_user_gpu_addr
// walks the hubs of the device and gmc_v11_0_flush_gpu_tlb takes the hub as
// an argument, so the MMHUB gets the same request as the GFXHUB, on engine
// 17 of the hub ("Use register 17 for GART"). The frame is the one of the
// GFXHUB (MESAPI__MISC, MESAPI_MISC__WAIT_REG_MEM) with the absolute offsets
// of the request and of the acknowledge of the MMHUB, the way Linux hands
// them to the firmware.
//
// The request is the one of the GFXHUB: the request register of the MMHUB
// has the same layout (MMVM_INVALIDATE_ENG17_REQ__* in mmhub_regs.h is the
// layout of GCVM_INVALIDATE_ENG17_REQ__*, the bit of the VMID in the first
// field and the five invalidate bits above it).
//
// The private invalidation of the MMHUB (bit 25 of
// regMMVM_L2_BANK_SELECT_RESERVED_CID2) is not done here: Linux does it on
// the CPU path, and the CPU path is not used on this card (0.0.59).
static void rn_navi33_mmhub_vm_invalidate(struct rn_device *adev, u32 vmid) {
    gMmhubInvalidate.sent = 0;
    gMmhubInvalidate.ackOk = 0;
    gMmhubInvalidate.ack = 0;
    gMmhubInvalidate.apiStatus = 0;
    gMmhubInvalidate.reqAfter = 0;
    gMmhubInvalidate.sem = 0;
    if (!adev || vmid > 15) return;
    // Use the semaphore-guarded MMHUB engine 17 path directly (matching Linux
    // gmc_v11_0_flush_gpu_tlb for MMHUB0): MMHUB 3.0.2 ignores ENG17_REQ writes
    // when ENG17_SEM is released, so MES WAIT_REG_MEM (which does not take
    // ENG17_SEM) timed out whenever rn_mmhub_gart_flush released the semaphore.
    u32 req = 0, ack = 0, sem = 0;
    const int rc = mmhubFlushVmid(adev, vmid, &req, &ack, &sem);
    gMmhubInvalidate.sent = (sem & 1u) ? 1u : 0u;
    gMmhubInvalidate.ackOk = (rc == 0) ? 1u : 0u;
    gMmhubInvalidate.ack = ack;
    gMmhubInvalidate.apiStatus = (rc == 0) ? 1u : 0u;
    gMmhubInvalidate.reqAfter = RREG32_SOC15(RN_MMHUB, 0, regMMVM_INVALIDATE_ENG17_REQ);
    gMmhubInvalidate.sem = (ack & MMVM_INVALIDATE_ENG17_ACK__SEMAPHORE_MASK) ? 1u : 0u;
}

static struct {
    u32 calls;
    u32 gcFails;
    u32 mmFails;
    u32 lastGcRc;
    u32 lastMmRc;
    u32 lastMmAck;
    u32 lastMmSem;
} gNavi33GartFlush;

// Invalidates VMID 0 (the GART window) on both GFXHUB and MMHUB.
// GFXHUB VMID 0 goes through MES (CPU invalidation wedges UTCL2IU_BUSY, 0.0.59).
// MMHUB VMID 0 uses rn_mmhub_gart_flush() (engine 17 SEM/REQ/ACK + private L2
// CID2 bit 25), which is already verified on Navi 33 in P7; MES WAIT_REG_MEM
// for MMHUB VMID 0 did not acknowledge during boot.
// Caller holds boLock and ensures MES is active (navi33NativeReady).
int rn_navi33_gart_flush(struct rn_device *adev) {
    if (!adev) return 2;
    ++gNavi33GartFlush.calls;
    const int gcRc = rn_navi33_gc_vm_invalidate_fast(adev, 0);
    const int mmRc = rn_mmhub_gart_flush(adev);
    gNavi33GartFlush.lastGcRc = static_cast<u32>(gcRc);
    gNavi33GartFlush.lastMmRc = static_cast<u32>(mmRc);
    gNavi33GartFlush.lastMmAck = gMmhubFlushLastAck;
    gNavi33GartFlush.lastMmSem = gMmhubFlushLastSem;
    if (gcRc != 0) ++gNavi33GartFlush.gcFails;
    if (mmRc != 0) ++gNavi33GartFlush.mmFails;
    return (gcRc == 0 && mmRc == 0) ? 0 : 1;
}

void rn_navi33_gart_flush_stats(u32 out[7]) {
    out[0] = gNavi33GartFlush.calls;
    out[1] = gNavi33GartFlush.gcFails;
    out[2] = gNavi33GartFlush.mmFails;
    out[3] = gNavi33GartFlush.lastGcRc;
    out[4] = gNavi33GartFlush.lastMmRc;
    out[5] = gNavi33GartFlush.lastMmAck;
    out[6] = gNavi33GartFlush.lastMmSem;
}

// Points the context of a VMID at its page table in VRAM and drops what
// the TLBs hold for it. The invalidation goes through the firmware: a request
// written by the CPU takes the translation unit of the hub and never gives it
// back on this card (docs/NAVI33_NATIVE_BOOT_LADDER.md, 0.0.59).
int rn_navi33_vm_bind(struct rn_device *adev, u32 vmid, u64 tableVramOffset,
                      struct rn_navi33_vm_invalidate_result *out) {
    if (!adev || vmid < 1 || vmid > 15) return 2;
    const u32 a = 2 * (vmid - 1);                            // ctx_addr_distance 2 (LO32 and HI32)
    const u64 base = tableVramOffset ? (tableVramOffset | 1ull) : 0;
    rn_wreg32(adev, VMR(regGCVM_CONTEXT1_PAGE_TABLE_BASE_ADDR_LO32, a), lower_32_bits(base));
    rn_wreg32(adev, VMR(regGCVM_CONTEXT1_PAGE_TABLE_BASE_ADDR_HI32, a), upper_32_bits(base));
    // The second memory hub has a context of its own for every VMID, and the
    // command processor reaches memory through it: the write of the fence of a
    // job is a write of the command processor (the RELEASE_MEM packet), so it
    // belongs to the tree of that VMID there as well (checkpoint 0.0.92).
    rn_wreg32(adev, MMR(regMMVM_CONTEXT1_PAGE_TABLE_BASE_ADDR_LO32, a), lower_32_bits(base));
    rn_wreg32(adev, MMR(regMMVM_CONTEXT1_PAGE_TABLE_BASE_ADDR_HI32, a), upper_32_bits(base));
    // Both hubs keep what they translated for the VMID, and Linux drops it on
    // both of them when the tree of a VMID is bound (amdgpu_gpu_set_user_gpu_addr
    // walks the hubs of the device). The write of the fence of a job is a
    // write of the command processor, and the command processor reaches memory
    // through the MMHUB, so the MMHUB has to forget the tree as well
    // (checkpoint 0.0.93).
    if (!out) {
        return rn_navi33_vm_invalidate_fast(adev, vmid);
    }
    const int rc = rn_navi33_vm_invalidate_probe(adev, vmid, out);
    rn_navi33_mmhub_vm_invalidate(adev, vmid);
    return rc;
}

// Asks the MES to write one register of the hub, the way Linux does it
// (amdgpu_mes_wreg, a MESAPI__MISC frame with the opcode
// MESAPI_MISC__WRITE_REG): the frame carries the register offset and the
// value, the firmware writes it and the frame completes like any other. It
// says whether the firmware can write the registers of the hub at all, which
// the invalidate frame needs as well. The scratch register is the one the
// graphics queue self test already writes and reads back, so its offset on
// this chip is known to be right.
int rn_navi33_mes_write_reg(struct rn_device *adev, u32 baseIdx, u32 reg, u32 value, struct rn_mes_wreg_result *out) {
    if (!adev || !out) return 2;
    memset(out, 0, sizeof(*out));
    out->reg = reg;
    out->value = value;
    // The firmware writes the offset it is given into the register file of
    // the hub, so it gets the absolute offset and not the one inside the
    // segment (Linux calls amdgpu_mes_wreg with SOC15_REG_OFFSET).
    const u32 absolute = rn_navi33_gc_offset(adev, baseIdx, reg);
    out->absolute = absolute;
    out->before = rn_rreg32(adev, absolute);
    union MESAPI__MISC frame;
    memset(&frame, 0, sizeof(frame));
    frame.header.type = MES_API_TYPE_SCHEDULER;
    frame.header.opcode = MES_SCH_API_MISC;
    frame.header.dwsize = API_FRAME_SIZE_IN_DWORDS;
    frame.opcode = MESAPI_MISC__WRITE_REG;
    frame.write_reg.reg_offset = absolute;
    frame.write_reg.reg_value = value;
    u32 status = 0;
    MesSendDetail detail;
    out->sent = mesSendLate(adev, &frame, rn_navi33::vm_invalidate::kApiStatusDword, &status, &detail) ? 1u : 0u;
    out->apiStatus = status;
    out->frameSubmitted = detail.frameSubmitted;
    out->querySubmitted = detail.querySubmitted;
    out->seq = detail.seq;
    out->fenceBefore = detail.fenceBefore;
    out->fenceAfter = detail.fenceAfter;
    out->polls = detail.polls;
    out->after = rn_rreg32(adev, absolute);
    out->ok = (out->after == value) ? 1u : 0u;
    return out->ok ? 0 : 1;
}

static void mesStart(struct rn_device *adev, const rn_mes::Workspace &workspace,
                     const struct rn_gmc *gmc, const u32 start[4], u32 maxStep,
                     void (*progress)(void *, u32), void *ctx,
                     struct rn_mes_result *res, bool nativeNavi33) {
    static_assert(sizeof(union MESAPI_SET_HW_RESOURCES) == 256 && sizeof(union MESAPI__ADD_QUEUE) == 256 &&
                  sizeof(union MESAPI__QUERY_MES_STATUS) == 256, "MES API frames are 64 dwords");
    memset(res, 0, sizeof(*res));
    (void)gmc;
    // No ownership or mappings are inferred from a matching ASIC or address.
    // Only the explicitly verified native adapter may start Navi33; the
    // public MES API retains its default rejection for that ASIC.
    rn_mes::Error error = rn_mes::validateLayout(workspace,
        nativeNavi33 ? rn_mes::kGraphicsBlockDriver : rn_mes::kGraphicsBlock);
    if ((adev->gfxhub_variant == RN_GFXHUB_NAVI33_V3_0) != nativeNavi33)
        error = rn_mes::Error::UnsupportedAsic;
    else if (maxStep >= 7)
        error = rn_mes::Error::UnsupportedProcessPath;
    else if (gMesMemory.backing != rn_mes::Backing::None)
        error = rn_mes::Error::AlreadyConfigured;
    if (error != rn_mes::Error::Ok) {
        res->workspace_error = static_cast<u32>(error);
        IOLog("RedNavi: MES workspace rejected (%u), no GPU I/O\n", res->workspace_error);
        return;
    }
    if (!gDoorbellBase || !maxStep) return;
    gMesMemory = workspace;
    gMesMemoryError = rn_mes::Error::Ok;
    rn_mes::Queue kiqQueue, schedulerQueue, computeQueue;
    if (!mesQueue(rn_mes::kKiqBlock, kKiqRingBytes, &kiqQueue) ||
        !mesQueue(rn_mes::kSchedulerBlock, kSchedRingBytes, &schedulerQueue) ||
        !mesQueue(rn_mes::kComputeBlock, kKcqRingBytes, &computeQueue)) {
        res->workspace_error = static_cast<u32>(gMesMemoryError);
        return;
    }
    res->bootload = RREG32_SOC15(RN_GC, 0, regRLC_RLCS_BOOTLOAD_STATUS);        // gfx_v11_0_wait_for_rlc_autoload_complete wants BOOTLOAD_COMPLETE (bit 31) and CP_STAT 0
    res->rlc_srm = RREG32_SOC15(RN_GC, 0, regRLC_SRM_CNTL);
    res->cp_stat0 = RREG32_SOC15(RN_GC, 0, regCP_STAT);
    res->cp_me_cntl = RREG32_SOC15(RN_GC, 0, regCP_ME_CNTL);                    // Linux after its bring-up: 0x00000000
    res->mec_cntl = RREG32_SOC15(RN_GC, 0, regCP_MEC_RS64_CNTL);                // Linux: 0x3c000000
    res->rlc_sched = RREG32_SOC15(RN_GC, 0, regRLC_CP_SCHEDULERS);              // Linux: 0x000030e8
    if (!gDoorbellBase) return;                                // the rings are driven by doorbell writes
    // The layout is relative to the allocation. Its GPU mapping and CPU
    // backing may have completely unrelated numeric addresses.
    const u64 kiqOff = rn_mes::kKiqBlock, schedOff = rn_mes::kSchedulerBlock;
    const u64 sharedOff = rn_mes::kSharedBlock, qOff = rn_mes::kComputeBlock;
    const u64 schCtxOff = sharedOff, queryFenceOff = sharedOff + 0x10, ringFenceOff = sharedOff + 0x20, apiStatusOff = sharedOff + 0x100;
    const u32 qPipe = 0, qQueue = 0;   // a kernel-owned queue (outside the MES hqd mask 0xc), as Linux maps its first compute ring
    const u32 legDb = 6;               // mec_ring0 << 1

    // What the previous boot left in the card (a warm reboot may not reset it): MES control and both pipes' program counters, the scheduler and KIQ queues'
    // HQD state, the RLC scheduler register, the MEC queues that are active. Read before anything of this boot's touches the MES.
    res->init_state[0] = RREG32_SOC15(RN_GC, 0, regCP_MES_CNTL);
    res->init_state[1] = RREG32_SOC15(RN_GC, 0, regRLC_CP_SCHEDULERS);
    for (u32 pipe = 0; pipe < 2; pipe++) {
        grbmSelect(adev, 3, pipe, 0, 0);
        res->init_state[2 + pipe] = RREG32_SOC15(RN_GC, 0, regCP_MES_INSTR_PNTR);
        res->init_state[4 + pipe] = RREG32_SOC15(RN_GC, 0, regCP_HQD_ACTIVE);
        res->init_state[6 + pipe] = RREG32_SOC15(RN_GC, 0, regCP_HQD_PQ_DOORBELL_CONTROL);
    }
    for (u32 pipe = 0; pipe < 4; pipe++)
        for (u32 q = 0; q < 8; q++) {
            grbmSelect(adev, 1, pipe, 0, q);
            if (RREG32_SOC15(RN_GC, 0, regCP_HQD_ACTIVE) & 1u) res->init_state[8] |= 1u << (pipe * 8 + q);
        }
    grbmSelect(adev, 0, 0, 0, 0);
    res->init_state[9] = RREG32_SOC15(RN_GC, 0, regRLC_RLCS_BOOTLOAD_STATUS);
    // VRAM keeps its contents over a warm reboot, and the MES writes its scheduler context, fences and logs into this area: a buffer Linux allocates zeroed
    // (amdgpu_bo_create_kernel clears it) would otherwise start here with whatever the previous boot left in it. Everything between the base and the GART page table.
    for (u64 o = 0; o < kMesAreaBytes; o += 4) mesWr32(adev, o, 0);
    // step 1: enable (mes_v11_0_enable): reset both pipes, give each its program counter, then un-halt and activate both
    if (progress) progress(ctx, 1);
    const u64 logOff = rn_mes::kEventLog, logVa = mesGpuAddress(logOff, rn_mes::kEventLogBytes, 4096);           // MES event log (amdgpu_mes_log_enable): history in the first half, scratch in the second
    for (u32 o = 0; o < 0x8000; o += 4) mesWr32(adev, logOff + o, 0);
    WREG32_SOC15(RN_GC, 0, regCP_MES_MSCRATCH_LO, lower_32_bits(logVa + 0x4000));
    WREG32_SOC15(RN_GC, 0, regCP_MES_MSCRATCH_HI, upper_32_bits(logVa + 0x4000));
    u32 d = RREG32_SOC15(RN_GC, 0, regCP_MES_CNTL);
    d = REG_SET_FIELD(d, CP_MES_CNTL, MES_PIPE0_RESET, 1);
    d = REG_SET_FIELD(d, CP_MES_CNTL, MES_PIPE1_RESET, 1);
    WREG32_SOC15(RN_GC, 0, regCP_MES_CNTL, d);
    for (u32 pipe = 0; pipe < 2; pipe++) {
        const u64 pc = ((static_cast<u64>(start[pipe * 2 + 1]) << 32) | start[pipe * 2]) >> 2;
        grbmSelect(adev, 3, pipe, 0, 0);
        WREG32_SOC15(RN_GC, 0, regCP_MES_PRGRM_CNTR_START, lower_32_bits(pc));
        WREG32_SOC15(RN_GC, 0, regCP_MES_PRGRM_CNTR_START_HI, upper_32_bits(pc));
    }
    grbmSelect(adev, 0, 0, 0, 0);
    d = 0;
    d = REG_SET_FIELD(d, CP_MES_CNTL, MES_PIPE0_ACTIVE, 1);
    d = REG_SET_FIELD(d, CP_MES_CNTL, MES_PIPE1_ACTIVE, 1);
    WREG32_SOC15(RN_GC, 0, regCP_MES_CNTL, d);
    udelay(500);
    res->cntl = RREG32_SOC15(RN_GC, 0, regCP_MES_CNTL);
    mesPcSample(adev, 0, &res->p0_pc, &res->p0_pc10);
    mesPcSample(adev, 1, &res->p1_pc, &res->p1_pc10);
    // The firmware version each pipe reports (mes_v11_0_get_fw_version reads CP_MES_GP3_LO) right after the start: proves which image the PSP really loaded.
    grbmSelect(adev, 3, 0, 0, 0);
    res->fw_ver0 = RREG32_SOC15(RN_GC, 0, regCP_MES_GP3_LO);
    grbmSelect(adev, 3, 1, 0, 0);
    res->fw_ver1 = RREG32_SOC15(RN_GC, 0, regCP_MES_GP3_LO);
    grbmSelect(adev, 0, 0, 0, 0);
    res->step = 1;
    if (nativeNavi33 && (res->fw_ver0 == 0xffffffffu ||
        res->fw_ver1 == 0xffffffffu || (res->fw_ver0 & 0xfffu) < 0x47u))
        return;
    if (maxStep < 2) return;

    // step 2: tell the RLC which queue is the KIQ (ME 3, pipe 1, queue 0), then bring the KIQ queue up through the registers
    if (progress) progress(ctx, 2);
    d = RREG32_SOC15(RN_GC, 0, regRLC_CP_SCHEDULERS);
    d &= 0xffffff00u;
    d |= (3u << 5) | (1u << 3) | 0u;
    WREG32_SOC15(RN_GC, 0, regRLC_CP_SCHEDULERS, d | 0x80);
    writeMesComputeMqd(adev, kiqOff, kKiqRingBytes, kMesKiqDoorbell, true);
    for (u32 o = 0; o < kKiqRingBytes; o += 4) mesWr32(adev, kiqOff + kRingAt + o, kKiqNop);   // amdgpu_ring_clear_ring: the KIQ ring starts full of NOPs
    mesQueueInitRegister(adev, kiqQueue, 1, kMesKiqDoorbell);
    grbmSelect(adev, 3, 1, 0, 0);
    res->kiq_active = RREG32_SOC15(RN_GC, 0, regCP_HQD_ACTIVE);
    res->kiq_doorbell_ctl = RREG32_SOC15(RN_GC, 0, regCP_HQD_PQ_DOORBELL_CONTROL);
    grbmSelect(adev, 0, 0, 0, 0);
    res->step = 2;
    // The queue is registered, so the command processor may pick it up on its
    // own. The read pointer of the KIQ ring and the program counters of both
    // MES pipes are read again a moment later: a read pointer that moved says
    // the ring is being consumed, and a program counter that moved says the
    // firmware is running.
    msleep(50);
    grbmSelect(adev, 3, 1, 0, 0);
    res->kiq_rptr = RREG32_SOC15(RN_GC, 0, regCP_HQD_PQ_RPTR);
    res->kiq_active = RREG32_SOC15(RN_GC, 0, regCP_HQD_ACTIVE);
    grbmSelect(adev, 3, 0, 0, 0);
    res->p0_pc_after = RREG32_SOC15(RN_GC, 0, regCP_MES_INSTR_PNTR);
    grbmSelect(adev, 3, 1, 0, 0);
    res->p1_pc_after = RREG32_SOC15(RN_GC, 0, regCP_MES_INSTR_PNTR);
    grbmSelect(adev, 0, 0, 0, 0);
    if (maxStep < 3) return;

    // step 3: the scheduler's MQD, then MAP_QUEUES on the KIQ ring (MES engine, ME field 2, engine select 5) loads it into pipe 0
    if (progress) progress(ctx, 3);
    writeMesComputeMqd(adev, schedOff, kSchedRingBytes, kMesSchedDoorbell, true);
    u64 kiqWptr = 0;
    {
        u32 pk[8];
        const u64 mqdVa = schedulerQueue.mqd.gpu.value, wptrVa = schedulerQueue.wptr.gpu.value;
        pk[0] = RN_PACKET3(0xA2u, 5);                                                  // PACKET3_MAP_QUEUES
        pk[1] = (0u << 4) | (0u << 8) | (0u << 13) | (0u << 16) | (2u << 18) | (0u << 21) | (0u << 24) | (5u << 26) | (1u << 29);
        pk[2] = kMesSchedDoorbell << 2;
        pk[3] = lower_32_bits(mqdVa); pk[4] = upper_32_bits(mqdVa);
        pk[5] = lower_32_bits(wptrVa); pk[6] = upper_32_bits(wptrVa);
        pk[7] = 0;                                                                     // align_mask 1: an even number of dwords
        if (!mesRingSubmit(adev, kiqOff, kKiqRingBytes, 0xff, kKiqNop, kiqOff + 0x1008, kMesKiqDoorbell, &kiqWptr, pk, 7)) {
            res->workspace_error = static_cast<u32>(gMesMemoryError);
            return;
        }
    }
    // GRBM_GFX_CNTL is one register the MES firmware also uses: it selects the HQD of the queue it is programming and then writes the HQD registers. A host write
    // to it while the KIQ pipe is mid-way through this MAP_QUEUES (the polling loop below used to flip it every millisecond, and so did the program counter
    // trace) redirects the firmware's HQD writes to another queue. Linux never touches it while the MES runs. So: no GRBM access at all until the KIQ has had
    // plenty of time to finish (a few milliseconds are enough for it); progress is then read once, not polled.
    msleep(300);
    // The MES event log: the first entries of the ring the firmware writes
    // into, so that a firmware that does not do what it is told can say why.
    for (u32 i = 0; i < 16u; i++) res->log_head[i] = mesRd32(adev, logOff + i * 4);
    for (int i = 0; i < 1000; i++) {                                                   // until the firmware has loaded the scheduler queue
        grbmSelect(adev, 3, 0, 0, 0);
        res->sched_active = RREG32_SOC15(RN_GC, 0, regCP_HQD_ACTIVE);
        grbmSelect(adev, 0, 0, 0, 0);
        if (res->sched_active & 1u) break;
        msleep(1);
    }
    grbmSelect(adev, 3, 0, 0, 0);                                                      // what the KIQ made of the scheduler's MQD: the HQD against what the MQD says
    res->sched_hqd[0] = RREG32_SOC15(RN_GC, 0, regCP_HQD_PQ_BASE);
    res->sched_hqd[1] = RREG32_SOC15(RN_GC, 0, regCP_HQD_PQ_BASE_HI);
    res->sched_hqd[2] = RREG32_SOC15(RN_GC, 0, regCP_MQD_BASE_ADDR);
    res->sched_hqd[3] = RREG32_SOC15(RN_GC, 0, regCP_HQD_PQ_CONTROL);
    res->sched_hqd[4] = RREG32_SOC15(RN_GC, 0, regCP_HQD_PQ_DOORBELL_CONTROL);
    res->sched_hqd[5] = RREG32_SOC15(RN_GC, 0, regCP_HQD_PQ_RPTR);
    res->sched_hqd[6] = RREG32_SOC15(RN_GC, 0, regCP_HQD_PQ_WPTR_LO);
    res->sched_hqd[7] = RREG32_SOC15(RN_GC, 0, regCP_HQD_ACTIVE);
    res->sched_hqd[8] = RREG32_SOC15(RN_GC, 0, regCP_HQD_PQ_RPTR_REPORT_ADDR);
    res->sched_hqd[9] = RREG32_SOC15(RN_GC, 0, regCP_HQD_PQ_WPTR_POLL_ADDR);
    grbmSelect(adev, 3, 1, 0, 0);
    res->kiq_rptr = RREG32_SOC15(RN_GC, 0, regCP_HQD_PQ_RPTR);
    res->kiq_doorbell_ctl = RREG32_SOC15(RN_GC, 0, regCP_HQD_PQ_DOORBELL_CONTROL);
    grbmSelect(adev, 0, 0, 0, 0);
    mesPcSample(adev, 0, &res->p0_pc, &res->p0_pc10);
    mesPcSample(adev, 1, &res->p1_pc, &res->p1_pc10);
    mesKiqRingTest(adev, kiqOff, &kiqWptr, &res->ktest[0], &res->ktest[1]);   // the KIQ right after it mapped the scheduler queue
    // The chain that wakes the KIQ, read from its own ends: the doorbell word in the BAR, the
    // queue's write pointer, the ring the firmware has to fetch, and the MAP_QUEUES packet that
    // was put into it. A doorbell that never reached the card leaves every one of them as it was.
    res->db_readback = gDoorbellBase ? *reinterpret_cast<volatile u32 *>(gDoorbellBase + kMesKiqDoorbell * 4) : 0u;
    grbmSelect(adev, 3, 1, 0, 0);
    res->kiq_wptr_lo = RREG32_SOC15(RN_GC, 0, regCP_HQD_PQ_WPTR_LO);
    res->kiq_pq_status = RREG32_SOC15(RN_GC, 0, regCP_PQ_STATUS);
    grbmSelect(adev, 0, 0, 0, 0);
    for (u32 i = 0; i < 8u; i++) res->kiq_ring_head[i] = mesRd32(adev, kiqOff + kRingAt + i * 4);
    res->step = 3;
    if (maxStep < 4 || !(res->sched_active & 1u)) return;

    // Send one API frame to the scheduler followed by QUERY_SCHEDULER_STATUS whose completion fence is the proof that the scheduler got through
    // the first (mes_v11_0_submit_pkt_and_poll_completion). The frame's own completion word is at apiStatusOff.
    u64 schedWptr = 0;
    u32 seq = 0;
    auto sendFrame = [&](void *frame, u32 statusDwordOff) -> bool {
        if (!frame || statusDwordOff > API_FRAME_SIZE_IN_DWORDS - 4 ||
            gMesMemoryError != rn_mes::Error::Ok) return false;
        u32 *f = static_cast<u32 *>(frame);
        // api_status {fence_addr, fence_value} sits at dword statusDwordOff of the frame
        const u64 stAddr = mesGpuAddress(apiStatusOff, 8, 8);
        f[statusDwordOff] = lower_32_bits(stAddr); f[statusDwordOff + 1] = upper_32_bits(stAddr);
        f[statusDwordOff + 2] = 1; f[statusDwordOff + 3] = 0;
        mesWr32(adev, apiStatusOff, 0); mesWr32(adev, apiStatusOff + 4, 0);
        seq++;
        union MESAPI__QUERY_MES_STATUS q;
        memset(&q, 0, sizeof(q));
        q.header.type = MES_API_TYPE_SCHEDULER;
        q.header.opcode = MES_SCH_API_QUERY_SCHEDULER_STATUS;
        q.header.dwsize = API_FRAME_SIZE_IN_DWORDS;
        q.api_status.api_completion_fence_addr = mesGpuAddress(ringFenceOff, 8, 8);
        q.api_status.api_completion_fence_value = seq;
        if (!mesRingSubmit(adev, schedOff, kSchedRingBytes, 1, 0, schedOff + 0x1008, kMesSchedDoorbell, &schedWptr, f, API_FRAME_SIZE_IN_DWORDS) ||
            !mesRingSubmit(adev, schedOff, kSchedRingBytes, 1, 0, schedOff + 0x1008, kMesSchedDoorbell, &schedWptr, reinterpret_cast<const u32 *>(&q), API_FRAME_SIZE_IN_DWORDS)) return false;
        // dma_rmb()/smp_rmb() before the fence poll, as amdgpu_fence_wait_polling reads the fence behind a read barrier: nothing read below may be satisfied from before it
        __atomic_thread_fence(__ATOMIC_ACQUIRE);
        for (int i = 0; i < 2000; i++) {
            const u32 fence = mesRd32(adev, ringFenceOff);
            if (gMesMemoryError != rn_mes::Error::Ok) return false;
            if (fence >= seq) break;
            msleep(1);
        }
        res->ring_fence = mesRd32(adev, ringFenceOff);
        res->api_status = mesRd32(adev, apiStatusOff);
        return gMesMemoryError == rn_mes::Error::Ok && res->ring_fence >= seq && res->api_status != 0;
    };
    mesWr32(adev, ringFenceOff, 0); mesWr32(adev, ringFenceOff + 4, 0);
    mesWr32(adev, schCtxOff, 0); mesWr32(adev, schCtxOff + 4, 0);
    mesWr32(adev, queryFenceOff, 0); mesWr32(adev, queryFenceOff + 4, 0);

    // 3b: the MES firmware's own log. The v11 API has a MISC opcode that hands the scheduler a circular buffer, and the firmware's debug
    // extension writes text records into it: the only way to see what it does, or waits for, inside a frame. Linux arms the same thing at the
    // end of mes_v11_0_hw_init (amdgpu_mes_dbgext_start, module parameter amdgpu_mes_dbgext_buffer_size) and expects nothing else from the
    // driver: the buffer size goes in the first dword as that function seeds it, and the header is left by the firmware, so the layout is
    // read out of the hardware rather than assumed.
    //
    // Where the buffer lives is a difference worth keeping switchable: Linux allocates it as a GTT BO in host memory and hands the firmware
    // its GART address, unlike the event log above, which is in VRAM. Two runs with it in VRAM (options word 0, then 3) had the frame
    // completed and the buffer untouched, not even a header (7800 XT, 2026-10-31), so the host buffer is the remaining arrangement to try.

    // step 4: SET_HW_RESOURCES
    if (progress) progress(ctx, 4);
    {
        union MESAPI_SET_HW_RESOURCES p;
        memset(&p, 0, sizeof(p));
        p.header.type = MES_API_TYPE_SCHEDULER;
        p.header.opcode = MES_SCH_API_SET_HW_RSRC;
        p.header.dwsize = API_FRAME_SIZE_IN_DWORDS;
        p.vmid_mask_mmhub = 0xff00;
        p.vmid_mask_gfxhub = 0xff00;
        p.paging_vmid = 0;
        p.g_sch_ctx_gpu_mc_ptr = mesGpuAddress(schCtxOff, 8, 8);
        p.query_status_fence_gpu_mc_ptr = mesGpuAddress(queryFenceOff, 8, 8);
        // Linux (6.x, same card, docs/logs/linux-reference/mes_dmesg_linux.txt)
        // reports compute_hqd_mask 0x0000000c: queues 2 and 3 of each pipe.
        // Keep that mask for the native legacy-queue path.
        p.compute_hqd_mask[0] = 0xc;
        for (int i = 1; i < 4; i++) p.compute_hqd_mask[i] = 0xc;
        p.gfx_hqd_mask[0] = 0x2; p.sdma_hqd_mask[0] = 0xfc; p.sdma_hqd_mask[1] = 0xfc;
        for (int i = 0; i < AMD_PRIORITY_NUM_LEVELS; i++) p.aggregated_doorbells[i] = kMesDbStart + i * 2;   // one doorbell per priority level, in the page after the kernel doorbells (amdgpu_mes_doorbell_init)
        for (int i = 0; i < 5; i++) {
            p.gc_base[i] = adev->reg_offset[RN_GC_HWIP][0][i];
            p.mmhub_base[i] = adev->reg_offset[RN_MMHUB_HWIP][0][i];
            p.osssys_base[i] = adev->reg_offset[RN_OSSSYS_HWIP][0][i];
        }
        p.disable_reset = 1;
        p.enable_mes_event_int_logging = 1;                // the event log area (see logOff); Linux sends it with amdgpu.mes_log_enable
        p.event_intr_history_gpu_mc_ptr = logVa;
        p.use_different_vmid_compute = 1;
        p.enable_reg_active_poll = 1;
        p.enable_level_process_quantum_check = 1;
        res->hw_res_ok = sendFrame(&p, offsetof(union MESAPI_SET_HW_RESOURCES, api_status) / 4);
    }
    if (res->hw_res_ok && (!nativeNavi33 || (res->fw_ver0 & 0xfffu) >= 0x52u)) {
        // Native firmware versions before 0x52 do not define resources_1.
        // Preserve the previously verified Navi32 sequence unchanged.
        union MESAPI_SET_HW_RESOURCES_1 p1;
        memset(&p1, 0, sizeof(p1));
        p1.header.type = MES_API_TYPE_SCHEDULER;
        p1.header.opcode = MES_SCH_API_SET_HW_RSRC_1;
        p1.header.dwsize = API_FRAME_SIZE_IN_DWORDS;
        for (u32 o = 0; o < 0x1000; o += 4) mesWr32(adev, sharedOff + 0x200 + o, 0);   // the fence area must start at zero (it read 0xffffffff in VRAM and the scheduler then spun in ADD_QUEUE)
        p1.enable_mes_info_ctx = 1;
        p1.cleaner_shader_fence_mc_addr = mesGpuAddress(sharedOff + 0x200, 0x1000, 8);
        res->hw_res_ok = sendFrame(&p1, offsetof(union MESAPI_SET_HW_RESOURCES_1, api_status) / 4);
        res->hw_res1_status = res->api_status;
    }

    mesPcSample(adev, 0, &res->p0_pc, &res->p0_pc10);
    res->step = 4;
    if (!res->hw_res_ok) {                                  // the scheduler did not answer SET_HW_RESOURCES: what it saw (HQD pointers, the ring head, the fence words)
        grbmSelect(adev, 3, 0, 0, 0);
        res->sched_rptr = RREG32_SOC15(RN_GC, 0, regCP_HQD_PQ_RPTR);
        res->sched_wptr = RREG32_SOC15(RN_GC, 0, regCP_HQD_PQ_WPTR_LO);
        res->sched_hqd[5] = RREG32_SOC15(RN_GC, 0, regCP_HQD_PQ_RPTR);
        res->sched_hqd[6] = RREG32_SOC15(RN_GC, 0, regCP_HQD_PQ_WPTR_LO);
        res->sched_hqd[4] = RREG32_SOC15(RN_GC, 0, regCP_HQD_PQ_DOORBELL_CONTROL);
        res->p0_pc_end = RREG32_SOC15(RN_GC, 0, regCP_MES_INSTR_PNTR);
        grbmSelect(adev, 0, 0, 0, 0);
        for (u32 i = 0; i < 4; i++) res->ring_head[i] = mesRd32(adev, schedOff + kRingAt + i * 4);
        res->ring_head[4] = mesRd32(adev, schedOff + 0x1000);          // rptr word
        res->ring_head[5] = mesRd32(adev, schedOff + 0x1008);          // wptr word
        res->ring_head[6] = mesRd32(adev, ringFenceOff);
        res->ring_head[7] = mesRd32(adev, apiStatusOff);
    }
    if (maxStep < 5 || !res->hw_res_ok) return;

    // step 5: map a legacy kernel compute queue (ME 1) through the scheduler (mes_v11_0_map_legacy_queue)
    if (progress) progress(ctx, 5);
    // Which MEC hardware queues are active right now (bit pipe * 8 + queue)? The map of a legacy queue starts with the HQD being free; a queue left
    // active by an earlier hand-programmed test would make the scheduler wait for it to drain (the event log shows its map operation started and never ended).
    for (u32 pipe = 0; pipe < 4; pipe++)
        for (u32 q = 0; q < 8; q++) {
            grbmSelect(adev, 1, pipe, 0, q);
            if (RREG32_SOC15(RN_GC, 0, regCP_HQD_ACTIVE) & 1u) res->hqd_active |= 1u << (pipe * 8 + q);
        }
    grbmSelect(adev, 0, 0, 0, 0);
    gMappedDoorbell = legDb;
    writeMesComputeMqd(adev, qOff, kKcqRingBytes, legDb, false);
    {
        // amdgpu_gfx_mes_enable_kcq: SET_RESOURCES on the KIQ ring with every queue in the mask comes before the legacy queue is mapped.
        // Dwords 4 and 5 are the cleaner shader address; RedNavi sends none (Linux's shader is not copied, and sending a one-instruction shader
        // changed nothing on the hardware, 2026-11-01).
        u32 pk[8];
        pk[0] = RN_PACKET3(0xA0u, 6);
        pk[1] = (0u << 0) | (0xau << 16) | (0u << 29);
        pk[2] = 0xffffffffu; pk[3] = 0xffffffffu; pk[4] = 0; pk[5] = 0; pk[6] = 0; pk[7] = 0;
        if (!mesRingSubmit(adev, kiqOff, kKiqRingBytes, 0xff, kKiqNop, kiqOff + 0x1008, kMesKiqDoorbell, &kiqWptr, pk, 8)) {
            res->workspace_error = static_cast<u32>(gMesMemoryError);
            return;
        }
        msleep(300);                                                      // no GRBM access while the KIQ handles it (see the step 3 comment)
        mesKiqRingTest(adev, kiqOff, &kiqWptr, &res->ktest[2], &res->ktest[3]);   // and after SET_RESOURCES, as amdgpu_gfx_mes_enable_kcq does
        grbmSelect(adev, 3, 1, 0, 0);
        res->kiq_rptr = RREG32_SOC15(RN_GC, 0, regCP_HQD_PQ_RPTR);       // 0x10 once both the MAP_QUEUES and the SET_RESOURCES are consumed
        grbmSelect(adev, 0, 0, 0, 0);
    }
    // The MQD must be 4 KB aligned and a full struct v11_compute_mqd (512 dwords, written and zeroed by writeComputeMqd above).
    {
        union MESAPI__ADD_QUEUE p;
        memset(&p, 0, sizeof(p));
        p.header.type = MES_API_TYPE_SCHEDULER;
        p.header.opcode = MES_SCH_API_ADD_QUEUE;
        p.header.dwsize = API_FRAME_SIZE_IN_DWORDS;
        p.pipe_id = qPipe;
        p.queue_id = qQueue;
        p.doorbell_offset = legDb;
        p.mqd_addr = computeQueue.mqd.gpu.value;
        p.wptr_addr = computeQueue.wptr.gpu.value;
        p.queue_type = MES_QUEUE_TYPE_COMPUTE;
        p.map_legacy_kq = 1;
        rn_gc_safe_mode(adev, 1);
        res->add_ok = sendFrame(&p, offsetof(union MESAPI__ADD_QUEUE, api_status) / 4);
        rn_gc_safe_mode(adev, 0);
    }
    // Find the active HQD carrying the legacy queue's doorbell.
    u32 foundPipe = qPipe, foundQueue = qQueue;
    for (u32 pipe = 0; pipe < 4 && !(res->q_active & 1u); pipe++)
        for (u32 q = 0; q < 8; q++) {
            grbmSelect(adev, 1, pipe, 0, q);
            const u32 act = RREG32_SOC15(RN_GC, 0, regCP_HQD_ACTIVE), db = RREG32_SOC15(RN_GC, 0, regCP_HQD_PQ_DOORBELL_CONTROL);
            if ((act & 1u) && ((db >> 2) & 0x3ffffffu) == gMappedDoorbell) {
                res->q_active = act; res->q_doorbell_ctl = db; foundPipe = pipe; foundQueue = q;
                break;
            }
        }
    grbmSelect(adev, 0, 0, 0, 0);
    // The ten registers of the queue the scheduler mapped, so that the firmware's version of our
    // MQD can be compared with the MQD: the ring base, the queue control, the doorbell and the two
    // address registers.
    grbmSelect(adev, 1, foundPipe, 0, foundQueue);
    res->q_hqd[0] = RREG32_SOC15(RN_GC, 0, regCP_HQD_PQ_BASE);
    res->q_hqd[1] = RREG32_SOC15(RN_GC, 0, regCP_HQD_PQ_BASE_HI);
    res->q_hqd[2] = RREG32_SOC15(RN_GC, 0, regCP_MQD_BASE_ADDR);
    res->q_hqd[3] = RREG32_SOC15(RN_GC, 0, regCP_HQD_PQ_CONTROL);
    res->q_hqd[4] = RREG32_SOC15(RN_GC, 0, regCP_HQD_PQ_DOORBELL_CONTROL);
    res->q_hqd[5] = RREG32_SOC15(RN_GC, 0, regCP_HQD_PQ_RPTR);
    res->q_hqd[6] = RREG32_SOC15(RN_GC, 0, regCP_HQD_PQ_WPTR_LO);
    res->q_hqd[7] = RREG32_SOC15(RN_GC, 0, regCP_HQD_ACTIVE);
    res->q_hqd[8] = RREG32_SOC15(RN_GC, 0, regCP_HQD_PQ_RPTR_REPORT_ADDR);
    res->q_hqd[9] = RREG32_SOC15(RN_GC, 0, regCP_HQD_PQ_WPTR_POLL_ADDR);
    grbmSelect(adev, 0, 0, 0, 0);
    res->q_pipe = foundPipe; res->q_queue = foundQueue;
    res->fault_status = RREG32_SOC15(RN_GC, 0, regGCVM_L2_PROTECTION_FAULT_STATUS);
    res->fault_addr[0] = RREG32_SOC15(RN_GC, 0, regGCVM_L2_PROTECTION_FAULT_ADDR_LO32);   // the address that faulted, with the status above
    res->fault_addr[1] = RREG32_SOC15(RN_GC, 0, regGCVM_L2_PROTECTION_FAULT_ADDR_HI32);
    res->ring_fence_late = mesRd32(adev, ringFenceOff);
    res->rlc_sched = RREG32_SOC15(RN_GC, 0, regRLC_CP_SCHEDULERS);              // again, after the KIQ setting: Linux 0x000030e8
    res->cp_me_cntl = RREG32_SOC15(RN_GC, 0, regCP_ME_CNTL);
    res->api_status = mesRd32(adev, apiStatusOff);
    grbmSelect(adev, 3, 0, 0, 0);
    res->sched_version = RREG32_SOC15(RN_GC, 0, regCP_MES_GP3_LO);
    res->mepc = RREG32_SOC15(RN_GC, 0, regCP_MES_MEPC_LO);
    res->mcause = RREG32_SOC15(RN_GC, 0, regCP_MES_MCAUSE_LO);
    res->p0_pc_end = RREG32_SOC15(RN_GC, 0, regCP_MES_INSTR_PNTR);
    res->sched_rptr = RREG32_SOC15(RN_GC, 0, regCP_HQD_PQ_RPTR);
    res->sched_wptr = RREG32_SOC15(RN_GC, 0, regCP_HQD_PQ_WPTR_LO);
    grbmSelect(adev, 3, 1, 0, 0);
    res->kiq_version = RREG32_SOC15(RN_GC, 0, regCP_MES_GP3_LO);
    grbmSelect(adev, 0, 0, 0, 0);
    res->step = 5;
    if ((res->q_active & 1u) || res->add_ok) { gMapped = true; gMappedUsesMes = true; gMappedRingOff = qOff; gMappedWptr = 0; gMappedRingAt = kRingAt; gMappedRingBytes = kKcqRingBytes; gMappedPipe = foundPipe; gMappedQueue = foundQueue; }   // later rn_compute_submit_ib calls use this queue
    if (gMappedUsesMes) gMesCtx = {true, schedOff, qOff, ringFenceOff, apiStatusOff, schedWptr, kiqWptr, seq, legDb, foundPipe, foundQueue, res->sched_version, res->sched_rptr};
}

void rn_mes_start(struct rn_device *adev, const rn_mes::Workspace &workspace,
                  const struct rn_gmc *gmc, const u32 start[4], u32 maxStep,
                  void (*progress)(void *, u32), void *ctx,
                  struct rn_mes_result *res) {
    mesStart(adev, workspace, gmc, start, maxStep, progress, ctx, res, false);
}

// The dispatch, on its own: the diagnostic shader in the workspace writes one
// dword into the buffer the caller names, and the fence the GPU writes says
// it is done. The boot path and the user client's request path run the same
// code, so a buffer of a program goes through exactly what the boot-time
// buffer went through. Returns RN_NAVI33_COMPUTE_OK or the reason.
u32 rn_navi33_run_marker(struct rn_device *adev, const rn_mes::Workspace &workspace,
                         u64 out_gpu_va, void *out_cpu, struct rn_navi33_compute_result *result) {
    if (!adev || !result || !out_cpu || !out_gpu_va) return RN_NAVI33_COMPUTE_BAD_WORKSPACE;
    if (workspace.backing != rn_mes::Backing::Host || !workspace.cpuBase ||
        !workspace.gpuBase.value) return RN_NAVI33_COMPUTE_BAD_WORKSPACE;
    constexpr u64 shaderOff = 0xb0000u, ibOff = 0xb1000u, fenceOff = 0xb2000u;
    const u64 shaderVa = workspace.gpuBase.value + shaderOff;
    const u64 ibVa = workspace.gpuBase.value + ibOff;
    const u64 fenceVa = workspace.gpuBase.value + fenceOff;
    // This is the existing GFX11 diagnostic shader, not vendor firmware:
    // one active lane stores 0x600dc0de, waits for the store, then ends.
    const u32 code[] = {
        0xbe8000ffu, lower_32_bits(out_gpu_va),
        0xbe8100ffu, upper_32_bits(out_gpu_va),
        0x7e020280u, 0x7e0402ffu, 0x600dc0deu,
        0xdc6a0000u, 0x00000201u, 0xbc7c0000u, 0xbfb00000u
    };
    volatile u32 *const shader = reinterpret_cast<volatile u32 *>(workspace.cpuBase + shaderOff);
    volatile u32 *const ib = reinterpret_cast<volatile u32 *>(workspace.cpuBase + ibOff);
    volatile u32 *const fence = reinterpret_cast<volatile u32 *>(workspace.cpuBase + fenceOff);
    volatile u32 *const output = reinterpret_cast<volatile u32 *>(out_cpu);
    for (u32 i = 0; i < sizeof(code) / sizeof(code[0]); ++i) shader[i] = code[i];
    for (u32 i = sizeof(code) / sizeof(code[0]); i < 64u; ++i) shader[i] = 0xbf9f0000u;
    u32 packet[64];
    const u32 dwords = rn_build_dispatch_ib(adev, packet, shaderVa);
    for (u32 i = 0; i < dwords; ++i) ib[i] = packet[i];
    *output = 0xdead0000u;
    *fence = 0x0badf00du;
    result->output_before = *output;
    result->fence_before = *fence;
    __sync_synchronize();
    result->submit_rc = rn_compute_submit_ib(adev, workspace.gpuBase.value,
        rn_mes::kComputeBlock, rn_mes::kComputeRingBytes,
        ibVa, dwords, fenceVa, 0xf00df00du, 0u);
    if (result->submit_rc) return RN_NAVI33_COMPUTE_SUBMIT_FAILED;
    result->step = 4;
    // Poll only retained CPU memory while MES programs its HQDs; repeated
    // GRBM_GFX_CNTL selection can redirect the firmware's register writes.
    for (u32 i = 0; i < 2000u; ++i) {
        __atomic_thread_fence(__ATOMIC_ACQUIRE);
        result->fence = *fence;
        ++result->polls;
        if (result->fence == 0xf00df00du) break;
        msleep(1);
    }
    __atomic_thread_fence(__ATOMIC_ACQUIRE);
    result->output = *output;
    result->fault_status = RREG32_SOC15(RN_GC, 0, regGCVM_L2_PROTECTION_FAULT_STATUS);
    result->fault_addr_lo = RREG32_SOC15(RN_GC, 0, regGCVM_L2_PROTECTION_FAULT_ADDR_LO32);
    result->fault_addr_hi = RREG32_SOC15(RN_GC, 0, regGCVM_L2_PROTECTION_FAULT_ADDR_HI32);
    if (result->fence != 0xf00df00du) return RN_NAVI33_COMPUTE_FENCE_TIMEOUT;
    if (result->output != 0x600dc0deu || result->output_before != 0xdead0000u ||
        result->fence_before != 0x0badf00du || result->fault_status != 0u)
        return RN_NAVI33_COMPUTE_OUTPUT_MISMATCH;
    return RN_NAVI33_COMPUTE_OK;
}

// The reset of the compute queue on Navi 33.
//
// The queue belongs to the MES: the scheduler maps it (ADD_QUEUE) and takes it
// away again (REMOVE_QUEUE). A reset is the mapping of the bring-up without
// the rest of the bring-up: the queue is removed from the scheduler, the
// software ring is emptied and its two pointers are put back to zero, the MQD
// is written again, the KIQ is told about the queues again and the queue is
// mapped again. The host side starts at the beginning of the ring again.
//
// What it cannot do is recover a queue that is stuck in the hardware: the
// scheduler is asked to take the queue away, and if it does not answer, the
// reset fails and says so.
u32 rn_navi33_mes_reset(struct rn_device *adev, const rn_mes::Workspace &workspace,
                        struct rn_navi33_mes_reset_result *result) {
    if (!adev || !result) return RN_NAVI33_COMPUTE_BAD_WORKSPACE;
    memset(result, 0, sizeof(*result));
    result->error = RN_NAVI33_COMPUTE_NOT_READY;
    if (adev->gfxhub_variant != RN_GFXHUB_NAVI33_V3_0) {
        result->error = RN_NAVI33_COMPUTE_WRONG_ASIC;
        return result->error;
    }
    if (!gMappedUsesMes || !gMesCtx.valid || !gDoorbellBase ||
        gMesMemoryError != rn_mes::Error::Ok || !gMesMemory.valid()) {
        result->error = RN_NAVI33_COMPUTE_NOT_READY;
        return result->error;
    }
    // The same workspace the bring-up used: the MQD and the ring of the queue
    // are in it, and the scheduler knows those addresses.
    if (workspace.backing != rn_mes::Backing::Host || !workspace.cpuBase ||
        workspace.gpuBase.value != gMesMemory.gpuBase.value) {
        result->error = RN_NAVI33_COMPUTE_BAD_WORKSPACE;
        return result->error;
    }
    const u64 qOff = gMesCtx.qOff;
    u32 apiStatus = 0;

    // 1. the scheduler takes the queue away (MES_SCH_API_REMOVE_QUEUE, what
    //    amdgpu_mes_stop_queue sends).
    {
        union MESAPI__REMOVE_QUEUE rq;
        memset(&rq, 0, sizeof(rq));
        rq.header.type = MES_API_TYPE_SCHEDULER;
        rq.header.opcode = MES_SCH_API_REMOVE_QUEUE;
        rq.header.dwsize = API_FRAME_SIZE_IN_DWORDS;
        rq.pipe_id = gMesCtx.pipe;
        rq.queue_id = gMesCtx.queue;
        rq.queue_type = MES_QUEUE_TYPE_COMPUTE;
        rq.doorbell_offset = gMesCtx.doorbell;
        rq.unmap_legacy_queue = 1;
        result->remove_ok = mesSendLate(adev, &rq,
            offsetof(union MESAPI__REMOVE_QUEUE, api_status) / 4, &apiStatus) ? 1u : 0u;
        result->remove_status = apiStatus;
    }
    result->step = 1;
    if (!result->remove_ok) {
        result->error = RN_NAVI33_COMPUTE_REMOVE_FAILED;
        return result->error;
    }

    // 2. the MQD again: the scheduler reads it when it maps the queue. The
    //    same write empties the software ring and puts its two pointers back
    //    to zero (writeComputeMqdImage), so the queue ends up exactly as it
    //    was after the bring-up: without that the GPU would run the packets
    //    of the round before again, because the ring starts at zero.
    if (!writeMesComputeMqd(adev, qOff, kKcqRingBytes, gMesCtx.doorbell, false)) {
        result->error = RN_NAVI33_COMPUTE_BAD_WORKSPACE;
        return result->error;
    }
    gMappedWptr = 0;
    result->step = 2;

    // 3. the KIQ is told about the queues again, as amdgpu_gfx_mes_enable_kcq
    //    does before it maps the legacy queue. The KIQ ring is written where
    //    the bring-up left it.
    {
        u64 kiqWptr = gMesCtx.kiqWptr;
        u32 pk[8];
        pk[0] = RN_PACKET3(0xA0u, 6);
        pk[1] = (0u << 0) | (0xau << 16) | (0u << 29);
        pk[2] = 0xffffffffu; pk[3] = 0xffffffffu; pk[4] = 0; pk[5] = 0; pk[6] = 0; pk[7] = 0;
        if (!mesRingSubmit(adev, rn_mes::kKiqBlock, kKiqRingBytes, 0xff, kKiqNop,
                           rn_mes::kKiqBlock + 0x1008, kMesKiqDoorbell, &kiqWptr, pk, 8)) {
            result->error = RN_NAVI33_COMPUTE_SUBMIT_FAILED;
            return result->error;
        }
        gMesCtx.kiqWptr = kiqWptr;
        msleep(300);                                  // no GRBM access while the KIQ handles it (see the step 3 comment in mesStart)
    }
    result->step = 3;

    // 4. map it again.
    {
        union MESAPI__ADD_QUEUE aq;
        memset(&aq, 0, sizeof(aq));
        aq.header.type = MES_API_TYPE_SCHEDULER;
        aq.header.opcode = MES_SCH_API_ADD_QUEUE;
        aq.header.dwsize = API_FRAME_SIZE_IN_DWORDS;
        aq.pipe_id = gMesCtx.pipe;
        aq.queue_id = gMesCtx.queue;
        aq.doorbell_offset = gMesCtx.doorbell;
        aq.mqd_addr = mesGpuAddress(qOff + rn_mes::kMqdAt, rn_mes::kMqdBytes, 4096);
        aq.wptr_addr = mesGpuAddress(qOff + rn_mes::kWptrAt, 8, 8);
        aq.queue_type = MES_QUEUE_TYPE_COMPUTE;
        aq.map_legacy_kq = 1;
        rn_gc_safe_mode(adev, 1);
        result->add_ok = mesSendLate(adev, &aq,
            offsetof(union MESAPI__ADD_QUEUE, api_status) / 4, &apiStatus) ? 1u : 0u;
        rn_gc_safe_mode(adev, 0);
        result->add_status = apiStatus;
    }
    result->step = 4;
    if (!result->add_ok) {
        result->error = RN_NAVI33_COMPUTE_MAP_FAILED;
        return result->error;
    }

    // 5. the HQD that carries the queue: the scheduler may have picked
    //    another one, so it is looked for again.
    u32 foundPipe = gMesCtx.pipe, foundQueue = gMesCtx.queue;
    for (u32 pipe = 0; pipe < 4 && !(result->q_active & 1u); pipe++)
        for (u32 q = 0; q < 8; q++) {
            grbmSelect(adev, 1, pipe, 0, q);
            const u32 act = RREG32_SOC15(RN_GC, 0, regCP_HQD_ACTIVE);
            const u32 db = RREG32_SOC15(RN_GC, 0, regCP_HQD_PQ_DOORBELL_CONTROL);
            if ((act & 1u) && ((db >> 2) & 0x3ffffffu) == gMesCtx.doorbell) {
                result->q_active = act;
                result->q_doorbell_ctl = db;
                foundPipe = pipe;
                foundQueue = q;
                break;
            }
        }
    grbmSelect(adev, 0, 0, 0, 0);
    result->q_pipe = foundPipe;
    result->q_queue = foundQueue;
    result->step = 5;
    if (!(result->q_active & 1u)) {
        result->error = RN_NAVI33_COMPUTE_MAP_FAILED;
        return result->error;
    }
    gMappedPipe = foundPipe;
    gMappedQueue = foundQueue;
    gMesCtx.pipe = foundPipe;
    gMesCtx.queue = foundQueue;
    gMappedWptr = 0;
    result->ring_wptr = mesRd32(adev, qOff + rn_mes::kWptrAt);
    result->ring_rptr = mesRd32(adev, qOff + rn_mes::kRptrAt);
    result->fault_status = RREG32_SOC15(RN_GC, 0, regGCVM_L2_PROTECTION_FAULT_STATUS);
    result->error = RN_NAVI33_COMPUTE_OK;
    return RN_NAVI33_COMPUTE_OK;
}

void rn_navi33_native_compute(struct rn_device *adev,
    const rn_mes::Workspace &workspace, const struct rn_gmc *gmc,
    const struct rn_navi33_compute_boot *boot, u32 maxMesStep,
    u64 out_gpu_va, void *out_cpu,
    void (*progress)(void *, u32), void *ctx,
    struct rn_navi33_compute_result *result) {
    if (!result) return;
    memset(result, 0, sizeof(*result));
    result->error = RN_NAVI33_COMPUTE_WRONG_ASIC;
    result->submit_rc = -ENODEV;
    if (!adev || !gmc || !boot ||
        adev->gfxhub_variant != RN_GFXHUB_NAVI33_V3_0 ||
        boot->pci_device != 0x7480u ||
        boot->gc_major != 11u || boot->gc_minor != 0u || boot->gc_revision != 2u ||
        boot->mp1_major != 13u || boot->mp1_minor != 0u || boot->mp1_revision != 7u)
        return;
    result->error = RN_NAVI33_COMPUTE_NOT_READY;
    if (!boot->firmware_accepted || !boot->smu_verified ||
        !boot->rlc_autoload_accepted || !boot->vmid0_ready ||
        !boot->host_window_owned || !boot->gfxoff_disabled ||
        boot->cp_stat != 0u || !(boot->rlc_bootload_status & 0x80000000u) ||
        boot->rlc_bootload_status == 0xffffffffu || maxMesStep > 5u)
        return;
    const u32 cpLo[] = {boot->cp_start.pfp_lo, boot->cp_start.me_lo,
                       boot->cp_start.mec_lo};
    const u32 cpHi[] = {boot->cp_start.pfp_hi, boot->cp_start.me_hi,
                       boot->cp_start.mec_hi};
    result->error = RN_NAVI33_COMPUTE_BAD_PC;
    for (u32 i = 0; i < 3; ++i)
        if ((!cpLo[i] && !cpHi[i]) || (cpLo[i] & 3u)) return;
    for (u32 i = 0; i < 2; ++i)
        if ((!boot->mes_start[i * 2] && !boot->mes_start[i * 2 + 1]) ||
            (boot->mes_start[i * 2] & 3u)) return;

    result->error = RN_NAVI33_COMPUTE_BAD_WORKSPACE;
    if (workspace.backing != rn_mes::Backing::Host ||
        workspace.bytes < 0xb4000u ||
        rn_mes::validateLayout(workspace, rn_mes::kGraphicsBlockDriver) != rn_mes::Error::Ok ||
        workspace.gpuBase.value < gmc->gart_start ||
        gmc->gart_end < workspace.gpuBase.value ||
        workspace.bytes - 1u > gmc->gart_end - workspace.gpuBase.value ||
        !out_gpu_va || !out_cpu || out_gpu_va < gmc->gart_start ||
        gmc->gart_end < out_gpu_va)
        return;
    result->error = RN_NAVI33_COMPUTE_NO_DOORBELL;
    if (!gDoorbellBase || !gSubmitLock || !gFlushLock) return;
    result->error = RN_NAVI33_COMPUTE_ALREADY_STARTED;
    if (gMesMemory.backing != rn_mes::Backing::None) return;
    // The owner already serialized this initialization window. Consume a
    // second image-wide slot before reading or changing live GC state; no
    // same-image retry may reset processors after a partial MES startup.
    static u32 attempted = 0;
    u32 expected = 0;
    if (!__atomic_compare_exchange_n(&attempted, &expected, 1u, false,
                                    __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) return;
    result->step = 1;
    result->cp_stat_before = RREG32_SOC15(RN_GC, 0, regCP_STAT);
    result->rlc_bootload_before = RREG32_SOC15(RN_GC, 0, regRLC_RLCS_BOOTLOAD_STATUS);
    result->error = RN_NAVI33_COMPUTE_RLC_CHANGED;
    // The RLC has to be the one that was observed at checkpoint 4. The status of
    // the command processor is not a precondition: the firmware starts it, and a
    // driver written invalidation request can leave it busy for good.
    if (result->rlc_bootload_before == 0xffffffffu ||
        !(result->rlc_bootload_before & 0x80000000u)) return;

    // The entry points of the three RS64 processors. Linux programs them in the
    // PSP load path as well: gfx_v11_0_gfx_init calls gfx_v11_0_config_gfx_rs64
    // when the load type is AMDGPU_FW_LOAD_PSP and rs64_enable is set, so the
    // firmware does not do it. The card agrees: the PFP and the ME program
    // counter read their reset default of 0 and the MEC reads its reset default
    // of 0x800. The values are read back before the write so that a card that
    // already had them can be told apart from one that did not. The MEC is read
    // from the instance that Linux writes it to (instance 1).
    grbmSelect(adev, 0, 0, 0, 0);
    result->rs64_pfp_lo = RREG32_SOC15(RN_GC, 0, regCP_PFP_PRGRM_CNTR_START);
    result->rs64_pfp_hi = RREG32_SOC15(RN_GC, 0, regCP_PFP_PRGRM_CNTR_START_HI);
    result->rs64_me_lo = RREG32_SOC15(RN_GC, 0, regCP_ME_PRGRM_CNTR_START);
    result->rs64_me_hi = RREG32_SOC15(RN_GC, 0, regCP_ME_PRGRM_CNTR_START_HI);
    grbmSelect(adev, 1, 0, 0, 0);
    result->rs64_mec_lo = RREG32_SOC15(RN_GC, 0, regCP_MEC_RS64_PRGRM_CNTR_START);
    result->rs64_mec_hi = RREG32_SOC15(RN_GC, 0, regCP_MEC_RS64_PRGRM_CNTR_START_HI);
    grbmSelect(adev, 0, 0, 0, 0);
    // A register that still holds its reset default was never programmed. The
    // MEC default is 0x800 and not 0, so a test against zero would have taken a
    // card without entry points for one that had them.
    const bool rs64Empty =
        result->rs64_pfp_lo == regCP_PFP_PRGRM_CNTR_START_DEFAULT &&
        result->rs64_pfp_hi == regCP_PFP_PRGRM_CNTR_START_HI_DEFAULT &&
        result->rs64_me_lo == regCP_ME_PRGRM_CNTR_START_DEFAULT &&
        result->rs64_me_hi == regCP_ME_PRGRM_CNTR_START_HI_DEFAULT &&
        result->rs64_mec_lo == regCP_MEC_RS64_PRGRM_CNTR_START_DEFAULT &&
        result->rs64_mec_hi == regCP_MEC_RS64_PRGRM_CNTR_START_HI_DEFAULT;
    result->rs64_previously_programmed = rs64Empty ? 0u : 1u;

    if (progress) progress(ctx, 0); // GC setup, before MES checkpoint 1
    // The driver programs the entry points, the way Linux does in the PSP load
    // path. The addresses come from the firmware headers the PSP loaded, never
    // from a value this driver invented.
    configureCpRs64(adev, &boot->cp_start);
    result->rs64_programmed = 1;
    {
        grbmSelect(adev, 0, 0, 0, 0);
        const u32 pfpLo = RREG32_SOC15(RN_GC, 0, regCP_PFP_PRGRM_CNTR_START);
        const u32 pfpHi = RREG32_SOC15(RN_GC, 0, regCP_PFP_PRGRM_CNTR_START_HI);
        const u32 meLo = RREG32_SOC15(RN_GC, 0, regCP_ME_PRGRM_CNTR_START);
        const u32 meHi = RREG32_SOC15(RN_GC, 0, regCP_ME_PRGRM_CNTR_START_HI);
        grbmSelect(adev, 1, 0, 0, 0);
        const u32 mecLo = RREG32_SOC15(RN_GC, 0, regCP_MEC_RS64_PRGRM_CNTR_START);
        const u32 mecHi = RREG32_SOC15(RN_GC, 0, regCP_MEC_RS64_PRGRM_CNTR_START_HI);
        grbmSelect(adev, 0, 0, 0, 0);
        result->rs64_write_ok =
            (pfpLo == ((boot->cp_start.pfp_hi << 30) | (boot->cp_start.pfp_lo >> 2)) &&
             pfpHi == (boot->cp_start.pfp_hi >> 2) &&
             meLo == ((boot->cp_start.me_hi << 30) | (boot->cp_start.me_lo >> 2)) &&
             meHi == (boot->cp_start.me_hi >> 2) &&
             mecLo == ((boot->cp_start.mec_lo >> 2) | (boot->cp_start.mec_hi << 30)) &&
             mecHi == (boot->cp_start.mec_hi >> 2)) ? 1u : 0u;
    }
    rn_gfx_constants_init(adev);
    result->cp_stat_after = RREG32_SOC15(RN_GC, 0, regCP_STAT);
    result->mec_control = RREG32_SOC15(RN_GC, 0, regCP_MEC_RS64_CNTL);
    // The command processor can start now that it has an entry point. It is
    // watched for a short while, so that a processor that starts and stays
    // busy can be told apart from one that faults right away.
    {
        const u64 startNs = rn_now_ns();
        const u64 windowNs = 50ull * 1000000ull;
        while (rn_now_ns() - startNs < windowNs) {
            const u32 stat = RREG32_SOC15(RN_GC, 0, regCP_STAT);
            if (stat != 0u) ++result->cp_busy_polls;
            result->cp_stat_final = stat;
            udelay(100);
        }
    }
    result->fault_status = RREG32_SOC15(RN_GC, 0, regGCVM_L2_PROTECTION_FAULT_STATUS);
    result->fault_addr_lo = RREG32_SOC15(RN_GC, 0, regGCVM_L2_PROTECTION_FAULT_ADDR_LO32);
    result->fault_addr_hi = RREG32_SOC15(RN_GC, 0, regGCVM_L2_PROTECTION_FAULT_ADDR_HI32);
    result->step = 2;
    result->error = RN_NAVI33_COMPUTE_OK;
    if (!maxMesStep) return;
    mesStart(adev, workspace, gmc, boot->mes_start, maxMesStep,
             progress, ctx, &result->mes, true);
    result->error = RN_NAVI33_COMPUTE_MES_FAILED;
    if (result->mes.workspace_error != 0u || result->mes.step != maxMesStep ||
        result->mes.fw_ver0 == 0xffffffffu || result->mes.fw_ver1 == 0xffffffffu ||
        (result->mes.fw_ver0 & 0xfffu) < 0x47u ||
        (maxMesStep >= 2u && !(result->mes.kiq_active & 1u)) ||
        (maxMesStep >= 3u && !(result->mes.sched_active & 1u)) ||
        (maxMesStep >= 4u && !result->mes.hw_res_ok))
        return;
    if (maxMesStep < 5u) {
        result->error = RN_NAVI33_COMPUTE_OK;
        return;
    }
    if (!result->mes.hw_res_ok || !result->mes.add_ok ||
        !(result->mes.q_active & 1u) || !gMappedUsesMes || !gMesCtx.valid)
        return;
    result->step = 3;
    if (progress) progress(ctx, 6); // actual shader dispatch
    result->error = rn_navi33_run_marker(adev, workspace, out_gpu_va, out_cpu, result);
    if (result->error != RN_NAVI33_COMPUTE_OK) return;
    result->step = 5;
    result->verified = 1;
}

// Gets a hung legacy compute queue going again, the way Linux resets a kernel compute queue through the MES (gfx_v11_0_reset_kcq, mes_v11_0_reset_queue_mmio,
// amdgpu_gfx_mes_reset_queue_start): dequeue the hardware queue and reset its waves, have the MES remove it (REMOVE_QUEUE with unmap_legacy_queue and remove_queue_after_reset),
// put the MQD and the ring back as they were at boot and have the MES map it again (ADD_QUEUE with map_legacy_kq). Everything that was in the ring or running is lost. Returns 0, or
// -ENODEV (no mapped queue), -EIO with info[0] the step that failed: 1 the hardware queue did not go inactive, 2 REMOVE_QUEUE, 3 ADD_QUEUE, 4 the queue is not active afterwards, 5 it is mapped but takes no work (a second pass resets the MEC pipe first; info[2] then holds the first pass's failure, 5).
// After a bad access of the command processor itself (an IB that cannot be fetched) the dequeue and the MES frames can all succeed and the compute pipe still does not run
// anything: Linux then resets the MEC pipe (mes_v11_0_reset_compute_pipe_mmio). The pipe is held in reset, the hardware queues on it are cleared, and the pipe goes back
// to the start of its firmware; every queue on it is lost, here the one MES mapped.
static void mecPipeReset(struct rn_device *adev, u32 pipe) {
    u32 hold = RREG32_SOC15(RN_GC, 0, regCP_MEC_RS64_CNTL);
    const u32 release = REG_SET_FIELD(hold, CP_MEC_RS64_CNTL, MEC_PIPE0_RESET, 0);
    hold = REG_SET_FIELD(hold, CP_MEC_RS64_CNTL, MEC_PIPE0_RESET, 1);          // pipe 0 is the only one RedNavi maps a queue on
    (void)pipe;
    WREG32_SOC15(RN_GC, 0, regCP_MEC_RS64_CNTL, hold);
    for (u32 q = 0; q < 8; q++) {
        grbmSelect(adev, 1, 0, 0, q);
        WREG32_SOC15(RN_GC, 0, regCP_HQD_ACTIVE, 0);
        WREG32_SOC15(RN_GC, 0, regCP_HQD_DEQUEUE_REQUEST, 0);
    }
    grbmSelect(adev, 0, 0, 0, 0);
    WREG32_SOC15(RN_GC, 0, regCP_MEC_RS64_CNTL, release);
    msleep(5);
}

// Does the mapped queue run what it is given? A two-dword NOP into the ring and the read pointer word must follow the write pointer (the ring was just rebuilt, write pointer 0).
static bool mappedQueueAlive(struct rn_device *adev) {
    if (!gMesCtx.valid || !gMappedUsesMes || !gMappedRingBytes || !gDoorbellBase ||
        !gMesMemory.valid() || gMesMemoryError != rn_mes::Error::Ok) return false;
    const u32 mmask = gMappedRingBytes / 4 - 1;
    const u64 data = gMesCtx.qOff + gMappedRingAt, wptrOff = gMesCtx.qOff + 0x1008;
    const u32 w = gMappedWptr;
    mesWr32(adev, data + ((w) & mmask) * 4, RN_PACKET3(RN_PACKET3_NOP, 0));
    mesWr32(adev, data + ((w + 1) & mmask) * 4, 0);
    mesWr32(adev, wptrOff, w + 2); mesWr32(adev, wptrOff + 4, 0);
    (void)mesRd32(adev, data + ((w + 1) & mmask) * 4);
    if (gMesMemoryError != rn_mes::Error::Ok) return false;
    __sync_synchronize();
    rn_hdp_flush(adev);
    *reinterpret_cast<volatile u64 *>(gDoorbellBase + gMappedDoorbell * 4) = w + 2;
    gMappedWptr = w + 2;
    for (int i = 0; i < 100; i++) {
        const u32 rptr = mesRd32(adev, gMesCtx.qOff + 0x1000);
        if (gMesMemoryError != rn_mes::Error::Ok) return false;
        if (rptr == ((w + 2) & mmask)) return true;
        msleep(1);
    }
    return false;
}

static int queueResetPassLocked(struct rn_device *adev, u32 info[4], bool pipeReset) {
    int rc = -EIO;
    rn_gc_safe_mode(adev, 1);
    if (pipeReset) mecPipeReset(adev, gMesCtx.pipe);
    grbmSelect(adev, 1, gMesCtx.pipe, 0, gMesCtx.queue);
    WREG32_SOC15(RN_GC, 0, regCP_HQD_DEQUEUE_REQUEST, 2);
    WREG32_SOC15(RN_GC, 0, regSPI_COMPUTE_QUEUE_RESET, 1);
    bool inactive = false;
    for (int i = 0; i < 100000; i++) {                                       // up to ~100 ms, as adev->usec_timeout
        if (!(RREG32_SOC15(RN_GC, 0, regCP_HQD_ACTIVE) & 1u)) { inactive = true; break; }
        udelay(1);
    }
    info[1] = RREG32_SOC15(RN_GC, 0, regCP_HQD_ACTIVE);
    grbmSelect(adev, 0, 0, 0, 0);
    if (!inactive) { info[0] = 1; goto out; }
    {
        union MESAPI__REMOVE_QUEUE r;
        memset(&r, 0, sizeof(r));
        r.header.type = MES_API_TYPE_SCHEDULER;
        r.header.opcode = MES_SCH_API_REMOVE_QUEUE;
        r.header.dwsize = API_FRAME_SIZE_IN_DWORDS;
        r.doorbell_offset = gMesCtx.doorbell;
        r.gang_context_addr = 0;
        r.pipe_id = gMesCtx.pipe;
        r.queue_id = gMesCtx.queue;
        r.unmap_legacy_queue = 1;
        r.queue_type = MES_QUEUE_TYPE_COMPUTE;
        if ((gMesCtx.schedVersion & 0xfffu) >= 0x60) r.remove_queue_after_reset = 1;
        u32 st = 0;
        if (!mesSendLate(adev, &r, offsetof(union MESAPI__REMOVE_QUEUE, api_status) / 4, &st)) { info[0] = 2; info[2] = st; goto out; }
    }
    // amdgpu_gfx_mqd_reset_restore: the MQD as it was built at boot, the ring empty, the read and write words back at 0
    writeMesComputeMqd(adev, gMesCtx.qOff, kKcqRingBytes, gMesCtx.doorbell, false);
    for (u32 o = 0; o < kKcqRingBytes; o += 4) mesWr32(adev, gMesCtx.qOff + kRingAt + o, 0);
    for (u32 o = 0; o < 16; o += 4) mesWr32(adev, gMesCtx.qOff + 0x1000 + o, 0);
    gMappedWptr = 0;
    {
        union MESAPI__ADD_QUEUE p;
        memset(&p, 0, sizeof(p));
        p.header.type = MES_API_TYPE_SCHEDULER;
        p.header.opcode = MES_SCH_API_ADD_QUEUE;
        p.header.dwsize = API_FRAME_SIZE_IN_DWORDS;
        p.pipe_id = gMesCtx.pipe;
        p.queue_id = gMesCtx.queue;
        p.doorbell_offset = gMesCtx.doorbell;
        p.mqd_addr = mesGpuAddress(gMesCtx.qOff + 0x2000, 2048, 4096);
        p.wptr_addr = mesGpuAddress(gMesCtx.qOff + 0x1008, 8, 8);
        p.queue_type = MES_QUEUE_TYPE_COMPUTE;
        p.map_legacy_kq = 1;
        u32 st = 0;
        if (!mesSendLate(adev, &p, offsetof(union MESAPI__ADD_QUEUE, api_status) / 4, &st)) { info[0] = 3; info[2] = st; goto out; }
    }
    grbmSelect(adev, 1, gMesCtx.pipe, 0, gMesCtx.queue);
    info[3] = RREG32_SOC15(RN_GC, 0, regCP_HQD_ACTIVE);
    grbmSelect(adev, 0, 0, 0, 0);
    if (!(info[3] & 1u)) { info[0] = 4; goto out; }
    // Restore the compute EOP buffer and fetcher state wiped by writeMesComputeMqd().
    if (gNavi33IrqOwned && gNavi33EopVa && gNavi33EopCpu && gNavi33EopBytes >= 8u) {
        struct rn_navi33_irq_result eopRe {};
        (void)rn_navi33_irq_eop_arm(adev, gNavi33EopVa, gNavi33EopCpu, gNavi33EopBytes, &eopRe);
    }
    if (!mappedQueueAlive(adev)) { info[0] = 5; goto out; }                // mapped and active, and still does not take work
    rc = 0;
out:
    rn_gc_safe_mode(adev, 0);
    return rc;
}

static int rn_compute_queue_reset_locked(struct rn_device *adev, u32 info[4]) {
    memset(info, 0, 4 * sizeof(u32));
    if (!gMesCtx.valid || !gMapped || !gMappedUsesMes || !gMesMemory.valid() || gMesMemoryError != rn_mes::Error::Ok) return -ENODEV;
    int rc = queueResetPassLocked(adev, info, false);
    if (rc != 0 && info[0] == 5) {                                          // the queue is back but the pipe does not run it: reset the pipe and map again
        u32 first[4];
        memcpy(first, info, sizeof(first));
        rc = queueResetPassLocked(adev, info, true);
        info[2] = first[0];                                                 // the failure of the first pass is kept for the caller to see
        if (rc == 0) info[0] = 0;
    }
    return rc;
}

int rn_compute_queue_reset(struct rn_device *adev, u32 info[4]) {
    if (gSubmitLock) IOLockLock(gSubmitLock);                                // no submit while the ring and the wptr are rebuilt
    const int rc = rn_compute_queue_reset_locked(adev, info);
    if (gSubmitLock) IOLockUnlock(gSubmitLock);
    return rc;
}

void rn_kiq_map_compute(struct rn_device *adev, u64 vaBase, u64 kiqOff, u64 queueOff, u32 maxStep, void (*progress)(void *, u32),
                        void *progressCtx, bool rlcSched, u32 kiqPipe, u32 kiqQueue, struct rn_kiq_result *res) {
    memset(res, 0, sizeof(*res));
    const u32 kiqMe = 1, kiqDoorbellDword = 0;
    const u32 qMe = 1, qPipe = 0, qQueue = 3;
    const u32 ringBytes = 4096;

    // gfx_v11_0_kiq_setting: tell the RLC which queue is the KIQ
    if (progress) progress(progressCtx, 1);
    // Writing this register hung the machine (step 1 alone, 2026-10-30), so it is skipped unless rlcSched is set.
    u32 tmp;
    if (rlcSched) {
        tmp = RREG32_SOC15(RN_GC, 0, regRLC_CP_SCHEDULERS);
        tmp &= 0xffffff00u;
        tmp |= (kiqMe << 5) | (kiqPipe << 3) | kiqQueue;
        WREG32_SOC15(RN_GC, 0, regRLC_CP_SCHEDULERS, tmp | 0x80);
    }
    res->step = 1;
    if (maxStep < 2) return;

    // the KIQ itself: MQD image, then the registers
    if (progress) progress(progressCtx, 2);
    writeComputeMqd(adev, vaBase, kiqOff, ringBytes, kiqOff + 0x2000, kiqOff + 0x4000, kiqDoorbellDword);
    grbmSelect(adev, kiqMe, kiqPipe, 0, kiqQueue);
    programHqdFromMqd(adev, vaBase, kiqOff, ringBytes, kiqOff + 0x2000, kiqOff + 0x4000, kiqDoorbellDword);
    grbmSelect(adev, 0, 0, 0, 0);
    res->step = 2;
    if (maxStep < 3) return;

    // the compute queue's complete MQD (not activated through registers: the firmware will load it)
    if (progress) progress(progressCtx, 3);
    writeComputeMqd(adev, vaBase, queueOff, ringBytes, queueOff + 0x2000, queueOff + 0x4000, kMappedDoorbellDword);
    res->step = 3;
    if (maxStep < 4) return;

    // KIQ commands: SET_RESOURCES (which queues it may map), MAP_QUEUES (this one)
    u32 pk[24];
    u32 n = 0;
    pk[n++] = RN_PACKET3(0xA0u, 6);                                           // PACKET3_SET_RESOURCES
    pk[n++] = (0u << 0) | (0xau << 16) | (0u << 29);                         // vmid mask 0, unmap latency 0xa, queue type 0 (KIQ)
    pk[n++] = (1u << qQueue) | 0u; pk[n++] = 0;                              // queue mask: pipe 0 queue 3
    pk[n++] = 0; pk[n++] = 0; pk[n++] = 0; pk[n++] = 0;                      // no cleaner shader, oac, gds
    pk[n++] = RN_PACKET3(0xA2u, 5);                                           // PACKET3_MAP_QUEUES
    pk[n++] = (0u << 4) | (0u << 8) | (qQueue << 13) | (qPipe << 16) | (qMe << 18) | (0u << 21) | (0u << 24) | (0u << 26) | (1u << 29);
    pk[n++] = kMappedDoorbellDword << 2;
    const u64 mqdVa = vaBase + queueOff + 0x2000, wptrVa = vaBase + queueOff + 0x1008;
    pk[n++] = lower_32_bits(mqdVa); pk[n++] = upper_32_bits(mqdVa);
    pk[n++] = lower_32_bits(wptrVa); pk[n++] = upper_32_bits(wptrVa);
    // Pad to a multiple of 8 dwords with one NOP packet. (The earlier loop added two dwords at a time to an odd count, never reached a
    // multiple of 8, and ran off the end of pk[]: the kernel stack overflow of 2026-10-30.)
    u32 pad = (8u - (n & 7u)) & 7u;
    if (pad == 1) pad = 9;
    if (pad) {
        pk[n++] = RN_PACKET3(RN_PACKET3_NOP, pad - 2);
        for (u32 i = 1; i < pad; i++) pk[n++] = 0;
    }
    for (u32 i = 0; i < n; i++) rn_vram_wr32(adev, kiqOff + i * 4, pk[i]);
    if (progress) progress(progressCtx, 4);
    res->step = 4;
    *reinterpret_cast<volatile u64 *>(gDoorbellBase + kiqDoorbellDword * 4) = n;     // the KIQ's own doorbell (slot 0)

    for (int i = 0; i < 1000; i++) {                                         // until the firmware has loaded the queue
        grbmSelect(adev, qMe, qPipe, 0, qQueue);
        res->map_active = RREG32_SOC15(RN_GC, 0, regCP_HQD_ACTIVE);
        grbmSelect(adev, 0, 0, 0, 0);
        if (res->map_active & 1u) break;
        msleep(1);
    }
    grbmSelect(adev, qMe, qPipe, 0, qQueue);
    res->map_pq_control = RREG32_SOC15(RN_GC, 0, regCP_HQD_PQ_CONTROL);
    res->map_doorbell_ctl = RREG32_SOC15(RN_GC, 0, regCP_HQD_PQ_DOORBELL_CONTROL);
    res->map_rptr = RREG32_SOC15(RN_GC, 0, regCP_HQD_PQ_RPTR);
    res->map_wptr = RREG32_SOC15(RN_GC, 0, regCP_HQD_PQ_WPTR_LO);
    grbmSelect(adev, kiqMe, kiqPipe, 0, kiqQueue);
    res->kiq_active = RREG32_SOC15(RN_GC, 0, regCP_HQD_ACTIVE);
    res->kiq_rptr = RREG32_SOC15(RN_GC, 0, regCP_HQD_PQ_RPTR);
    res->kiq_wptr = RREG32_SOC15(RN_GC, 0, regCP_HQD_PQ_WPTR_LO);
    res->kiq_doorbell_ctl = RREG32_SOC15(RN_GC, 0, regCP_HQD_PQ_DOORBELL_CONTROL);
    res->kiq_pq_control = RREG32_SOC15(RN_GC, 0, regCP_HQD_PQ_CONTROL);
    res->kiq_pq_base = RREG32_SOC15(RN_GC, 0, regCP_HQD_PQ_BASE);
    res->kiq_pq_status = RREG32_SOC15(RN_GC, 0, regCP_PQ_STATUS);
    res->cp_stat = RREG32_SOC15(RN_GC, 0, regCP_STAT);
    msleep(200);
    res->kiq_rptr_late = RREG32_SOC15(RN_GC, 0, regCP_HQD_PQ_RPTR);
    grbmSelect(adev, 0, 0, 0, 0);
    res->ring_dw0 = rn_vram_rd32(adev, kiqOff);
    res->ring_dw1 = rn_vram_rd32(adev, kiqOff + 4);
    res->fault_status = RREG32_SOC15(RN_GC, 0, regGCVM_L2_PROTECTION_FAULT_STATUS);
    res->fault_addr_lo = RREG32_SOC15(RN_GC, 0, regGCVM_L2_PROTECTION_FAULT_ADDR_LO32);
    res->ok = (res->map_active & 1u) != 0;
    if (res->ok) { gMapped = true; gMappedUsesMes = false; gMappedRingAt = 0; gMappedRingBytes = 0; gMappedWptr = 0; }                        // later rn_compute_submit_ib calls use the mapped queue
}

}


// ---------------------------------------------------------------------------------------------------------------------------------------------------- graphics queue
// The kernel graphics queue of GC 11: ME 0, pipe 0, queue 0, doorbell index 0x8B (AMDGPU_NAVI10_DOORBELL_GFX_RING0) times two in dwords, as gfx_v11_0_gfx_ring_init has it.
// Linux maps it through the MES (amdgpu_gfx_enable_kgq: mes_v11_0_map_legacy_queue with queue_type AMDGPU_RING_TYPE_GFX), from an MQD that gfx_v11_0_gfx_mqd_init fills
// (struct v11_gfx_mqd: the dword numbers below are those of v11_structs.h), and then gfx_v11_0_cp_gfx_start sends the clear state preamble through the ring.
#ifndef CP_RB_DOORBELL_CONTROL__DOORBELL_OFFSET_MASK
#define CP_RB_DOORBELL_CONTROL__DOORBELL_OFFSET__SHIFT 0x2          // bits 27:2, gc_11_0_3_sh_mask.h
#define CP_RB_DOORBELL_CONTROL__DOORBELL_OFFSET_MASK 0x0FFFFFFCL
#endif
static const u32 kGfxRingBytes = rn_mes::kGraphicsRingBytes, kGfxDoorbell = 0x8B << 1;
static u32 gGfxWptr;                       // dwords written to the graphics ring so far (the ring is addressed by this counter modulo its size)
static u32 gGfxLastVmid = 0xffffffffu;      // the VMID of the last job: a different one is a context switch
static u64 gGfxBlk;                        // Workspace offset of the queue's block: rptr +0x1000, wptr +0x1008, MQD +0x2000, ring data +0x5000 (the same layout as a compute queue's)

static void writeGfxMqd(struct rn_device *adev, u64 blk, u32 ringBytes, u32 doorbellDword) {
    rn_mes::Queue queue;
    if (!mesQueue(blk, ringBytes, &queue)) return;
    const u64 mqdOff = queue.mqd.offset, ringOff = queue.ring.offset;
    const u64 ringVa = queue.ring.gpu.value;
    u32 qOrder = 0;
    while ((4u << qOrder) < ringBytes) qOrder++;                            // order_base_2(queue_size / 4)
    u32 mqdCtl = regCP_GFX_MQD_CONTROL_DEFAULT;
    mqdCtl = REG_SET_FIELD(mqdCtl, CP_GFX_MQD_CONTROL, VMID, 0);
    mqdCtl = REG_SET_FIELD(mqdCtl, CP_GFX_MQD_CONTROL, PRIV_STATE, 1);
    mqdCtl = REG_SET_FIELD(mqdCtl, CP_GFX_MQD_CONTROL, CACHE_POLICY, 0);
    u32 quantum = regCP_GFX_HQD_QUANTUM_DEFAULT;
    quantum = REG_SET_FIELD(quantum, CP_GFX_HQD_QUANTUM, QUANTUM_EN, 1);
    u32 hqdCntl = regCP_GFX_HQD_CNTL_DEFAULT;
    hqdCntl = REG_SET_FIELD(hqdCntl, CP_GFX_HQD_CNTL, RB_BUFSZ, qOrder - 1);
    hqdCntl = REG_SET_FIELD(hqdCntl, CP_GFX_HQD_CNTL, RB_BLKSZ, qOrder - 3);
    hqdCntl = REG_SET_FIELD(hqdCntl, CP_GFX_HQD_CNTL, KMD_QUEUE, 1);
    u32 db = regCP_RB_DOORBELL_CONTROL_DEFAULT;
    db = REG_SET_FIELD(db, CP_RB_DOORBELL_CONTROL, DOORBELL_OFFSET, doorbellDword);
    db = REG_SET_FIELD(db, CP_RB_DOORBELL_CONTROL, DOORBELL_EN, 1);
    for (u32 o = 0; o < 512 * 4; o += 4) mesWr32(adev, mqdOff + o, 0);
    for (u32 o = 0; o < ringBytes; o += 4) mesWr32(adev, ringOff + o, 0);
    for (u32 o = 0; o < 16; o += 4) mesWr32(adev, blk + 0x1000 + o, 0);
    struct { u32 dw; u32 v; } mqd[] = {
        {128, lower_32_bits(queue.mqd.gpu.value) & 0xfffffffcu}, {129, upper_32_bits(queue.mqd.gpu.value)},   // cp_mqd_base_addr
        {162, mqdCtl},                                                                                 // cp_gfx_mqd_control
        {131, 0},                                                                                      // cp_gfx_hqd_vmid
        {134, 0},                                                                                      // cp_gfx_hqd_queue_priority: low
        {135, quantum},
        {136, lower_32_bits(ringVa >> 8)}, {137, upper_32_bits(ringVa >> 8)},                          // cp_gfx_hqd_base
        {139, lower_32_bits(queue.rptr.gpu.value) & 0xfffffffcu}, {140, upper_32_bits(queue.rptr.gpu.value) & 0xFFFFu},   // cp_gfx_hqd_rptr_addr
        {141, lower_32_bits(queue.wptr.gpu.value) & 0xfffffffcu}, {142, upper_32_bits(queue.wptr.gpu.value) & 0xFFFFu},   // cp_rb_wptr_poll_addr
        {143, db},                                                                                     // cp_rb_doorbell_control
        {145, hqdCntl},                                                                                // cp_gfx_hqd_cntl
        {138, regCP_GFX_HQD_RPTR_DEFAULT},                                                             // cp_gfx_hqd_rptr
        {130, 1},                                                                                      // cp_gfx_hqd_active
    };
    for (u32 i = 0; i < sizeof(mqd) / sizeof(mqd[0]); i++) mesWr32(adev, mqdOff + mqd[i].dw * 4, mqd[i].v);
    (void)mesRd32(adev, mqdOff + 511 * 4);
    __sync_synchronize();
}

// The MES maps the graphics queue (amdgpu_gfx_enable_kgq: MAP_LEGACY_QUEUE of type GFX) from the MQD that writeGfxMqd built.
static bool gfxMesAdd(struct rn_device *adev, u64 blk, u32 *status) {
    rn_mes::Queue queue;
    if (!mesQueue(blk, kGfxRingBytes, &queue)) return false;
    union MESAPI__ADD_QUEUE p;
    memset(&p, 0, sizeof(p));
    p.header.type = MES_API_TYPE_SCHEDULER;
    p.header.opcode = MES_SCH_API_ADD_QUEUE;
    p.header.dwsize = API_FRAME_SIZE_IN_DWORDS;
    p.pipe_id = 0;
    p.queue_id = 0;
    p.doorbell_offset = kGfxDoorbell;
    p.mqd_addr = queue.mqd.gpu.value;
    p.wptr_addr = queue.wptr.gpu.value;
    p.queue_type = MES_QUEUE_TYPE_GFX;
    p.map_legacy_kq = 1;
    *status = 0;
    return mesSendLate(adev, &p, offsetof(union MESAPI__ADD_QUEUE, api_status) / 4, status);
}

// Dwords to the graphics ring, the write pointer shadow, and the doorbell (a 64-bit write of the running dword count).
static bool gfxRingEmit(struct rn_device *adev, const u32 *pk, u32 n) {
    if (!pk || !n || n >= kGfxRingBytes / 4 || !gDoorbellBase ||
        !gMesMemory.valid() || gMesMemoryError != rn_mes::Error::Ok) return false;
    const u32 mask = kGfxRingBytes / 4 - 1;
    const u64 data = gGfxBlk + kRingAt;
    const u32 w = gGfxWptr;
    mesWriteRingDwords(adev, data, mask, w, pk, n);
    mesWr32(adev, gGfxBlk + 0x1008, w + n); mesWr32(adev, gGfxBlk + 0x100C, 0);
    (void)mesRd32(adev, data + (((w + n - 1) & mask) * 4));
    if (gMesMemoryError != rn_mes::Error::Ok) return false;
    __sync_synchronize();
    rn_hdp_flush(adev);
    *reinterpret_cast<volatile u64 *>(gDoorbellBase + kGfxDoorbell * 4) = w + n;
    gGfxWptr = w + n;
    return true;
}

static u32 gfxEmitClearState(struct rn_device *adev) {
    // gfx_v11_0_cp_gfx_start: the clear state, the default values of all context registers (gfx11_csb.h), between the preamble packets, then CLEAR_STATE, which makes the
    // command processor load them into every context it creates. Without the defaults a new context starts with every register 0 and a draw produces nothing.
    const u32 head[] = {RN_PACKET3(0x4Au, 0), 2u << 28,                     // PREAMBLE_CNTL: begin clear state
                        RN_PACKET3(0x28u, 1), 0x80000000u, 0x80000000u};    // CONTEXT_CONTROL
    if (!gfxRingEmit(adev, head, sizeof(head) / sizeof(head[0]))) return 0;
    for (u32 e = 0; e < sizeof(kGfx11CsbExtents) / sizeof(kGfx11CsbExtents[0]); e++) {
        const u32 hdr[] = {RN_PACKET3(0x69u, kGfx11CsbExtents[e].count), kGfx11CsbExtents[e].first_reg - 0xA000u};   // SET_CONTEXT_REG
        if (!gfxRingEmit(adev, hdr, 2) ||
            !gfxRingEmit(adev, kGfx11CsbExtents[e].values, kGfx11CsbExtents[e].count)) return 0;
    }
    const u32 tail[] = {RN_PACKET3(0x69u, 1), 0xA1ECu - 0xA000u, 0,           // SET_CONTEXT_REG PA_SC_TILE_STEERING_OVERRIDE = 0 (gfx.config.pa_sc_tile_steering_override)
                        RN_PACKET3(0x4Au, 0), 3u << 28,                       // PREAMBLE_CNTL: end clear state
                        RN_PACKET3(0x12u, 0), 0};                             // CLEAR_STATE
    if (!gfxRingEmit(adev, tail, sizeof(tail) / sizeof(tail[0]))) return 0;
    return 5 + 934 + 2 * 7 + sizeof(tail) / sizeof(tail[0]);
}

void rn_gfx_ring_pointers(struct rn_device *adev, u32 *rptr, u32 *wptr) {
    *rptr = gGfxBlk ? mesRd32(adev, gGfxBlk + 0x1000) : 0;
    *wptr = gGfxBlk ? gGfxWptr : 0;
}

// gfx_v11_0_update_gfx_clock_gating(true) for GC 11.0.2: coarse grain clock gating and light sleep, the gating
// overrides the flag set releases, and the GUI idle interrupts on the two graphics pipes, which the bring-up
// switched off (rn_gfx_constants_init) and nothing switched back on. The values come from navi33_gfx_cg.h; a
// register is written only when its value changes, inside RLC safe mode as Linux does. Call once the queues
// are mapped and before a client can submit. res->verified says every register read back as written.
void rn_navi33_gfx_clock_gating(struct rn_device *adev, u32 flags, u32 sdmaInstances, struct rn_navi33_gfx_cg_result *res) {
    using namespace rn_navi33::gfx_cg;
    *res = {};
    res->flags = flags;
    if (adev->gfxhub_variant != RN_GFXHUB_NAVI33_V3_0 || !validFlags(flags)) return;
    if (sdmaInstances > 2u) sdmaInstances = 2u;
    res->grbm_status_before = rn_rreg32(adev, adev->reg_offset[RN_GC_HWIP][0][0] + 0xda4);
    rn_gc_safe_mode(adev, 1);
    // The RLC runs the clock gating machine. A card whose RLC does not take the safe mode request is left
    // as it is: gating clocks that nothing ungates would hang the graphics block.
    res->safe_mode_acked = (RREG32_SOC15(RN_GC, 0, regRLC_SAFE_MODE) & RLC_SAFE_MODE__CMD_MASK) == 0 ? 1u : 0u;
    if (!res->safe_mode_acked) {
        rn_gc_safe_mode(adev, 0);
        return;
    }
    grbmSelect(adev, 0, 0, 0, 0);
    Registers before;
    before.mgcgOverride = RREG32_SOC15(RN_GC, 0, regRLC_CGTT_MGCG_OVERRIDE);
    before.cgcgCtrl = RREG32_SOC15(RN_GC, 0, regRLC_CGCG_CGLS_CTRL);
    before.wptrPollCntl = RREG32_SOC15(RN_GC, 0, regCP_RB_WPTR_POLL_CNTL);
    before.cpIntCntl = RREG32_SOC15(RN_GC, 0, regCP_INT_CNTL);
    before.cpIntCntlRing0 = RREG32_SOC15(RN_GC, 0, regCP_INT_CNTL_RING0);
    before.cpIntCntlRing1 = RREG32_SOC15(RN_GC, 0, regCP_INT_CNTL_RING1);
    if (sdmaInstances > 0u) before.sdma0CgcgCtrl = RREG32_SOC15(RN_GC, 0, regSDMA0_RLC_CGCG_CTRL);
    if (sdmaInstances > 1u) before.sdma1CgcgCtrl = RREG32_SOC15(RN_GC, 0, regSDMA1_RLC_CGCG_CTRL);
    before.gpmThreadEnable = RREG32_SOC15(RN_GC, 0, regRLC_GPM_THREAD_ENABLE);
    const Registers want = enable(before, flags, sdmaInstances);
    // The order of gfx_v11_0_update_coarse_grain_clock_gating: ensure both RLC GPM threads
    // (THREAD0 + THREAD1 = 0x3) are enabled before the CGCG/CGLS state machine, then the
    // overrides, the state machine, the poll count, the idle interrupts and the pipes.
    if (want.gpmThreadEnable != before.gpmThreadEnable) WREG32_SOC15(RN_GC, 0, regRLC_GPM_THREAD_ENABLE, want.gpmThreadEnable);
    if (want.mgcgOverride != before.mgcgOverride) WREG32_SOC15(RN_GC, 0, regRLC_CGTT_MGCG_OVERRIDE, want.mgcgOverride);
    if (want.cgcgCtrl != before.cgcgCtrl) WREG32_SOC15(RN_GC, 0, regRLC_CGCG_CGLS_CTRL, want.cgcgCtrl);
    if (want.wptrPollCntl != before.wptrPollCntl) WREG32_SOC15(RN_GC, 0, regCP_RB_WPTR_POLL_CNTL, want.wptrPollCntl);
    if (want.cpIntCntl != before.cpIntCntl) WREG32_SOC15(RN_GC, 0, regCP_INT_CNTL, want.cpIntCntl);
    if (sdmaInstances > 0u && want.sdma0CgcgCtrl != before.sdma0CgcgCtrl) WREG32_SOC15(RN_GC, 0, regSDMA0_RLC_CGCG_CTRL, want.sdma0CgcgCtrl);
    if (sdmaInstances > 1u && want.sdma1CgcgCtrl != before.sdma1CgcgCtrl) WREG32_SOC15(RN_GC, 0, regSDMA1_RLC_CGCG_CTRL, want.sdma1CgcgCtrl);
    if (want.cpIntCntlRing0 != before.cpIntCntlRing0) WREG32_SOC15(RN_GC, 0, regCP_INT_CNTL_RING0, want.cpIntCntlRing0);
    if (want.cpIntCntlRing1 != before.cpIntCntlRing1) WREG32_SOC15(RN_GC, 0, regCP_INT_CNTL_RING1, want.cpIntCntlRing1);
    Registers after;
    after.mgcgOverride = RREG32_SOC15(RN_GC, 0, regRLC_CGTT_MGCG_OVERRIDE);
    after.cgcgCtrl = RREG32_SOC15(RN_GC, 0, regRLC_CGCG_CGLS_CTRL);
    after.wptrPollCntl = RREG32_SOC15(RN_GC, 0, regCP_RB_WPTR_POLL_CNTL);
    after.cpIntCntl = RREG32_SOC15(RN_GC, 0, regCP_INT_CNTL);
    after.cpIntCntlRing0 = RREG32_SOC15(RN_GC, 0, regCP_INT_CNTL_RING0);
    after.cpIntCntlRing1 = RREG32_SOC15(RN_GC, 0, regCP_INT_CNTL_RING1);
    if (sdmaInstances > 0u) after.sdma0CgcgCtrl = RREG32_SOC15(RN_GC, 0, regSDMA0_RLC_CGCG_CTRL);
    if (sdmaInstances > 1u) after.sdma1CgcgCtrl = RREG32_SOC15(RN_GC, 0, regSDMA1_RLC_CGCG_CTRL);
    after.gpmThreadEnable = RREG32_SOC15(RN_GC, 0, regRLC_GPM_THREAD_ENABLE);
    rn_gc_safe_mode(adev, 0);
    res->applied = 1;
    res->sdma_instances = sdmaInstances;
    res->mgcg_before = before.mgcgOverride; res->mgcg_after = after.mgcgOverride;
    res->cgcg_before = before.cgcgCtrl; res->cgcg_after = after.cgcgCtrl;
    res->wptr_poll_before = before.wptrPollCntl; res->wptr_poll_after = after.wptrPollCntl;
    res->cp_int_before = before.cpIntCntl; res->cp_int_after = after.cpIntCntl;
    res->ring0_before = before.cpIntCntlRing0; res->ring0_after = after.cpIntCntlRing0;
    res->ring1_before = before.cpIntCntlRing1; res->ring1_after = after.cpIntCntlRing1;
    res->sdma0_before = before.sdma0CgcgCtrl; res->sdma0_after = after.sdma0CgcgCtrl;
    res->sdma1_before = before.sdma1CgcgCtrl; res->sdma1_after = after.sdma1CgcgCtrl;
    res->gpm_thread_before = before.gpmThreadEnable; res->gpm_thread_after = after.gpmThreadEnable;
    // GC 11.0.2 implements a single GFX pipe, so CP_INT_CNTL_RING1 reads back 0 even on Linux
    // (docs/logs/navi33/rx7600-gigabyte/gc_sdma_regs_linux.txt); accept read-as-zero pipe 1.
    const bool ring1Ok = (after.cpIntCntlRing1 == want.cpIntCntlRing1) ||
                         (before.cpIntCntlRing1 == 0u && after.cpIntCntlRing1 == 0u);
    res->verified = after.mgcgOverride == want.mgcgOverride && after.cgcgCtrl == want.cgcgCtrl &&
                    after.wptrPollCntl == want.wptrPollCntl && after.cpIntCntl == want.cpIntCntl &&
                    after.cpIntCntlRing0 == want.cpIntCntlRing0 && ring1Ok &&
                    after.sdma0CgcgCtrl == want.sdma0CgcgCtrl && after.sdma1CgcgCtrl == want.sdma1CgcgCtrl &&
                    after.gpmThreadEnable == want.gpmThreadEnable;
    // What the block says about itself once it had time to go idle: GUI_ACTIVE and CP_BUSY of GRBM_STATUS,
    // RLC clock status, and Linux-compared CP/RLC idle diagnostic registers. Read only; the caller publishes them.
    msleep(20);
    res->grbm_status = rn_rreg32(adev, adev->reg_offset[RN_GC_HWIP][0][0] + 0xda4);
    res->rlc_gpm_stat = rn_rreg32(adev, adev->reg_offset[RN_GC_HWIP][0][1] + 0x4e6b);
    res->cp_me_cntl = RREG32_SOC15(RN_GC, 0, regCP_ME_CNTL);
    res->cp_stat = RREG32_SOC15(RN_GC, 0, regCP_STAT);
    res->rlc_pg_cntl = RREG32_SOC15(RN_GC, 0, regRLC_PG_CNTL);
    res->cp_pq_status = RREG32_SOC15(RN_GC, 0, regCP_PQ_STATUS);
    res->cp_debug = RREG32_SOC15(RN_GC, 0, regCP_DEBUG);
    res->cp_rb_active = RREG32_SOC15(RN_GC, 0, regCP_RB_ACTIVE);
    res->cp_gfx_hqd_active = RREG32_SOC15(RN_GC, 0, regCP_GFX_HQD_ACTIVE);
}

bool rn_gfx_enable_eop(struct rn_device *adev) {
    if (!gNavi33IrqOwned || adev->gfxhub_variant != RN_GFXHUB_NAVI33_V3_0) return false;
    const u32 mask = CP_INT_CNTL_RING0__TIME_STAMP_INT_ENABLE_MASK | CP_INT_CNTL_RING0__GENERIC0_INT_ENABLE_MASK;
    const u32 value = RREG32_SOC15(RN_GC, 0, regCP_INT_CNTL_RING0);
    WREG32_SOC15(RN_GC, 0, regCP_INT_CNTL_RING0, value | mask);
    return (RREG32_SOC15(RN_GC, 0, regCP_INT_CNTL_RING0) & mask) == mask;
}

int rn_gfx_submit_chain(struct rn_device *adev, const struct rn_gfx_ib *ibs, u32 count, u64 fenceVa, u32 fenceValue, u32 vmid, bool interrupt) {
    if (!gGfxBlk || !gDoorbellBase) return -ENODEV;
    if (!gMesMemory.valid() || gMesMemoryError != rn_mes::Error::Ok) return -EIO;
    if (!count || count > 8) return -EINVAL;
    if (gGfxSubmitLock) IOLockLock(gGfxSubmitLock);
    u32 pk[64];                                    // the chain: one INDIRECT_BUFFER packet (3 dwords) per IB
    u32 n = 0;
    // What amdgpu_ib_schedule sends for a job on the graphics ring: FRAME_CONTROL start, CONTEXT_CONTROL (load enable, plus the load flags when the context changed since the
    // last job: gfx_v11_0_ring_emit_cntxcntl), the INDIRECT_BUFFER (no INDIRECT_BUFFER_VALID bit on the graphics ring: gfx_v11_0_ring_emit_ib_gfx), the fence, FRAME_CONTROL end.
    const bool ctxSwitch = gGfxLastVmid != vmid;
    pk[n++] = RN_PACKET3(0x90u, 0); pk[n++] = 0;                              // PACKET3_FRAME_CONTROL, FRAME_CMD(0) = start
    pk[n++] = RN_PACKET3(0x28u, 1); pk[n++] = 0x80000000u | (ctxSwitch ? (0x8001u | 0x01000000u | 0x10002u) : 0u); pk[n++] = 0;
    for (u32 i = 0; i < count; i++) {                                          // one INDIRECT_BUFFER packet per IB of the chain
        pk[n++] = RN_PACKET3(0x3Fu, 2);                                       // INDIRECT_BUFFER
        pk[n++] = lower_32_bits(ibs[i].va) & 0xfffffffcu;
        pk[n++] = upper_32_bits(ibs[i].va) & 0xFFFFu;
        pk[n++] = (ibs[i].dwords & 0xFFFFFu) | ((vmid & 0xFu) << 24);
    }
    pk[n++] = RN_PACKET3(RN_PACKET3_RELEASE_MEM, 6);
    pk[n++] = (1u << 22) | (1u << 21) | (1u << 13) | (1u << 12) | (3u << 25) | RN_CACHE_FLUSH_AND_INV_TS_EVENT | (5u << 8);
    pk[n++] = (1u << 29) | (rn_navi33::irq_owner::releaseMemIntSel(interrupt) << 24);
    pk[n++] = lower_32_bits(fenceVa); pk[n++] = upper_32_bits(fenceVa);
    pk[n++] = fenceValue; pk[n++] = 0; pk[n++] = 0;
    pk[n++] = RN_PACKET3(0x90u, 0); pk[n++] = 1u << 28;                       // FRAME_CMD(1) = end
    u32 pad = (8u - (n & 7u)) & 7u;
    if (pad == 1) pad = 9;
    if (pad) {
        pk[n++] = RN_PACKET3(RN_PACKET3_NOP, pad - 2);
        for (u32 i = 1; i < pad; i++) pk[n++] = 0;
    }
    const u32 mask = kGfxRingBytes / 4 - 1;
    int rc = 0;
    u32 spins = 0, rptr = mesRd32(adev, gGfxBlk + 0x1000);
    if (gMesMemoryError != rn_mes::Error::Ok) rc = -EIO;
    while (rc == 0 && n > mask - ((gGfxWptr - rptr) & mask)) {             // the ring is never filled completely, a full ring would look empty
        if (spins++ == 0) __atomic_fetch_add(&gRingFullWaits, 1u, __ATOMIC_RELAXED);
        if (spins > 200000) { rc = -EAGAIN; break; }
        udelay(10);
        const u32 now = mesRd32(adev, gGfxBlk + 0x1000);
        if (gMesMemoryError != rn_mes::Error::Ok) { rc = -EIO; break; }
        if (now != rptr) { rptr = now; spins = 1; }
    }
    if (rc == 0 && !gfxRingEmit(adev, pk, n)) rc = gDoorbellBase ? -EIO : -ENODEV;
    if (rc == 0) gGfxLastVmid = vmid;
    if (gGfxSubmitLock) IOLockUnlock(gGfxSubmitLock);
    return rc;
}

void rn_gfx_invalidate_vmid_ctx(u32 vmid) {
    if (gGfxSubmitLock) IOLockLock(gGfxSubmitLock);
    if (gGfxLastVmid == vmid) gGfxLastVmid = 0xffffffffu;
    if (gGfxSubmitLock) IOLockUnlock(gGfxSubmitLock);
}

// Does the graphics queue run what it is given? The scratch register ring test of Linux.
static bool gfxQueueAlive(struct rn_device *adev) {
    const u32 scratchDw = 0xc000u + 0x40u;
    WREG32_SOC15(RN_GC, 0, regSCRATCH_REG0, 0xCAFEDEADu);
    const u32 pk[] = {RN_PACKET3(RN_PACKET3_SET_UCONFIG_REG, 1), scratchDw - RN_PACKET3_SET_UCONFIG_REG_START, 0xDEADBEEFu};
    if (!gfxRingEmit(adev, pk, 3)) return false;
    for (int i = 0; i < 2000; i++) { if (RREG32_SOC15(RN_GC, 0, regSCRATCH_REG0) == 0xDEADBEEFu) return true; udelay(10); }
    return false;
}

#ifndef regCP_VMID_RESET
#define regCP_VMID_RESET 0x1e53          // gc_11_0_3_offset.h; RESET_REQUEST is bits 15:0 (one per VMID), PIPE0_QUEUES bits 23:16
#define regCP_VMID_RESET_BASE_IDX 0
#endif

// A hung graphics queue: ask the CP to reset every VMID's work on queue 0 of pipe 0 (mes_v11_0_reset_queue_mmio, the path Linux takes with use_mmio), take the queue out of the
// MES, and map it again from a fresh MQD with the clear state resent. If the HQD does not leave, the ME and PFP of pipe 0 are reset as well (mes_v11_0_reset_pipe_mmio).
// info: [0] failed step (0 none), [1] HQD_ACTIVE after the VMID reset, [2] api status of the failing frame, [3] HQD_ACTIVE after the re-map.
static int rn_gfx_queue_reset_locked(struct rn_device *adev, u32 info[4]) {
    memset(info, 0, 4 * sizeof(u32));
    if (!gGfxBlk || !gMesMemory.valid() || gMesMemoryError != rn_mes::Error::Ok) return -ENODEV;
    int rc = -EIO;
    rn_gc_safe_mode(adev, 1);
    grbmSelect(adev, 0, 0, 0, 0);
    WREG32_SOC15(RN_GC, 0, regCP_VMID_RESET, 0xFFFFu | (1u << 16));
    bool inactive = false;
    for (int i = 0; i < 100000; i++) {
        if (!(RREG32_SOC15(RN_GC, 0, regCP_GFX_HQD_ACTIVE) & 1u)) { inactive = true; break; }
        udelay(1);
    }
    if (!inactive) {                                                         // the front end is wedged: reset pfp and me of pipe 0, then the queue is released by the firmware's restart
        const u32 hold = RREG32_SOC15(RN_GC, 0, regCP_ME_CNTL);
        u32 reset = REG_SET_FIELD(hold, CP_ME_CNTL, PFP_PIPE0_RESET, 1);
        reset = REG_SET_FIELD(reset, CP_ME_CNTL, ME_PIPE0_RESET, 1);
        u32 clean = REG_SET_FIELD(hold, CP_ME_CNTL, PFP_PIPE0_RESET, 0);
        clean = REG_SET_FIELD(clean, CP_ME_CNTL, ME_PIPE0_RESET, 0);
        WREG32_SOC15(RN_GC, 0, regCP_ME_CNTL, reset);
        WREG32_SOC15(RN_GC, 0, regCP_ME_CNTL, clean);
        for (int i = 0; i < 100000; i++) {
            if (!(RREG32_SOC15(RN_GC, 0, regCP_GFX_HQD_ACTIVE) & 1u) && !(RREG32_SOC15(RN_GC, 0, regCP_VMID_RESET) & (1u << 16))) { inactive = true; break; }
            udelay(1);
        }
    }
    info[1] = RREG32_SOC15(RN_GC, 0, regCP_GFX_HQD_ACTIVE);
    if (!inactive) { info[0] = 1; goto out; }
    {
        union MESAPI__REMOVE_QUEUE r;
        memset(&r, 0, sizeof(r));
        r.header.type = MES_API_TYPE_SCHEDULER;
        r.header.opcode = MES_SCH_API_REMOVE_QUEUE;
        r.header.dwsize = API_FRAME_SIZE_IN_DWORDS;
        r.doorbell_offset = kGfxDoorbell;
        r.gang_context_addr = 0;
        r.pipe_id = 0;
        r.queue_id = 0;
        r.unmap_legacy_queue = 1;
        r.queue_type = MES_QUEUE_TYPE_GFX;
        u32 st = 0;
        if (!mesSendLate(adev, &r, offsetof(union MESAPI__REMOVE_QUEUE, api_status) / 4, &st)) { info[0] = 2; info[2] = st; goto out; }
    }
    writeGfxMqd(adev, gGfxBlk, kGfxRingBytes, kGfxDoorbell);
    gGfxWptr = 0;
    gGfxLastVmid = 0xffffffffu;
    {
        u32 st = 0;
        if (!gfxMesAdd(adev, gGfxBlk, &st)) { info[0] = 3; info[2] = st; goto out; }
    }
    grbmSelect(adev, 0, 0, 0, 0);
    info[3] = RREG32_SOC15(RN_GC, 0, regCP_GFX_HQD_ACTIVE);
    if (!(info[3] & 1u)) { info[0] = 4; goto out; }
    if (!gfxEmitClearState(adev) || !gfxQueueAlive(adev)) { info[0] = 5; goto out; }
    rc = 0;
out:
    rn_gc_safe_mode(adev, 0);
    return rc;
}

int rn_gfx_queue_reset(struct rn_device *adev, u32 info[4]) {
    if (gGfxSubmitLock) IOLockLock(gGfxSubmitLock);
    const int rc = rn_gfx_queue_reset_locked(adev, info);
    if (gGfxSubmitLock) IOLockUnlock(gGfxSubmitLock);
    return rc;
}

void rn_gfx_queue_map(struct rn_device *adev, struct rn_gfxq_result *res,
                      void (*progress)(void *, u32), void *progressCtx) {
    memset(res, 0, sizeof(*res));
    if (!gMesCtx.valid || !gDoorbellBase || gMesMemoryError != rn_mes::Error::Ok || !gMesMemory.valid()) return;
    // Where the queue's block lives: the legacy Navi 32 M4 linear MES memory
    // convention keeps it after the MES event log, inside the area the MES
    // firmware owns. On Navi 33 it goes into the driver's own area, where the
    // firmware's dbgext buffer cannot reach it.
    const u64 blk = adev->gfxhub_variant == RN_GFXHUB_NAVI33_V3_0
        ? rn_mes::kGraphicsBlockDriver
        : rn_mes::kGraphicsBlock;
    gGfxBlk = blk;
    gGfxWptr = 0;
    rn_gc_safe_mode(adev, 1);
    if (progress) progress(progressCtx, 1);            // the doorbell range and the stale queue
    // gfx_v11_0_cp_set_doorbell_range: the graphics doorbells, from gfx_ring0 to the end of the graphics user queues (0x100)
    WREG32_SOC15(RN_GC, 0, regCP_RB_DOORBELL_RANGE_LOWER, (0x8B * 2) << 2);
    WREG32_SOC15(RN_GC, 0, regCP_RB_DOORBELL_RANGE_UPPER, (0x100 * 2) << 2);
    res->step = 1;
    // The hand-programmed graphics ring test left its hardware queue active: the MES maps a free one.
    grbmSelect(adev, 0, 0, 0, 0);
    res->hqd_active_before = RREG32_SOC15(RN_GC, 0, regCP_GFX_HQD_ACTIVE);
    WREG32_SOC15(RN_GC, 0, regCP_GFX_HQD_ACTIVE, 0);
    for (int i = 0; i < 1000 && (RREG32_SOC15(RN_GC, 0, regCP_GFX_HQD_ACTIVE) & 1u); i++) udelay(1);
    if (progress) progress(progressCtx, 2);            // the MQD
    writeGfxMqd(adev, blk, kGfxRingBytes, kGfxDoorbell);
    res->step = 2;
    if (progress) progress(progressCtx, 3);            // the ADD_QUEUE frame
    res->add_ok = gfxMesAdd(adev, gGfxBlk, &res->add_status);
    res->step = 3;
    grbmSelect(adev, 0, 0, 0, 0);
    res->hqd_active = RREG32_SOC15(RN_GC, 0, regCP_GFX_HQD_ACTIVE);
    res->hqd_cntl = RREG32_SOC15(RN_GC, 0, regCP_GFX_HQD_CNTL);
    res->hqd_base = RREG32_SOC15(RN_GC, 0, regCP_GFX_HQD_BASE);
    res->mqd_base = RREG32_SOC15(RN_GC, 0, regCP_GFX_MQD_BASE_ADDR);
    res->doorbell_ctl = RREG32_SOC15(RN_GC, 0, regCP_RB_DOORBELL_CONTROL);
    res->cp_stat = RREG32_SOC15(RN_GC, 0, regCP_STAT);
    res->me_cntl = RREG32_SOC15(RN_GC, 0, regCP_ME_CNTL);
    if (!(res->hqd_active & 1u)) goto out;
    res->step = 4;
    if (progress) progress(progressCtx, 4);            // the clear state
    res->csb_dwords = gfxEmitClearState(adev);
    if (!res->csb_dwords) goto out;
    if (progress) progress(progressCtx, 5);            // the scratch register test
    {   // the ring test of Linux: SET_UCONFIG_REG SCRATCH_REG0
        const u32 scratchDw = 0xc000u + 0x40u;
        WREG32_SOC15(RN_GC, 0, regSCRATCH_REG0, 0xCAFEDEADu);
        const u32 pk[] = {RN_PACKET3(RN_PACKET3_SET_UCONFIG_REG, 1), scratchDw - RN_PACKET3_SET_UCONFIG_REG_START, 0xDEADBEEFu};
        if (!gfxRingEmit(adev, pk, 3)) goto out;
        for (int i = 0; i < 2000; i++) { if (RREG32_SOC15(RN_GC, 0, regSCRATCH_REG0) == 0xDEADBEEFu) break; udelay(10); }
        res->scratch = RREG32_SOC15(RN_GC, 0, regSCRATCH_REG0);
    }
    if (res->scratch != 0xDEADBEEFu) goto out;
    res->step = 5;
    if (progress) progress(progressCtx, 6);            // the write to memory
    {   // WRITE_DATA to memory (ME, DST_SEL 5, WR_CONFIRM)
        const u64 target = mesGpuAddress(blk + 0x1010, 4, 4);
        mesWr32(adev, blk + 0x1010, 0xCAFEDEADu);
        const u32 pk[] = {RN_PACKET3(0x37u, 3), (5u << 8) | (1u << 20), lower_32_bits(target), upper_32_bits(target), 0x600DC0DEu};
        if (!gfxRingEmit(adev, pk, 5)) goto out;
        for (int i = 0; i < 2000; i++) { if (mesRd32(adev, blk + 0x1010) == 0x600DC0DEu) break; udelay(10); }
        res->write_data = mesRd32(adev, blk + 0x1010);
    }
    if (res->write_data != 0x600DC0DEu) goto out;
    res->step = 6;
    if (progress) progress(progressCtx, 7);            // the fence
    {   // RELEASE_MEM, as the compute submit writes its fence
        const u64 fenceVa = mesGpuAddress(blk + 0x1018, 8, 8);
        mesWr32(adev, blk + 0x1018, 0);
        const u32 pk[] = {RN_PACKET3(RN_PACKET3_RELEASE_MEM, 6),
                          (1u << 22) | (1u << 21) | (1u << 13) | (1u << 12) | (3u << 25) | RN_CACHE_FLUSH_AND_INV_TS_EVENT | (5u << 8), (1u << 29),
                          lower_32_bits(fenceVa), upper_32_bits(fenceVa), 0x77u, 0, 0};
        if (!gfxRingEmit(adev, pk, 8)) goto out;
        for (int i = 0; i < 2000; i++) { if (mesRd32(adev, blk + 0x1018) == 0x77u) break; udelay(10); }
        res->fence = mesRd32(adev, blk + 0x1018);
    }
    if (res->fence == 0x77u) res->step = 7;
out:
    grbmSelect(adev, 0, 0, 0, 0);
    res->rptr = RREG32_SOC15(RN_GC, 0, regCP_GFX_HQD_RPTR);
    res->wptr = RREG32_SOC15(RN_GC, 0, regCP_GFX_HQD_WPTR);
    res->rptr_word = mesRd32(adev, blk + 0x1000);
    res->fault_status = RREG32_SOC15(RN_GC, 0, regGCVM_L2_PROTECTION_FAULT_STATUS);
    res->fault_lo = RREG32_SOC15(RN_GC, 0, regGCVM_L2_PROTECTION_FAULT_ADDR_LO32);
    res->fault_hi = RREG32_SOC15(RN_GC, 0, regGCVM_L2_PROTECTION_FAULT_ADDR_HI32);
    rn_gc_safe_mode(adev, 0);
}

// ---------------------------------------------------------------------------------------------------------------------------------------------------- Navi 33 MES SDMA 6.0.2 & CP DMA VRAM zeroing
static int sdmaRingEmit(struct rn_device *adev, struct rn_navi33_sdma_queue *q, const u32 *pk, u32 n) {
    using namespace rn_navi33::sdma;
    if (!adev || !q || !q->workspace_cpu || !gDoorbellBase || !pk || !n || n >= kRingDwords - 16u)
        return -EINVAL;
    const u32 mask = kRingDwords - 1u;
    volatile u32 *ring = q->workspace_cpu;
    volatile u64 *rptrMem = reinterpret_cast<volatile u64 *>(
        reinterpret_cast<volatile u8 *>(q->workspace_cpu) + kRptrOffset);
    volatile u64 *wptrMem = reinterpret_cast<volatile u64 *>(
        reinterpret_cast<volatile u8 *>(q->workspace_cpu) + kWptrOffset);

    // Pad to 16-dword boundary (sdma_v6_0_ring_funcs.align_mask = 0xf) with SDMA_OP_NOP (0).
    const u32 pad = (16u - ((q->wptr_dwords + n) & 15u)) & 15u;
    const u32 total = n + pad;
    u32 spins = 0;
    u32 rptrDw = static_cast<u32>(rptrFromBytes(*rptrMem));
    while (total > mask - ((q->wptr_dwords - rptrDw) & mask)) {
        if (spins++ == 0) __atomic_fetch_add(&gRingFullWaits, 1u, __ATOMIC_RELAXED);
        if (spins > 200000u) return -EAGAIN;
        udelay(10);
        const u32 now = static_cast<u32>(rptrFromBytes(*rptrMem));
        if (now != rptrDw) { rptrDw = now; spins = 1u; }
    }
    const u32 w = q->wptr_dwords;
    for (u32 i = 0; i < n; i++) ring[(w + i) & mask] = pk[i];
    for (u32 i = 0; i < pad; i++) ring[(w + n + i) & mask] = kOpNop;
    const u32 nextWptr = w + total;
    const u64 nextBytes = wptrToBytes(nextWptr);
    *wptrMem = nextBytes;
    (void)ring[(w + total - 1u) & mask];
    __sync_synchronize();
    rn_hdp_flush(adev);
    *reinterpret_cast<volatile u64 *>(gDoorbellBase + kDoorbellDword * 4u) = nextBytes;
    q->wptr_dwords = nextWptr;
    return 0;
}

int rn_navi33_sdma_queue_map(struct rn_device *adev, struct rn_navi33_sdma_queue *q,
                             struct rn_navi33_sdma_result *res) {
    using namespace rn_navi33::sdma;
    if (res) memset(res, 0, sizeof(*res));
    if (!adev || !q || !q->workspace_cpu || !q->workspace_gpu_va ||
        q->workspace_bytes < kTotalWorkspaceBytes || !gMesCtx.valid || !gDoorbellBase ||
        !gMesMemory.valid() || gMesMemoryError != rn_mes::Error::Ok)
        return -ENODEV;

    q->active = 0;
    q->wptr_dwords = 0;
    q->fence_seq = 0;
    memset(const_cast<u32 *>(q->workspace_cpu), 0, kTotalWorkspaceBytes);

    if (gSdmaSubmitLock) IOLockLock(gSdmaSubmitLock);
    int rc = -EIO;
    rn_gc_safe_mode(adev, 1);

    // Step 1: Steer NBIO S2A_DOORBELL_ENTRY_2_CTRL to SDMA0 doorbell range (nbio_v4_3_sdma_doorbell_range).
    const u32 s2aBefore = RREG32_SOC15(RN_NBIO, 0, regS2A_DOORBELL_ENTRY_2_CTRL);
    const u32 s2aVal = encodeS2aDoorbellEntry2(s2aBefore, true, kDoorbellDword, kDoorbellRangeTotal * 2u);
    WREG32_SOC15(RN_NBIO, 0, regS2A_DOORBELL_ENTRY_2_CTRL, s2aVal);
    const u32 s2aAfter = RREG32_SOC15(RN_NBIO, 0, regS2A_DOORBELL_ENTRY_2_CTRL);
    if (res) { res->step = 1; res->s2a_before = s2aBefore; res->s2a_after = s2aAfter; }

    // Step 2: Populate struct v11_sdma_mqd into GART workspace.
    {
        MqdParams mp{};
        mp.ringGpuVa = q->workspace_gpu_va;
        mp.ringBytes = kRingBytes;
        mp.rptrGpuVa = q->workspace_gpu_va + kRptrOffset;
        mp.wptrGpuVa = q->workspace_gpu_va + kWptrOffset;
        mp.csaGpuVa = q->workspace_gpu_va + kCsaOffset;
        mp.fenceGpuVa = q->workspace_gpu_va + kFenceOffset;
        mp.doorbellDword = kDoorbellDword;
        const u32 ibCntl = RREG32_SOC15(RN_GC, 0, regSDMA0_QUEUE0_IB_CNTL);
        mp.ibCntlDefault = (ibCntl != 0xffffffffu) ? (ibCntl | 1u) : 0x00000101u;
        u32 mqdBuf[64];
        if (!buildMqd(mqdBuf, 64u, mp)) { rc = -EINVAL; goto out; }
        volatile u32 *mqdDst = q->workspace_cpu + (kMqdOffset / 4u);
        for (u32 i = 0; i < 64u; i++) mqdDst[i] = mqdBuf[i];
        (void)mqdDst[63];
        __sync_synchronize();
        if (res) res->step = 2;
    }

    // Step 3: Map legacy SDMA queue 0 via MES ADD_QUEUE (MES_QUEUE_TYPE_SDMA, map_legacy_kq = 1).
    {
        union MESAPI__ADD_QUEUE p;
        memset(&p, 0, sizeof(p));
        p.header.type = MES_API_TYPE_SCHEDULER;
        p.header.opcode = MES_SCH_API_ADD_QUEUE;
        p.header.dwsize = API_FRAME_SIZE_IN_DWORDS;
        p.pipe_id = 0;
        p.queue_id = 0;
        p.doorbell_offset = kDoorbellDword;
        p.mqd_addr = q->workspace_gpu_va + kMqdOffset;
        p.wptr_addr = q->workspace_gpu_va + kWptrOffset;
        p.queue_type = MES_QUEUE_TYPE_SDMA;
        p.map_legacy_kq = 1;
        u32 st = 0;
        const bool ok = mesSendLate(adev, &p, offsetof(union MESAPI__ADD_QUEUE, api_status) / 4, &st);
        if (res) { res->step = 3; res->add_ok = ok ? 1u : 0u; res->add_status = st; }
        if (!ok) goto out;
    }

    // Step 4: Self-test with a FENCE packet writing 0x5D3A0001 to kFenceOffset.
    {
        const u32 magic = 0x5D3A0001u;
        volatile u32 *fenceCpu = q->workspace_cpu + (kFenceOffset / 4u);
        *fenceCpu = 0u;
        u32 pk[8];
        const u32 n = buildFence(pk, 8u, q->workspace_gpu_va + kFenceOffset, magic, false);
        if (!n || sdmaRingEmit(adev, q, pk, n) != 0) goto out;
        u32 obs = 0;
        for (int i = 0; i < 500; i++) {
            obs = *fenceCpu;
            if (obs == magic) break;
            udelay(100);
        }
        if (res) {
            res->step = 4;
            res->fence_expected = magic;
            res->fence_observed = obs;
            res->fault_status = RREG32_SOC15(RN_GC, 0, regGCVM_L2_PROTECTION_FAULT_STATUS);
        }
        if (obs != magic) goto out;
        // Re-baseline the fence memory to match q->fence_seq (1) so the first CONST_FILL (seq=2) actually waits.
        *fenceCpu = 1u;
        __sync_synchronize();
    }

    q->active = 1;
    q->fence_seq = 1u;
    if (res) res->ok = 1;
    rc = 0;
out:
    rn_gc_safe_mode(adev, 0);
    if (gSdmaSubmitLock) IOLockUnlock(gSdmaSubmitLock);
    return rc;
}

void rn_navi33_sdma_queue_unmap(struct rn_device *adev, struct rn_navi33_sdma_queue *q) {
    using namespace rn_navi33::sdma;
    if (!adev || !q || !q->active) return;
    if (gSdmaSubmitLock) IOLockLock(gSdmaSubmitLock);
    if (gMesCtx.valid && gMesMemory.valid() && gMesMemoryError == rn_mes::Error::Ok) {
        rn_gc_safe_mode(adev, 1);
        union MESAPI__REMOVE_QUEUE r;
        memset(&r, 0, sizeof(r));
        r.header.type = MES_API_TYPE_SCHEDULER;
        r.header.opcode = MES_SCH_API_REMOVE_QUEUE;
        r.header.dwsize = API_FRAME_SIZE_IN_DWORDS;
        r.doorbell_offset = kDoorbellDword;
        r.pipe_id = 0;
        r.queue_id = 0;
        r.unmap_legacy_queue = 1;
        r.queue_type = MES_QUEUE_TYPE_SDMA;
        u32 st = 0;
        (void)mesSendLate(adev, &r, offsetof(union MESAPI__REMOVE_QUEUE, api_status) / 4, &st);
        rn_gc_safe_mode(adev, 0);
    }
    q->active = 0;
    if (gSdmaSubmitLock) IOLockUnlock(gSdmaSubmitLock);
}

int rn_navi33_sdma_fill_vram(struct rn_device *adev, struct rn_navi33_sdma_queue *q,
                             u64 vram_offset, u32 value, u64 bytes, int interrupt) {
    using namespace rn_navi33::sdma;
    if (!adev || !q || !q->active || !q->workspace_cpu) return -ENODEV;
    if (!bytes || (vram_offset & 3ull) || (bytes & 3ull)) return -EINVAL;
    u32 seq = 0;
    volatile u32 *fenceCpu = nullptr;
    int rc = 0;
    if (gSdmaSubmitLock) IOLockLock(gSdmaSubmitLock);
    {
        u32 pk[64];
        const u32 nFill = buildConstFill(pk, 56u, RN_VRAM_MC_BASE + vram_offset, value, bytes);
        if (!nFill) { rc = -EINVAL; goto out_unlock; }
        seq = ++q->fence_seq ? q->fence_seq : ++q->fence_seq;
        const u32 nFence = buildFence(pk + nFill, 64u - nFill,
                                      q->workspace_gpu_va + kFenceOffset, seq, interrupt != 0);
        if (!nFence) { rc = -EINVAL; goto out_unlock; }
        fenceCpu = q->workspace_cpu + (kFenceOffset / 4u);
        rc = sdmaRingEmit(adev, q, pk, nFill + nFence);
    }
out_unlock:
    if (gSdmaSubmitLock) IOLockUnlock(gSdmaSubmitLock);
    if (rc == 0 && fenceCpu) {
        // Wait for the SDMA fence OUTSIDE gSdmaSubmitLock so GFX/Compute submissions
        // (especially WindowServer 100 Hz compositing) never stall behind VRAM clears.
        const u64 startNs = rn_now_ns();
        const u64 limitNs = 2000ull * 1000000ull; // up to 2 s for 2 GiB VRAM zeroing
        const u64 spinCutoffNs = 500000ull;       // short 500 us spin, then sleep 1 ms
        while (static_cast<int32_t>(*fenceCpu - seq) < 0) {
            const u64 elapsed = rn_now_ns() - startNs;
            if (elapsed >= limitNs) { rc = -ETIMEDOUT; break; }
            if (elapsed < spinCutoffNs) udelay(10);
            else msleep(1);
        }
    }
    return rc;
}

int rn_navi33_sdma_submit_ib(struct rn_device *adev, struct rn_navi33_sdma_queue *q,
                             u64 ib_va, u32 ib_dwords, u64 fence_va, u32 fence_value,
                             u32 vmid, int interrupt) {
    using namespace rn_navi33::sdma;
    if (!adev || !q || !q->active || !q->workspace_cpu) return -ENODEV;
    if (!ib_va || (ib_va & 31ull) || !ib_dwords || !fence_va || (fence_va & 3ull) || vmid > 15u)
        return -EINVAL;
    if (gSdmaSubmitLock) IOLockLock(gSdmaSubmitLock);
    u32 pk[24];
    u32 n = 0;
    const u32 alignNops = ibAlignNops(q->wptr_dwords);
    for (u32 i = 0; i < alignNops; i++) pk[n++] = kOpNop;
    const u32 ibN = buildIndirectBuffer(pk + n, 24u - n, vmid, ib_va, ib_dwords,
                                        q->workspace_gpu_va + kCsaOffset);
    if (!ibN) { if (gSdmaSubmitLock) IOLockUnlock(gSdmaSubmitLock); return -EINVAL; }
    n += ibN;
    const u32 fnN = buildFence(pk + n, 24u - n, fence_va, fence_value, interrupt != 0);
    if (!fnN) { if (gSdmaSubmitLock) IOLockUnlock(gSdmaSubmitLock); return -EINVAL; }
    n += fnN;
    const int rc = sdmaRingEmit(adev, q, pk, n);
    if (gSdmaSubmitLock) IOLockUnlock(gSdmaSubmitLock);
    return rc;
}

int rn_navi33_cp_dma_fill_vram_submit(struct rn_device *adev, u64 vram_offset, u32 value, u64 bytes,
                                      u64 scratch_ib_va, volatile u32 *scratch_ib_cpu, u32 scratch_ib_bytes,
                                      u64 fence_va, u32 *fence_seq, u32 *submitted_seq) {
    using namespace rn_navi33::sdma;
    if (!adev || !scratch_ib_va || !scratch_ib_cpu || scratch_ib_bytes < 512u ||
        !fence_va || !fence_seq || !submitted_seq)
        return -EINVAL;
    if (!bytes || (vram_offset & 3ull) || (bytes & 3ull)) return -EINVAL;
    const u32 maxDw = scratch_ib_bytes / 4u;
    const u32 ibDw = buildCpDmaFill(const_cast<u32 *>(scratch_ib_cpu), maxDw,
                                    RN_VRAM_MC_BASE + vram_offset, value, bytes);
    if (!ibDw) return -EINVAL;
    (void)scratch_ib_cpu[ibDw - 1u];
    __sync_synchronize();
    const u32 seq = (++(*fence_seq) ? *fence_seq : ++(*fence_seq));
    const int rc = rn_compute_submit_ib(adev, 0, rn_mes::kComputeBlock, rn_mes::kComputeRingBytes,
                                        scratch_ib_va, ibDw, fence_va, seq, 0u);
    if (rc == 0) *submitted_seq = seq;
    return rc;
}

int rn_navi33_cp_dma_fill_vram_wait(volatile u32 *fence_cpu, u32 seq) {
    if (!fence_cpu) return -EINVAL;
    const u64 startNs = rn_now_ns();
    const u64 limitNs = 2000ull * 1000000ull;
    const u64 spinCutoffNs = 500000ull;
    while (static_cast<int32_t>(*fence_cpu - seq) < 0) {
        const u64 elapsed = rn_now_ns() - startNs;
        if (elapsed >= limitNs) return -ETIMEDOUT;
        if (elapsed < spinCutoffNs) udelay(10);
        else msleep(1);
    }
    return 0;
}

int rn_navi33_cp_dma_fill_vram(struct rn_device *adev, u64 vram_offset, u32 value, u64 bytes,
                               u64 scratch_ib_va, volatile u32 *scratch_ib_cpu, u32 scratch_ib_bytes,
                               u64 fence_va, volatile u32 *fence_cpu, u32 *fence_seq) {
    u32 seq = 0;
    const int rc = rn_navi33_cp_dma_fill_vram_submit(adev, vram_offset, value, bytes,
                                                     scratch_ib_va, scratch_ib_cpu, scratch_ib_bytes,
                                                     fence_va, fence_seq, &seq);
    if (rc != 0) return rc;
    return rn_navi33_cp_dma_fill_vram_wait(fence_cpu, seq);
}

int rn_navi33_mes_reset_queue(struct rn_device *adev, int gfx, u32 info[4]) {
    if (!adev || !info) return -EINVAL;
    memset(info, 0, 4 * sizeof(u32));
    if (!gMesCtx.valid || !gMesMemory.valid() || gMesMemoryError != rn_mes::Error::Ok)
        return -ENODEV;
    if (gfx && !gGfxBlk) return -ENODEV;
    if (!gfx && (!gMapped || !gMappedUsesMes)) return -ENODEV;

    // Hold the target engine's submit lock continuously across MES_SCH_API_RESET and queue teardown/remap
    // so no concurrent submission can race into the half-reset ring.
    IOLock *engLock = gfx ? gGfxSubmitLock : gSubmitLock;
    if (engLock) IOLockLock(engLock);
    {
        rn_gc_safe_mode(adev, 1);
        union MESAPI__RESET rst;
        memset(&rst, 0, sizeof(rst));
        rst.header.type = MES_API_TYPE_SCHEDULER;
        rst.header.opcode = MES_SCH_API_RESET;
        rst.header.dwsize = API_FRAME_SIZE_IN_DWORDS;
        if (gfx) {
            rn_mes::Queue q;
            if (mesQueue(gGfxBlk, kGfxRingBytes, &q)) {
                rst.reset_legacy_gfx = 1;
                rst.queue_type = MES_QUEUE_TYPE_GFX;
                rst.pipe_id_lp = 0;
                rst.queue_id_lp = 0;
                rst.vmid_id_lp = 0;
                rst.mqd_mc_addr_lp = q.mqd.gpu.value;
                rst.doorbell_offset_lp = kGfxDoorbell;
                rst.wptr_addr_lp = q.wptr.gpu.value;
                u32 st = 0;
                (void)mesSendLate(adev, &rst, offsetof(union MESAPI__RESET, api_status) / 4, &st);
            }
        } else {
            rst.reset_queue_only = 1;
            rst.queue_type = MES_QUEUE_TYPE_COMPUTE;
            rst.doorbell_offset = gMesCtx.doorbell;
            u32 st = 0;
            (void)mesSendLate(adev, &rst, offsetof(union MESAPI__RESET, api_status) / 4, &st);
        }
        rn_gc_safe_mode(adev, 0);
    }

    // Complete dequeue, REMOVE_QUEUE (remove_queue_after_reset), MQD/ring rebuild,
    // ADD_QUEUE, clear state (for GFX), and liveness verification while still holding engLock.
    const int rc = gfx ? rn_gfx_queue_reset_locked(adev, info) : rn_compute_queue_reset_locked(adev, info);
    if (engLock) IOLockUnlock(engLock);
    return rc;
}

// Software teardown only. The device owner must stop queues before releasing
// their GPU mappings; invalidating these views cannot stop firmware DMA.
void rn_mes_forget_workspace(void) {
    gMesMemory = {};
    gMesMemoryError = rn_mes::Error::Ok;
    gMesCtx = {};
    gMappedUsesMes = false;
    gMapped = false;
    gMappedRingOff = 0;
    gMappedRingAt = 0;
    gMappedRingBytes = 0;
    gMappedWptr = 0;
    gGfxBlk = 0;
    gGfxWptr = 0;
    gGfxLastVmid = 0xffffffffu;
}
