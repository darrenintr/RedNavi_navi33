#pragma once
#include <stdint.h>

namespace rn_dcn_scanout {

// Surface numbers 1 and 2 name the two reserved VRAM buffers. Surface 0
// is owned by the framebuffer. The caller serializes changes with DCN flips.
class Queue {
    static constexpr unsigned kDestinations = 8;
    struct Slot {
        uint32_t id, seed;
        uint64_t token;
        bool complete;
    };
    Slot slots[2] {};
    uint32_t known[kDestinations] {};
    unsigned nextKnown = 0;
    uint64_t nextToken = 0;

public:
    void observe(uint32_t id) {
        if (!id) return;
        for (uint32_t value : known) if (value == id) return;
        known[nextKnown] = id;
        nextKnown = (nextKnown + 1) % kDestinations;
    }

    uint32_t acquire(uint32_t id, uint32_t front, uint64_t &token) {
        if (!id) return 0;
        bool learned = false;
        for (uint32_t value : known) learned |= value == id;
        if (!learned) return 0;
        // A completed but superseded frame can be evicted. An in-flight
        // transfer and the current scanout are never available for reuse.
        unsigned best = 2;
        for (unsigned i = 0; i < 2; i++) {
            if (front == i + 1 || (slots[i].token && !slots[i].complete)) continue;
            if (best == 2 || slots[i].token < slots[best].token) best = i;
        }
        if (best == 2) return 0;
        token = ++nextToken;
        if (!token) token = ++nextToken;
        slots[best] = {id, 0, token, false};
        return best + 1;
    }

    bool finish(uint32_t surface, uint64_t token, uint32_t seed, bool success) {
        if (surface < 1 || surface > 2 || !token) return false;
        Slot &slot = slots[surface - 1];
        if (slot.token != token || slot.complete) return false;
        if (success) {
            slot.seed = seed;
            slot.complete = true;
        } else {
            slot = {};
        }
        return true;
    }

    uint32_t take(uint32_t id, uint32_t seed) {
        observe(id);
        if (!id) return 0;
        uint32_t best = 0;
        for (unsigned i = 0; i < 2; i++) {
            const Slot &slot = slots[i];
            if (slot.complete && slot.id == id && slot.seed == seed &&
                (!best || slot.token > slots[best - 1].token))
                best = i + 1;
        }
        if (best) {
            const uint64_t consumed = slots[best - 1].token;
            // An already superseded frame can no longer be selected. Preserve
            // newer frames that have completed and every in-flight transfer.
            for (Slot &slot : slots)
                if (slot.complete && slot.token <= consumed) slot = {};
        }
        return best;
    }

    void clear() {
        for (Slot &slot : slots) slot = {};
        for (uint32_t &id : known) id = 0;
        nextKnown = 0;
    }
};

}
