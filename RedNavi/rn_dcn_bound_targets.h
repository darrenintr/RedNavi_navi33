// SPDX-License-Identifier: BSD-3-Clause
#pragma once
#include "rn_dcn_render_target.h"
#include "rn_uapi.h"

namespace rn_dcn_scanout {

// The CPU slots retain their original addresses and numbers 1..3. These
// separate scanout-only targets are linear ranges inside pinned private BOs.
struct BoundTargets {
    static constexpr uint32_t first = RN_DCN_TARGET_FIRST;
    static constexpr uint64_t bytes = 7680ull * 1080u;
    struct Pin {
        int bo = -1;
        uint64_t va = 0, off = 0;
    };
    static constexpr unsigned capacity = RN_DCN_TARGET_COUNT;
    static constexpr uint32_t allSlots = (2u << capacity) - 2;
    Pin pins[capacity] {};
    RenderTargets pool;
    RenderLease leases[capacity] {};
    uint32_t writingId[capacity] {};
    // A second coherent snapshot owns a different physical slot. Track the
    // exact older ticket, even if that slot is later reused for another ID.
    uint64_t predecessor[capacity] {};
    uint32_t unordered = 0;
    // Remember published hostless generations independently of the current
    // front. A CPU flip to B does not make the old host pages of A readable.
    struct Published { uint32_t id, seed, rejected; bool waiting, unknown; };
    static constexpr unsigned maxHostless = 32;
    Published hostless[maxHostless] {};
    // Only successful exclusive leases grow this prefix. A host-backed
    // desktop that never issued one has no stale generations to search.
    // The prefix may contain holes and survives mode changes and close.
    unsigned hostlessEnd = 0;
    uint32_t unknownHosts = 0;
    uint32_t producerTag = 0; // unique work connection at pin time, not the control client
    bool awaitingProducer = false;
    // Reserve one entry per destination before encoding. Never evict A
    // because B was updated often. Exhaustion means ordinary host rendering.
    Published *entry(uint32_t id) {
        Published *empty = nullptr;
        for (unsigned i = 0; i < hostlessEnd; ++i) {
            auto &p = hostless[i];
            if (p.id == id) return &p;
            if (!p.id && !empty) empty = &p;
        }
        if (empty || hostlessEnd == maxHostless) return empty;
        return &hostless[hostlessEnd];
    }
    uint32_t epoch = 1;
    uint32_t blocked = 0; // submitted and superseded before latch confirmation
    uint32_t blockedCpu = 0; // includes CPU flips superseded by private targets
    uint32_t lastId = 0, lastSeed = 0, lastSurface = 0;
    uint32_t acquired = 0, ready = 0, aborted = 0, refused = 0, presented = 0;
    bool revoked = false;
    // Native render slots always have an independent, synchronized host
    // image. Only these completed slots may be displaced before consumption.
    uint32_t nativePlanes = 0, nativeRequests = 0, pinMisses = 0;
    uint32_t nativeUnobserved = 0, nativePinMisses = 0, nativeVaMismatches = 0, nativeBlocked = 0;
    uint32_t coherent = 0, nativeAcquired = 0, nativeReady = 0, nativePresented = 0, nativeLatched = 0;
    uint32_t nativeEvicted = 0, nativeDisplaced = 0, nativeOtherSeed = 0, nativeAbsent = 0;
    uint32_t nativeHeld = 0, nativeCpuBusy = 0, nativeWritingBusy = 0, nativeOverlap = 0;
    uint32_t nativeFollowers = 0, nativeFollowerLatched = 0, nativeOutOfOrder = 0;
    uint32_t fallbackId = 0;
    Publication displaced[16] {};
    unsigned cursor = 0;
    bool native(uint32_t s) const { return (coherent & bit(s)) != 0; }

    static bool target(uint32_t s) { return s >= first && s < first + capacity; }
    static uint32_t bit(uint32_t s) { return target(s) ? 2u << (s - first) : 0; }
    void supersede(uint32_t surface) {
        blocked |= bit(surface);
        if (surface >= 1 && surface <= 3) blockedCpu |= 1u << surface;
    }
    void latched(uint32_t surface = 0) {
        if (native(surface)) {
            ++nativeLatched;
            if (predecessor[surface - first]) ++nativeFollowerLatched;
        }
        blocked = blockedCpu = 0;
    }
    bool overlaps(uint64_t va, uint64_t length) const {
        if (!length) return false;
        for (const auto &pin : pins) {
            if (pin.bo < 0) continue;
            if (va >= pin.va ? va - pin.va < bytes : pin.va - va < length) return true;
        }
        return false;
    }
    static bool bounds(uint64_t address, uint64_t va, uint64_t length, uint64_t offset,
                       uint64_t size, uint64_t vram, uint64_t &out) {
        if (!address || address < va || length < bytes || address - va > length - bytes ||
            offset > size || length > size - offset || vram > UINT64_MAX - size) return false;
        out = vram + offset + (address - va);
        return out && !(out & 255u);
    }
    static bool distinct(const Pin (&p)[capacity], unsigned count = 3) {
        if (count != 3 && count != capacity) return false;
        for (unsigned i = 0; i < count; ++i) {
            if (p[i].bo < 0 || !p[i].off || p[i].off > UINT64_MAX - bytes) return false;
            for (unsigned j = 0; j < i; ++j) {
                if (p[i].off < p[j].off + bytes && p[j].off < p[i].off + bytes) return false;
            }
        }
        return true;
    }
    bool matches(const rn_uc_dcn_targets &req, const uint64_t *extra = nullptr) const {
        if (bool(extra) != (pins[3].bo >= 0)) return false;
        if (extra) for (unsigned i = 3; i < capacity; ++i)
            if (extra[i - 3] != pins[i].va) return false;
        for (unsigned i = 0; i < 3; ++i) if (req.gpu_va[i] != pins[i].va) return false;
        return true;
    }
    void init() { pool.configure(epoch, allSlots, 0); }
    // Do not reissue an outstanding GPU destination through a modeset. Old
    // completions cancel their own token and force the producer to materialize.
    void invalidate() {
        if (!++epoch) ++epoch;
        lastSurface = fallbackId = 0;
        for (auto &g : displaced) g = {};
        for (auto &p : hostless) p.waiting = false;
        for (unsigned i = 0; i < capacity; ++i) {
            if (leases[i]) {
                pool.finish(leases[i], 0, false);
                blocked |= 2u << i;
            }
        }
        pool.configure(epoch, allSlots, 0);
    }
    // Called only after DCN has released the pool. Closing the control
    // connection cannot certify that another connection has retired its
    // writes. Hold all pins until that exact work VM drains.
    void disconnect(int (&unpin)[capacity]) {
        if (!awaitingProducer) invalidate();
        if (producerTag) {
            for (const auto &lease : leases) if (lease) {
                revoked = awaitingProducer = true;
                return;
            }
        }
        for (unsigned i = 0; i < capacity; ++i) {
            if (leases[i] && !native(first + i)) {
                // No FINISH means the unlock seed may never have been
                // reported. No seed can prove a host repair in this case.
                auto *state = entry(writingId[i]);
                if (!state->unknown) ++unknownHosts;
                state->unknown = true;
            }
            unpin[i] = pins[i].bo;
            pins[i] = {};
            leases[i] = {};
            writingId[i] = 0;
            predecessor[i] = 0;
        }
        for (auto &p : hostless) if (!p.seed && !p.rejected && !p.unknown) p = {};
        // A CPU supersession may still be pending when the control client closes.
        blocked = 0;
        coherent = unordered = 0;
        producerTag = 0;
        revoked = awaitingProducer = false;
    }
    // Called after the producer's fences and VM teardown are confirmed.
    // If it closes first, DCN may still own the buffers.
    void producerDrained(uint32_t tag, int (&unpin)[capacity]) {
        if (!tag || tag != producerTag) return;
        producerTag = 0;
        if (awaitingProducer) disconnect(unpin);
        else if (!revoked) { invalidate(); revoked = true; }
    }
    bool writing(uint32_t id) const {
        if (id) for (uint32_t active : writingId) if (active == id) return true;
        return false;
    }
    // A second commit can arrive before the previous GPU completion
    // publishes its unlock seed. The six-pin ABI always has host images.
    // An exclusive writer, a stale binding or a third writer must wait.
    bool admitsWriter(uint32_t id, bool wideHost, uint64_t *prior = nullptr) const {
        uint64_t previous = 0;
        for (unsigned i = 0; i < capacity; ++i) {
            if (!id || writingId[i] != id) continue;
            if (!wideHost || !producerTag || revoked || previous || unknownHosts ||
                !leases[i] || leases[i].generation != epoch || !native(first + i) ||
                (unordered & bit(first + i))) return false;
            previous = leases[i].token;
        }
        if (prior) *prior = previous;
        return true;
    }
    bool begin(const rn_uc_dcn_targets &req, uint32_t front, uint32_t pending, rn_uc_dcn_lease &out,
               const uint64_t *extra = nullptr) {
        const RenderRequest pass {req.iosurface_id, epoch, req.width, req.height, req.pitch,
                                  true, req.format == RN_DCN_TARGET_BGRA8, true, true};
        const bool host = req.reserved == RN_DCN_TARGET_HOST_VALID;
        if (revoked || (!host && (req.reserved || extra)) || !matches(req, extra) || !pass.eligible()) return false;
        uint64_t prior = 0;
        if (!admitsWriter(req.iosurface_id, host && extra, &prior)) return false;
        auto *state = entry(req.iosurface_id);
        if ((!host && (!state || state->unknown)) || (state && state->waiting)) { ++refused; return false; }
        uint32_t busy = bit(front) | bit(pending) | blocked | (pool.reservedMask() & ~coherent);
        for (unsigned i = 0; i < capacity; ++i) if (leases[i]) busy |= 2u << i;
        if (!extra) busy |= ~busyMask(1,2,3);
        Publication old {};
        auto lease = pool.begin(pass, busy, &old);
        if (!lease) { ++refused; return false; }
        if (old.id) {
            ++nativeEvicted;
            displaced[cursor++ % 16] = old;
        }
        const uint32_t mask = 1u << lease.slot;
        unordered &= ~mask;
        predecessor[lease.slot - 1] = prior;
        if (prior) ++nativeFollowers;
        if (host) {
            coherent |= mask;
            ++nativeAcquired;
        } else {
            coherent &= ~mask;
            if (state == hostless + hostlessEnd) ++hostlessEnd;
            state->id = req.iosurface_id;
        }
        leases[lease.slot - 1] = lease;
        writingId[lease.slot - 1] = req.iosurface_id;
        if (lastSurface == first + lease.slot - 1) lastSurface = 0;
        out = {lease.token, first + lease.slot - 1, epoch};
        ++acquired;
        return true;
    }
    bool finish(const rn_uc_dcn_finish &f, bool valid) {
        if (!target(f.surface) || f.reserved || f.ready > RN_DCN_FINISH_READY) return false;
        RenderLease &lease = leases[f.surface - first];
        if (!lease || lease.token != f.token) return false;
        const bool publish = f.ready && f.seed && valid && !revoked && lease.generation == epoch;
        // Submission order cannot be inferred across queues. When a
        // newer READY gets here first, retire both leases normally but
        // withhold both private images. A valid host image is available
        // once all writers have retired. ABORT alone publishes no seed.
        const uint64_t prior = predecessor[f.surface - first];
        if (publish && prior) {
            for (unsigned i = 0; i < capacity; ++i) {
                if (leases[i].token == prior && writingId[i] == writingId[f.surface - first]) {
                    unordered |= bit(f.surface) | bit(first + i);
                    ++nativeOutOfOrder;
                    break;
                }
            }
        }
        const bool retain = publish && !(unordered & bit(f.surface));
        const bool accepted = pool.finish(lease, f.seed, retain);
        lease = {};
        uint32_t &id = writingId[f.surface - first];
        if (native(f.surface)) {
            // No hostless entry for a native publication. Even after a mode
            // transition the consumer can present the real IOSurface.
            if (accepted && publish && !retain) {
                // FINISH was consumed, not a lost lease. No READY is
                // counted or left in the queue for the ambiguous pair.
                id = 0;
                return true;
            }
            if (accepted && publish) {
                ++ready; ++nativeReady;
                if (unknownHosts) {
                    auto *state = entry(id);
                    if (state && state->unknown) {
                        // A complete synchronized HOST_VALID publication
                        // repairs a lost exclusive unlock, even after close.
                        *state = {};
                        --unknownHosts;
                    }
                }
            } else ++aborted;
        } else if (accepted && publish) {
            *entry(id) = {id, f.seed, 0, true, false};
            ++ready;
        } else {
            auto *record = entry(id);
            // An unlock can already have published the failed READY's
            // seed. Suppress host reads until recovery publishes a new one.
            if (f.seed) record->rejected = f.seed;
            if (!record->seed && !record->rejected) *record = {};
            ++aborted;
        }
        id = 0;
        return !f.ready || (accepted && publish);
    }
    uint32_t take(uint32_t id, uint32_t seed, bool eligiblePlane = true) {
        if (!eligiblePlane || writing(id)) return 0;
        const uint32_t slot = pool.observeAndTake(id, seed);
        if (slot && !(coherent & (1u << slot))) entry(id)->waiting = false;
        return slot ? first + slot - 1 : 0;
    }
    void didPresent(uint32_t id, uint32_t seed, uint32_t surface) {
        lastId = id; lastSeed = seed; lastSurface = surface;
        if (native(surface)) ++nativePresented;
        ++presented;
    }
    bool hostStale(uint32_t id, uint32_t seed) const {
        // A missing seed cannot prove a new host generation after a
        // display-only write. Retain the old frame until a real unlock.
        if (id) for (unsigned i = 0; i < hostlessEnd; ++i) {
            const auto &p = hostless[i];
            if (id == p.id && (p.unknown || !seed || seed == p.seed || seed == p.rejected)) return true;
        }
        return false;
    }
    bool repeated(uint32_t id, uint32_t seed, uint32_t actual) const {
        if (!target(actual) || actual != lastSurface || !id || id != lastId || seed != lastSeed) return false;
        if (writing(id)) return false;
        if (native(actual)) return true;
        for (unsigned i = 0; i < hostlessEnd; ++i) {
            const auto &p = hostless[i];
            if (p.id == id) return p.seed == seed && !p.waiting;
        }
        return false;
    }
    struct Presentation {
        uint32_t surface; // 0 when there is no matching target
        bool repeat;      // verify front/pending before acknowledging reuse
        bool hostValid;   // safe CPU fallback if submission or reuse fails
    };
    bool hostOnly(uint32_t id, uint32_t seed) {
        pool.forget(id);
        return !writing(id) && !hostStale(id, seed);
    }
    Presentation plan(uint32_t id, uint32_t seed, bool eligiblePlane, Queue *general = nullptr) {
        if (!eligiblePlane) return {0, false, hostOnly(id, seed)};
        ++nativePlanes;
        // The unlock seed can be visible before FINISH. Neither contract
        // permits reading the host or repeating during this window.
        if (writing(id)) { ++nativeHeld; return {0, false, false}; }
        const uint32_t surface = take(id, seed);
        if (surface) return {surface, false, native(surface)};
        if (repeated(id, seed, lastSurface))
            return {lastSurface, true, native(lastSurface)};
        // Classify misses without relaxing exact seed matching. The
        // displacement journal is diagnostic only, and contains no pixels.
        bool lost = false, different = false;
        for (auto &g : displaced) if (id && g.id == id && g.seed == seed) {
            g = {};
            lost = true;
        }
        for (unsigned i = 1; i <= capacity; ++i) {
            Publication g {};
            if (pool.completed(i, g.id, g.seed) && g.id == id) different = true;
        }
        if (lost) ++nativeDisplaced;
        else if (different) ++nativeOtherSeed;
        else ++nativeAbsent;
        // A mode change may have cleared both observations. Learn this
        // actual 1:1 plane while holding the frame, so a future synchronized
        // render can repair it without a speculative CPU read.
        if (general && unknownHosts) {
            const auto *state = entry(id);
            if (state && state->unknown) general->observe(id);
        }
        return {0, false, !hostStale(id, seed)};
    }
};
}
