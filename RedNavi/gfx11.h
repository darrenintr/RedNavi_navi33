// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026 Helemen7 and RedNavi contributors

// GC 11 memory hub and SDMA 6 bring-up written against the compat layer (struct rn_device, RREG32_SOC15). The sequences follow
// Linux: gfxhub_v3_0_gart_enable and sdma_v6_0_gfx_resume_instance / sdma_v6_0_ring_test_ring.
#ifndef REDNAVI_GFX11_H
#define REDNAVI_GFX11_H

#include <amd/rn_device.h>
#include "rn_mes_workspace.h"

#define RN_VRAM_MC_BASE 0x8000000000ull       // MC address of the start of VRAM on this card (MMHUB FB_LOCATION_BASE 0x8000)

struct rn_gmc {
    u64 fb_start, fb_end;                     // VRAM in MC addresses
    u64 gart_start, gart_end;                 // GART aperture (VMID 0 page table)
    u64 pt_vram_offset;                       // VRAM offset of the VMID 0 page table; rn_gfxhub_enable fills it with PTEs mapping
                                              // each GART page to the VRAM offset equal to its address (identity window)
    u64 scratch_vram_offset;                  // pages used as default and fault pages
    u64 dummy_vram_offset;
};

struct rn_sdma_result {
    u32 step;                                 // 0 = not started, higher = how far it got
    u32 rptr, wptr, f32_cntl, rb_cntl, value; // registers/memory read after the test
    u32 pre_value;                            // the target right after it was filled, to check the VRAM path itself
    u32 fault_status, fault_addr_lo, fault_addr_hi;   // GCVM_L2_PROTECTION_FAULT_*
    u32 sdma_status, sdma_status1, ctx_status;
    u32 version, cntl, power_cntl, checksum, freeze, chicken, program;   // is the block reachable at all?
    u32 ring0, ring3, rptr_shadow, wptr_shadow;                          // memory read back after the test
    int ok;
};

// Program counter start of the RS64 CP firmware, from the firmware headers (gfx_firmware_header_v2_0.ucode_start_addr_lo/hi).
struct rn_sdma_run_result {
    u32 rptr, wptr, rptr_shadow;
    u32 fault_status, fault_addr_lo, fault_addr_hi;   // GCVM_L2_PROTECTION_FAULT_*
    int ok;                                           // the read pointer reached the end of the packets
};

struct rn_kiq_result {
    u32 step;
    u32 kiq_active, kiq_rptr, kiq_wptr;           // the KIQ queue after the commands
    u32 map_active, map_pq_control, map_doorbell_ctl, map_rptr, map_wptr;   // the mapped compute queue, read from its HQD
    u32 fault_status, fault_addr_lo;
    u32 kiq_doorbell_ctl, kiq_pq_control, kiq_pq_base, kiq_pq_status, cp_stat, kiq_rptr_late, ring_dw0, ring_dw1;   // diagnostics of the KIQ after the doorbell
    int ok;
};

struct rn_cp_start {
    u32 pfp_lo, pfp_hi, me_lo, me_hi, mec_lo, mec_hi;
};

struct rn_gfx_result {
    u32 step;                                 // 0 = not started, higher = how far it got
    u32 me_cntl_before, cp_stat_before;       // CP_ME_CNTL and CP_STAT before the CP is touched
    u32 me_cntl, cp_stat, rptr, wptr, scratch;
    u32 rptr_shadow, ring0;                   // memory read back after the test
    u32 trace[8][3];                          // CP_ME_CNTL, CP_STAT, CP_RB0_RPTR at 0, 1, 2, 5, 10, 20, 50, 100 ms after the wptr write
    u32 fault_status, fault_addr_lo, fault_addr_hi;   // GCVM_L2_PROTECTION_FAULT_*, after the test
    u32 me_cntl_imm, me_cntl_10ms;            // CP_ME_CNTL right after the unhalt write, and 10 ms later
    u32 rb0_cntl_rd, rb0_base_rd, rb0_base_hi_rd, rb_active_rd, max_ctx_rd, device_id_rd, pfp_pc_rd, me_pc_rd;   // read back of what was written
    int ok;
};

struct rn_compute_result {
    u32 step;
    u32 scratch, active_rd, pq_control_rd, mqd_base_rd, rptr, wptr, rptr_shadow, ring0;
    u32 trace[8][3];                          // CP_MEC_RS64_CNTL, CP_HQD_ACTIVE, CP_HQD_PQ_RPTR at 0, 1, 2, 5, 10, 20, 50, 100 ms after the wptr write
    u32 fault_status, fault_addr_lo, fault_addr_hi;
    int ok;
};

struct rn_dispatch_result {
    u32 step;
    u32 fence, fence_before, rptr, wptr, active, scratch;
    u32 target, target_before;                // the dword the shader stores to (0 if no store was asked for)
    u32 trace[6][2];                          // CP_HQD_PQ_RPTR and the fence at 0, 1, 5, 20, 100, 500 ms after the wptr write
    u32 fault_status, fault_addr_lo, fault_addr_hi;
    int ok;
};

struct rn_ih_result {
    u32 step;
    u32 rb_cntl_rd, wptr_reg, wptr_shadow, rptr_reg, base_rd, cp_int_rd;
    u32 entry[16];                            // the first two interrupt vectors of the ring (8 dwords each)
};

#ifdef __cplusplus
extern "C" {
#endif

// Programs the GC memory hub: system aperture on the VRAM range, VMID 0 enabled with its page table, L1 TLB and L2 cache.
void rn_gfxhub_enable(struct rn_device *adev, const struct rn_gmc *gmc);
void rn_mmhub_enable(struct rn_device *adev, const struct rn_gmc *gmc);   // mmhub_v3_0_gart_enable: the same GART window and page table on the second memory hub (Linux does both)
// The user VMIDs on the second memory hub: the same page table contexts the GFXHUB has. Linux programs both hubs for every VMID (gfxhub_v3_0_setup_vm_pt_regs and mmhub_v3_0_setup_vm_pt_regs are the same thing for the two hubs), and the command processor reaches memory through the MMHUB, so the write of a fence belongs to its context as well (checkpoint 0.0.92).
void rn_mmhub_enable_user_contexts(struct rn_device *adev, u64 startVa, u64 endVa, u32 depth, u32 firstVmid, u32 lastVmid);
// What the second memory hub says about a user VMID: the page table base of its context, the control of the context, the fault the hub latched (the MMHUB and the GFXHUB each have one), and what the last invalidation of the hub did (sent, acknowledge, acknowledge value, the api status of the frame, the request register after it and the semaphore of the engine).
void rn_mmhub_vm_state(struct rn_device *adev, u32 vmid, u32 out[15]);
void rn_mmhub_state(struct rn_device *adev, u32 out[8]);
void rn_mmhub_prepare_invalidation(struct rn_device *adev);
int rn_mmhub_gart_flush(struct rn_device *adev);
void rn_mmhub_flush_stats(u32 out[3]); // failures, last ACK, last semaphore read

// The VMID 0 page table (VRAM, at gmc.pt_vram_offset) maps the GART window gmc.gart_start..gart_end in 4 KB pages. rn_gfxhub_enable
// zeroes it; rn_gart_map_page then makes page `page` of the window point at a system memory page (bus address as the IOMMU or the
// physical address gives it: valid, system, snooped, readable, writeable). Do this before rn_gfxhub_enable, which also flushes the TLBs.
u64 rn_vram_pte(u64 vram_offset);   // the PTE of a page of local VRAM at that offset in VRAM (what the user address spaces map VRAM buffers with)
u64 rn_vram_pte_frag(u64 vram_offset, u32 frag);   // local VRAM PTE with AMDGPU_PTE_FRAG(frag) in bits 11:7 (e.g. frag=4 for 64 KiB)
u64 rn_system_pte_nc(u64 bus_addr, bool read_only = false);   // system memory PTE with MTYPE_NC (GPU cached + SNOOPED coherent)
u64 rn_system_pte(u64 bus_addr, bool read_only = false);   // system memory PTE with MTYPE_UC (uncached: GART, fence pages, explicit coherent/UC mappings)
u64 rn_prt_pte(void);   // the PTE of an unbacked range of a user address space (Linux AMDGPU_VM_PAGE_PRT): the GPU reads it as zero and drops writes to it
bool rn_gpu_clock_counter(struct rn_device *adev, u64 *out);   // the GPU clock counter AMDGPU_INFO_TIMESTAMP asks for; false when the SMUIO base is not known
void rn_gart_map_page(struct rn_device *adev, const struct rn_gmc *gmc, u32 page, u64 bus_addr);
void rn_gart_unmap_page(struct rn_device *adev, const struct rn_gmc *gmc, u32 page);   // an invalid PTE; follow with rn_gart_flush
void rn_gart_clear(struct rn_device *adev, const struct rn_gmc *gmc);
void rn_gart_map_vram_page(struct rn_device *adev, const struct rn_gmc *gmc, u32 page, u64 mc_addr);   // a GART page that points at VRAM
// With the hub already on: change or remove a PTE (bus 0 = unmap), then flush VMID 0's TLBs through invalidation engine 17, the one
// Linux reserves for the GART (gmc_v11_0_flush_vm_hub). Returns 0 once the engine acknowledges, -1 on timeout.
int rn_gart_update_page(struct rn_device *adev, const struct rn_gmc *gmc, u32 page, u64 bus_addr);
int rn_gart_flush(struct rn_device *adev);
void rn_gart_prepare_invalidation(struct rn_device *adev); // program engine 17 full-range invalidation window before first VMID0 flush

// What one GFXHUB invalidation did: the request that was written, what the registers read back afterwards, and whether the per VMID
// acknowledge arrived. Linux writes the request from the GFX firmware once the KIQ or the MES runs (amdgpu_gmc_fw_reg_write_reg_wait),
// so a request written by the CPU is not acknowledged on Navi33 and every step of it has to be seen.
// The invalidation cannot finish while the command processor is busy, so the
// acknowledge is watched together with the CP status over the whole window.
#define RN_GART_FLUSH_SAMPLES 8

struct rn_gart_flush_result {
    int rc;                 // 0 when the per VMID acknowledge arrived, -1 when it did not
    u32 reqWritten;         // the value written to the request register
    u32 reqReadback;        // what the request register read back right after the write
    u32 ackBefore;          // the acknowledge register before the request
    u32 ackLast;            // the last acknowledge register read
    u32 semBefore;          // the engine semaphore before the request: bit 0 set means the engine was free
    u32 semAfter;           // the engine semaphore after the poll
    u32 polls;              // how many times the acknowledge register was read
    u32 rangeLo;            // the programmed address range of engine 17, read back
    u32 rangeHi;
    u32 l2Cntl2After;       // the global L1 TLB and L2 cache invalidation register, read back
    u32 l2Cntl2Cleared;     // 1 when the hardware cleared those bits, so the invalidation ran
    u32 globalInvalidated;  // 1 when that global invalidation was written
    u32 cpStatBefore;       // the command processor while the request was sent
    u32 cpStatAfter;        // ... and when the poll gave up
    u32 elapsedUs;          // how long the poll ran
    u32 sampleCount;
    u32 cpStatSamples[RN_GART_FLUSH_SAMPLES];
    u32 ackSamples[RN_GART_FLUSH_SAMPLES];
    u32 semSamples[RN_GART_FLUSH_SAMPLES];
    u32 sampleElapsedUs[RN_GART_FLUSH_SAMPLES];
};

// The registers that rn_gfxhub_enable programs, read back, so that a later failure can be told apart from a hub that never answered.
struct rn_gfxhub_state {
    u32 context0Cntl;
    u32 l1TlbCntl;
    u32 l2Cntl;
    u32 ptBaseLo;
    u32 ptBaseHi;
    u32 faultStatus;
};

int rn_gart_flush_ex(struct rn_device *adev, u32 mask, struct rn_gart_flush_result *out);

// The global invalidation of the GFXHUB: the whole L1 TLB and the L2 cache. This is
// the invalidation the GFXHUB answers from the CPU; the per VMID request of the
// invalidate engine wedges the translation unit on Navi33.
int rn_gart_invalidate_global(struct rn_device *adev, struct rn_gart_flush_result *out);
void rn_gfxhub_read_state(struct rn_device *adev, struct rn_gfxhub_state *out);

// gfx_v11_0_cp_gfx_enable(adev, false): halt the ME and the PFP and wait for the
// command processor to go idle, the way Linux does before it touches the GC.
// Returns the microseconds it waited, or 0xffffffff when the command processor
// is still busy at the end of the wait.
u32 rn_cp_halt(struct rn_device *adev, u32 timeoutUs, u32 *cpStatOut);
void rn_cp_unhalt(struct rn_device *adev);

// Runs a packet list on SDMA0's gfx ring (the setup of rn_sdma0_test, reprogrammed) and waits for the read pointer to reach its end.
// Addresses inside the packets are whatever the SDMA can translate: MC addresses in the VRAM aperture, or GART addresses.
void rn_sdma0_run(struct rn_device *adev, u64 va_base, u64 ring_vram_offset, u32 ring_bytes, const u32 *pkt, u32 dwords,
                  struct rn_sdma_run_result *res);

// Starts SDMA0 on a ring of ring_bytes at ring_vram_offset (the read and write pointer shadows follow in the same page) and
// asks it to write a magic value to target_vram_offset. Everything lives in VRAM, so no GART mapping is needed.
// va_base is added to the offsets to form the addresses the SDMA uses: RN_VRAM_MC_BASE (system aperture) or 0 (the identity GART window).
void rn_sdma0_test(struct rn_device *adev, u64 va_base, u64 ring_vram_offset, u32 ring_bytes, u64 target_vram_offset, struct rn_sdma_result *res);

// First command on the graphics ring (gfx_v11_0_config_gfx_rs64, gfx_v11_0_cp_gfx_resume and gfx_v11_0_ring_test_ring): points the CP
// at its firmware entry, programs ring 0 of the gfx pipe 0 in VRAM (no doorbell, no MES) and asks it to write a magic value to
// SCRATCH_REG0 with SET_UCONFIG_REG. Needs rn_gfxhub_enable and the RLC booted. Written from the Linux sources, NOT yet run on hardware.
void rn_gfx_ring_test(struct rn_device *adev, u64 va_base, u64 ring_vram_offset, u32 ring_bytes, const struct rn_cp_start *pc,
                      struct rn_gfx_result *res);

// First command on a compute queue: the MEC pipes are activated and one hardware queue (MEC 1, pipe 0, queue 2) is programmed straight
// into the CP_HQD_* registers the way gfx_v11_0_kiq_init_register does for the KIQ, then SET_UCONFIG_REG writes SCRATCH_REG0.
// Needs rn_gfx_ring_test to have run first (it points the MEC at its firmware). Written from the Linux sources.
void rn_compute_ring_test(struct rn_device *adev, u64 va_base, u64 ring_vram_offset, u32 ring_bytes, struct rn_compute_result *res);

// First shader dispatch: on the compute queue that rn_compute_ring_test left active, a shader that is a single s_endpgm is set up
// (SET_SH_REG: program address, resources, thread counts) and run as one workgroup of one thread (DISPATCH_DIRECT), followed by a
// RELEASE_MEM that writes 0xF00DF00D to a fence in VRAM when the dispatch is done. Written from nvd.h and the register headers, and
// from the packet layout of gfx_v11_0_ring_emit_fence; NOT yet run on hardware.
// With target_vram_offset nonzero the shader is not just s_endpgm: it stores 0x600DC0DE to that VRAM dword (global_store_b32, the
// instruction words hand-assembled from the encodings in LLVM's MC tests, llvm/test/MC/AMDGPU/gfx11_asm_*.s).
void rn_compute_dispatch_test(struct rn_device *adev, u64 va_base, u64 ring_vram_offset, u64 shader_vram_offset, u64 fence_vram_offset,
                              u64 target_vram_offset, u64 target_gpu_va, volatile u32 *host_target, u32 int_sel,
                              int (*wait_done)(void *ctx, u32 timeout_ms), void *wait_ctx, struct rn_dispatch_result *res);
// (With wait_done set, the fence is not polled: after the submission the caller's function waits, e.g. for the interrupt, and the fence
// is read once afterwards.)
// (With target_gpu_va and host_target set, the shader stores to that GPU address instead - a GART-mapped host page - and the result is
// read from host_target; target_vram_offset is then ignored.)

// Interrupt handler (ih_v6_0_irq_init, simplified): ring 0 of OSSSYS in VRAM, its write pointer written back to memory, no MSI and no
// doorbell; the CP's end-of-pipe timestamp interrupt for MEC pipe 0 is enabled. A RELEASE_MEM with int_sel 2 then makes the CP
// push an interrupt vector into the ring, which rn_ih_read shows. Written from the Linux sources; NOT yet run on hardware.
// Doorbells: the NBIO doorbell aperture is switched on, and while rn_set_doorbell has a base, the compute queue is programmed with a
// doorbell (CP_HQD_PQ_DOORBELL_CONTROL, wptr polling off) and every submission is a 64-bit write of the wptr to that doorbell instead of a
// register write. base is the mapped doorbell BAR (BAR2), dword_index the queue's doorbell in dwords (mec_ring0 << 1 = 6 here).
// before[0..2] receive DOORBELL_APER_EN, S2A_DOORBELL_ENTRY_0_CTRL and _3_CTRL as they were; APER_EN is only written if it was 0, and the
// two S2A entries (nbio_v4_3_gc_doorbell_init) only if write_s2a is set.
void rn_doorbell_aperture_enable(struct rn_device *adev, int write_s2a, u32 before[3]);
// The doorbell steering registers, read only: the aperture enable and the two S2A entries that point the
// doorbell BAR at the GC (nbio_v4_3_gc_doorbell_init writes the latter two, on every gfx11 chip).
void rn_doorbell_steering(struct rn_device *adev, u32 out[3]);
void rn_set_doorbell(volatile void *base, u32 dword_index);

// msi: IH_RB_CNTL.RPTR_REARM, the ring re-arms the message-signalled interrupt when the read pointer is written.
// Command submission on the compute queue that rn_compute_ring_test programmed (through its doorbell if one is set): appends an
// INDIRECT_BUFFER packet for the command buffer at ib_va (ib_dwords PM4 dwords) and a RELEASE_MEM that writes fence_value to fence_va
// (a GPU address, VRAM aperture or GART) when the buffer has executed. The ring is addressed by the running wptr counter, so it wraps.
struct rn_gfx_ib;
int rn_compute_lock_init(void);   // allocates the lock rn_compute_submit_ib takes; call before the first submit
void rn_compute_lock_free(void);
int rn_compute_submit_ib(struct rn_device *adev, u64 va_base, u64 ring_vram_offset, u32 ring_bytes, u64 ib_va, u32 ib_dwords,
                         u64 fence_va, u32 fence_value, u32 vmid);   // vmid: the VM the IB's addresses are translated in (0: the GART window, 1 to 7: a user VM)
int rn_compute_submit_chain(struct rn_device *adev, u64 va_base, u64 ring_vram_offset, u32 ring_bytes,
                            const struct rn_gfx_ib *ibs, u32 count, u64 fence_va, u32 fence_value, u32 vmid);
// The user VMIDs 1 to 7 (the MES owns 8 to 15): a page table in VRAM each, `depth` directory levels (0: flat) over [start_va, end_va].
void rn_vm_enable_contexts(struct rn_device *adev, u64 start_va, u64 end_va, u32 depth, u32 first_vmid, u32 last_vmid);   // depth: directory levels above the page table (Linux: 3 over 48 bits)
int rn_vm_bind(struct rn_device *adev, u32 vmid, u64 table_vram_offset);   // 0 unbinds; flushes the VMID's TLBs
void rn_vm_write_pte(struct rn_device *adev, u64 table_vram_offset, u32 index, u64 pte);
int rn_vm_flush(struct rn_device *adev, u32 vmid);
u64 rn_gart_read_pte(struct rn_device *adev, const struct rn_gmc *gmc, u32 page);
void rn_vm_clear_fault(struct rn_device *adev);
void rn_mmhub_clear_fault(struct rn_device *adev);   // the fault status of the second memory hub (checkpoint 0.0.96)
void rn_vm_flush_stats(u32 out[2]);   // [0] TLB flushes whose acknowledge never came, [1] the last acknowledge register value read
// Fills ib with the PM4 of a 1x1x1 dispatch of the shader at shader_va (the packets of rn_compute_dispatch_test, without the fence)
// and returns the number of dwords.
// What the compute queue and the memory hub say now: HQD read pointer, wptr, active, CP_STAT, the VM fault status and address.
void rn_compute_diag(struct rn_device *adev, u32 out[11]);   // out[8..10]: SDMA0_VERSION (0x600 when the GC is powered), GRBM_STATUS, RLC_GPM_STAT
// RLC safe mode (gfx_v11_0_set_safe_mode): keeps the graphics block out of GFXOFF while it is being used; enter 0 leaves it again.
// The doorbell and queue registers as they are now (compare with the values that were programmed): HQD doorbell control, CP_PQ_STATUS, the
// MEC doorbell range (lower, upper), NBIO DOORBELL_APER_EN, HQD PQ base, PQ control, MQD base.
// The kernel graphics queue (ME 0, pipe 0, queue 0), mapped through the MES like the compute queue (ADD_QUEUE with MES_QUEUE_TYPE_GFX and map_legacy_kq), and a self test on it:
// a SET_UCONFIG_REG to SCRATCH_REG0, a WRITE_DATA to memory and a RELEASE_MEM fence. Needs rn_mes_start to have mapped the compute queue (it reuses the scheduler ring).
struct rn_gfxq_result {
    u32 step;                                                  // 1 doorbell range set, 2 MQD written, 3 ADD_QUEUE answered, 4 queue active, 5 scratch test, 6 WRITE_DATA, 7 RELEASE_MEM
    u32 add_status, add_ok;                                    // api status of the ADD_QUEUE frame, and whether the scheduler answered it
    u32 hqd_active_before, hqd_active, hqd_cntl, hqd_base, mqd_base, doorbell_ctl, rptr, wptr;   // CP_GFX_HQD_* before the map and after it
    u32 cp_stat, me_cntl, scratch, write_data, fence, rptr_word, fault_status, fault_lo, fault_hi, csb_dwords;
};
// progress (if set) is told the step that is about to run, before it runs:
// a stage that stops the machine then says where it stopped.
void rn_gfx_queue_map(struct rn_device *adev, struct rn_gfxq_result *res,
                      void (*progress)(void *, u32) = nullptr, void *progressCtx = nullptr);
void rn_gfx_ring_pointers(struct rn_device *adev, u32 *rptr, u32 *wptr);   // the graphics ring's read pointer word (in memory) and the write counter
// What the card answered when the GFX firmware was asked to invalidate the TLB of one VMID.
struct rn_navi33_vm_invalidate_result {
    u32 vmid, request, apiStatus;
    u32 semBefore, ackBefore, cpStatBefore;
    u32 semAfter, ackAfter, cpStatAfter;
    u32 sent, ackOk;
    // The layers of the attempt, so that a failure names the step that failed
    // instead of one bit. ctxValid and memValid are the guards of the send,
    // the two submitted flags say that the frames went into the scheduler
    // ring, the fence words say whether the scheduler answered them, and the
    // read pointer says how far the firmware got with the ring.
    u32 ctxValid, memValid, frameSubmitted, querySubmitted;
    u32 seq, fenceBefore, fenceAfter, polls;
    u32 schedRptrBefore, schedRptrAfter, mesPc;
    u32 rangeLo, rangeHi;      // the address range of the invalidate engine 17
    u32 reqBefore, reqAfter;   // the request register: did the firmware write it?
    u32 reqOffset, ackOffset;  // the absolute offsets the frame carried to the firmware
    u32 log[8];                // the first words of the MES event log
};
// What the card answered when the MES was asked to write one register, the
// way Linux does it (amdgpu_mes_wreg, a MESAPI__MISC frame with the opcode
// MESAPI_MISC__WRITE_REG). It says whether the firmware can write the
// registers of the hub at all, which the invalidate frame needs as well.
struct rn_mes_wreg_result {
    u32 reg, value, before, after, ok;
    u32 absolute;                       // the offset the firmware was given
    u32 apiStatus, sent, frameSubmitted, querySubmitted;
    u32 seq, fenceBefore, fenceAfter, polls;
};
// Asks the firmware to invalidate the TLB of one VMID (the frame of
// rn_navi33::vm_invalidate, sent through the MES scheduler ring). 0 when the
// frame was answered and the acknowledge holds the bit of the VMID, 1 when
// it was not answered, 2 when the card could not be asked at all.
int rn_navi33_vm_invalidate_probe(struct rn_device *adev, u32 vmid, struct rn_navi33_vm_invalidate_result *out);
// Fast production invalidation for an already-bound VMID on both GFXHUB (MES) and
// MMHUB (engine 17 semaphore) without the diagnostic register/event-log probe.
int rn_navi33_vm_invalidate_fast(struct rn_device *adev, u32 vmid);
// Points the context of a VMID at its page table in VRAM and drops what the
// TLBs hold for it. The invalidation goes through the GFX firmware, the way
// Linux asks for it once the MES runs (gmc_v11_0_flush_gpu_tlb hands the
// request to the firmware). Both hubs are invalidated, the way Linux does it:
// the GFXHUB for the engines and the MMHUB for the command processor, which
// writes the fence of a job. The CPU path is not used on this card: a request
// written by the CPU takes the translation unit of the hub and never gives it
// back (docs/NAVI33_NATIVE_BOOT_LADDER.md, 0.0.59). 0 when the firmware
// acknowledged the invalidation of the GFXHUB.
int rn_navi33_vm_bind(struct rn_device *adev, u32 vmid, u64 table_vram_offset,
                      struct rn_navi33_vm_invalidate_result *out);
// Invalidates VMID 0 (the GART window) on both hubs: GFXHUB via MES (CPU path
// wedges UTCL2IU_BUSY, 0.0.59) and MMHUB via engine 17 SEM/REQ/ACK + private L2
// invalidation (verified on Navi 33 in P7). 0 when both hubs acknowledged bit 0.
int rn_navi33_gart_flush(struct rn_device *adev);
// [0] calls, [1] gc_fails, [2] mm_fails, [3] last_gc_rc, [4] last_mm_rc,
// [5] last_mm_ack, [6] last_mm_sem.
void rn_navi33_gart_flush_stats(u32 out[7]);
// The absolute offset of a register of the hub, the way Linux hands it to
// the firmware (SOC15_REG_OFFSET): the base of the IP segment from the
// discovery plus the offset of the register inside the segment. The MES
// writes the offset it is given into the register file of the hub, so it
// must be this one and not the offset inside the segment alone.
u32 rn_navi33_gc_offset(struct rn_device *adev, u32 baseIdx, u32 reg);
// Asks the MES to write one register of the hub and reads it back: the
// firmware's own register write, the way Linux writes a register through the
// firmware (amdgpu_mes_wreg). 0 when the firmware wrote it.
int rn_navi33_mes_write_reg(struct rn_device *adev, u32 baseIdx, u32 reg, u32 value, struct rn_mes_wreg_result *out);
int rn_gfx_queue_reset(struct rn_device *adev, u32 info[4]);   // see gfx11.cpp; info as for rn_compute_queue_reset
// An indirect buffer on the graphics queue followed by a fence write (the same two packets rn_compute_submit_ib sends); 0, -EAGAIN when the ring stayed full for 2 s without the
// read position moving (nothing was written), -ENODEV when the queue/doorbell is unavailable, -EIO for a workspace access failure.
// One IB of a job: the address inside a mapping of the connection and its length in dwords.
struct rn_gfx_ib { u64 va; u32 dwords; };
// The IBs of one job go into the ring as one frame: one CONTEXT_CONTROL and one INDIRECT_BUFFER packet per IB. Linux writes a chain the same
// way (amdgpu_sched_run_job), and it matters: the load flags of the CONTEXT_CONTROL are only set when the VMID changed since the last job, so a
// job of another client between the preamble and the command stream of a job takes the context away from it, and the frame comes out empty.
bool rn_gfx_enable_eop(struct rn_device *adev);
// Graphics clock gating and the GUI idle interrupts of GC 11.0.2 (navi33_gfx_cg.h); flags are rn_navi33::gfx_cg::kFlag*.
struct rn_navi33_gfx_cg_result {
    u32 flags, applied, verified, sdma_instances;
    u32 safe_mode_acked;                    // the RLC took the safe mode request; nothing is programmed otherwise
    u32 mgcg_before, mgcg_after;            // RLC_CGTT_MGCG_OVERRIDE
    u32 cgcg_before, cgcg_after;            // RLC_CGCG_CGLS_CTRL
    u32 wptr_poll_before, wptr_poll_after;  // CP_RB_WPTR_POLL_CNTL
    u32 cp_int_before, cp_int_after;        // CP_INT_CNTL
    u32 ring0_before, ring0_after;          // CP_INT_CNTL_RING0
    u32 ring1_before, ring1_after;          // CP_INT_CNTL_RING1
    u32 sdma0_before, sdma0_after;          // SDMA0_RLC_CGCG_CTRL
    u32 sdma1_before, sdma1_after;          // SDMA1_RLC_CGCG_CTRL
    u32 gpm_thread_before, gpm_thread_after; // RLC_GPM_THREAD_ENABLE
    u32 grbm_status_before;                 // GRBM_STATUS before CG programming
    u32 grbm_status, rlc_gpm_stat;          // 20 ms after the block left safe mode
    u32 cp_me_cntl, cp_stat, rlc_pg_cntl;   // read-only idle diagnostics (Linux golden comparison)
    u32 cp_pq_status, cp_debug;
    u32 cp_rb_active, cp_gfx_hqd_active;
};
void rn_navi33_gfx_clock_gating(struct rn_device *adev, u32 flags, u32 sdma_instances, struct rn_navi33_gfx_cg_result *res);
int rn_gfx_submit_chain(struct rn_device *adev, const struct rn_gfx_ib *ibs, u32 count, u64 fence_va, u32 fence_value, u32 vmid, bool interrupt = false);
void rn_gfx_invalidate_vmid_ctx(u32 vmid);
int rn_compute_queue_reset(struct rn_device *adev, u32 info[4]);   // see gfx11.cpp; info: [0] failed step, [1] HQD_ACTIVE after the dequeue, [2] api status of the failing frame, [3] HQD_ACTIVE after the re-map
void rn_compute_ring_state(struct rn_device *adev, u32 out[4]);   // [0] rptr write-back word, [1] wptr word, [2] driver wptr of the mapped compute ring, all in dwords, [3] submits that had to wait for room
void rn_compute_diag2(struct rn_device *adev, u32 out[8]);
void rn_mes_state(struct rn_device *adev, u32 out[15]);
void rn_gfx_constants_init(struct rn_device *adev);   // gfx_v11_0_hw_init steps between the memory hub and the CP resume (golden TCP_CNTL, read timeout, SH_MEM per VMID, doorbell ranges)
// Drop software references before the caller releases the retained BO. This
// does not stop the GPU; the owner must quiesce it before unmapping memory.
void rn_mes_forget_workspace(void);
void rn_hdp_flush(struct rn_device *adev);   // soc21_flush_hdp: write 0 to HDP_MEM_COHERENCY_FLUSH_CNTL and read it back
void rn_mec_enable(struct rn_device *adev);   // MEC pipes out of reset and running, no queue
void rn_mes_doorbell_regs(struct rn_device *adev, u32 out[12]);   // CP_MES_DOORBELL_CONTROL1..6 per MES pipe
void rn_scan_hqds(struct rn_device *adev, u32 out[33]);   // the active ME 1 queues: 8 x {pipe*8+queue, doorbell control, rptr, wptr}, count

struct rn_mes_result {
    u32 step;
    u32 workspace_error;                         // rn_mes::Error; rejected before GPU I/O when nonzero at step 0
    u32 cntl, p0_pc, p0_pc10, p1_pc, p1_pc10;     // CP_MES_CNTL and the instruction pointers of both pipes (the second 10 ms after the first)
    u32 p0_pc_after, p1_pc_after;                    // the instruction pointers of both pipes after the KIQ queue was registered
    u32 log_head[16];                                 // the first entries of the MES event log ring the firmware writes into
    u32 kiq_active, kiq_doorbell_ctl, kiq_rptr;   // the MES KIQ queue (ME 3, pipe 1)
    u32 kiq_wptr_lo, kiq_pq_status;               // the KIQ queue's own write pointer and its queue status after the last doorbell
    u32 db_readback;                              // the KIQ doorbell word read back from the doorbell BAR after the last write
    u32 kiq_ring_head[8];                         // the first eight dwords of the KIQ ring: the MAP_QUEUES packet as the firmware finds it
    u32 sched_active;                              // the scheduler queue (ME 3, pipe 0) loaded through MAP_QUEUES
    u32 ring_fence, api_status;                    // QUERY_SCHEDULER_STATUS fence and the last frame's completion word
    int hw_res_ok, add_ok;
    u32 hw_res1_status;
    u32 init_state[10];                            // at the start of rn_mes_start: CP_MES_CNTL, RLC_CP_SCHEDULERS, pc pipe 0/1, HQD ACTIVE me3 pipe 0/1, doorbell control me3 pipe 0/1, MEC active queue mask, bootload status
    u32 fault_addr[2];                             // GCVM_L2_PROTECTION_FAULT_ADDR_LO32/HI32 (4 KB page number) at the end of the MES bring-up
    u32 ring_head[8];                              // when SET_HW_RESOURCES got no answer: scheduler ring dwords 0..3, rptr word, wptr word, ring fence, api status
    u32 sched_hqd[10];                             // the scheduler's HQD after the KIQ mapped it: PQ_BASE lo/hi, MQD_BASE, PQ_CONTROL, DOORBELL_CONTROL, RPTR, WPTR_LO, ACTIVE, RPTR_REPORT_ADDR, WPTR_POLL_ADDR
    u32 q_hqd[10];                                  // the same ten registers of the legacy compute queue the scheduler mapped: what the firmware made of our MQD
    u32 ktest[6];                                  // KIQ ring test (WRITE_DATA to SCRATCH_REG0, 0xDEADBEEF expected) and the KIQ pc after it: after the scheduler queue map, after SET_RESOURCES, after the stuck map
    u32 hqd_active;                                // MEC queues with CP_HQD_ACTIVE set before the legacy map, bit pipe * 8 + queue
    u32 cp_me_cntl, mec_cntl, rlc_sched;           // CP_ME_CNTL, CP_MEC_RS64_CNTL, RLC_CP_SCHEDULERS before the MES start
    u32 bootload, rlc_srm, cp_stat0;               // RLC_RLCS_BOOTLOAD_STATUS, RLC_SRM_CNTL and CP_STAT before the MES start
    u32 fw_ver0, fw_ver1;                         // CP_MES_GP3_LO of each pipe right after the start: the version of the image that runs
    int sched_cfg_ok;
    u32 q_pipe, q_queue;                          // the hardware queue the MES gave ours
    u32 q_active, q_doorbell_ctl, fault_status;    // the legacy compute queue mapped by ADD_QUEUE
    u32 sched_version, kiq_version, sched_rptr, sched_wptr, mepc, mcause, ring_fence_late, p0_pc_end;   // diagnostics after the last stage
};

// Actual same-boot evidence supplied by the Navi33 PCI/DMA owner. Firmware
// metadata alone cannot supply these prerequisites. The owner holds the PCI
// initialization window, retains the mapped workspace and BAR2 until reboot,
// and has already received DisallowGfxOff from SMU13.0.7.
struct rn_navi33_compute_boot {
    u32 pci_device;
    u32 gc_major, gc_minor, gc_revision;
    u32 mp1_major, mp1_minor, mp1_revision;
    bool firmware_accepted, smu_verified, rlc_autoload_accepted;
    bool vmid0_ready, host_window_owned, gfxoff_disabled;
    u32 cp_stat, rlc_bootload_status;
    struct rn_cp_start cp_start;
    u32 mes_start[4];
};

enum rn_navi33_compute_error {
    RN_NAVI33_COMPUTE_OK = 0,
    RN_NAVI33_COMPUTE_WRONG_ASIC,
    RN_NAVI33_COMPUTE_NOT_READY,
    RN_NAVI33_COMPUTE_BAD_PC,
    RN_NAVI33_COMPUTE_BAD_WORKSPACE,
    RN_NAVI33_COMPUTE_NO_DOORBELL,
    RN_NAVI33_COMPUTE_ALREADY_STARTED,
    RN_NAVI33_COMPUTE_RLC_CHANGED,
    RN_NAVI33_COMPUTE_MES_FAILED,
    RN_NAVI33_COMPUTE_SUBMIT_FAILED,
    RN_NAVI33_COMPUTE_FENCE_TIMEOUT,
    RN_NAVI33_COMPUTE_OUTPUT_MISMATCH,
    RN_NAVI33_COMPUTE_REMOVE_FAILED,   // the scheduler did not take the queue away
    RN_NAVI33_COMPUTE_MAP_FAILED,       // the scheduler did not map the queue again
    RN_NAVI33_IRQ_WRONG_ASIC,           // this card is not the Navi 33
    RN_NAVI33_IRQ_BAD_RING,             // the ring of the interrupt handler is not usable
};

struct rn_navi33_compute_result {
    u32 error, step;
    u32 cp_stat_before, cp_stat_after, rlc_bootload_before, mec_control;
    u32 rs64_pfp_lo, rs64_pfp_hi, rs64_me_lo, rs64_me_hi, rs64_mec_lo, rs64_mec_hi;
    u32 rs64_programmed;   // 1 when the driver wrote the entry points
    u32 rs64_write_ok;     // 1 when the read back after the write is the value that was written
    u32 rs64_previously_programmed;   // 1 when the card held a value that is not the reset default
    u32 cp_stat_final, cp_busy_polls;   // the command processor after the entry points were written
    struct rn_mes_result mes;
    u32 output_before, output, fence_before, fence, polls;
    u32 fault_status, fault_addr_lo, fault_addr_hi;
    int submit_rc, verified;
};

// One bounded native GC/MES initialization, followed at max_mes_step=5 by
// a real 1x1x1 global-store shader and CPU readback. max_mes_step=0 only
// configures GC; 1..4 stop at the existing MES checkpoints. This does not
// expose a userspace queue or run a graphics-ring test. The caller must
// allocate result outside the small kernel stack.
// The shader writes its one dword into the buffer the caller names
// (out_gpu_va is its address in the GART window, out_cpu the same page in
// host memory): the output is a buffer of its own, so a user process can
// map it and read what the GPU wrote.
void rn_navi33_native_compute(struct rn_device *adev,
    const rn_mes::Workspace &workspace, const struct rn_gmc *gmc,
    const struct rn_navi33_compute_boot *boot, u32 max_mes_step,
    u64 out_gpu_va, void *out_cpu,
    void (*progress)(void *ctx, u32 step), void *ctx,
    struct rn_navi33_compute_result *result);
// The dispatch alone, into a buffer the caller names: the diagnostic shader
// writes 0x600dc0de into the first dword of that buffer and the GPU writes a
// fence behind it. The boot path and the user client's request path share it.
// Returns RN_NAVI33_COMPUTE_OK or the reason it did not finish.
u32 rn_navi33_run_marker(struct rn_device *adev, const rn_mes::Workspace &workspace,
                         u64 out_gpu_va, void *out_cpu, struct rn_navi33_compute_result *result);
// The reset of the compute queue on Navi 33. The queue belongs to the MES: the
// scheduler maps it (ADD_QUEUE) and takes it away again (REMOVE_QUEUE). A
// reset is the mapping of the bring-up without the rest of the bring-up: the
// queue is removed from the scheduler, the software ring is emptied and its
// two pointers are put back to zero, the MQD is written again, the KIQ is told
// about the queues again and the queue is mapped again. The host side starts
// at the beginning of the ring again.
//
// What it cannot do is recover a queue that is stuck in the hardware: the
// scheduler is asked to take the queue away, and if it does not answer, the
// reset fails and says so (RN_NAVI33_COMPUTE_REMOVE_FAILED).
struct rn_navi33_mes_reset_result {
    u32 error, step;
    u32 remove_ok, remove_status;     // the scheduler took the queue away
    u32 add_ok, add_status;           // the scheduler mapped it again
    u32 q_active, q_doorbell_ctl, q_pipe, q_queue;
    u32 ring_wptr, ring_rptr;
    u32 fault_status;
};
u32 rn_navi33_mes_reset(struct rn_device *adev, const rn_mes::Workspace &workspace,
                        struct rn_navi33_mes_reset_result *result);
// Native legacy-queue MES bootstrap (steps 1..6). The caller retains a
// kWorkspaceBytes allocation with a real VMID0 mapping for setup, submits and
// resets. Host CPU pointers, VRAM offsets and GPU addresses remain separate.
// start[] is {pipe0 start lo, hi, pipe1 start lo, hi} from firmware headers.
// Doorbell aperture must already be mapped. Unverified process-queue steps
// >=7 and Navi33 hardware execution are rejected before any GPU I/O.
void rn_mes_start(struct rn_device *adev, const rn_mes::Workspace &workspace,
                  const struct rn_gmc *gmc, const u32 start[4], u32 max_step,
                  void (*progress)(void *ctx, u32 step), void *ctx,
                  struct rn_mes_result *res);
void rn_gc_safe_mode(struct rn_device *adev, int enter);
u32 rn_build_dispatch_ib(struct rn_device *adev, u32 *ib, u64 shader_va);
// The addresses a SET_SH_REG packet names for the compute state: pgm_lo,
// pgm_rsrc1, pgm_rsrc3, start_x, num_workgroups_x, resource_limits. A program
// that builds its own command buffer needs them, and they are the ones the
// driver writes itself.
void rn_compute_state_addresses(struct rn_device *adev, u32 out[6]);

// The way Linux runs compute queues (gfx_v11_0_kiq_* and gfx11_kiq_map_queues): the KIQ, a queue the firmware knows (ME 1, pipe 3,
// queue 0, announced to the RLC with RLC_CP_SCHEDULERS), is programmed through the CP_HQD_* registers; the compute queue is then handed to
// the firmware with SET_RESOURCES and MAP_QUEUES from a complete MQD in memory (ME 1, pipe 0, queue 3, doorbell slot mec_ring0 + 1 =
// dword 8). Afterwards rn_compute_submit_ib and rn_compute_diag work on that mapped queue. Needs a doorbell (rn_set_doorbell).
// kiq_off and queue_off are VRAM offsets of two 24 KB areas (ring, MQD at +0x2000, EOP at +0x4000).
// max_step stops early, to find a step that hangs the machine: 1 RLC_CP_SCHEDULERS, 2 + program the KIQ registers, 3 + the compute queue's
// MQD, 4 + SET_RESOURCES/MAP_QUEUES and the KIQ doorbell. progress (if set) receives the step about to run, before it runs.
void rn_kiq_map_compute(struct rn_device *adev, u64 va_base, u64 kiq_off, u64 queue_off, u32 max_step, void (*progress)(void *ctx, u32 step),
                        void *progress_ctx, bool rlc_sched, u32 kiq_pipe, u32 kiq_queue, struct rn_kiq_result *res);

void rn_ih_enable(struct rn_device *adev, u64 va_base, u64 ring_vram_offset, u32 ring_bytes, u64 wptr_shadow_vram_offset, int msi);
// Acknowledge: the read pointer is set to the current write pointer (which re-arms the next MSI). Returns the write pointer.
u32 rn_ih_ack(struct rn_device *adev, u32 ring_bytes);
void rn_ih_read(struct rn_device *adev, u64 ring_vram_offset, u64 wptr_shadow_vram_offset, struct rn_ih_result *res);

// The interrupt owner of the compute queue on Navi 33: the card raises the
// end-of-pipe interrupt of the compute pipe when the queue has finished a
// job, and the entry arrives in the interrupt handler ring of the OSSSYS
// block. The driver owns that interrupt: the ring is programmed, the
// interrupt is enabled in the pipe, and an interrupt source is attached to
// the card.
struct rn_navi33_irq_result {
    u32 ih_rb_cntl;         // the ring control register after the setup
    u32 ih_base_lo, ih_base_hi;
    u32 ih_wptr, ih_rptr;
    u32 me_int_cntl;        // CP_ME1_PIPE0_INT_CNTL
    u32 entries;            // the entries the card wrote since the ring was armed
    u32 eop_entries;        // the end-of-pipe interrupts among them
    u32 vcn_trap_entries;   // VCN 4.0.4 unified queue trap interrupts (0x10 / 114, 119)
    u32 sdma_trap_entries;  // SDMA 6.0.2 trap/fence interrupts (0x0A / 49, 67)
    u32 dcn_vupdate_entries; // DCN 3.2.1 OTG0 VUPDATE_NO_LOCK (0x04 / 0x57) interrupts
    u32 dcn_vstartup_entries; // DCN 3.2.1 OTG0 VSTARTUP (0x04 / 0x3C) interrupts
    u32 dcn_hpd_entries;    // DCN 3.2.1 HPD1..6 (0x04 / 9) interrupts
    u32 dcn_pflip_entries;  // DCN 3.2.1 HUBP0..3 flip (0x04 / 0x4F..0x52) interrupts
    u32 dcn_pipe_vupdate_entries[4];  // per-pipe OTG0..3 VUPDATE_NO_LOCK counts
    u32 dcn_pipe_vstartup_entries[4]; // per-pipe OTG0..3 VSTARTUP counts
    u32 dcn_pipe_pflip_entries[4];    // per-pipe HUBP0..3 flip counts
    u32 dcn_hpd_mask;                 // per-drain bitmask of HPD ctxId bits fired
    u32 dcn_vupdate_pipe_mask;        // per-drain bitmask of OTG pipes 0..3 fired
    u32 dcn_vstartup_pipe_mask;       // per-drain bitmask of OTG pipes 0..3 fired
    u32 dcn_pflip_pipe_mask;          // per-drain bitmask of HUBP pipes 0..3 fired
    u32 other_entries;      // the rest
    u32 last_client, last_src, last_ring_id, last_data0;
    u32 overflow;           // the card overran the ring: an entry was lost
    u32 processed;          // the byte pointer of the last entry that was read
    u32 error;
    // What the card wrote: the eight words of the first entry, and how many
    // entries came from which client (DCN, GFX, VCN, VMC, CP, and the rest).
    u32 first_words[8];
    u32 cli_dcn, cli_gfx, cli_vcn, cli_vmc, cli_cp, cli_other;
    // What the compute queue wrote into its end-of-pipe buffer: the CP puts
    // the timestamp of every finished job there, and the write pointer says
    // how many it wrote. The first entry lands at the dword the write pointer
    // started at, which is 8.
    u32 eop_wptr, eop_rptr;
    u32 eop_buf[8];
    u32 eop_buf_hi[8];    // the words after them: the entry the queue wrote
    // The end-of-pipe machinery of the queue: where its entries go, and
    // whether the fetcher that writes them is started.
    u32 eop_base_lo, eop_base_hi;
    u32 eop_control;
    u32 eop_fetch;        // CP_HQD_EOP_RPTR after the fetcher was started
    u32 eop_armed;        // 1 when the driver armed the machinery
    u32 eop_events;       // CP_HQD_EOP_EVENTS, the events the queue counts
    u32 eop_me_int;       // CP_ME1_PIPE0_INT_CNTL, read again after the work
    // The registers of the queue, read again: where the card writes its
    // end-of-pipe entries, and whether the firmware changed them.
    u32 eop_hw_base_lo, eop_hw_base_hi;
    u32 eop_hw_control;
    // The last fault of the memory controller: the card reports faults of
    // the virtual memory as interrupts of the client 0x12.
    u32 fault_addr_lo, fault_addr_hi;
    u32 fault_status;
};

// Programs the interrupt handler ring in the GART window and enables the
// end-of-pipe interrupt of the compute pipe, the way Linux does for a compute
// queue (ih_v6_0_enable_ring, gfx_v11_0_set_compute_eop_interrupt_state).
// ring_va is the address of the ring in the GART window, wptr_shadow_va the
// address of the word the card writes the write pointer back to. rearm tells
// whether writing the read pointer re-arms the interrupt: this driver has no
// doorbell for the read pointer (Linux rings one), so it always re-arms.
// Returns 0 when the owner is up.
int rn_navi33_irq_owner_enable(struct rn_device *adev, u64 ring_va, u32 ring_bytes, u64 wptr_shadow_va, int rearm,
                               struct rn_navi33_irq_result *out);

// Reads the entries the card wrote since the last call. ring is the host
// mapping of the ring, wptr_shadow the mapping of the word the card writes
// the write pointer back to. Returns the number of new entries.
u32 rn_navi33_irq_drain(struct rn_device *adev, const volatile u32 *ring, const volatile u32 *wptr_shadow,
                        u32 ring_bytes, struct rn_navi33_irq_result *state);

// What the compute queue wrote into its end-of-pipe buffer, and how far the
// end-of-pipe write pointer went. When the buffer stays empty, the fetcher
// that fills it never ran, and no interrupt can come from it.
int rn_navi33_irq_eop_state(struct rn_device *adev, struct rn_navi33_irq_result *out);

// Arms the end-of-pipe machinery of the compute queue: the buffer the card
// writes its end-of-pipe entries to, and the fetcher that writes them.
//
// The card raises the end-of-pipe interrupt of the compute pipe when the
// queue has finished a job, but only when the queue has a buffer for those
// entries and the fetcher that fills it. Linux gives every queue a buffer of
// its own (mes_v11_0_allocate_eop_buf) and starts the fetcher when it loads
// the queue (amdgpu_amdkfd_gfx_v11.c). eop_va is the address of the buffer in
// the GART window, eop_cpu its mapping for the driver, eop_bytes its size.
// Returns 0 when the machinery is armed.
int rn_navi33_irq_eop_arm(struct rn_device *adev, u64 eop_va, volatile u32 *eop_cpu,
                          u32 eop_bytes, struct rn_navi33_irq_result *out);

// Opt-in Navi 33 MES-managed SDMA 6.0.2 legacy queue (queue 0 on engine 0).
// Workspace layout follows RedNavi/navi33_sdma_queue.h (28 KiB GART-mapped host BO).
struct rn_navi33_sdma_queue {
    u64 workspace_gpu_va;
    volatile u32 *workspace_cpu;
    u32 workspace_bytes;
    u32 wptr_dwords;
    u32 fence_seq;
    int active;
};

struct rn_navi33_sdma_result {
    u32 step;
    u32 s2a_before, s2a_after;
    u32 add_ok, add_status;
    u32 fence_expected, fence_observed;
    u32 fault_status;
    int ok;
};

// Map SDMA 6.0.2 legacy queue 0 via MES ADD_QUEUE (MES_QUEUE_TYPE_SDMA, map_legacy_kq = 1)
// after steering NBIO S2A_DOORBELL_ENTRY_2_CTRL and programming struct v11_sdma_mqd.
int rn_navi33_sdma_queue_map(struct rn_device *adev, struct rn_navi33_sdma_queue *q,
                             struct rn_navi33_sdma_result *res);
// Unmap SDMA 6.0.2 legacy queue 0 via MES REMOVE_QUEUE on teardown or reset.
void rn_navi33_sdma_queue_unmap(struct rn_device *adev, struct rn_navi33_sdma_queue *q);
// Fill `bytes` of device-local VRAM at `vram_offset` with 32-bit `value` using SDMA 6.0 CONST_FILL
// and wait synchronously for the SDMA fence to retire.
int rn_navi33_sdma_fill_vram(struct rn_device *adev, struct rn_navi33_sdma_queue *q,
                             u64 vram_offset, u32 value, u64 bytes, int interrupt);
// Submit a user VMID-aware SDMA 6.0 IB + fence (+ optional trap IRQ).
int rn_navi33_sdma_submit_ib(struct rn_device *adev, struct rn_navi33_sdma_queue *q,
                             u64 ib_va, u32 ib_dwords, u64 fence_va, u32 fence_value,
                             u32 vmid, int interrupt);
// Fallback kernel device-local VRAM constant fill via GFX11 PKT3_DMA_DATA on the active compute queue
// (works even when SDMA is not mapped).
int rn_navi33_cp_dma_fill_vram_submit(struct rn_device *adev, u64 vram_offset, u32 value, u64 bytes,
                                      u64 scratch_ib_va, volatile u32 *scratch_ib_cpu, u32 scratch_ib_bytes,
                                      u64 fence_va, u32 *fence_seq, u32 *submitted_seq);
int rn_navi33_cp_dma_fill_vram_wait(volatile u32 *fence_cpu, u32 seq);
int rn_navi33_cp_dma_fill_vram(struct rn_device *adev, u64 vram_offset, u32 value, u64 bytes,
                               u64 scratch_ib_va, volatile u32 *scratch_ib_cpu, u32 scratch_ib_bytes,
                               u64 fence_va, volatile u32 *fence_cpu, u32 *fence_seq);

// Production Navi 33 hung queue recovery (opt-in via rednavi_navi33_hang_reset=1):
// sends MES_SCH_API_RESET for the target legacy queue (GFX or Compute), then falls
// through to REMOVE_QUEUE + MQD/ring rebuild + ADD_QUEUE + liveness test.
int rn_navi33_mes_reset_queue(struct rn_device *adev, int gfx, u32 info[4]);

#ifdef __cplusplus
}
#endif

#endif
