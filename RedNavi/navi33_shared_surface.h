#ifndef REDNAVI_NAVI33_SHARED_SURFACE_H
#define REDNAVI_NAVI33_SHARED_SURFACE_H
// SPDX-License-Identifier: BSD-3-Clause
//
// Cross-process GPU-to-GPU IOSurface backing registry.
// Tracks refcounted device-local VRAM buffer objects keyed by (iosurface_id, plane)
// alongside the macOS IOSurface seed observed when the GPU producer finished writing.
// A consumer only imports the VRAM buffer when the current IOSurface seed still
// matches `publishedSeed`, guaranteeing automatic fallback when any CPU writer
// mutates the IOSurface afterwards.
#include <stdint.h>

namespace rn_navi33 { namespace shared_surface {

constexpr uint32_t kCapacity = 128u;
constexpr uint64_t kMaxTotalVramBytes = 512ull << 20;
constexpr uint32_t kMaxSingleBytes = 128u << 20;

struct Entry {
    bool active = false;
    bool published = false;
    uint32_t iosurfaceId = 0;
    uint32_t plane = 0;
    uint32_t format = 0;
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t payloadBytes = 0;
    uint32_t boBytes = 0;
    uint32_t publishedSeed = 0;
    uint32_t ownerTag = 0;
    int boIdx = -1;
    uint64_t generation = 0;
    uint64_t lastUse = 0;
};

class Table {
public:
    Entry entries[kCapacity]{};
    uint64_t vramBytes = 0;
    uint64_t clock = 0;
    uint64_t nextGeneration = 0;
    uint32_t count = 0;
    uint32_t publishes = 0;
    uint32_t hits = 0;
    uint32_t misses = 0;
    uint32_t imports = 0;
    uint32_t evictions = 0;

    static constexpr uint32_t alignPage(uint32_t bytes) {
        return (bytes + 4095u) & ~4095u;
    }

    int findSlot(uint32_t iosurfaceId, uint32_t plane) const {
        if (!iosurfaceId) return -1;
        for (uint32_t i = 0; i < kCapacity; i++) {
            const Entry &e = entries[i];
            if (e.active && e.iosurfaceId == iosurfaceId && e.plane == plane)
                return static_cast<int>(i);
        }
        return -1;
    }

    int pickVictim(int skipSlot) const {
        int best = -1;
        for (uint32_t i = 0; i < kCapacity; i++) {
            if (static_cast<int>(i) == skipSlot || !entries[i].active) continue;
            if (best < 0 || entries[i].lastUse < entries[best].lastUse)
                best = static_cast<int>(i);
        }
        return best;
    }

    int dropSlot(int slot) {
        if (slot < 0 || slot >= static_cast<int>(kCapacity) || !entries[slot].active) return -1;
        const int oldBo = entries[slot].boIdx;
        vramBytes -= entries[slot].boBytes;
        count--;
        entries[slot] = Entry{};
        return oldBo;
    }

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
            if (e.boBytes == needBytes && e.boIdx >= 0) {
                if (e.width != width || e.height != height || e.format != format || e.payloadBytes != payloadBytes) {
                    e.width = width;
                    e.height = height;
                    e.format = format;
                    e.payloadBytes = payloadBytes;
                    e.published = false;
                    e.generation = 0;
                }
                e.lastUse = ++clock;
                if (outBoBytes) *outBoBytes = e.boBytes;
                if (outGeneration) *outGeneration = e.generation;
                return true;
            }
            const int oldBo = dropSlot(slot);
            if (oldBo >= 0) freeBo(oldBo);
        }

        while (count >= kCapacity || vramBytes + needBytes > kMaxTotalVramBytes) {
            const int victim = pickVictim(-1);
            if (victim < 0) return false;
            const int oldBo = dropSlot(victim);
            evictions++;
            if (oldBo >= 0) freeBo(oldBo);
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
            const int oldBo = dropSlot(victim);
            evictions++;
            if (oldBo >= 0) freeBo(oldBo);
            boIdx = allocBo(needBytes);
        }
        if (boIdx < 0) return false;

        Entry &e = entries[freeSlot];
        e.active = true;
        e.published = false;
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
            e.format != format || e.payloadBytes != payloadBytes || e.publishedSeed != currentSeed) {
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
