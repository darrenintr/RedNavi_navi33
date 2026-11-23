// SPDX-License-Identifier: BSD-3-Clause
// Compile the actual driver into this translation unit and drive the Navi 33
// MES queue reset against a host-backed workspace: what the scheduler is
// asked to do, what the software ring looks like afterwards, and what
// happens when the scheduler does not answer.
//
// The stubs stand in for the firmware: they answer the scheduler frames and
// report one active HQD. They do not emulate a GPU.
#include <cassert>
#include <cstdio>
#include <vector>
#include "../../RedNavi/gfx11.cpp"

static uint32_t *gMemory = nullptr;      // the workspace, in host memory
static bool gSchedulerAnswers = true;    // the firmware gets through the frames
static u32 gActiveAddr = 0, gDoorbellCtlAddr = 0, gGfxCntlAddr = 0;
static u32 gSelectedPipe = 0xffffffffu, gSelectedQueue = 0xffffffffu;
static const u32 kTestDoorbell = 6;      // mec_ring0 << 1, the doorbell of the legacy queue
static const u32 kTestPipe = 0, kTestQueue = 2;

// asic.cpp owns the register-offset table pointer of the kext; the test device is the 11.0.3 variant, the primary table.
const struct rn_gc_offsets *rn_gc = &kRNGcOffsets_primary;
extern "C" {
IOLock *IOLockAlloc(void) { return nullptr; }
void IOLockFree(IOLock *) {}
void IOLockLock(IOLock *) {}
void IOLockUnlock(IOLock *) {}
void IOLog(const char *, ...) {}
void rn_delay_us(unsigned long) {}
void rn_sleep_ms(unsigned long) {
    // The scheduler answers the frame: its completion fence reaches the
    // number of the frame and the api_status word is not zero.
    if (gSchedulerAnswers && gMemory) {
        gMemory[gMesCtx.ringFenceOff / 4] = gMesCtx.seq;
        gMemory[gMesCtx.apiStatusOff / 4] = 1;
    }
}
uint64_t rn_now_ns(void) {
    static uint64_t now = 0;
    now += 1000000ull;
    return now;
}
u32 rn_rreg32(rn_device *, u32 reg) {
    // The one queue of the card is active; the others are not.
    if (reg == gActiveAddr)
        return (gSelectedPipe == kTestPipe && gSelectedQueue == kTestQueue) ? 1u : 0u;
    if (reg == gDoorbellCtlAddr) return kTestDoorbell << 2;  // and carries our doorbell
    return 0;
}
void rn_wreg32(rn_device *, u32 reg, u32 value) {
    // The queue the driver selects is in GRBM_GFX_CNTL.
    if (reg == gGfxCntlAddr) {
        gSelectedPipe = (value >> GRBM_GFX_CNTL__PIPEID__SHIFT) & (GRBM_GFX_CNTL__PIPEID_MASK >> GRBM_GFX_CNTL__PIPEID__SHIFT);
        gSelectedQueue = (value >> GRBM_GFX_CNTL__QUEUEID__SHIFT) & (GRBM_GFX_CNTL__QUEUEID_MASK >> GRBM_GFX_CNTL__QUEUEID__SHIFT);
    }
}
u32 rn_vram_rd32(rn_device *, u64) { assert(false); return 0; }   // the workspace is host memory
void rn_vram_wr32(rn_device *, u64, u32) { assert(false); }
}

// The frames the driver put into the scheduler ring, in the order it sent them.
static const union MESAPI__REMOVE_QUEUE *removeFrame(const std::vector<uint32_t> &memory) {
    return reinterpret_cast<const union MESAPI__REMOVE_QUEUE *>(
        memory.data() + (rn_mes::kSchedulerBlock + rn_mes::kRingAt) / 4);
}
static const union MESAPI__ADD_QUEUE *addFrame(const std::vector<uint32_t> &memory) {
    // The remove frame, the query frame, then the add frame.
    return reinterpret_cast<const union MESAPI__ADD_QUEUE *>(
        memory.data() + (rn_mes::kSchedulerBlock + rn_mes::kRingAt) / 4 + 2 * API_FRAME_SIZE_IN_DWORDS);
}

int main() {
    std::vector<uint32_t> memory(rn_mes::kWorkspaceBytes / 4, 0);
    std::vector<uint64_t> doorbells(4096, 0);
    gMemory = memory.data();
    rn_set_doorbell(doorbells.data(), kTestDoorbell);

    rn_device device{};
    device.gfxhub_variant = RN_GFXHUB_NAVI33_V3_0;
    gActiveAddr = gfxSoc15Offset(&device, RN_GC_HWIP, 0, regCP_HQD_ACTIVE_BASE_IDX, regCP_HQD_ACTIVE);
    gDoorbellCtlAddr = gfxSoc15Offset(&device, RN_GC_HWIP, 0, regCP_HQD_PQ_DOORBELL_CONTROL_BASE_IDX, regCP_HQD_PQ_DOORBELL_CONTROL);
    gGfxCntlAddr = gfxSoc15Offset(&device, RN_GC_HWIP, 0, regGRBM_GFX_CNTL_BASE_IDX, regGRBM_GFX_CNTL);

    const u64 gpuBase = 0x7fff00200000ull;
    const rn_mes::Workspace workspace = rn_mes::Workspace::host(
        rn_mes::GpuVa(gpuBase), memory.data(), rn_mes::kWorkspaceBytes);
    gMesMemory = workspace;
    gMesMemoryError = rn_mes::Error::Ok;
    gMapped = true;
    gMappedUsesMes = true;
    gMappedRingOff = rn_mes::kComputeBlock;
    gMappedRingAt = rn_mes::kRingAt;
    gMappedRingBytes = rn_mes::kComputeRingBytes;
    gMappedDoorbell = kTestDoorbell;
    gMappedPipe = kTestPipe;
    gMappedQueue = kTestQueue;
    gMappedWptr = 1234;                      // the driver thinks the ring is somewhere
    gMesCtx = {};
    gMesCtx.valid = true;
    gMesCtx.schedOff = rn_mes::kSchedulerBlock;
    gMesCtx.qOff = rn_mes::kComputeBlock;
    gMesCtx.ringFenceOff = rn_mes::kSharedBlock + 0x20;
    gMesCtx.apiStatusOff = rn_mes::kSharedBlock + 0x100;
    gMesCtx.doorbell = kTestDoorbell;
    gMesCtx.pipe = kTestPipe;
    gMesCtx.queue = kTestQueue;

    // The ring of the queue holds the packets of an earlier round.
    for (u32 o = 0; o < rn_mes::kComputeRingBytes; o += 4)
        memory[(rn_mes::kComputeBlock + rn_mes::kRingAt + o) / 4] = 0xdeadbeef;
    memory[(rn_mes::kComputeBlock + rn_mes::kWptrAt) / 4] = 0x40;
    memory[(rn_mes::kComputeBlock + rn_mes::kRptrAt) / 4] = 0x20;

    rn_navi33_mes_reset_result result{};
    const u32 err = rn_navi33_mes_reset(&device, workspace, &result);
    if (err != RN_NAVI33_COMPUTE_OK)
        std::printf("reset failed: error %u, step %u, removed %u, mapped %u\n",
                    result.error, result.step, result.remove_ok, result.add_ok);
    assert(err == RN_NAVI33_COMPUTE_OK);
    assert(result.remove_ok == 1 && result.add_ok == 1);
    assert(result.step == 5);

    // The scheduler was asked to take the queue away, with the queue it knows.
    const union MESAPI__REMOVE_QUEUE *rq = removeFrame(memory);
    assert(rq->header.type == MES_API_TYPE_SCHEDULER);
    assert(rq->header.opcode == MES_SCH_API_REMOVE_QUEUE);
    assert(rq->header.dwsize == API_FRAME_SIZE_IN_DWORDS);
    assert(rq->pipe_id == kTestPipe && rq->queue_id == kTestQueue);
    assert(rq->queue_type == MES_QUEUE_TYPE_COMPUTE);
    assert(rq->doorbell_offset == kTestDoorbell);
    assert(rq->unmap_legacy_queue == 1);

    // And to map it again, with the MQD and the write pointer of the queue.
    const union MESAPI__ADD_QUEUE *aq = addFrame(memory);
    assert(aq->header.type == MES_API_TYPE_SCHEDULER);
    assert(aq->header.opcode == MES_SCH_API_ADD_QUEUE);
    assert(aq->header.dwsize == API_FRAME_SIZE_IN_DWORDS);
    assert(aq->pipe_id == kTestPipe && aq->queue_id == kTestQueue);
    assert(aq->queue_type == MES_QUEUE_TYPE_COMPUTE);
    assert(aq->doorbell_offset == kTestDoorbell);
    assert(aq->map_legacy_kq == 1);
    assert(aq->mqd_addr == gpuBase + rn_mes::kComputeBlock + rn_mes::kMqdAt);
    assert(aq->wptr_addr == gpuBase + rn_mes::kComputeBlock + rn_mes::kWptrAt);

    // The KIQ was told about the queues again, as the bring-up does.
    const uint32_t *kiq = memory.data() + (rn_mes::kKiqBlock + rn_mes::kRingAt) / 4;
    assert(kiq[0] == RN_PACKET3(0xA0u, 6));

    // The software ring is empty again and both its pointers are at zero:
    // the GPU would otherwise run the packets of the round before.
    for (u32 o = 0; o < rn_mes::kComputeRingBytes; o += 4)
        assert(memory[(rn_mes::kComputeBlock + rn_mes::kRingAt + o) / 4] == 0);
    assert(memory[(rn_mes::kComputeBlock + rn_mes::kWptrAt) / 4] == 0);
    assert(memory[(rn_mes::kComputeBlock + rn_mes::kRptrAt) / 4] == 0);
    assert(gMappedWptr == 0);
    // The MQD was written again.
    assert(memory[(rn_mes::kComputeBlock + rn_mes::kMqdAt) / 4] == 0xC0310800u);
    // The HQD was looked for again and found.
    assert(result.q_active & 1u);
    assert(result.q_pipe == kTestPipe && result.q_queue == kTestQueue);

    // A scheduler that does not answer: the reset fails, and nothing of the
    // queue is touched - the ring keeps the packets of the round before.
    gSchedulerAnswers = false;
    for (u32 o = 0; o < rn_mes::kComputeRingBytes; o += 4)
        memory[(rn_mes::kComputeBlock + rn_mes::kRingAt + o) / 4] = 0xfeedface;
    memory[(rn_mes::kComputeBlock + rn_mes::kWptrAt) / 4] = 0x40;
    rn_navi33_mes_reset_result failed{};
    assert(rn_navi33_mes_reset(&device, workspace, &failed) == RN_NAVI33_COMPUTE_REMOVE_FAILED);
    assert(failed.remove_ok == 0 && failed.add_ok == 0);
    assert(failed.step == 1);
    assert(memory[(rn_mes::kComputeBlock + rn_mes::kRingAt) / 4] == 0xfeedface);
    assert(memory[(rn_mes::kComputeBlock + rn_mes::kWptrAt) / 4] == 0x40);

    // A card that is not a Navi 33: no reset at all.
    device.gfxhub_variant = RN_GFXHUB_NAVI32_V3_0_3;
    rn_navi33_mes_reset_result wrong{};
    assert(rn_navi33_mes_reset(&device, workspace, &wrong) == RN_NAVI33_COMPUTE_WRONG_ASIC);

    std::puts("Actual runtime: MES queue reset frames, ring rebuild and failure paths PASS");
}
