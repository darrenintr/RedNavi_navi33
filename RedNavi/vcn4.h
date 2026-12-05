// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026 Helemen7 and RedNavi contributors
//
// Kernel interface for Navi 33 (RX 7600) VCN 4.0.4 unified video queue.
#ifndef REDNAVI_VCN4_H
#define REDNAVI_VCN4_H

#include <amd/rn_device.h>

struct rn_vcn4_ring {
    u64 ring_gpu_va;        // GART address of the unified ring (4 KB aligned)
    volatile u32 *ring_cpu; // the ring in the kernel's address space
    u32 ring_bytes;         // a power of two, at least 4096
    u32 ring_dwords;        // ring_bytes / 4
    u32 wptr;               // the write pointer in dwords, already wrapped

    u64 shared_gpu_va;      // GART address of the firmware's shared page (amdgpu_vcn4_fw_shared on Linux)
    void *shared_cpu;
    u32 shared_bytes;       // whole pages

    u64 state_gpu_va;       // GART address of the VCPU's stack followed by its context
    u32 stack_bytes;        // 128 KB on Linux
    u32 context_bytes;      // 512 KB on Linux

    u64 fw_tmr_mc;          // where the PSP put the firmware (the fw_addr of its LOAD_IP_FW response)
    u32 fw_cache_bytes;     // the size of the first cache window: the microcode plus 8, in whole pages

    u32 gb_addr_config;     // GB_ADDR_CONFIG of the graphics core, for the tiling registers of the VCN

    u64 test_fence_gpu_va;  // GART address of the dword the start-up test has the firmware write
    volatile u32 *test_fence_cpu;

    u64 sram_gpu_va;        // GART address of the register list the PSP applies (the DPG "indirect SRAM" of Linux)
    u32 *sram_cpu;
    u32 sram_capacity;      // bytes
    u32 sram_bytes;         // bytes rn_vcn4_dpg_prepare filled

    volatile u32 *doorbell_cpu; // the ring's dword in the doorbell BAR, or null: the write pointer goes to its register
    u32 doorbell_index;     // that doorbell, in dwords

    int active;             // 1 once the ring passed the start-up tests
};

// What rn_vcn4_start saw. `step` is the last step that began:
//   1 the registers before anything is written      6 the VCPU is released and reports
//   2 the static power gates are opened             7 the ring is programmed
//   3 clocks, the memory interface, the multiplexers 8 the ring test: an END packet moves the read pointer
//   4 the cache and non-cache windows               9 the fence test: the firmware writes a dword
//   5 the tiling register, the VCPU's register access
struct rn_vcn4_result {
    u32 step;
    u32 power_status_before;
    u32 power_status_after;
    u32 vcn_status_before;
    u32 vcn_status_after;
    u32 pgfsm_status;
    u32 vcpu_cntl;
    u32 vcpu_resets;        // how many times the VCPU was reset again because it did not report
    u32 rptr_before;
    u32 rptr_after;
    u32 wptr_after;
    u32 test_fence_expected;
    u32 test_fence_observed;
    u32 trace[16];          // read-backs along the start, in the order rn_vcn4_start takes them
    int ok;
};

#ifdef __cplusplus
extern "C" {
#endif

int  rn_vcn4_lock_init(void);
void rn_vcn4_lock_free(void);

// Starts the VCN without dynamic power gating, the way Linux starts a VCN 4.0 whose power gating flags are
// off (vcn_v4_0_start below its DPG branch). The caller has powered the block up through the SMU and loaded
// the firmware through the PSP. Unverified on hardware.
int rn_vcn4_start(struct rn_device *adev, struct rn_vcn4_ring *ring, struct rn_vcn4_result *res);

// The start Linux uses on this card (vcn_v4_0_start_dpg_mode with the indirect register list), in two halves
// around the PSP command only the probe can send. rn_vcn4_dpg_prepare switches the block to dynamic power
// gating and fills ring->sram_cpu with the (register, value) pairs; the caller hands that list to the PSP
// (LOAD_IP_FW, type VCN0_RAM), which programs the registers the driver may not write on a secure part; then
// rn_vcn4_dpg_finish programs the unified ring and runs the two start-up tests. `step` is 11..13 in
// prepare and 14..16 (ring, ring test, fence test) in finish.
int rn_vcn4_dpg_prepare(struct rn_device *adev, struct rn_vcn4_ring *ring, struct rn_vcn4_result *res);
int rn_vcn4_dpg_finish(struct rn_device *adev, struct rn_vcn4_ring *ring, struct rn_vcn4_result *res);

// Submit one VMID-aware Indirect Buffer on the active VCN 4.0.4 unified ring and write
// `fence_seq` to `fence_gpu_va` on completion. Returns 0 on success, -EAGAIN if ring full,
// -ENODEV if inactive, -EINVAL on bad arguments.
int rn_vcn4_submit_ib(struct rn_device *adev, struct rn_vcn4_ring *ring,
                      u64 ib_va, u32 ib_dwords, u64 fence_gpu_va, u32 fence_seq, u32 vmid);
// Extended submit allowing hardware VCN_ENC_CMD_TRAP interrupt emission when the OSSSYS IH owner is armed.
int rn_vcn4_submit_ib_ex(struct rn_device *adev, struct rn_vcn4_ring *ring,
                         u64 ib_va, u32 ib_dwords, u64 fence_gpu_va, u32 fence_seq, u32 vmid, int emit_trap);

// Soft-reset the VCN 4.0.4 unified queue ring after a hang/timeout (FW_QUEUE_RING_RESET) and re-verify
// liveness with a fence self-test. Returns 0 when the queue is healthy again.
int rn_vcn4_soft_reset(struct rn_device *adev, struct rn_vcn4_ring *ring);

// The registers of the VCN for diagnostics: status, power status, VCPU control, read pointer, write pointer, power gate status.
void rn_vcn4_diag(struct rn_device *adev, u32 out[6]);

// Cleanly halt the VCN 4.0.4 VCPU on teardown.
void rn_vcn4_stop(struct rn_device *adev, struct rn_vcn4_ring *ring);

#ifdef __cplusplus
}
#endif

#endif
