// SPDX-License-Identifier: BSD-3-Clause
// Compile the production binding and lock sequence against ordinary memory.
// No IOKit, MMIO, GPU submissions or firmware.
#include "rn_dcn_bound_targets.h"
#include "rn_gpu_client_policy.h"
#include "navi33_bo_lifetime.h"
#include <cassert>
#include <cstdio>

using namespace rn_dcn_scanout;
using task_t = unsigned;
using IOReturn = int;
enum { kIOReturnSuccess, kIOReturnNotPermitted, kIOReturnBadArgument,
       kIOReturnNotFound, kIOReturnNotReady, kScanOk, kScanFailed, kScanPending, kRNHwIdDmu };
static task_t current_task() { return 7; }

enum { mode = 1, queue = 2, work = 4, bo = 8 };
struct Lock { unsigned kind, entries = 0; };
static unsigned held;
struct RNLockGuard {
    Lock *lock;
    explicit RNLockGuard(Lock *l) : lock(l) {
        // Only work -> BO may nest. Never resolve pins under modeLock.
        assert(l && (!held || (held == work && l->kind == bo)));
        held |= l->kind;
        ++l->entries;
    }
    ~RNLockGuard() { held ^= lock->kind; }
};

struct RNBo {
    bool fixed = false, quarantined = false, imported = false, gart = false;
    uint32_t dom = RN_BO_VRAM, extraRefs = 0;
    uint64_t size = BoundTargets::bytes, vramOff = 0;
};
struct Map {
    bool used = true, prt = false;
    uint64_t va = 0, size = BoundTargets::bytes;
    uint32_t handle = 0, offsetPages = 0;
};
struct IOAccelRedNaviClient {
    bool controlOnly = false, closing = false, dmaStalled = false, admin = false;
    task_t importTask = current_task();
    uint32_t ownerTag = 21;
    int vmSlot = 1;
    Lock mutex {work};
    Lock *lock = &mutex;
    Map entries[3], *maps = entries;
    uint32_t mapHighWater = 3;
    int handles[3] = {0,1,2}, *boIdx = handles;
    unsigned refs = 1;
    uint64_t *mapChangeOnRelease = nullptr;
    void retain() { assert(held == queue); ++refs; }
    void release() {
        assert(!held && --refs == 1);
        if (mapChangeOnRelease) ++*mapChangeOnRelease;
    }
    int boOf(uint32_t handle) const {
        assert(held == (work | bo));
        return handle && handle <= 3 ? boIdx[handle - 1] : -1;
    }
    bool boChargedVram(uint32_t i) const { return i < 3 && boIdx[i] >= 0; }
};

struct RedNaviProbe {
    static constexpr unsigned kMaxClients = 3;
    Lock m {mode}, q {queue}, b {bo};
    Lock *modeLock = &m, *queueLock = &q, *boLock = &b;
    IOAccelRedNaviClient *clients[kMaxClients] {};
    const IOAccelRedNaviClient *renderOwner = nullptr;
    bool directScanoutOwner = false, legacyScanoutOwner = false, directFlipFailed = false;
    bool renderEnabled = true, renderExclusive = false, navi33Card = true, navi33NativeReady = true;
    bool liveScanoutEnabled = true, cpuScanoutFlipEnabled = true;
    uint32_t navi33DepthIndex = 0;
    task_t displayRoleTask = current_task();
    uint64_t renderMapChanges = 0;
    struct { bool valid = true; unsigned width = 1920, height = 1080, pitchBytes = 7680; } liveSurface;
    struct { bool known = true; uint32_t ownCount = 3, pendingSurface = 0, inuseMc = 0; } navi33Scan;
    struct { bool asleep = false; bool isAsleep() const { return asleep; } } navi33Dpms;
    ArmedFlip armedFlip;
    Queue directScanout;
    CpuWriter cpuWriter;
    BoundTargets rendered;
    RNBo bos[3];
    unsigned refreshes = 0;
    unsigned publishAttempts = 0;
    void publishNavi33ScanMaybe(bool force) {
        assert(held == mode && !force);
        ++publishAttempts;
    }
    int status = kScanOk;
    bool directScanoutPermittedLocked(const IOAccelRedNaviClient *c) const {
        assert(held == mode);
        return rn_gpu_client::mayAcquireDisplayLease(c->controlOnly,c->admin,displayRoleTask != 0,
                                                      c->importTask == displayRoleTask);
    }
    bool ipBase(int id, uint32_t *base, int segment) {
        assert(held == mode && id == kRNHwIdDmu && segment == 2);
        *base = 1;
        return true;
    }
    int refreshNavi33Flip(uint32_t base) {
        assert(held == mode && base == 1);
        ++refreshes;
        return status;
    }
    uint32_t navi33SurfaceAt(uint32_t index) const { return index; }
    void destroyBo(int i) {
        assert(!held && i >= 0 && i < 3 && !rn_bo_drop_ref(&bos[i].extraRefs));
    }
    bool canRenderLocked(const IOAccelRedNaviClient *) const;
    void renderUnmap(task_t, uint64_t, uint64_t);
    bool pinRenderTargets(task_t, const rn_uc_dcn_targets &, BoundTargets::Pin (&)[3], uint32_t &);
    IOReturn acquireRenderTarget(const IOAccelRedNaviClient *, const rn_uc_dcn_targets &, rn_uc_dcn_lease &);
};

#include "rn_dcn_target_binding.h"

int main() {
    RedNaviProbe probe;
    probe.rendered.init();
    IOAccelRedNaviClient control, producer, second;
    control.controlOnly = true;
    probe.clients[0] = &control;
    probe.clients[1] = &producer;
    rn_uc_dcn_targets req {17,1920,1080,7680,RN_DCN_TARGET_BGRA8,RN_DCN_TARGET_HOST_VALID,{}};
    for (unsigned i = 0; i < 3; ++i) {
        req.gpu_va[i] = producer.maps[i].va = 0x40000000u + i * 0x800000u;
        producer.maps[i].handle = i + 1;
        probe.bos[i].vramOff = 0x10000000u + i * 0x800000u;
    }
    rn_uc_dcn_lease out {};
    auto acquire = [&] {
        int rc = probe.acquireRenderTarget(&control,req,out);
        assert(!held && producer.refs == 1);
        if (rc) assert(!out.token && !out.surface && !out.reserved);
        return rc;
    };
    auto noPins = [&] {
        for (const auto &buffer : probe.bos) assert(!buffer.extraRefs);
        assert(!probe.renderOwner && !probe.rendered.producerTag);
    };
    control.importTask = 6;
    assert(acquire() == kIOReturnNotPermitted);
    assert(!probe.publishAttempts);
    control.importTask = current_task();
    assert(acquire() == kIOReturnNotFound);
    // If every request fails, no successful flip will publish the counters.
    assert(probe.publishAttempts == 1);
    probe.directScanout.observe(req.iosurface_id);
    // Old Accel2 or an ineligible plane can teach the general queue the
    // ID. It cannot justify pinning or taking over display ownership.
    assert(!probe.rendered.take(17,1,false));
    assert(acquire() == kIOReturnNotFound && !probe.q.entries && !probe.refreshes);
    noPins();
    assert(!probe.rendered.take(17,1,true));
    // A later non-native presentation of the same ID retracts the old
    // observation, without losing the general HiDPI destination.
    assert(probe.rendered.plan(17,2,false).hostValid);
    assert(probe.directScanout.knows(17));
    assert(acquire() == kIOReturnNotFound && !probe.q.entries && !probe.refreshes);
    noPins();
    assert(!probe.rendered.plan(17,3,true).surface);
    assert(probe.rendered.nativeUnobserved == 3 && probe.rendered.nativeRequests == 3);
    assert(!probe.rendered.nativeBlocked && probe.publishAttempts == 3);
    req.reserved = 0;
    assert(acquire() == kIOReturnNotPermitted);
    req.reserved = RN_DCN_TARGET_HOST_VALID;
    probe.navi33Dpms.asleep = true;
    assert(acquire() == kIOReturnNotReady);
    probe.navi33Dpms.asleep = false;
    probe.displayRoleTask = 6;
    control.admin = true;
    assert(acquire() == kIOReturnNotReady);
    control.admin = false;
    probe.displayRoleTask = current_task();
    probe.armedFlip.valid = true;
    assert(acquire() == kIOReturnNotReady);
    probe.armedFlip.valid = false;
    CpuScanoutSlot cpu {1,0,4096,BoundTargets::bytes};
    CpuScanoutLayout layout {1920,1080,7680,0,false};
    assert(probe.cpuWriter.begin(cpu,&layout));
    assert(acquire() == kIOReturnNotReady && probe.cpuWriter.finish(cpu));
    assert(probe.rendered.nativeBlocked == 3 && probe.rendered.nativeRequests == 6);
    assert(!probe.q.entries);
    probe.clients[2] = &second;
    assert(acquire() == kIOReturnNotReady && probe.rendered.pinMisses == 1);
    probe.clients[2] = nullptr;
    probe.bos[1].imported = true;
    assert(acquire() == kIOReturnNotReady && probe.rendered.pinMisses == 2);
    probe.bos[1].imported = false;
    probe.bos[2].extraRefs = UINT32_MAX;
    assert(acquire() == kIOReturnNotReady && probe.rendered.pinMisses == 3);
    probe.bos[2].extraRefs = 0;
    noPins();
    producer.ownerTag = 0;
    assert(acquire() == kIOReturnNotReady && probe.rendered.pinMisses == 4);
    assert(probe.rendered.nativePinMisses == 4 && probe.publishAttempts == 10);
    producer.ownerTag = 123;
    noPins();
    producer.mapChangeOnRelease = &probe.renderMapChanges;
    assert(acquire() == kIOReturnNotReady && !probe.refreshes);
    producer.mapChangeOnRelease = nullptr;
    noPins();
    probe.status = kScanFailed;
    assert(acquire() == kIOReturnNotReady);
    probe.status = kScanPending;
    assert(acquire() == kIOReturnNotReady); // unknown pending owner
    noPins();
    probe.navi33Scan.inuseMc = 4;
    probe.navi33Scan.pendingSurface = 5;
    probe.rendered.supersede(6);
    assert(acquire() == kIOReturnNotReady);
    noPins(); // Losing the last free target must not bind an unused pool.
    probe.rendered.latched();
    const unsigned missed = probe.publishAttempts;
    assert(!acquire() && out.surface == 6 && out.reserved == probe.rendered.epoch);
    assert(probe.publishAttempts == missed && probe.rendered.nativeAcquired == 1);
    assert(probe.rendered.producerTag == 123);
    for (const auto &buffer : probe.bos) assert(buffer.extraRefs == 1);
    const auto initial = out;
    const auto lookups = probe.q.entries, reads = probe.refreshes;
    assert(acquire() == kIOReturnNotReady && probe.refreshes == reads);
    assert(!probe.rendered.plan(17,1,false).hostValid); // writing, even while ineligible
    assert(probe.rendered.finish({initial.token,6,1,RN_DCN_FINISH_READY,0},true));
    assert(acquire() == kIOReturnNotFound && probe.refreshes == reads);
    assert(!probe.rendered.take(17,2) && probe.rendered.take(17,1) == 6);
    ++req.gpu_va[1];
    assert(acquire() == kIOReturnBadArgument);
    assert(probe.rendered.nativeVaMismatches == 1 && probe.rendered.nativeUnobserved == 4);
    assert(probe.rendered.nativeBlocked == 8 && probe.rendered.nativePinMisses == 4);
    assert(probe.rendered.nativeRequests == 18 && probe.publishAttempts == 17);
    --req.gpu_va[1];
    const unsigned locks = probe.m.entries;
    probe.renderExclusive = true;
    req.reserved = 0;
    assert(!acquire() && out.surface == 6 && out.token != initial.token);
    assert(probe.rendered.producerTag == 123);
    assert(probe.m.entries == locks + 1 && probe.q.entries == lookups && probe.refreshes == reads + 1);
    probe.renderUnmap(6,req.gpu_va[0],4096);
    probe.renderUnmap(current_task(),req.gpu_va[2] + BoundTargets::bytes,4096);
    assert(!probe.rendered.revoked);
    probe.renderUnmap(current_task(),req.gpu_va[2] + BoundTargets::bytes - 1,1);
    assert(probe.rendered.revoked && probe.rendered.epoch != out.reserved);
    assert(!probe.rendered.finish({out.token,6,3,RN_DCN_FINISH_READY,0},true));
    assert(probe.rendered.hostStale(17,3) && acquire() == kIOReturnNotReady);
    // Neither a successful exclusive lease nor its later refusal is a
    // HOST_VALID attempt, and neither produces an extra publication here.
    assert(probe.rendered.acquired == 2 && probe.rendered.nativeAcquired == 1);
    assert(probe.rendered.nativeRequests == 18 && probe.publishAttempts == 17);
    std::puts("DCN binding: verified task, pin lifetime, one-lock reuse and epoch checks passed");
}
