// SPDX-License-Identifier: BSD-3-Clause
// Included after IOAccelRedNaviClient. All target state except BO references
// belongs to modeLock. No client, VM or BO lock is taken under modeLock.
bool RedNaviProbe::canRenderLocked(const IOAccelRedNaviClient *client) const {
    return renderEnabled && client && client->controlOnly && displayRoleTask &&
        client->importTask == displayRoleTask && directScanoutPermittedLocked(client) &&
        !directScanoutOwner && !legacyScanoutOwner && !armedFlip.valid &&
        !directFlipFailed && !rendered.revoked && (!renderOwner || renderOwner == client) &&
        navi33Card && navi33NativeReady && liveScanoutEnabled && liveSurface.valid &&
        navi33Scan.known && navi33Scan.ownCount >= 2 && cpuScanoutFlipEnabled &&
        navi33DepthIndex == 0 && !navi33Dpms.isAsleep() &&
        liveSurface.width == 1920 && liveSurface.height == 1080 && liveSurface.pitchBytes == 7680;
}

// A pin protects the physical pages, not the identity of a GPU VA. Revoke
// before removing any part of the target bindings, including sparse cuts.
// Also close the race between resolving a new pool and publishing its pins.
void RedNaviProbe::renderUnmap(task_t task, uint64_t va, uint64_t length) {
    if (!modeLock || !task || task != __atomic_load_n(&displayRoleTask, __ATOMIC_ACQUIRE)) return;
    RNLockGuard guard(modeLock);
    if (task != displayRoleTask) return;
    ++renderMapChanges;
    if (renderOwner && !rendered.revoked && rendered.overlaps(va, length)) {
        rendered.invalidate();
        rendered.revoked = true;
    }
}

bool RedNaviProbe::pinRenderTargets(task_t task, const rn_uc_dcn_targets &in,
                                    rn_dcn_scanout::BoundTargets::Pin (&pins)[RN_DCN_TARGET_COUNT], uint32_t &producer,
                                    const uint64_t *extra) {
    const unsigned count = extra ? RN_DCN_TARGET_COUNT : 3;
    producer = 0;
    if (!task || !queueLock || !boLock) return false;
    IOAccelRedNaviClient *work = nullptr;
    {
        RNLockGuard guard(queueLock);
        // A GPU VA has meaning only in its originating VM. Never guess
        // between two open work connections even if the number looks unique.
        for (uint32_t i = 0; i < kMaxClients; ++i) {
            auto *c = clients[i];
            if (!c || c->controlOnly || c->vmSlot <= 0 || c->importTask != task) continue;
            if (work) return false;
            work = c;
        }
        if (!work) return false;
        work->retain();
    }
    bool valid = false;
    {
        RNLockGuard guard(work->lock);
        if (!work->closing && work->vmSlot > 0 && work->ownerTag && !work->dmaStalled &&
            work->importTask == task && work->maps && work->boIdx) {
            RNLockGuard bg(boLock);
            for (unsigned i = 0; i < count; ++i) {
                const uint64_t address = i < 3 ? in.gpu_va[i] : extra[i - 3];
                for (uint32_t j = 0; j < work->mapHighWater; ++j) {
                    const auto &m = work->maps[j];
                    if (!m.used || m.prt || address < m.va || address - m.va >= m.size) continue;
                    const int idx = work->boOf(m.handle);
                    if (idx < 0 || !work->boChargedVram(m.handle - 1)) break;
                    const RNBo &bo = bos[idx];
                    if (bo.fixed || bo.quarantined || bo.imported || bo.gart ||
                        (bo.dom != RN_BO_VRAM && bo.dom != RN_BO_VRAM_VISIBLE)) break;
                    uint64_t off = 0;
                    if (!rendered.bounds(address, m.va, m.size, uint64_t(m.offsetPages) << 12,
                                         bo.size, bo.vramOff, off)) break;
                    pins[i] = {idx, address, off};
                    break;
                }
            }
            if (rendered.distinct(pins, count)) {
                unsigned held = 0;
                while (held < count && rn_bo_add_ref(&bos[pins[held].bo].extraRefs)) ++held;
                valid = held == count;
                if (valid) producer = work->ownerTag;
                else
                    while (held) rn_bo_drop_ref(&bos[pins[--held].bo].extraRefs);
            }
        }
    }
    work->release();
    return valid;
}

IOReturn RedNaviProbe::acquireRenderTarget(const IOAccelRedNaviClient *client,
                                          const rn_uc_dcn_targets &in, rn_uc_dcn_lease &out,
                                          const uint64_t *extra) {
    const unsigned count = extra ? RN_DCN_TARGET_COUNT : 3;
    out = {};
    if (!modeLock || !client || !client->controlOnly || !client->importTask ||
        current_task() != client->importTask) return kIOReturnNotPermitted;
    if ((extra || !renderExclusive) && in.reserved != RN_DCN_TARGET_HOST_VALID) return kIOReturnNotPermitted;
    if (!in.iosurface_id || in.reserved > RN_DCN_TARGET_HOST_VALID || in.format != RN_DCN_TARGET_BGRA8 ||
        in.width != 1920 || in.height != 1080 || in.pitch != 7680) return kIOReturnBadArgument;
    // Check both observations before the expensive first pin. The general
    // direct queue also knows scaled surfaces and old Accel2 destinations.
    bool nativeRequest = false;
    auto admitted = [&]() -> IOReturn {
        if (!canRenderLocked(client)) return kIOReturnNotReady;
        // Private pins never alias the CPU scanout slots. Overlap only
        // coherent writes to another known IOSurface, never an exclusive
        // pass, a writer with unknown source, or a stale mode generation.
        if (cpuWriter.busy() && !(nativeRequest && cpuWriter.disjoint(in.iosurface_id))) {
            if (nativeRequest) ++rendered.nativeCpuBusy;
            return kIOReturnNotReady;
        }
        if (!rendered.admitsWriter(in.iosurface_id, nativeRequest && extra && renderOwner == client)) {
            if (nativeRequest) ++rendered.nativeWritingBusy;
            return kIOReturnNotReady;
        }
        if (!directScanout.knows(in.iosurface_id) || !rendered.pool.knows(in.iosurface_id))
            return kIOReturnNotFound;
        return kIOReturnSuccess;
    };
    using Pin = rn_dcn_scanout::BoundTargets::Pin;
    uint32_t producer = 0;
    auto acquireLocked = [&](const Pin *pins) -> IOReturn {
        uint32_t base = 0;
        if (!ipBase(kRNHwIdDmu, &base, 2)) return kIOReturnNotReady;
        const int status = refreshNavi33Flip(base);
        if (status != kScanOk && !(status == kScanPending && navi33Scan.pendingSurface))
            return kIOReturnNotReady;
        if (pins) {
            for (unsigned i = 0; i < count; ++i) rendered.pins[i] = pins[i];
            renderOwner = client;
        }
        const auto inUse = navi33SurfaceAt(navi33Scan.inuseMc);
        if (rendered.begin(in, inUse, navi33Scan.pendingSurface, out, extra)) {
            if (nativeRequest && cpuWriter.busy()) ++rendered.nativeOverlap;
            if (pins) rendered.producerTag = producer;
            return kIOReturnSuccess;
        }
        if (pins) {
            renderOwner = nullptr;
            for (auto &pin : rendered.pins) pin = {};
        }
        return kIOReturnNotReady;
    };

    uint32_t epoch;
    uint64_t maps;
    // Only classify validated HOST_VALID requests from the display task.
    // Completion may straddle a snapshot while modeLock is dropped to pin.
    auto resultLocked = [&](IOReturn rc, bool pinMiss = false) {
        if (nativeRequest && rc != kIOReturnSuccess) {
            if (rc == kIOReturnNotFound) ++rendered.nativeUnobserved;
            else if (pinMiss) ++rendered.nativePinMisses;
            else if (rc == kIOReturnBadArgument) ++rendered.nativeVaMismatches;
            else ++rendered.nativeBlocked;
            // There may never be a subsequent flip to publish this miss.
            publishNavi33ScanMaybe(false);
        }
        return rc;
    };
    {
        RNLockGuard guard(modeLock);
        nativeRequest = in.reserved == RN_DCN_TARGET_HOST_VALID && client->importTask == displayRoleTask;
        if (nativeRequest) ++rendered.nativeRequests;
        const IOReturn rc = admitted();
        if (rc != kIOReturnSuccess) return resultLocked(rc);
        // No VM work or lock handoff on an existing binding. Keep the
        // geometry, owner, address and live display checks on every lease.
        if (renderOwner)
            return resultLocked(rendered.matches(in, extra) ? acquireLocked(nullptr) : kIOReturnBadArgument);
        epoch = rendered.epoch;
        maps = renderMapChanges;
    }
    Pin candidate[RN_DCN_TARGET_COUNT] {};
    if (!pinRenderTargets(client->importTask, in, candidate, producer, extra)) {
        RNLockGuard guard(modeLock);
        ++rendered.pinMisses;
        return resultLocked(kIOReturnNotReady, true);
    }
    IOReturn rc = kIOReturnNotReady;
    {
        RNLockGuard guard(modeLock);
        if (!renderOwner && epoch == rendered.epoch && maps == renderMapChanges &&
            admitted() == kIOReturnSuccess)
            rc = acquireLocked(candidate);
        resultLocked(rc);
    }
    if (rc != kIOReturnSuccess) for (const auto &pin : candidate) if (pin.bo >= 0) destroyBo(pin.bo);
    return rc;
}
