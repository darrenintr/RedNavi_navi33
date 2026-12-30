#pragma once
#include <stdint.h>

namespace rn_dcn_scanout {

// Fourth argument of rednavi-dcn-present-surface. The display pipe, not
// the producer, confirms the actual plane layout at every transaction.
constexpr uintptr_t kPackedBgraPlane = 0x42475241u;
constexpr uint32_t kL10r = 0x6c313072u;
struct PlaneSource {
    uint32_t width, height, pitch, format;
    uint64_t x, y, w, h; // effective source window, independent of damage
    bool converted;
};

// The first rectangle of IOAccelDeviceRegion is in device coordinates.
// Its two signed 16-bit origins have a nonnegative difference of at most
// 65535. Publish all four effective components together, without a lock
// across the transaction or any access to a missing first rectangle.
class VisibleShape {
    alignas(8) uint64_t window = 0;
public:
    void update(const int16_t *bounds, const int16_t *rect) {
        uint64_t value = 0;
        if (bounds && rect && rect[0] >= bounds[0] && rect[1] >= bounds[1]) {
            value = uint64_t(rect[0] - bounds[0]) | (uint64_t(rect[1] - bounds[1]) << 16) |
                    (uint64_t(uint16_t(rect[2])) << 32) | (uint64_t(uint16_t(rect[3])) << 48);
        }
        __atomic_store_n(&window, value, __ATOMIC_RELEASE);
    }

    PlaneSource source(uint32_t sw, uint32_t sh, uint32_t pitch, uint32_t format,
                       uint64_t width, uint64_t height, uint64_t depth) const {
        PlaneSource src {sw,sh,pitch,format,0,0,sw,sh,!depth && format == kL10r};
        // The global shape is not keyed by IOSurface. Do not mistake
        // transaction damage or a previous surface's shape for a crop.
        if (sw == width && sh == height) return src;
        const uint64_t value = __atomic_load_n(&window, __ATOMIC_ACQUIRE);
        src.x = uint16_t(value);
        src.y = uint16_t(value >> 16);
        src.w = uint16_t(value >> 32);
        src.h = uint16_t(value >> 48);
        return src;
    }
};

// A padded or scaled surface can be eligible for the general GPU copy.
// Only the exact 1:1 layout can attest an in-place render target.
inline bool nativePlane(const PlaneSource &src, uint64_t width, uint64_t height,
                        uint64_t pitch, uint64_t depth) {
    return width == 1920 && height == 1080 && pitch == 7680 && !depth &&
           src.width == width && src.height == height && src.pitch == pitch &&
           !src.x && !src.y && src.w == width && src.h == height &&
           src.format == kPackedBgraPlane && !src.converted;
}

struct Publication {
    uint32_t id, seed;
};

// Surface numbers 1 to kMaxSlots name the reserved VRAM buffers. Surface 0 is
// owned by the framebuffer. The caller serializes changes with DCN flips.
//
// With the flip of the display not waited for (Phase 3), two of our surfaces can
// belong to the display at the same time: the one it scans out now and the one
// latched for the next vertical blank. The caller passes them as a mask of busy
// surfaces (bit s for surface s), and a third surface is what keeps the renderer
// from waiting for either of them.
template<unsigned Capacity> class SlotQueue {
public:
    static constexpr unsigned kMaxSlots = Capacity;

private:
    static constexpr unsigned kDestinations = 32;
    struct Slot {
        uint32_t id, seed;
        uint64_t token;
        bool complete;
        bool invalidated = false, abandoned = false;

        // On a modeset the physical slot survives even if the producer
        // hasn't reported its EOP yet. Only its own FINISH may release it.
        void invalidate(bool disconnected) {
            if (token && !complete) {
                invalidated = true;
                abandoned |= disconnected;
            } else *this = {};
        }
    };
    Slot slots[kMaxSlots] {};
    // A presentation can be taken, superseded or cancelled independently
    // of EOP. A mode reset clears the leases, never these physical writers.
    struct Writer {
        uint32_t owner, seq;
        bool retired;
        bool pending() const { return seq && !retired; }
    };
    Writer writers[kMaxSlots] {};
    unsigned count = 2;
    uint32_t known[kDestinations] {};
    uint64_t knownTick[kDestinations] {};
    uint64_t nextKnownTick = 0;
    uint64_t nextToken = 0;
    uint32_t presentedId = 0;
    uint32_t presentedSeed = 0;
    uint32_t presentedSurface = 0;

public:
    // Shrinking withdraws presentations. An unfinished writer must still
    // be accounted for if this physical slot later returns.
    void setCount(unsigned n) {
        if (n < 1) n = 1;
        if (n > kMaxSlots) n = kMaxSlots;
        for (unsigned i = n; i < kMaxSlots; i++) slots[i].invalidate(false);
        if (presentedSurface > n) presentedSurface = 0;
        count = n;
    }
    unsigned slotCount() const { return count; }

    void observe(uint32_t id) {
        if (!id) return;
        unsigned victim = 0;
        uint64_t oldest = UINT64_MAX;
        for (unsigned i = 0; i < kDestinations; i++) {
            if (known[i] == id) {
                knownTick[i] = ++nextKnownTick;
                return;
            }
            if (known[i] == 0) {
                known[i] = id;
                knownTick[i] = ++nextKnownTick;
                return;
            }
            if (knownTick[i] < oldest) {
                oldest = knownTick[i];
                victim = i;
            }
        }
        known[victim] = id;
        knownTick[victim] = ++nextKnownTick;
    }
    bool knows(uint32_t id) const {
        if (id) for (uint32_t value : known) {
            if (!value) break;
            if (value == id) return true;
        }
        return false;
    }
    // Retract only the observation. Neither a pending write nor a READY
    // ticket is retired by a change of plane geometry.
    void forget(uint32_t id) {
        for (unsigned i = 0; i < kDestinations && known[i]; ++i) {
            if (known[i] != id) continue;
            unsigned last = i;
            while (last + 1 < kDestinations && known[last + 1]) ++last;
            known[i] = known[last];
            knownTick[i] = knownTick[last];
            known[last] = 0;
            knownTick[last] = 0;
            return;
        }
    }

    // busy: bit s set when surface s belongs to the display (scanned out now or
    // latched for the next vertical blank) and must not be written.
    uint32_t acquire(uint32_t id, uint32_t busy, uint64_t &token, Publication *displaced = nullptr) {
        if (displaced) *displaced = {};
        // A new render may change the pixels even if its lease is refused.
        if (presentedId == id) presentedSurface = 0;
        bool found = false;
        if (id) {
            for (unsigned i = 0; i < kDestinations && known[i]; i++) {
                if (known[i] == id) {
                    knownTick[i] = ++nextKnownTick;
                    found = true;
                    break;
                }
            }
        }
        if (!found) return 0;
        // A completed but superseded frame can be evicted. An in-flight
        // transfer and a surface the display owns are never available for reuse.
        unsigned best = kMaxSlots;
        for (unsigned i = 0; i < count; i++) {
            if (writers[i].pending() || (busy & (1u << (i + 1))) || (slots[i].token && !slots[i].complete)) continue;
            // Token zero is the best possible choice. Ties, including empty
            // slots, always favor the first available slot.
            if (!slots[i].token) { best = i; break; }
            if (best == kMaxSlots || slots[i].token < slots[best].token) best = i;
        }
        if (best == kMaxSlots) return 0;
        if (displaced && slots[best].complete)
            *displaced = {slots[best].id, slots[best].seed};
        token = ++nextToken;
        if (!token) token = ++nextToken;
        writers[best] = {};
        slots[best] = {id, 0, token, false};
        return best + 1;
    }

    bool finish(uint32_t surface, uint64_t token, uint32_t seed, bool success) {
        if (surface < 1 || surface > kMaxSlots || !token) return false;
        Slot &slot = slots[surface - 1];
        if (slot.token != token || slot.complete || slot.abandoned) return false;
        if (slot.invalidated) {
            slot = {};
            return !success; // accept cancellation, reject a stale publication
        }
        if (success) {
            slot.seed = seed;
            slot.complete = true;
        } else {
            slot = {};
        }
        return true;
    }

    // Mark a scanout lease as submitted on the GPU with hardware fence
    // (fenceOwner, fenceSeq). The display may arm a flip for this surface and
    // latch it once the EOP fence is reached without blocking the compositor.
    bool finishPending(uint32_t surface, uint64_t token, uint32_t seed,
                       uint32_t fenceOwner, uint32_t fenceSeq) {
        if (surface < 1 || surface > kMaxSlots || !token || !fenceOwner || !fenceSeq) return false;
        Slot &slot = slots[surface - 1];
        if (slot.token != token || slot.complete || slot.abandoned) return false;
        writers[surface - 1] = {fenceOwner, fenceSeq, false};
        if (slot.invalidated) {
            // The caller must recover for the new layout. A subsequent
            // ABORT must not cancel this already submitted GPU write.
            slot = {};
            return false;
        }
        slot.seed = seed;
        slot.complete = true;
        return true;
    }

    // A producer may drain and close between arming a flip and the
    // display worker running. Keep its positive EOP observation until the
    // slot is newly leased. Absence of a producer is never a completion.
    template<typename Reached>
    bool fenceReached(uint32_t surface, uint32_t owner, uint32_t seq, Reached reached) {
        if (!surface || surface > kMaxSlots || !owner || !seq) return false;
        auto &w = writers[surface - 1];
        if (w.owner != owner || w.seq != seq) return false;
        if (!w.retired) w.retired = reached(owner, seq);
        return w.retired;
    }

    // Already occupied slots stay blocked without polling their fences
    // again. Producer teardown always checks every outstanding writer.
    template<typename Reached>
    uint32_t retireFences(Reached reached, uint32_t occupied = 0) {
        uint32_t busy = 0;
        for (unsigned i = 0; i < kMaxSlots; ++i) {
            auto &w = writers[i];
            const uint32_t bit = 1u << (i + 1);
            if (slots[i].invalidated) busy |= bit;
            if (!w.pending()) continue;
            if (!(occupied & bit)) w.retired = reached(w.owner, w.seq);
            if (!w.retired) busy |= bit;
        }
        return busy;
    }

    // Only report the fence attached to a publication that can still be taken.
    bool slotFence(uint32_t surface, uint32_t &owner, uint32_t &seq) const {
        owner = 0;
        seq = 0;
        if (surface < 1 || surface > count) return false;
        const Slot &slot = slots[surface - 1];
        const auto &w = writers[surface - 1];
        if (!slot.complete || !w.pending()) return false;
        owner = w.owner;
        seq = w.seq;
        return true;
    }

    uint32_t take(uint32_t id, uint32_t seed, uint32_t *outFenceOwner = nullptr, uint32_t *outFenceSeq = nullptr) {
        if (outFenceOwner) *outFenceOwner = 0;
        if (outFenceSeq) *outFenceSeq = 0;
        observe(id);
        if (!id) return 0;
        uint32_t best = 0;
        for (unsigned i = 0; i < count; i++) {
            const Slot &slot = slots[i];
            if (slot.complete && slot.id == id && slot.seed == seed &&
                (!best || slot.token > slots[best - 1].token))
                best = i + 1;
        }
        if (best) {
            const auto &w = writers[best - 1];
            if (outFenceOwner && w.pending()) *outFenceOwner = w.owner;
            if (outFenceSeq && w.pending()) *outFenceSeq = w.seq;
            const uint64_t consumed = slots[best - 1].token;
            // CoreDisplay can present another IOSurface out of lease order.
            // Retire only older completed copies of this destination.
            for (unsigned i = 0; i < count; i++)
                if (slots[i].complete && slots[i].id == id && slots[i].token <= consumed) slots[i] = {};
        }
        return best;
    }

    bool completed(uint32_t slot, uint32_t &id, uint32_t &seed) const {
        if (!slot || slot > count || !slots[slot - 1].complete) return false;
        id = slots[slot - 1].id;
        seed = slots[slot - 1].seed;
        return true;
    }

    // A destination rendered directly must survive until the consumer has
    // matched its published seed, even if a later frame acquires first.
    uint32_t reservedMask() const {
        uint32_t mask = 0;
        for (unsigned i = 0; i < kMaxSlots; ++i)
            if (slots[i].token || writers[i].pending()) mask |= 1u << (i + 1);
        return mask;
    }

    unsigned quarantinedSlots() const {
        unsigned n = 0;
        for (const auto &slot : slots) n += slot.abandoned;
        return n;
    }

    void didPresent(uint32_t id, uint32_t seed, uint32_t surface) {
        presentedId = id;
        presentedSeed = seed;
        presentedSurface = surface;
    }

    bool alreadyPresented(uint32_t id, uint32_t seed, uint32_t target) const {
        if (!target || target != presentedSurface || id != presentedId || seed != presentedSeed) return false;
        for (const Slot &slot : slots) if (slot.token && slot.id == id) return false;
        return true;
    }

    // Without a reported fence there is no producer identity for a
    // different control connection to prove. Quarantine those slots.
    void clear(bool disconnected = false) {
        for (Slot &slot : slots) slot.invalidate(disconnected);
        for (uint32_t &id : known) id = 0;
        for (uint64_t &t : knownTick) t = 0;
        nextKnownTick = 0;
        presentedSurface = 0;
    }
};

using Queue = SlotQueue<3>;

struct ArmedFlip {
    bool valid = false;
    uint32_t surface = 0;
    uint32_t id = 0;
    uint32_t seed = 0;
    uint32_t fenceOwner = 0;
    uint32_t fenceSeq = 0;
};

// What the display owns, worked out from the registers of the HUBP (Phase 3).
// inUse is the surface whose address is the earliest in use (0 when it is the
// system's surface or unknown); pending is the surface last written when the
// flip of it is not yet confirmed; armed is a surface waiting on GPU EOP before
// its flip address is written. Returns the busy mask for Queue::acquire.
inline uint32_t busyMask(uint32_t inUse, uint32_t pending, uint32_t armed = 0) {
    uint32_t mask = 0;
    if (inUse) mask |= 1u << inUse;
    if (pending) mask |= 1u << pending;
    if (armed) mask |= 1u << armed;
    return mask;
}

struct CpuScanoutSlot {
    uint32_t slot;   // 1..Queue::kMaxSlots (0 when unavailable)
    uint32_t gen;    // Probe scanout generation (guards against modeset/takeover mid-copy)
    uint64_t phys;   // Host physical BAR0 address of the inactive VRAM slot
    uint64_t bytes;  // Active byte size of the slot for the current display mode
};

// Optional third argument to cpu-acquire. Older probes ignore it and leave
// exclusive false. Keep CpuScanoutSlot unchanged for mixed kext versions.
struct CpuScanoutLayout {
    uint32_t width, height;
    uint64_t pitch, depth;
    bool exclusive;

    bool matches(uint32_t w, uint32_t h, uint32_t p, uint32_t d) const {
        return width == w && height == h && pitch == p && depth == d;
    }
};

// Optional kernel-to-kernel extension. Older probes ignore both pointers,
// so the caller never obtains a nonzero publication from them. A receipt
// proves residency only. Accel2 must independently compare every source byte.
struct CpuAcquireOptions {
    uint64_t publication;
    bool confirmed;
    // A real source crop bypasses the direct queue. Check the host
    // generation and withdraw any older native observation under modeLock.
    uint32_t croppedId, croppedSeed;
};

// Invalidation prevents presentation but cannot stop a CPU store already
// executing outside modeLock. Keep the slot busy until flip or cancellation.
// Older Accel2 clients cannot cancel after a mapping failure. Preserve their
// previous replace-on-acquire behavior and never grant them partial copies.
class CpuWriter {
    uint32_t slot = 0, generation = 1, acquired = 0, source = 0;
    uint32_t publishedSlot = 0;
    uint64_t publication = 0;
    bool tracked = false;
    bool exposed = false;
public:
    uint32_t busy() const { return tracked ? slot : 0; }
    bool disjoint(uint32_t id) const {
        return busy() && acquired == generation && source && id && source != id;
    }
    void invalidate() { ++generation; publishedSlot = 0; }

    bool begin(CpuScanoutSlot &out, CpuScanoutLayout *layout, uint32_t sourceId = 0) {
        if (busy() || !out.slot || out.slot > Queue::kMaxSlots) return false;
        publishedSlot = 0;
        slot = out.slot;
        source = sourceId;
        out.gen = acquired = generation;
        tracked = layout != nullptr;
        if (layout) layout->exclusive = !exposed;
        return true;
    }

    bool expose(uint32_t surface) {
        if (!surface || surface > Queue::kMaxSlots || surface == busy()) return false;
        exposed = true;
        publishedSlot = 0;
        return true;
    }

    bool finish(const CpuScanoutSlot &in, uint64_t skipped = 0, uint64_t *receipt = nullptr) {
        if (receipt) *receipt = 0;
        if (!slot || slot != in.slot || acquired != in.gen) return false;
        const bool valid = acquired == generation && (!skipped || (tracked && !exposed));
        if (receipt && valid && tracked && !exposed) {
            if (!++publication) ++publication;
            publishedSlot = slot;
            *receipt = publication;
        }
        slot = 0;
        tracked = false;
        return valid;
    }

    bool confirms(uint64_t receipt, uint32_t actual) const {
        return receipt && receipt == publication && actual && actual == publishedSlot &&
               !slot && !exposed;
    }
};

// Intervals between successful, non-reused requests from either producer.
// A request can still be superseded before DCN latches it.
struct SubmitStats {
    uint64_t lastNs = 0;
    uint32_t buckets[5] {};
    uint32_t maxUs = 0;
    uint64_t cpuFlips = 0, cpuWritten = 0, cpuSkipped = 0;
    uint64_t cpuRepeats = 0, cpuWaits = 0;

    void record(uint64_t nowNs) {
        const uint64_t prev = lastNs;
        lastNs = nowNs;
        if (!prev || nowNs <= prev || nowNs - prev > 50000000ull) return;
        const uint64_t dt = nowNs - prev;
        const uint32_t us = static_cast<uint32_t>(dt / 1000);
        if (us > maxUs) maxUs = us;
        ++buckets[dt <= 10500000 ? 0 : dt <= 12000000 ? 1 : dt <= 16700000 ? 2 : dt <= 25000000 ? 3 : 4];
    }

    void recordCpu(uint64_t nowNs, uint64_t visible, uint64_t skipped) {
        record(nowNs);
        ++cpuFlips;
        cpuWritten += visible - skipped;
        cpuSkipped += skipped;
    }
};

// Accel2 also drains CPU stores that never become accepted P4 slot flips.
// Keep these disjoint from SubmitStats::cpuWritten. Publish only the first
// and every eighth event of each kind, as for the other Accel2 counters.
struct ExtraCpuStores {
    struct Bucket { uint64_t bytes = 0, events = 0; };
    Bucket framebuffer, rejected;
    bool record(uint64_t visible, uint64_t skipped, bool slot, bool accepted) {
        if ((slot && accepted) || skipped > visible) return false;
        auto &b = accepted ? framebuffer : rejected;
        b.bytes += visible - skipped;
        ++b.events;
        return b.events == 1 || b.events % 8 == 0;
    }
};

constexpr uint64_t kAsyncFlipStallNs = 50000000ull;

// Only wait if every slot is busy and the display still has a pending flip.
// Slow modes need a full refresh plus polling slack. Never renew the budget
// on a superseding flip. The caller rechecks the slots after every wakeup.
class CpuSlotWait {
    uint64_t startNs = 0, budgetNs = 0;
public:
    bool retry(uint64_t nowNs, uint64_t periodNs) {
        if (!budgetNs) {
            startNs = nowNs;
            constexpr uint64_t kSlackNs = 2000000ull;
            budgetNs = periodNs >= kAsyncFlipStallNs - kSlackNs ? kAsyncFlipStallNs : periodNs + kSlackNs;
            if (budgetNs < 20000000ull) budgetNs = 20000000ull;
        }
        return nowNs - startNs < budgetNs;
    }
};

// Pick an inactive scanout slot in 1..count whose bit is not set in `busy`
// (bit s corresponds to surface s). Rotates round-robin after `lastSlot`.
// Returns 0 when all slots are busy or count == 0.
inline uint32_t pickCpuSlot(unsigned count, uint32_t busy, uint32_t lastSlot) {
    if (count > Queue::kMaxSlots) count = Queue::kMaxSlots;
    if (!count) return 0;
    const unsigned start = (lastSlot >= 1u && lastSlot <= count) ? (lastSlot % count) : 0u;
    for (unsigned i = 0; i < count; i++) {
        const uint32_t candidate = ((start + i) % count) + 1u;
        if (!(busy & (1u << candidate))) return candidate;
    }
    return 0;
}

// A known GPU destination may have stale host pixels after skipped readback.
// Hold only while a reserved scanout surface is still owned by the display.
inline bool holdLastFrame(bool knownDestination, uint32_t target) {
    return knownDestination && target >= 1 && target <= Queue::kMaxSlots;
}

// True when the presented IOSurface represents the full display surface
// (either 1:1 native or full-surface HiDPI scaling with no sub-rectangle crop).
inline bool isFullSurfaceDirectEligible(uint32_t sw, uint32_t sh,
                                        uint64_t sx, uint64_t sy, uint64_t rw, uint64_t rh,
                                        uint64_t dstW, uint64_t dstH) {
    if (!sw || !sh || !dstW || !dstH) return false;
    return sx == 0 && sy == 0 && rw == sw && rh == sh;
}

// Use the same input, window and conversion checks in performTransaction
// and the host regression. Damage never changes the effective source window.
struct TransactionPlane {
    bool supported, fullSurfaceDirect, native;
};
inline TransactionPlane transactionPlane(const PlaneSource &s, uint64_t width, uint64_t height,
                                          uint64_t pitch, uint64_t depth, bool depthKnown) {
    const bool packed = depth == 1 ? s.format == kL10r : s.format == kPackedBgraPlane;
    const bool convert = !depth && s.format == kL10r;
    if (!width || width > UINT32_MAX || !height || height > UINT32_MAX || !s.width || !s.height ||
        pitch < width * 4 || pitch % 4 || height > UINT64_MAX / pitch ||
        (!packed && !convert) || s.converted != convert ||
        s.pitch < static_cast<uint64_t>(s.width) * 4 || s.pitch % 4 ||
        !s.w || !s.h || s.x >= s.width || s.y >= s.height ||
        s.w > s.width - s.x || s.h > s.height - s.y) return {};
    const bool full = isFullSurfaceDirectEligible(s.width, s.height, s.x, s.y, s.w, s.h, width, height);
    return {true, full, depthKnown && full && nativePlane(s, width, height, pitch, depth)};
}

// Sanity bounds for RN_UC_DCN_ACQUIRE source IOSurface dimensions when the
// Metal driver scales or converts on the GPU into the active DCN surface.
inline bool validAcquireDims(uint32_t w, uint32_t h) {
    return w >= 64u && h >= 64u && w <= 16384u && h <= 16384u;
}

class AsyncHealth {
    static constexpr unsigned kWindow = 32;
    static constexpr unsigned kInitialRecoverStreak = 64;
    static constexpr unsigned kMaxRecoverStreak = 512;
    unsigned attempts = 0;
    unsigned misses = 0;
    unsigned cleanStreak = 0;
    unsigned recoverThreshold = kInitialRecoverStreak;
public:
    void reset() {
        attempts = 0;
        misses = 0;
        cleanStreak = 0;
        recoverThreshold = kInitialRecoverStreak;
    }
    // Count display transactions. Requests for intermediate render targets
    // often fail because those IOSurfaces are never shown.
    bool shouldFallBack(bool presented) {
        if (!presented) misses++;
        if (++attempts < kWindow) return false;
        const bool copyingOften = misses >= kWindow / 2;
        attempts = 0;
        misses = 0;
        if (copyingOften) cleanStreak = 0;
        return copyingOften;
    }
    // While in synchronous fallback, a sustained run of clean direct
    // presentations confirms the transient burst (such as a modeset or
    // session transition) has settled and async flips can safely resume.
    // Repeated fallbacks back off the required streak (64..512).
    bool shouldRecover(bool presented) {
        if (!presented) {
            cleanStreak = 0;
            return false;
        }
        if (++cleanStreak < recoverThreshold) return false;
        cleanStreak = 0;
        attempts = 0;
        misses = 0;
        if (recoverThreshold < kMaxRecoverStreak) {
            recoverThreshold *= 2;
            if (recoverThreshold > kMaxRecoverStreak) recoverThreshold = kMaxRecoverStreak;
        }
        return true;
    }
};

// All times use the caller's clock units. Once a timer has fired, a nearby
// measured blank can be the edge it just reported. Schedule the following edge.
inline uint64_t nextVBlankDeadline(uint64_t now, uint64_t previous, uint64_t period,
                                  uint64_t measuredDelay, uint64_t correction) {
    const uint64_t nominal = previous ? previous + period : now + period;
    const uint64_t halfPeriod = period / 2;
    if (!measuredDelay) return nominal > now + halfPeriod ? nominal : now + period;
    const uint64_t measured = now + measuredDelay +
        (previous && measuredDelay < halfPeriod ? period : 0);
    if (!previous || nominal <= now + halfPeriod ||
        nominal > measured + halfPeriod || measured > nominal + halfPeriod)
        return measured;
    if (measured + correction < nominal) return nominal - correction;
    if (measured > nominal + correction) return nominal + correction;
    return measured;
}

}
