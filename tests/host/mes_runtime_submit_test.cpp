// SPDX-License-Identifier: BSD-3-Clause
// Compile the actual driver in this translation unit so failures can be
// injected into its private queue state without adding test hooks to the kext.
// This tests software error propagation; it does not emulate GPU execution.
#include <cassert>
#include <cstdio>
#include <vector>
#include "../../RedNavi/gfx11.cpp"

static unsigned reads, writes, delays;
static bool poisonOnDelay;
static uint32_t *advanceRptrOnDelay;
// asic.cpp owns the register-offset table pointer of the kext; the test device is the 11.0.3 variant, the primary table.
const struct rn_gc_offsets *rn_gc = &kRNGcOffsets_primary;
extern "C" {
IOLock *IOLockAlloc(void) { return nullptr; }
void IOLockFree(IOLock *) {}
void IOLockLock(IOLock *) {}
void IOLockUnlock(IOLock *) {}
void IOLog(const char *, ...) {}
void rn_delay_us(unsigned long) {
    ++delays;
    if (poisonOnDelay) gMesMemoryError = rn_mes::Error::OutsideWorkspace;
    if (advanceRptrOnDelay) {
        ++*advanceRptrOnDelay;
        advanceRptrOnDelay = nullptr;
    }
}
void rn_sleep_ms(unsigned long) { ++delays; if (poisonOnDelay) gMesMemoryError = rn_mes::Error::OutsideWorkspace; }
uint64_t rn_now_ns(void) {          // a clock that moves, so that a bounded wait ends
    static uint64_t now = 0;
    now += 1000000ull;
    return now;
}
u32 rn_rreg32(rn_device *, u32) { ++reads; return 0; }
void rn_wreg32(rn_device *, u32, u32) { ++writes; }
u32 rn_vram_rd32(rn_device *, u64) { assert(false); return 0; }
void rn_vram_wr32(rn_device *, u64, u32) { assert(false); }
}

int main() {
    std::vector<uint32_t> memory(rn_mes::kWorkspaceBytes / 4);
    std::vector<uint64_t> doorbells(4096);
    rn_device device{};
    gMesMemory = rn_mes::Workspace::host(rn_mes::GpuVa(0x2000100000ull), memory.data(), rn_mes::kWorkspaceBytes);
    gGfxBlk = rn_mes::kGraphicsBlock;
    rn_set_doorbell(doorbells.data(), 6);
    const struct rn_gfx_ib one[1] = {{0x2000200000ull, 16}};
    assert(rn_gfx_submit_chain(&device, one, 1, 0x2000201000ull, 1, 2) == 0);
    assert(gGfxWptr == 24 && doorbells[kGfxDoorbell / 2] == 24 && gGfxLastVmid == 2);
    const auto previous = memory;
    const auto previousDoorbells = doorbells;
    auto gfxSubmit = [&]() { return rn_gfx_submit_chain(&device, one, 1, 0x2000201000ull, 1, 3); };
    rn_set_doorbell(nullptr, 6);
    assert(gfxSubmit() == -ENODEV);
    rn_set_doorbell(doorbells.data(), 6);
    gMesMemoryError = rn_mes::Error::OutsideWorkspace;
    assert(gfxSubmit() == -EIO);
    assert(gGfxWptr == 24 && gGfxLastVmid == 2 && memory == previous && doorbells == previousDoorbells);
    // Fail a read after entering the ring-space wait: return EIO after one
    // delay instead of spending 200000 polls and returning EAGAIN.
    gMesMemoryError = rn_mes::Error::Ok;
    gGfxWptr = kGfxRingBytes / 4 - 1;
    poisonOnDelay = true;
    delays = 0;
    assert(gfxSubmit() == -EIO && delays == 1);
    assert(gGfxWptr == kGfxRingBytes / 4 - 1 && gGfxLastVmid == 2 && doorbells == previousDoorbells);
    // A structurally valid allocation with an invalid runtime queue offset
    // causes the first backing read to fail, without a delay or doorbell.
    poisonOnDelay = false;
    gMesMemoryError = rn_mes::Error::Ok;
    gGfxBlk = rn_mes::kWorkspaceBytes;
    delays = 0;
    assert(gfxSubmit() == -EIO && delays == 0 && doorbells == previousDoorbells);
    gGfxBlk = rn_mes::kGraphicsBlock;
    // The emitter can fail after a valid rptr read. Its result must reach
    // the public submit even when the ring had room.
    gMesMemoryError = rn_mes::Error::Ok;
    gGfxBlk = rn_mes::kWorkspaceBytes - 0x2000;
    gGfxWptr = 0;
    assert(gfxSubmit() == -EIO && gGfxWptr == 0 && gGfxLastVmid == 2 && doorbells == previousDoorbells);
    // Inject a truncated ring with space for only the first eight words.
    // Even if the scalar fallback wrote a prefix, it must never publish it.
    gMesMemoryError = rn_mes::Error::Ok;
    gGfxBlk = rn_mes::kWorkspaceBytes - kRingAt - 4096;
    gGfxWptr = 4096 / 4 - 8;
    memory[(gGfxBlk + rn_mes::kRptrAt) / 4] = gGfxWptr;
    const auto shadow = (gGfxBlk + rn_mes::kWptrAt) / 4;
    memory[shadow] = memory[shadow + 1] = UINT32_MAX;
    const auto writesBefore = writes;
    assert(gfxSubmit() == -EIO && gGfxWptr == 4096 / 4 - 8 && gGfxLastVmid == 2);
    assert(memory[shadow] == UINT32_MAX && memory[shadow + 1] == UINT32_MAX);
    assert(writes == writesBefore && doorbells == previousDoorbells);

    gMapped = true;
    gMappedUsesMes = true;
    gMappedRingAt = rn_mes::kRingAt;
    gMappedRingBytes = rn_mes::kComputeRingBytes;
    gMappedWptr = gMappedRingBytes / 4 - 1;
    gMesMemoryError = rn_mes::Error::Ok;
    poisonOnDelay = true;
    delays = 0;
    assert(rn_compute_submit_ib(&device, 0, rn_mes::kComputeBlock, 4096, 0, 16, 0, 1, 0) == -EIO);
    assert(delays == 1 && gMappedWptr == gMappedRingBytes / 4 - 1 && doorbells == previousDoorbells);
    rn_set_doorbell(nullptr, 6);
    gMesMemoryError = rn_mes::Error::Ok;
    assert(rn_compute_submit_ib(&device, 0, rn_mes::kComputeBlock, 4096, 0, 16, 0, 1, 0) == -ENODEV);
    // Late frames reject a bad scheduler queue before waiting, even if the
    // old fence and status would otherwise look completed.
    rn_set_doorbell(doorbells.data(), 6);
    poisonOnDelay = false;
    gMesMemoryError = rn_mes::Error::Ok;
    gMesCtx = {};
    gMesCtx.valid = true;
    gMesCtx.schedOff = rn_mes::kWorkspaceBytes;
    gMesCtx.apiStatusOff = rn_mes::kSharedBlock + 0x100;
    gMesCtx.ringFenceOff = rn_mes::kSharedBlock + 0x20;
    memory[gMesCtx.ringFenceOff / 4] = 0xFFFF;
    u32 status = 0xFFFF;
    union MESAPI__ADD_QUEUE frame{};
    delays = 0;
    assert(!mesSendLate(&device, &frame, offsetof(union MESAPI__ADD_QUEUE, api_status) / 4, &status));
    assert(status == 0 && delays == 0 && gMesCtx.schedWptr == 0 && doorbells == previousDoorbells);
    // The chain of a job: the preamble and the command stream are one job, so that no job of another client can come between them. The packets
    // of both IBs are written together, with one frame control around them: 24 dwords for one IB, 32 for two.
    gGfxBlk = rn_mes::kGraphicsBlock;
    gMesMemoryError = rn_mes::Error::Ok;
    rn_set_doorbell(doorbells.data(), 6);
    gGfxWptr = 0;
    {
        const struct rn_gfx_ib chain[2] = {{0x2000200000ull, 16}, {0x2000202000ull, 16}};
        assert(rn_gfx_submit_chain(&device, chain, 2, 0x2000201000ull, 1, 2, false) == 0);
        assert(gGfxWptr == 32 && doorbells[kGfxDoorbell / 2] == 32 && gGfxLastVmid == 2);
        const uint32_t *ring0 = &memory[(rn_mes::kGraphicsBlock + kRingAt) / 4];
        assert(ring0[15] == (1u << 29));
        assert(rn_gfx_submit_chain(&device, chain, 2, 0x2000201000ull, 2, 2, true) == 0);
        assert(gGfxWptr == 64 && doorbells[kGfxDoorbell / 2] == 64);
        assert(ring0[32 + 15] == ((1u << 29) | (2u << 24)));
    }
    // Replay the same job at zero and across both ring and WPTR wrap.
    // Verify the entire packet, the shadow pointer and the actual kick.
    gGfxBlk = rn_mes::kGraphicsBlockDriver;
    gMappedDoorbell = kGfxDoorbell + 2;
    for (const bool gfx : {true, false}) {
        const auto block = gfx ? gGfxBlk : rn_mes::kComputeBlock;
        const uint32_t mask = (gfx ? kGfxRingBytes : gMappedRingBytes) / 4 - 1;
        const auto bell = (gfx ? kGfxDoorbell : gMappedDoorbell) / 2;
        auto &wptr = gfx ? gGfxWptr : gMappedWptr;
        auto &rptr = memory[(block + rn_mes::kRptrAt) / 4];
        auto submit = [&](uint32_t start, uint32_t read) {
            wptr = start;
            gGfxLastVmid = UINT32_MAX;
            rptr = read;
            memory[(block + rn_mes::kWptrAt) / 4 + 1] = UINT32_MAX;
            doorbells[bell] = UINT64_MAX;
            const int rc = gfx
                ? rn_gfx_submit_chain(&device, one, 1, 0x2000201000ull, 7, 2)
                : rn_compute_submit_chain(&device, 0, block, gMappedRingBytes, one, 1, 0x2000201000ull, 7, 2);
            assert(rc == 0 && gMesMemoryError == rn_mes::Error::Ok);
            assert(doorbells[bell] == wptr && memory[(block + rn_mes::kWptrAt) / 4] == wptr);
            assert(memory[(block + rn_mes::kWptrAt) / 4 + 1] == 0);
        };
        auto *ring = &memory[(block + rn_mes::kRingAt) / 4];
        submit(0, 0);
        const uint32_t n = gfx ? 24u : 16u;
        assert(wptr == n);
        const std::vector<uint32_t> linear(ring, ring + n);
        for (uint32_t i = 0; i <= mask; ++i) ring[i] = 0xA5A5A5A5;
        const uint32_t start = UINT32_MAX - 7;
        // With the reserved slot, rptr == start + n leaves n - 1 free.
        // Releasing one dword must suffice across ring and WPTR wrap.
        delays = 0;
        advanceRptrOnDelay = &rptr;
        submit(start, (start + n) & mask);
        assert(delays == 1 && !advanceRptrOnDelay);
        assert(wptr == start + n);
        for (uint32_t i = 0; i <= mask; ++i)
            assert(ring[(start + i) & mask] == (i < n ? linear[i] : 0xA5A5A5A5));
    }
    std::puts("Actual runtime: submit errors, no false success/kick, immediate poll abort, late-frame rejection, the chain of a job PASS");
}
