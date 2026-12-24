#ifndef REDNAVI_NAVI33_SHARED_SURFACE_H
#define REDNAVI_NAVI33_SHARED_SURFACE_H
// SPDX-License-Identifier: BSD-3-Clause
//
// Cross-process GPU-to-GPU IOSurface backing registry.
// Tracks refcounted device-local VRAM buffer objects bound to a kernel-verified
// physical backing-page fingerprint (BackingProof) plus (iosurface_id, plane)
// and the macOS IOSurface seed observed when the GPU producer finished writing.
//
// Security & lifetime invariants:
//   - Hardened v2 entries are keyed by (iosurface_id, plane, BackingProof), where
//     BackingProof holds the caller task's live physical page frames sampled across
//     the IOSurface's host backing allocation. A process that does not possess a
//     live VM mapping to that IOSurface cannot match the proof, cannot query or
//     import the VRAM BO, and cannot squat or overwrite another surface's slot.
//   - Recycled IOSurface IDs with new backing pages never collide with stale entries.
//   - Owner re-reserve of a published slot double-buffers into a separate staging BO
//     while keeping the previous published BO, generation, and seed live so consumers
//     never observe mid-frame misses or fall back to stale host RAM. Publish atomically
//     swaps staging -> published and retains the prior published BO for zero-gap seed handoff.
//   - Per-connection import grants bind an unpredictable page-aligned token
//     (kGrantTag) strictly to the connection that proved possession and to the
//     entry's monotonic entrySerial; evicted, resized, or quarantined BOs fail closed.
//   - A consumer only imports the VRAM buffer when the current IOSurface seed still
//     matches publishedSeed (or prevSeed during the atomic seed-bump handoff), guaranteeing
//     automatic fallback when any CPU writer mutates the IOSurface afterwards.
#include <stdint.h>

namespace rn_navi33 { namespace shared_surface {

constexpr uint32_t kCapacity = 1024u;
constexpr uint32_t kInterestCapacity = 1024u;
constexpr uint32_t kProducerSeenCapacity = 1024u;
constexpr uint64_t kMaxTotalVramBytes = 2048ull << 20;
constexpr uint64_t kMinDynamicTotalVramBytes = 512ull << 20;
constexpr uint64_t kMaxDynamicTotalVramBytes = 3584ull << 20;
constexpr uint32_t kMaxSingleBytes = 128u << 20;
constexpr uint32_t kMaxBackingBytes = 256u << 20;
constexpr uint32_t kMaxBackingSamples = 8u;
constexpr uint32_t kMaxSlotsPerOwner = 768u;
constexpr uint64_t kMaxVramBytesPerOwner = 1024ull << 20;
constexpr uint64_t kStaleClockDelta = 16384ull;
constexpr uint64_t kIdleStagingTtlNs = 4000000000ull;       // shrink extra double-buffer staging BO after 4s idle
constexpr uint64_t kIdleUnpublishedTtlNs = 5000000000ull;   // reap unpublished reserve after 5s idle
constexpr uint64_t kIdlePublishedTtlNs = 15000000000ull;    // reap closed/offscreen published slot after 15s idle
constexpr uint64_t kIdleVideoAuthoritativeTtlNs = 60000000000ull; // reap idle planar video slots after 60s even if VRAM-authoritative

constexpr uint32_t kGrantCapacity = 512u;
constexpr uint64_t kGrantTag = (1ull << 62) | (1ull << 61);
constexpr uint64_t kGrantNonceMask = ((1ull << 49) - 1ull) << 12;

// Deterministically select up to kMaxBackingSamples strictly increasing,
// page-aligned byte offsets spanning [0, backingBytes).
// For surfaces up to 8 pages (32 KiB), every backing page is sampled.
inline uint32_t selectSampleOffsets(uint64_t backingBytes, uint64_t outOffsets[kMaxBackingSamples]) {
    if (!backingBytes || (backingBytes & 4095ull) || backingBytes > kMaxBackingBytes || !outOffsets)
        return 0u;
    const uint64_t totalPages = backingBytes >> 12;
    if (!totalPages) return 0u;
    if (totalPages <= kMaxBackingSamples) {
        for (uint64_t i = 0; i < totalPages; i++) outOffsets[i] = i << 12;
        return static_cast<uint32_t>(totalPages);
    }
    const uint64_t extra = totalPages - kMaxBackingSamples; // >= 1
    outOffsets[0] = 0ull;
    outOffsets[1] = 1ull << 12;
    outOffsets[2] = (2ull + (extra * 1ull) / 5ull) << 12;
    outOffsets[3] = (3ull + (extra * 2ull) / 5ull) << 12;
    outOffsets[4] = (4ull + (extra * 3ull) / 5ull) << 12;
    outOffsets[5] = (5ull + (extra * 4ull) / 5ull) << 12;
    outOffsets[6] = (totalPages - 2ull) << 12;
    outOffsets[7] = (totalPages - 1ull) << 12;
    return kMaxBackingSamples;
}

struct BackingProof {
    uint64_t backingBytes = 0;
    uint32_t sampleCount = 0;
    uint32_t reserved = 0;
    uint64_t physPages[kMaxBackingSamples]{};

    bool valid() const {
        if (!backingBytes || (backingBytes & 4095ull) || backingBytes > kMaxBackingBytes)
            return false;
        const uint64_t totalPages = backingBytes >> 12;
        const uint32_t expected = totalPages < kMaxBackingSamples
            ? static_cast<uint32_t>(totalPages)
            : kMaxBackingSamples;
        if (!sampleCount || sampleCount != expected) return false;
        for (uint32_t i = 0; i < sampleCount; i++) {
            if (!physPages[i] || (physPages[i] & 4095ull)) return false;
            // Reject duplicate physical frames (prevents vm_remap page-aliasing spoofs).
            for (uint32_t j = 0; j < i; j++) {
                if (physPages[i] == physPages[j]) return false;
            }
        }
        return true;
    }

    bool equals(const BackingProof &other) const {
        if (!valid() || !other.valid()) return false;
        if (backingBytes != other.backingBytes || sampleCount != other.sampleCount) return false;
        for (uint32_t i = 0; i < sampleCount; i++) {
            if (physPages[i] != other.physPages[i]) return false;
        }
        return true;
    }
};

struct VerifiedResult {
    uint32_t boBytes = 0;
    uint64_t generation = 0;
    uint64_t entrySerial = 0;
    int boIdx = -1;
    bool consumerObserved = false;
};

struct Entry {
    bool active = false;
    bool published = false;
    bool verified = false;
    bool consumerObserved = false;
    bool pendingVramOnly = false;
    bool vramAuthoritative = false;
    bool stagingInFlight = false;
    bool prevValid = false;
    uint32_t iosurfaceId = 0;
    uint32_t plane = 0;
    uint32_t format = 0;
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t payloadBytes = 0;
    uint32_t boBytes = 0;
    uint32_t publishedSeed = 0;
    uint32_t prevSeed = 0;
    uint32_t ownerTag = 0;
    uint32_t lastConsumerTag = 0;
    int boIdx = -1;
    int stagingBoIdx = -1;
    uint64_t entrySerial = 0;
    uint64_t generation = 0;
    uint64_t prevGeneration = 0;
    uint64_t lastUse = 0;
    uint64_t lastUseNs = 0;
    BackingProof proof{};
};

struct Grant {
    bool active = false;
    uint64_t token = 0;
    uint64_t entrySerial = 0;
    uint32_t iosurfaceId = 0;
    uint32_t plane = 0;
    uint32_t boBytes = 0;
    int boIdx = -1;
    uint64_t lastUse = 0;
};

class GrantTable {
public:
    Grant entries[kGrantCapacity]{};
    uint64_t clock = 0;

    static constexpr bool isGrantToken(uint64_t addr) {
        return (addr & kGrantTag) == kGrantTag && (addr & 4095ull) == 0 && (addr & kGrantNonceMask) != 0;
    }

    static constexpr uint64_t makeGrantToken(uint64_t rawNonce) {
        const uint64_t shifted = (rawNonce << 12) & kGrantNonceMask;
        return kGrantTag | (shifted ? shifted : (1ull << 12));
    }

    // Issue or reuse a per-connection import token bound to (entrySerial, boIdx, boBytes).
    // Up to 2 grants per active entrySerial are retained simultaneously so double-buffered
    // ping-ponging between primary and staging BOs stays cached without token churn; grants
    // belonging to a superseded entrySerial for the same (iosurfaceId, plane) are revoked.
    template <typename NextNonceFn>
    uint64_t grant(uint64_t entrySerial, uint32_t iosurfaceId, uint32_t plane,
                   uint32_t boBytes, int boIdx, NextNonceFn &&nextNonce) {
        if (!entrySerial || !iosurfaceId || !boBytes || (boBytes & 4095u) || boIdx < 0) return 0;
        int freeSlot = -1;
        int staleSurfaceSlot = -1;
        int sameSerialCount = 0;
        int oldestSameSerial = -1;
        int oldest = 0;
        for (uint32_t i = 0; i < kGrantCapacity; i++) {
            Grant &g = entries[i];
            if (g.active && g.entrySerial == entrySerial && g.iosurfaceId == iosurfaceId &&
                g.plane == plane && g.boBytes == boBytes && g.boIdx == boIdx) {
                g.lastUse = ++clock;
                return g.token;
            }
            if (g.active && g.iosurfaceId == iosurfaceId && g.plane == plane) {
                if (g.entrySerial != entrySerial) {
                    if (staleSurfaceSlot < 0) {
                        staleSurfaceSlot = static_cast<int>(i);
                    } else {
                        g = Grant{};
                        if (freeSlot < 0) freeSlot = static_cast<int>(i);
                    }
                    continue;
                }
                sameSerialCount++;
                if (oldestSameSerial < 0 || g.lastUse < entries[oldestSameSerial].lastUse)
                    oldestSameSerial = static_cast<int>(i);
            }
            if (!g.active && freeSlot < 0) freeSlot = static_cast<int>(i);
            if (g.active && (!entries[oldest].active || g.lastUse < entries[oldest].lastUse))
                oldest = static_cast<int>(i);
        }
        int slot = -1;
        if (staleSurfaceSlot >= 0) slot = staleSurfaceSlot;
        else if (sameSerialCount >= 2 && oldestSameSerial >= 0) slot = oldestSameSerial;
        else if (freeSlot >= 0) slot = freeSlot;
        else slot = oldest;
        uint64_t tok = 0;
        for (uint32_t tries = 0; tries < 8u; tries++) {
            const uint64_t cand = makeGrantToken(nextNonce());
            bool dup = false;
            for (uint32_t i = 0; i < kGrantCapacity; i++) {
                if (static_cast<int>(i) != slot && entries[i].active && entries[i].token == cand) {
                    dup = true;
                    break;
                }
            }
            if (!dup) { tok = cand; break; }
        }
        if (!tok) return 0;
        Grant &dst = entries[slot];
        dst = Grant{};
        dst.active = true;
        dst.token = tok;
        dst.entrySerial = entrySerial;
        dst.iosurfaceId = iosurfaceId;
        dst.plane = plane;
        dst.boBytes = boBytes;
        dst.boIdx = boIdx;
        dst.lastUse = ++clock;
        return tok;
    }

    const Grant *lookup(uint64_t token, uint64_t requestedBytes) {
        if (!isGrantToken(token) || !requestedBytes || (requestedBytes & 4095ull)) return nullptr;
        for (uint32_t i = 0; i < kGrantCapacity; i++) {
            Grant &g = entries[i];
            if (g.active && g.token == token && g.boBytes == requestedBytes) {
                g.lastUse = ++clock;
                return &g;
            }
        }
        return nullptr;
    }

    void revokeByToken(uint64_t token) {
        for (uint32_t i = 0; i < kGrantCapacity; i++) {
            if (entries[i].active && entries[i].token == token)
                entries[i] = Grant{};
        }
    }

    void revokeBySurface(uint32_t iosurfaceId) {
        if (!iosurfaceId) return;
        for (uint32_t i = 0; i < kGrantCapacity; i++) {
            if (entries[i].active && entries[i].iosurfaceId == iosurfaceId)
                entries[i] = Grant{};
        }
    }

    void clear() {
        for (uint32_t i = 0; i < kGrantCapacity; i++) entries[i] = Grant{};
        clock = 0;
    }
};

struct InterestEntry {
    bool active = false;
    uint32_t iosurfaceId = 0;
    uint32_t plane = 0;
    uint32_t consumerTag = 0;
    uint64_t lastUse = 0;
    BackingProof proof{};
};

struct ProducerSeenEntry {
    bool active = false;
    uint32_t iosurfaceId = 0;
    uint32_t plane = 0;
    uint32_t ownerTag = 0;
    uint64_t lastUse = 0;
};

class Table {
public:
    Entry entries[kCapacity]{};
    InterestEntry interest[kInterestCapacity]{};
    ProducerSeenEntry producerSeen[kProducerSeenCapacity]{};
    uint64_t vramBytes = 0;
    uint64_t maxTotalVramBytes = kMaxTotalVramBytes;
    uint64_t maxVramBytesPerOwner = kMaxVramBytesPerOwner;
    uint64_t clock = 0;
    uint64_t nextGeneration = 0;
    uint64_t nextEntrySerial = 0;
    uint32_t count = 0;
    uint32_t publishes = 0;
    uint32_t hits = 0;
    uint32_t misses = 0;
    uint32_t fastQueryMisses = 0;
    uint32_t imports = 0;
    uint32_t evictions = 0;
    uint32_t reaped = 0;
    uint32_t skippedNoInterest = 0;

    static constexpr uint32_t alignPage(uint32_t bytes) {
        return (bytes + 4095u) & ~4095u;
    }

    // Dynamically scale the shared-VRAM ceiling from the live device-local VRAM pool
    // (25% of pool, clamped to [512 MiB, 3584 MiB]; per-owner ceiling = 75% of total)
    // so cross-process caches leave ample headroom for per-process slabs and heaps.
    void configureBudget(uint64_t deviceLocalPoolBytes) {
        if (!deviceLocalPoolBytes) return;
        uint64_t target = (deviceLocalPoolBytes / 100ull) * 25ull;
        target &= ~4095ull;
        if (target < kMinDynamicTotalVramBytes) target = kMinDynamicTotalVramBytes;
        if (target > kMaxDynamicTotalVramBytes) target = kMaxDynamicTotalVramBytes;
        maxTotalVramBytes = target;
        maxVramBytesPerOwner = ((target * 3ull) / 4ull) & ~4095ull;
    }

    static bool isVramAuthoritative(const Entry &e) {
        return e.published && (e.vramAuthoritative || e.consumerObserved);
    }

    // Planar Y/UV video surfaces (NV12/P010: R8Unorm=10, R16Unorm=20, RG8Unorm=30,
    // RG16Unorm=60, or any secondary plane > 0) come from finite CVPixelBufferPools
    // whose IOSurfaces are destroyed when a clip or decode session ends.
    static bool isPlanarVideoEntry(const Entry &e) {
        return e.plane > 0u || e.format == 10u || e.format == 20u ||
               e.format == 30u || e.format == 60u;
    }

    // UNORM and sRGB companion MTLPixelFormats share identical 4-byte texel layout
    // (BGRA8Unorm=80 <-> BGRA8Unorm_sRGB=81, RGBA8Unorm=70 <-> RGBA8Unorm_sRGB=71).
    // Consumers (e.g., QuartzCore CA::CG::fill_image or WindowServer color-matched
    // compositing) frequently wrap the same IOSurface with the companion view format.
    static bool formatsCompatible(uint32_t a, uint32_t b) {
        if (a == b) return true;
        return (a == 80u && b == 81u) || (a == 81u && b == 80u) ||
               (a == 70u && b == 71u) || (a == 71u && b == 70u);
    }

    // Automatically reclaim idle VRAM back to the device-local pool:
    //   - Unpublished slots idle >= kIdleUnpublishedTtlNs (5s) are dropped.
    //   - Host-mirrored published slots idle >= kIdlePublishedTtlNs (15s) are dropped.
    //   - VRAM-authoritative / consumer-observed published slots (whose producer
    //     skipped host CPU writeback) keep their primary BO alive across idle
    //     periods (e.g., menu bar clocks or static windows) while shrinking their
    //     extra double-buffer staging BO after kIdleStagingTtlNs (4s).
    template <typename FreeFn>
    uint32_t reapIdle(uint64_t nowNs, FreeFn &&freeBo) {
        if (!nowNs || !count) return 0u;
        uint32_t reclaimed = 0u;
        for (uint32_t i = 0; i < kCapacity; i++) {
            Entry &e = entries[i];
            if (!e.active || !e.lastUseNs || nowNs <= e.lastUseNs) continue;
            const uint64_t ageNs = nowNs - e.lastUseNs;
            if ((!e.published && ageNs >= kIdleUnpublishedTtlNs) ||
                (e.published && !isVramAuthoritative(e) && ageNs >= kIdlePublishedTtlNs) ||
                (e.published && isPlanarVideoEntry(e) && ageNs >= kIdleVideoAuthoritativeTtlNs)) {
                int oldStaging = -1;
                const int oldBo = dropSlot(static_cast<int>(i), &oldStaging);
                reaped++;
                reclaimed++;
                if (oldBo >= 0) freeBo(oldBo);
                if (oldStaging >= 0) freeBo(oldStaging);
            } else if (e.published && !e.stagingInFlight && e.stagingBoIdx >= 0 &&
                       ageNs >= kIdleStagingTtlNs) {
                const int oldStaging = e.stagingBoIdx;
                e.stagingBoIdx = -1;
                e.prevValid = false;
                vramBytes = (vramBytes >= e.boBytes) ? (vramBytes - e.boBytes) : 0ull;
                reaped++;
                reclaimed++;
                freeBo(oldStaging);
            }
        }
        return reclaimed;
    }

    // Shrink extra double-buffer staging BOs under VRAM pressure (even before kIdleStagingTtlNs).
    template <typename FreeFn>
    uint32_t shrinkIdleStaging(FreeFn &&freeBo) {
        if (!count) return 0u;
        uint32_t shrunk = 0u;
        for (uint32_t i = 0; i < kCapacity; i++) {
            Entry &e = entries[i];
            if (!e.active || !e.published || e.stagingInFlight || e.stagingBoIdx < 0) continue;
            const int oldStaging = e.stagingBoIdx;
            e.stagingBoIdx = -1;
            e.prevValid = false;
            vramBytes = (vramBytes >= e.boBytes) ? (vramBytes - e.boBytes) : 0ull;
            reaped++;
            shrunk++;
            freeBo(oldStaging);
        }
        return shrunk;
    }

    // Evict the lowest-tier LRU entry at or below `maxTier` to satisfy external
    // device-local VRAM allocation pressure (e.g. createVramBo).
    template <typename FreeFn>
    bool evictOne(uint32_t maxTier, FreeFn &&freeBo, int skipSlot = -1) {
        int best = -1;
        for (uint32_t i = 0; i < kCapacity; i++) {
            if (static_cast<int>(i) == skipSlot || !entries[i].active) continue;
            if (evictionTier(entries[i]) > maxTier) continue;
            if (best < 0 || isBetterVictim(entries[i], entries[best]))
                best = static_cast<int>(i);
        }
        if (best < 0) return false;
        int oldStaging = -1;
        const int oldBo = dropSlot(best, &oldStaging);
        evictions++;
        if (oldBo >= 0) freeBo(oldBo);
        if (oldStaging >= 0) freeBo(oldStaging);
        return true;
    }

    void recordProducerSeen(uint32_t iosurfaceId, uint32_t plane, uint32_t ownerTag) {
        if (!iosurfaceId || !ownerTag) return;
        int freeSlot = -1;
        int sameIdSlot = -1;
        int oldest = 0;
        for (uint32_t i = 0; i < kProducerSeenCapacity; i++) {
            ProducerSeenEntry &pe = producerSeen[i];
            if (pe.active && pe.iosurfaceId == iosurfaceId && pe.plane == plane && pe.ownerTag == ownerTag) {
                pe.lastUse = ++clock;
                return;
            }
            if (!pe.active && freeSlot < 0) freeSlot = static_cast<int>(i);
            if (pe.active && sameIdSlot < 0 && pe.iosurfaceId == iosurfaceId && pe.plane == plane)
                sameIdSlot = static_cast<int>(i);
            if (pe.active && (!producerSeen[oldest].active || pe.lastUse < producerSeen[oldest].lastUse))
                oldest = static_cast<int>(i);
        }
        const int slot = sameIdSlot >= 0 ? sameIdSlot : (freeSlot >= 0 ? freeSlot : oldest);
        ProducerSeenEntry &dst = producerSeen[slot];
        dst = ProducerSeenEntry{};
        dst.active = true;
        dst.iosurfaceId = iosurfaceId;
        dst.plane = plane;
        dst.ownerTag = ownerTag;
        dst.lastUse = ++clock;
    }

    // Fast pre-check (before IOMemoryDescriptor backing-page wiring) for consumer QUERY:
    // true only if a Metal producer has an active entry or has probed this (iosurfaceId, plane).
    // CPU-drawn / AppKit / NV12 video surfaces return false in O(1) without wiring host pages
    // or polluting interest[].
    bool hasEntryOrProducer(uint32_t iosurfaceId, uint32_t plane) const {
        if (!iosurfaceId) return false;
        for (uint32_t i = 0; i < kCapacity; i++) {
            const Entry &e = entries[i];
            if (e.active && e.verified && e.iosurfaceId == iosurfaceId && e.plane == plane)
                return true;
        }
        for (uint32_t i = 0; i < kProducerSeenCapacity; i++) {
            const ProducerSeenEntry &pe = producerSeen[i];
            if (pe.active && pe.iosurfaceId == iosurfaceId && pe.plane == plane)
                return true;
        }
        return false;
    }

    // Fast pre-check (before IOMemoryDescriptor backing-page wiring) for producer RESERVE:
    // true only if this owner already holds a verified slot for (iosurfaceId, plane) or
    // a distinct consumer has recorded interest in it.
    bool hasEntryOrInterest(uint32_t iosurfaceId, uint32_t plane, uint32_t producerOwnerTag) const {
        if (!iosurfaceId || !producerOwnerTag) return false;
        for (uint32_t i = 0; i < kCapacity; i++) {
            const Entry &e = entries[i];
            if (e.active && e.verified && e.ownerTag == producerOwnerTag &&
                e.iosurfaceId == iosurfaceId && e.plane == plane)
                return true;
        }
        for (uint32_t i = 0; i < kInterestCapacity; i++) {
            const InterestEntry &ie = interest[i];
            if (ie.active && ie.iosurfaceId == iosurfaceId && ie.plane == plane &&
                ie.consumerTag != producerOwnerTag)
                return true;
        }
        return false;
    }

    void recordInterest(uint32_t iosurfaceId, uint32_t plane, const BackingProof &proof, uint32_t consumerTag) {
        if (!iosurfaceId || !consumerTag || !proof.valid()) return;
        int freeSlot = -1;
        int staleIdSlot = -1;
        int oldest = 0;
        for (uint32_t i = 0; i < kInterestCapacity; i++) {
            InterestEntry &ie = interest[i];
            if (ie.active && ie.iosurfaceId == iosurfaceId && ie.plane == plane && ie.proof.equals(proof)) {
                ie.consumerTag = consumerTag;
                ie.lastUse = ++clock;
                return;
            }
            if (!ie.active && freeSlot < 0) freeSlot = static_cast<int>(i);
            if (ie.active && staleIdSlot < 0 && ie.iosurfaceId == iosurfaceId && ie.plane == plane)
                staleIdSlot = static_cast<int>(i);
            if (ie.active && (!interest[oldest].active || ie.lastUse < interest[oldest].lastUse))
                oldest = static_cast<int>(i);
        }
        const int slot = staleIdSlot >= 0 ? staleIdSlot : (freeSlot >= 0 ? freeSlot : oldest);
        InterestEntry &dst = interest[slot];
        dst = InterestEntry{};
        dst.active = true;
        dst.iosurfaceId = iosurfaceId;
        dst.plane = plane;
        dst.consumerTag = consumerTag;
        dst.lastUse = ++clock;
        dst.proof = proof;
    }

    bool hasConsumerInterest(uint32_t iosurfaceId, uint32_t plane, const BackingProof &proof, uint32_t producerOwnerTag) const {
        if (!iosurfaceId || !producerOwnerTag || !proof.valid()) return false;
        for (uint32_t i = 0; i < kInterestCapacity; i++) {
            const InterestEntry &ie = interest[i];
            if (ie.active && ie.iosurfaceId == iosurfaceId && ie.plane == plane &&
                ie.consumerTag != producerOwnerTag && ie.proof.equals(proof))
                return true;
        }
        return false;
    }

    // Legacy v1 lookup (matches only unverified lab entries; isolated from v2 verified entries).
    int findSlot(uint32_t iosurfaceId, uint32_t plane) const {
        if (!iosurfaceId) return -1;
        for (uint32_t i = 0; i < kCapacity; i++) {
            const Entry &e = entries[i];
            if (e.active && !e.verified && e.iosurfaceId == iosurfaceId && e.plane == plane)
                return static_cast<int>(i);
        }
        return -1;
    }

    // Hardened v2 lookup: requires exact (iosurfaceId, plane) AND matching BackingProof.
    int findSlotVerified(uint32_t iosurfaceId, uint32_t plane, const BackingProof &proof) const {
        if (!iosurfaceId || !proof.valid()) return -1;
        for (uint32_t i = 0; i < kCapacity; i++) {
            const Entry &e = entries[i];
            if (e.active && e.verified && e.iosurfaceId == iosurfaceId && e.plane == plane &&
                e.proof.equals(proof))
                return static_cast<int>(i);
        }
        return -1;
    }

    static uint64_t entryVramBytes(const Entry &e) {
        if (!e.active) return 0ull;
        uint64_t bytes = 0ull;
        if (e.boIdx >= 0) bytes += e.boBytes;
        if (e.stagingBoIdx >= 0) bytes += e.boBytes;
        return bytes;
    }

    uint32_t evictionTier(const Entry &e) const {
        // Evict unpublished and stale host-mirrored slots first, then active
        // host-mirrored slots. Protect VRAM-authoritative / consumer-observed
        // desktop windows strictly above host-mirrored and planar video slots so
        // idle windows never fall back to stale host RAM while transient video
        // pool frames yield before desktop windows under pool pressure.
        if (!e.published) return 0u;
        const bool stale = clock > e.lastUse && (clock - e.lastUse) > kStaleClockDelta;
        if (!isVramAuthoritative(e)) return stale ? 0u : 1u;
        if (isPlanarVideoEntry(e)) return stale ? 1u : 2u;
        return stale ? 2u : 3u;
    }

    bool isBetterVictim(const Entry &cand, const Entry &best) const {
        const uint32_t tc = evictionTier(cand);
        const uint32_t tb = evictionTier(best);
        if (tc != tb) return tc < tb;
        return cand.lastUse < best.lastUse;
    }

    int pickVictim(int skipSlot) const {
        int best = -1;
        for (uint32_t i = 0; i < kCapacity; i++) {
            if (static_cast<int>(i) == skipSlot || !entries[i].active) continue;
            if (best < 0 || isBetterVictim(entries[i], entries[best]))
                best = static_cast<int>(i);
        }
        return best;
    }

    int pickVictimForOwner(uint32_t ownerTag, int skipSlot = -1) const {
        if (!ownerTag) return -1;
        int best = -1;
        for (uint32_t i = 0; i < kCapacity; i++) {
            if (static_cast<int>(i) == skipSlot || !entries[i].active || entries[i].ownerTag != ownerTag)
                continue;
            if (best < 0 || isBetterVictim(entries[i], entries[best]))
                best = static_cast<int>(i);
        }
        return best;
    }

    int dropSlot(int slot, int *outStagingBo = nullptr) {
        if (outStagingBo) *outStagingBo = -1;
        if (slot < 0 || slot >= static_cast<int>(kCapacity) || !entries[slot].active) return -1;
        const int oldBo = entries[slot].boIdx;
        const int oldStaging = entries[slot].stagingBoIdx;
        const uint64_t slotBytes = entryVramBytes(entries[slot]);
        vramBytes = (vramBytes >= slotBytes) ? (vramBytes - slotBytes) : 0ull;
        count--;
        entries[slot] = Entry{};
        if (outStagingBo) *outStagingBo = oldStaging;
        return oldBo;
    }

    template <typename FreeFn>
    uint32_t releaseOwner(uint32_t ownerTag, FreeFn &&freeBo) {
        if (!ownerTag) return 0u;
        uint32_t dropped = 0u;
        for (uint32_t i = 0; i < kCapacity; i++) {
            if (!entries[i].active) continue;
            if (entries[i].ownerTag == ownerTag) {
                int oldStaging = -1;
                const int oldBo = dropSlot(static_cast<int>(i), &oldStaging);
                if (oldBo >= 0) freeBo(oldBo);
                if (oldStaging >= 0) freeBo(oldStaging);
                dropped++;
            } else if (entries[i].lastConsumerTag == ownerTag) {
                entries[i].lastConsumerTag = 0u;
                entries[i].consumerObserved = false;
            }
        }
        for (uint32_t i = 0; i < kInterestCapacity; i++) {
            if (interest[i].active && interest[i].consumerTag == ownerTag)
                interest[i] = InterestEntry{};
        }
        for (uint32_t i = 0; i < kProducerSeenCapacity; i++) {
            if (producerSeen[i].active && producerSeen[i].ownerTag == ownerTag)
                producerSeen[i] = ProducerSeenEntry{};
        }
        return dropped;
    }

    // Explicitly release all verified slots for `iosurfaceId` owned by `ownerTag`
    // (e.g., when a video decode session closes and its CVPixelBufferPool is torn down).
    // Strictly checks `e.ownerTag == ownerTag` so a connection can only drop its own slots.
    template <typename FreeFn>
    uint32_t releaseSurface(uint32_t iosurfaceId, uint32_t ownerTag, FreeFn &&freeBo) {
        if (!iosurfaceId || !ownerTag) return 0u;
        uint32_t dropped = 0u;
        for (uint32_t i = 0; i < kCapacity; i++) {
            if (!entries[i].active || !entries[i].verified) continue;
            if (entries[i].iosurfaceId == iosurfaceId && entries[i].ownerTag == ownerTag) {
                int oldStaging = -1;
                const int oldBo = dropSlot(static_cast<int>(i), &oldStaging);
                if (oldBo >= 0) freeBo(oldBo);
                if (oldStaging >= 0) freeBo(oldStaging);
                dropped++;
            }
        }
        for (uint32_t i = 0; i < kProducerSeenCapacity; i++) {
            if (producerSeen[i].active && producerSeen[i].iosurfaceId == iosurfaceId &&
                producerSeen[i].ownerTag == ownerTag) {
                producerSeen[i] = ProducerSeenEntry{};
            }
        }
        return dropped;
    }

    // Hardened v2 reserve: binds slot to (iosurfaceId, plane, proof). When
    // requireConsumerInterest is true, new allocations only proceed once a distinct
    // consumer process has queried the surface (preventing internal app raster tiles
    // from thrashing the shared VRAM pool). When re-reserving a consumer-observed
    // published slot with matching shape, lazily allocates a staging BO and keeps
    // the published BO/seed/generation live so consumers never miss mid-frame.
    template <typename AllocFn, typename FreeFn>
    bool reserveVerified(uint32_t iosurfaceId, uint32_t plane, uint32_t format, uint32_t width, uint32_t height,
                         uint32_t payloadBytes, uint32_t ownerTag, const BackingProof &proof,
                         AllocFn &&allocBo, FreeFn &&freeBo, VerifiedResult *out,
                         bool requireConsumerInterest = false, uint64_t nowNs = 0ull) {
        if (!iosurfaceId || plane > 7u || !width || !height || !payloadBytes ||
            payloadBytes > kMaxSingleBytes || !ownerTag || !proof.valid())
            return false;
        const uint32_t needBytes = alignPage(payloadBytes);
        if (!needBytes || needBytes > kMaxSingleBytes || proof.backingBytes < needBytes)
            return false;

        int slot = findSlotVerified(iosurfaceId, plane, proof);
        if (slot >= 0) {
            Entry &e = entries[slot];
            if (e.ownerTag != ownerTag) return false;
            if (e.boBytes == needBytes && e.boIdx >= 0) {
                const bool sameShape = (e.width == width && e.height == height &&
                                        formatsCompatible(e.format, format) && e.payloadBytes == payloadBytes);
                if (sameShape && e.published && e.consumerObserved) {
                    // Double-buffered re-reserve: keep e.boIdx published and live for consumers
                    // while routing the producer's next frame into e.stagingBoIdx.
                    e.prevValid = false;
                    if (e.stagingBoIdx < 0) {
                        uint64_t ownerVram = 0ull;
                        for (uint32_t i = 0; i < kCapacity; i++) {
                            if (entries[i].active && entries[i].ownerTag == ownerTag)
                                ownerVram += entryVramBytes(entries[i]);
                        }
                        bool quotaOk = true;
                        while (ownerVram + needBytes > maxVramBytesPerOwner) {
                            const int victim = pickVictimForOwner(ownerTag, slot);
                            if (victim < 0) { quotaOk = false; break; }
                            ownerVram -= entryVramBytes(entries[victim]);
                            int oldStaging = -1;
                            const int oldBo = dropSlot(victim, &oldStaging);
                            evictions++;
                            if (oldBo >= 0) freeBo(oldBo);
                            if (oldStaging >= 0) freeBo(oldStaging);
                        }
                        while (quotaOk && vramBytes + needBytes > maxTotalVramBytes) {
                            const int victim = pickVictim(slot);
                            if (victim < 0) { quotaOk = false; break; }
                            int oldStaging = -1;
                            const int oldBo = dropSlot(victim, &oldStaging);
                            evictions++;
                            if (oldBo >= 0) freeBo(oldBo);
                            if (oldStaging >= 0) freeBo(oldStaging);
                        }
                        int stagingBo = quotaOk ? allocBo(needBytes) : -1;
                        while (quotaOk && stagingBo < 0 && count > 1u) {
                            int victim = pickVictimForOwner(ownerTag, slot);
                            if (victim < 0) victim = pickVictim(slot);
                            if (victim < 0) break;
                            int oldStaging = -1;
                            const int oldBo = dropSlot(victim, &oldStaging);
                            evictions++;
                            if (oldBo >= 0) freeBo(oldBo);
                            if (oldStaging >= 0) freeBo(oldStaging);
                            stagingBo = allocBo(needBytes);
                        }
                        if (stagingBo >= 0) {
                            e.stagingBoIdx = stagingBo;
                            vramBytes += needBytes;
                        }
                    }
                    if (e.stagingBoIdx >= 0) {
                        e.stagingInFlight = true;
                        e.pendingVramOnly = true;
                        e.lastUse = ++clock;
                        if (nowNs) e.lastUseNs = nowNs;
                        if (out) {
                            out->boBytes = e.boBytes;
                            out->generation = 0;
                            out->entrySerial = e.entrySerial;
                            out->boIdx = e.stagingBoIdx;
                            out->consumerObserved = e.consumerObserved;
                        }
                        return true;
                    }
                    // Extreme VRAM exhaustion fallback: unpublish before reusing primary BO so
                    // consumers never read half-written pixels.
                    e.published = false;
                    e.generation = 0;
                    e.stagingInFlight = false;
                    e.prevValid = false;
                    e.pendingVramOnly = e.consumerObserved;
                    e.vramAuthoritative = false;
                    e.lastUse = ++clock;
                    if (nowNs) e.lastUseNs = nowNs;
                    if (out) {
                        out->boBytes = e.boBytes;
                        out->generation = 0;
                        out->entrySerial = e.entrySerial;
                        out->boIdx = e.boIdx;
                        out->consumerObserved = e.consumerObserved;
                    }
                    return true;
                }
                // Either unpublished or geometry/format changed: unpublish and reuse primary BO.
                e.published = false;
                e.generation = 0;
                e.stagingInFlight = false;
                e.prevValid = false;
                e.vramAuthoritative = false;
                if (!sameShape) {
                    if (e.stagingBoIdx >= 0) {
                        const int oldStaging = e.stagingBoIdx;
                        e.stagingBoIdx = -1;
                        vramBytes = (vramBytes >= e.boBytes) ? (vramBytes - e.boBytes) : 0ull;
                        freeBo(oldStaging);
                    }
                    e.width = width;
                    e.height = height;
                    e.format = format;
                    e.payloadBytes = payloadBytes;
                    e.consumerObserved = false;
                    e.lastConsumerTag = 0;
                }
                e.pendingVramOnly = e.consumerObserved;
                e.lastUse = ++clock;
                if (nowNs) e.lastUseNs = nowNs;
                if (out) {
                    out->boBytes = e.boBytes;
                    out->generation = 0;
                    out->entrySerial = e.entrySerial;
                    out->boIdx = e.boIdx;
                    out->consumerObserved = e.consumerObserved;
                }
                return true;
            }
            int oldStaging = -1;
            const int oldBo = dropSlot(slot, &oldStaging);
            if (oldBo >= 0) freeBo(oldBo);
            if (oldStaging >= 0) freeBo(oldStaging);
        }

        if (requireConsumerInterest && !hasConsumerInterest(iosurfaceId, plane, proof, ownerTag)) {
            recordProducerSeen(iosurfaceId, plane, ownerTag);
            skippedNoInterest++;
            return false;
        }
        if (nextEntrySerial == UINT64_MAX) return false;

        // Reclaim expired idle entries before enforcing hard quotas or evicting live surfaces.
        if (nowNs && (count >= kCapacity / 2u || vramBytes + needBytes > maxTotalVramBytes / 2ull)) {
            reapIdle(nowNs, freeBo);
        }

        // Enforce per-owner slot and VRAM quotas before touching other owners' live entries.
        uint32_t ownerSlots = 0u;
        uint64_t ownerVram = 0ull;
        for (uint32_t i = 0; i < kCapacity; i++) {
            if (entries[i].active && entries[i].ownerTag == ownerTag) {
                ownerSlots++;
                ownerVram += entryVramBytes(entries[i]);
            }
        }
        while (ownerSlots >= kMaxSlotsPerOwner || ownerVram + needBytes > maxVramBytesPerOwner) {
            const int victim = pickVictimForOwner(ownerTag);
            if (victim < 0) return false;
            ownerVram -= entryVramBytes(entries[victim]);
            ownerSlots--;
            int oldStaging = -1;
            const int oldBo = dropSlot(victim, &oldStaging);
            evictions++;
            if (oldBo >= 0) freeBo(oldBo);
            if (oldStaging >= 0) freeBo(oldStaging);
        }

        while (count >= kCapacity || vramBytes + needBytes > maxTotalVramBytes) {
            const int victim = pickVictim(-1);
            if (victim < 0) return false;
            int oldStaging = -1;
            const int oldBo = dropSlot(victim, &oldStaging);
            evictions++;
            if (oldBo >= 0) freeBo(oldBo);
            if (oldStaging >= 0) freeBo(oldStaging);
        }

        int freeSlot = -1;
        for (uint32_t i = 0; i < kCapacity; i++) {
            if (!entries[i].active) { freeSlot = static_cast<int>(i); break; }
        }
        if (freeSlot < 0) return false;

        int boIdx = allocBo(needBytes);
        while (boIdx < 0 && count > 0) {
            int victim = pickVictimForOwner(ownerTag);
            if (victim < 0) victim = pickVictim(-1);
            if (victim < 0) break;
            int oldStaging = -1;
            const int oldBo = dropSlot(victim, &oldStaging);
            evictions++;
            if (oldBo >= 0) freeBo(oldBo);
            if (oldStaging >= 0) freeBo(oldStaging);
            boIdx = allocBo(needBytes);
        }
        if (boIdx < 0) return false;

        Entry &e = entries[freeSlot];
        e = Entry{};
        e.active = true;
        e.published = false;
        e.verified = true;
        e.consumerObserved = false;
        e.stagingInFlight = false;
        e.prevValid = false;
        e.iosurfaceId = iosurfaceId;
        e.plane = plane;
        e.format = format;
        e.width = width;
        e.height = height;
        e.payloadBytes = payloadBytes;
        e.boBytes = needBytes;
        e.publishedSeed = 0;
        e.prevSeed = 0;
        e.ownerTag = ownerTag;
        e.lastConsumerTag = 0;
        e.boIdx = boIdx;
        e.stagingBoIdx = -1;
        e.entrySerial = ++nextEntrySerial;
        e.generation = 0;
        e.prevGeneration = 0;
        e.lastUse = ++clock;
        e.lastUseNs = nowNs;
        e.proof = proof;
        vramBytes += needBytes;
        count++;
        if (out) {
            out->boBytes = needBytes;
            out->generation = 0;
            out->entrySerial = e.entrySerial;
            out->boIdx = boIdx;
            out->consumerObserved = false;
        }
        return true;
    }

    bool publishVerified(uint32_t iosurfaceId, uint32_t plane, uint32_t format, uint32_t width, uint32_t height,
                         uint32_t payloadBytes, uint32_t seed, uint32_t ownerTag, const BackingProof &proof,
                         VerifiedResult *out, uint64_t nowNs = 0ull) {
        if (!ownerTag || !proof.valid()) return false;
        const int slot = findSlotVerified(iosurfaceId, plane, proof);
        if (slot < 0) return false;
        Entry &e = entries[slot];
        if (e.ownerTag != ownerTag || e.boIdx < 0 || e.width != width || e.height != height ||
            !formatsCompatible(e.format, format) || e.payloadBytes != payloadBytes)
            return false;
        if (nextGeneration == UINT64_MAX) {
            e.published = false;
            e.prevValid = false;
            return false;
        }
        if (e.stagingInFlight && e.stagingBoIdx >= 0) {
            // Atomically promote completed staging BO to live published BO while retaining
            // the prior published BO/seed in stagingBoIdx for zero-gap seed handoff.
            if (e.published && e.boIdx >= 0 && e.generation != 0 && e.publishedSeed != seed) {
                e.prevSeed = e.publishedSeed;
                e.prevGeneration = e.generation;
                e.prevValid = true;
            } else {
                e.prevValid = false;
            }
            const int prevBo = e.boIdx;
            e.boIdx = e.stagingBoIdx;
            e.stagingBoIdx = prevBo;
            e.stagingInFlight = false;
        } else if (e.prevValid && e.prevSeed == seed) {
            e.prevValid = false;
        }
        e.publishedSeed = seed;
        e.published = true;
        e.vramAuthoritative = e.pendingVramOnly;
        e.generation = ++nextGeneration;
        e.lastUse = ++clock;
        if (nowNs) e.lastUseNs = nowNs;
        publishes++;
        if (out) {
            out->boBytes = e.boBytes;
            out->generation = e.generation;
            out->entrySerial = e.entrySerial;
            out->boIdx = e.boIdx;
            out->consumerObserved = e.consumerObserved;
        }
        return true;
    }

    bool queryVerified(uint32_t iosurfaceId, uint32_t plane, uint32_t format, uint32_t width, uint32_t height,
                       uint32_t payloadBytes, uint32_t currentSeed, uint32_t callerOwnerTag,
                       const BackingProof &proof, VerifiedResult *out, uint64_t nowNs = 0ull) {
        if (!callerOwnerTag || !proof.valid()) { misses++; return false; }
        recordInterest(iosurfaceId, plane, proof, callerOwnerTag);
        const int slot = findSlotVerified(iosurfaceId, plane, proof);
        if (slot < 0) { misses++; return false; }
        Entry &e = entries[slot];
        if (!e.published || e.boIdx < 0 || e.width != width || e.height != height ||
            !formatsCompatible(e.format, format) || e.payloadBytes != payloadBytes) {
            misses++;
            return false;
        }
        int hitBoIdx = -1;
        uint64_t hitGen = 0;
        if (e.publishedSeed == currentSeed) {
            hitBoIdx = e.boIdx;
            hitGen = e.generation;
        } else if (e.prevValid && !e.stagingInFlight && e.stagingBoIdx >= 0 && e.prevSeed == currentSeed) {
            hitBoIdx = e.stagingBoIdx;
            hitGen = e.prevGeneration;
        } else {
            misses++;
            return false;
        }
        if (callerOwnerTag != e.ownerTag) {
            e.consumerObserved = true;
            e.lastConsumerTag = callerOwnerTag;
        }
        e.lastUse = ++clock;
        if (nowNs) e.lastUseNs = nowNs;
        hits++;
        if (out) {
            out->boBytes = e.boBytes;
            out->generation = hitGen;
            out->entrySerial = e.entrySerial;
            out->boIdx = hitBoIdx;
            out->consumerObserved = e.consumerObserved;
        }
        return true;
    }

    // Look up a verified v2 entry by its monotonic entrySerial for grant-backed import.
    int lookupBoBySerial(uint64_t entrySerial, uint32_t iosurfaceId, uint32_t plane,
                         uint64_t requestedBytes, uint32_t callerOwnerTag, int expectedBoIdx = -1,
                         uint64_t nowNs = 0ull) {
        if (!entrySerial || !iosurfaceId || !callerOwnerTag) return -1;
        for (uint32_t i = 0; i < kCapacity; i++) {
            Entry &e = entries[i];
            if (!e.active || !e.verified || e.entrySerial != entrySerial ||
                e.iosurfaceId != iosurfaceId || e.plane != plane)
                continue;
            if (e.boBytes != requestedBytes) return -1;
            int targetBo = -1;
            if (callerOwnerTag == e.ownerTag) {
                if (expectedBoIdx >= 0) {
                    if (expectedBoIdx == e.boIdx && e.boIdx >= 0) targetBo = e.boIdx;
                    else if (expectedBoIdx == e.stagingBoIdx && e.stagingBoIdx >= 0) targetBo = e.stagingBoIdx;
                } else {
                    targetBo = (e.stagingInFlight && e.stagingBoIdx >= 0) ? e.stagingBoIdx : e.boIdx;
                }
            } else {
                if (!e.published) return -1;
                if (expectedBoIdx >= 0) {
                    if (expectedBoIdx == e.boIdx && e.boIdx >= 0) targetBo = e.boIdx;
                    else if (e.prevValid && !e.stagingInFlight &&
                             expectedBoIdx == e.stagingBoIdx && e.stagingBoIdx >= 0)
                        targetBo = e.stagingBoIdx;
                } else {
                    targetBo = e.boIdx;
                }
            }
            if (targetBo < 0) return -1;
            e.lastUse = ++clock;
            if (nowNs) e.lastUseNs = nowNs;
            imports++;
            return targetBo;
        }
        return -1;
    }

    // Legacy v1 lab-only reserve/publish/query/import (numeric-ID keyed, isolated from v2).
    template <typename AllocFn, typename FreeFn>
    bool reserve(uint32_t iosurfaceId, uint32_t plane, uint32_t format, uint32_t width, uint32_t height,
                 uint32_t payloadBytes, uint32_t ownerTag, AllocFn &&allocBo, FreeFn &&freeBo,
                 uint32_t *outBoBytes, uint64_t *outGeneration) {
        if (!iosurfaceId || plane > 7u || !width || !height || !payloadBytes || payloadBytes > kMaxSingleBytes || !ownerTag)
            return false;
        const uint32_t needBytes = alignPage(payloadBytes);
        if (!needBytes || needBytes > kMaxSingleBytes) return false;

        int slot = findSlot(iosurfaceId, plane);
        if (slot >= 0) {
            Entry &e = entries[slot];
            if (e.ownerTag != ownerTag) return false;
            e.published = false;
            e.generation = 0;
            if (e.boBytes == needBytes && e.boIdx >= 0) {
                if (e.width != width || e.height != height || e.format != format || e.payloadBytes != payloadBytes) {
                    e.width = width;
                    e.height = height;
                    e.format = format;
                    e.payloadBytes = payloadBytes;
                }
                e.lastUse = ++clock;
                if (outBoBytes) *outBoBytes = e.boBytes;
                if (outGeneration) *outGeneration = e.generation;
                return true;
            }
            int oldStaging = -1;
            const int oldBo = dropSlot(slot, &oldStaging);
            if (oldBo >= 0) freeBo(oldBo);
            if (oldStaging >= 0) freeBo(oldStaging);
        }

        while (count >= kCapacity || vramBytes + needBytes > kMaxTotalVramBytes) {
            const int victim = pickVictim(-1);
            if (victim < 0) return false;
            int oldStaging = -1;
            const int oldBo = dropSlot(victim, &oldStaging);
            evictions++;
            if (oldBo >= 0) freeBo(oldBo);
            if (oldStaging >= 0) freeBo(oldStaging);
        }

        int freeSlot = -1;
        for (uint32_t i = 0; i < kCapacity; i++) {
            if (!entries[i].active) { freeSlot = static_cast<int>(i); break; }
        }
        if (freeSlot < 0) return false;

        int boIdx = allocBo(needBytes);
        while (boIdx < 0 && count > 0) {
            const int victim = pickVictim(-1);
            if (victim < 0) break;
            int oldStaging = -1;
            const int oldBo = dropSlot(victim, &oldStaging);
            evictions++;
            if (oldBo >= 0) freeBo(oldBo);
            if (oldStaging >= 0) freeBo(oldStaging);
            boIdx = allocBo(needBytes);
        }
        if (boIdx < 0) return false;

        Entry &e = entries[freeSlot];
        e = Entry{};
        e.active = true;
        e.published = false;
        e.verified = false;
        e.iosurfaceId = iosurfaceId;
        e.plane = plane;
        e.format = format;
        e.width = width;
        e.height = height;
        e.payloadBytes = payloadBytes;
        e.boBytes = needBytes;
        e.publishedSeed = 0;
        e.boIdx = boIdx;
        e.ownerTag = ownerTag;
        e.generation = 0;
        e.lastUse = ++clock;
        vramBytes += needBytes;
        count++;
        if (outBoBytes) *outBoBytes = needBytes;
        if (outGeneration) *outGeneration = 0;
        return true;
    }

    bool publish(uint32_t iosurfaceId, uint32_t plane, uint32_t format, uint32_t width, uint32_t height,
                 uint32_t payloadBytes, uint32_t seed, uint32_t ownerTag,
                 uint32_t *outBoBytes, uint64_t *outGeneration) {
        const int slot = findSlot(iosurfaceId, plane);
        if (slot < 0 || !ownerTag) return false;
        Entry &e = entries[slot];
        if (e.ownerTag != ownerTag || e.boIdx < 0 || e.width != width || e.height != height || e.format != format || e.payloadBytes != payloadBytes)
            return false;
        // Zero denotes an unpublished entry. Once the serial space is
        // exhausted, fall back instead of making an old generation match.
        if (nextGeneration == UINT64_MAX) {
            e.published = false;
            return false;
        }
        e.publishedSeed = seed;
        e.published = true;
        e.vramAuthoritative = e.pendingVramOnly;
        e.generation = ++nextGeneration;
        e.lastUse = ++clock;
        publishes++;
        if (outBoBytes) *outBoBytes = e.boBytes;
        if (outGeneration) *outGeneration = e.generation;
        return true;
    }

    bool query(uint32_t iosurfaceId, uint32_t plane, uint32_t format, uint32_t width, uint32_t height,
               uint32_t payloadBytes, uint32_t currentSeed, uint32_t *outBoBytes, uint64_t *outGeneration) {
        const int slot = findSlot(iosurfaceId, plane);
        if (slot < 0) { misses++; return false; }
        Entry &e = entries[slot];
        if (!e.published || e.boIdx < 0 || e.width != width || e.height != height ||
            !formatsCompatible(e.format, format) || e.payloadBytes != payloadBytes || e.publishedSeed != currentSeed) {
            misses++;
            return false;
        }
        e.lastUse = ++clock;
        hits++;
        if (outBoBytes) *outBoBytes = e.boBytes;
        if (outGeneration) *outGeneration = e.generation;
        return true;
    }

    int lookupBoForImport(uint32_t iosurfaceId, uint32_t plane, uint64_t requestedBytes, uint32_t ownerTag) {
        const int slot = findSlot(iosurfaceId, plane);
        if (slot < 0 || !ownerTag) return -1;
        Entry &e = entries[slot];
        if (e.boIdx < 0 || e.boBytes != requestedBytes) return -1;
        // Only the reserving connection may import unpublished backing. After
        // publication other clients may import it, subject to the seed query
        // their userland made before using the token.
        if (!e.published && e.ownerTag != ownerTag) return -1;
        e.lastUse = ++clock;
        imports++;
        return e.boIdx;
    }
};

}} // namespace rn_navi33::shared_surface

#endif
