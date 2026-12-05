// SPDX-License-Identifier: BSD-3-Clause
// Compile the actual driver into this translation unit and drive the Navi 33
// interrupt owner against a register file: what the driver writes into the
// interrupt handler ring of the OSSSYS block and into the compute pipe, and
// what it reads back out of the ring when the card raises the end-of-pipe
// interrupt.
//
// The stubs stand in for the card: they keep the registers the driver
// writes and the entries the card would write into the ring. They do not
// emulate a GPU.
#include <cassert>
#include <cstdio>
#include <map>
#include <vector>

#include "../../RedNavi/gfx11.cpp"

static std::map<u32, u32> gRegisters;      // the registers of the card

// asic.cpp owns the register-offset table pointer of the kext; the test device is the 11.0.3 variant, the primary table.
const struct rn_gc_offsets *rn_gc = &kRNGcOffsets_primary;
extern "C" {
IOLock *IOLockAlloc(void) { return nullptr; }
void IOLockFree(IOLock *) {}
void IOLockLock(IOLock *) {}
void IOLockUnlock(IOLock *) {}
void IOLog(const char *, ...) {}
void rn_delay_us(unsigned long) {}
void rn_sleep_ms(unsigned long) {}
uint64_t rn_now_ns(void) {
    static uint64_t now = 0;
    now += 1000000ull;
    return now;
}
u32 rn_rreg32(rn_device *, u32 reg) {
    const std::map<u32, u32>::const_iterator it = gRegisters.find(reg);
    return it == gRegisters.end() ? 0u : it->second;
}
void rn_wreg32(rn_device *, u32 reg, u32 value) { gRegisters[reg] = value; }
u32 rn_vram_rd32(rn_device *, u64) { return 0; }
void rn_vram_wr32(rn_device *, u64, u32) {}
}

int main() {
    rn_device device{};
    device.gfxhub_variant = RN_GFXHUB_NAVI33_V3_0;
    const u32 ossys = 0x1000, nbio = 0x2000, gc = 0x3000;
    // Every segment of an IP gets the same base here: the base index of a
    // register (the NBIO ones live in segment 2) does not matter for this test.
    for (u32 seg = 0; seg < RN_MAX_SEG; seg++) {
        device.reg_offset[RN_OSSSYS_HWIP][0][seg] = ossys;
        device.reg_offset[RN_NBIO_HWIP][0][seg] = nbio;
        device.reg_offset[RN_GC_HWIP][0][seg] = gc;
    }

    const u64 ringVa = 0x7fff00300000ull;
    const u64 wptrVa = ringVa + 2048;
    rn_navi33_irq_result state{};
    assert(rn_navi33_irq_owner_enable(&device, ringVa, 4096, wptrVa, 1, &state) == 0);
    assert(state.error == 0);

    // The ring of the interrupt handler: on, the interrupts on, the write
    // pointer written back to memory, the read pointer re-armed (this driver
    // has no doorbell for it), the ring in the address space of the card.
    const u32 cntl = gRegisters[ossys + regIH_RB_CNTL];
    assert(REG_GET_FIELD(cntl, IH_RB_CNTL, RB_ENABLE) == 1);
    assert(REG_GET_FIELD(cntl, IH_RB_CNTL, ENABLE_INTR) == 1);
    assert(REG_GET_FIELD(cntl, IH_RB_CNTL, MC_SNOOP) == 1);
    assert(REG_GET_FIELD(cntl, IH_RB_CNTL, MC_SPACE) == 4);
    assert(REG_GET_FIELD(cntl, IH_RB_CNTL, RPTR_REARM) == 1);
    assert(REG_GET_FIELD(cntl, IH_RB_CNTL, RB_SIZE) == 10);       // 4096 bytes
    assert(REG_GET_FIELD(cntl, IH_RB_CNTL, MC_VMID) == 0);
    assert(REG_GET_FIELD(cntl, IH_RB_CNTL, MC_RO) == 0);
    assert(gRegisters[ossys + regIH_RB_BASE] == (u32)(ringVa >> 8));
    assert(gRegisters[ossys + regIH_RB_BASE_HI] == (u32)((ringVa >> 40) & 0xffu));
    assert(gRegisters[ossys + regIH_RB_WPTR_ADDR_LO] == (u32)wptrVa);
    assert(gRegisters[ossys + regIH_RB_WPTR_ADDR_HI] == (u32)((wptrVa >> 32) & 0xFFFFu));
    assert(gRegisters[ossys + regIH_RB_RPTR] == 0);
    assert(gRegisters[ossys + regIH_RB_WPTR] == 0);
    assert(gRegisters[ossys + regIH_DOORBELL_RPTR] == 0);

    // The routing of the interrupt: no dummy read (this driver has no dummy
    // page for it), and the ring is in host memory, so the requests may
    // snoop, as they do in Linux.
    assert(gRegisters[nbio + regBIF_BX0_INTERRUPT_CNTL2] == 0);
    const u32 bif = gRegisters[nbio + regBIF_BX0_INTERRUPT_CNTL];
    assert(REG_GET_FIELD(bif, BIF_BX0_INTERRUPT_CNTL, IH_DUMMY_RD_OVERRIDE) == 1);
    assert(REG_GET_FIELD(bif, BIF_BX0_INTERRUPT_CNTL, IH_DUMMY_RD_EN) == 0);
    assert(REG_GET_FIELD(bif, BIF_BX0_INTERRUPT_CNTL, IH_REQ_NONSNOOP_EN) == 0);

    // The end-of-pipe interrupt of the compute pipe, as Linux enables it.
    const u32 intCntl = gRegisters[gc + regCP_ME1_PIPE0_INT_CNTL];
    assert(REG_GET_FIELD(intCntl, CP_ME1_PIPE0_INT_CNTL, TIME_STAMP_INT_ENABLE) == 1);
    assert(REG_GET_FIELD(intCntl, CP_ME1_PIPE0_INT_CNTL, GENERIC0_INT_ENABLE) == 1);

    // The card writes an entry into the ring: the client GRBM_CP, the source
    // CP_EOP_INTERRUPT, and the doorbell offset of the queue.
    std::vector<u32> ring(4096 / 4, 0);
    ring[0] = (rn_navi33::irq_owner::kEopSourceId << 8) | rn_navi33::irq_owner::kGfxClientId;
    ring[4] = 0x2a;
    volatile u32 wptrWord = 32;                       // one entry
    rn_navi33_irq_result entries{};
    assert(rn_navi33_irq_drain(&device, ring.data(), &wptrWord, 4096, &entries) == 1);
    assert(entries.entries == 1);
    assert(entries.eop_entries == 1);
    assert(entries.other_entries == 0);
    assert(entries.last_client == rn_navi33::irq_owner::kGfxClientId);
    assert(entries.last_src == rn_navi33::irq_owner::kEopSourceId);
    assert(entries.last_data0 == 0x2a);
    assert(gRegisters[ossys + regIH_RB_RPTR] == 32);   // the entries are acknowledged
    // The raw words of the first entry, and the client it came from.
    assert(entries.first_words[0] == ((rn_navi33::irq_owner::kEopSourceId << 8) | rn_navi33::irq_owner::kGfxClientId));
    assert(entries.first_words[4] == 0x2a);
    assert(entries.cli_cp == 1);        // the command processor
    assert(entries.cli_gfx == 0 && entries.cli_vmc == 0 && entries.cli_other == 0);

    // Nothing new: the next drain reads nothing.
    assert(rn_navi33_irq_drain(&device, ring.data(), &wptrWord, 4096, &entries) == 0);
    assert(entries.entries == 1);

    // The card overran the ring: the register holds the fresh pointer.
    ring[8] = (rn_navi33::irq_owner::kEopSourceId << 8) | rn_navi33::irq_owner::kGfxClientId;
    ring[12] = 0x2b;
    gRegisters[ossys + regIH_RB_WPTR] = 64;
    wptrWord = 64 | 1;                                // the overflow bit and the pointer
    assert(rn_navi33_irq_drain(&device, ring.data(), &wptrWord, 4096, &entries) == 1);
    assert(entries.overflow == 1);
    assert(entries.entries == 2 && entries.eop_entries == 2);
    assert(entries.last_data0 == 0x2b);

    // An entry of another source is counted, but it is not the interrupt of
    // the queue.
    ring[16] = (rn_navi33::irq_owner::kEopSourceId << 8) | (rn_navi33::irq_owner::kGfxClientId + 1);
    gRegisters[ossys + regIH_RB_WPTR] = 96;
    wptrWord = 96;
    assert(rn_navi33_irq_drain(&device, ring.data(), &wptrWord, 4096, &entries) == 1);
    assert(entries.entries == 3 && entries.eop_entries == 2 && entries.other_entries == 1);
    assert(entries.cli_cp == 2 && entries.cli_other == 1 && entries.cli_dcn == 0);

    // Mixed batch in the same OSSSYS IH ring:
    //  - DCN 3.2.1 OTG0 VUPDATE_NO_LOCK (0x04 / 0x57)
    //  - CP EOP (0x14 / 181)
    //  - DCN 3.2.1 OTG0 VSTARTUP (0x04 / 0x3C)
    //  - DCN 3.2.1 HPD (0x04 / 0x09, ctxId 2)
    //  - DCN 3.2.1 HUBP1 flip (0x04 / 0x50)
    //  - DCN 3.2.1 OTG2 VUPDATE_NO_LOCK (0x04 / 0x59)
    //  - VCN 4.0.4 unified trap (0x10 / 119)
    //  - SDMA 6.0.2 trap (0x0A / 49)
    //  - Unrelated DCN IV (0x04 / 0xFF)
    ring[24] = (rn_navi33::irq_owner::kDcnOtg0VUpdateNoLockSourceId << 8) | rn_navi33::irq_owner::kDcnClientId;
    ring[32] = (rn_navi33::irq_owner::kEopSourceId << 8) | rn_navi33::irq_owner::kGfxClientId;
    ring[40] = (rn_navi33::irq_owner::kDcnOtg0VStartupSourceId << 8) | rn_navi33::irq_owner::kDcnClientId;
    ring[48] = (rn_navi33::irq_owner::kDcnHpdSourceId << 8) | rn_navi33::irq_owner::kDcnClientId;
    ring[52] = 2u; // HPD ctxId = 2
    ring[56] = ((rn_navi33::irq_owner::kDcnHubpFlipSourceBase + 1u) << 8) | rn_navi33::irq_owner::kDcnClientId;
    ring[64] = ((rn_navi33::irq_owner::kDcnOtgVUpdateNoLockSourceBase + 2u) << 8) | rn_navi33::irq_owner::kDcnClientId;
    ring[72] = (rn_navi33::irq_owner::kVcnEncGeneralPurposeSourceId << 8) | rn_navi33::irq_owner::kVcnClientId;
    ring[80] = (rn_navi33::irq_owner::kSdmaTrapSourceId << 8) | rn_navi33::irq_owner::kGfxBlockClientId;
    ring[88] = (0xFFu << 8) | rn_navi33::irq_owner::kDcnClientId;
    gRegisters[ossys + regIH_RB_WPTR] = 384;
    wptrWord = 384;
    assert(rn_navi33_irq_drain(&device, ring.data(), &wptrWord, 4096, &entries) == 9);
    assert(entries.entries == 12);
    assert(entries.eop_entries == 3);
    assert(entries.vcn_trap_entries == 1);
    assert(entries.sdma_trap_entries == 1);
    assert(entries.dcn_vupdate_entries == 1);
    assert(entries.dcn_vstartup_entries == 1);
    assert(entries.dcn_hpd_entries == 1);
    assert(entries.dcn_pflip_entries == 1);
    assert(entries.dcn_pipe_vupdate_entries[0] == 1 && entries.dcn_pipe_vupdate_entries[2] == 1);
    assert(entries.dcn_pipe_pflip_entries[1] == 1);
    assert(entries.dcn_hpd_mask == (1u << 2));
    assert(entries.dcn_vupdate_pipe_mask == ((1u << 0) | (1u << 2)));
    assert(entries.dcn_vstartup_pipe_mask == (1u << 0));
    assert(entries.dcn_pflip_pipe_mask == (1u << 1));
    assert(entries.other_entries == 2);
    assert(entries.cli_cp == 3 && entries.cli_dcn == 6 && entries.cli_vcn == 1 && entries.cli_gfx == 1 && entries.cli_other == 1);
    assert(gRegisters[ossys + regIH_RB_RPTR] == 384);

    // A card that is not a Navi 33: no owner at all.
    device.gfxhub_variant = RN_GFXHUB_NAVI32_V3_0_3;
    rn_navi33_irq_result wrong{};
    assert(rn_navi33_irq_owner_enable(&device, ringVa, 4096, wptrVa, 1, &wrong) == -ENODEV);
    assert(wrong.error == RN_NAVI33_IRQ_WRONG_ASIC);

    // A ring that is not a power of two: refused.
    device.gfxhub_variant = RN_GFXHUB_NAVI33_V3_0;
    rn_navi33_irq_result bad{};
    assert(rn_navi33_irq_owner_enable(&device, ringVa, 3000, wptrVa, 1, &bad) == -EINVAL);
    assert(bad.error == RN_NAVI33_IRQ_BAD_RING);

    std::puts("Actual runtime: the Navi 33 interrupt owner PASS");
    return 0;
}
