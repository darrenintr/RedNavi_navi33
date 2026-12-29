// SPDX-License-Identifier: BSD-3-Clause
#pragma once
#include "rn_dcn_scanout.h"

namespace rn_dcn_scanout {

// Inputs from the final pass, before choosing its attachment. displayOnly must
// be an explicit promise from the producer. A known ID alone is insufficient.
struct RenderRequest {
    uint32_t id, generation;
    uint32_t width, height, pitch;
    bool displayOnly;
    bool nativeBGRA8;   // single-plane, single-sample, no conversion or swizzle
    bool fullFrame;     // no crop, scale, resolve, partial render area or aliases
    bool clearAndStore;

    bool eligible() const {
        return id && generation && displayOnly && nativeBGRA8 && fullFrame && clearAndStore &&
               width == 1920 && height == 1080 && pitch == 7680;
    }
};

struct RenderLease {
    uint32_t slot = 0, generation = 0;
    uint64_t token = 0;
    explicit operator bool() const { return slot != 0; }
};

// Serialized producer-side model of a pool of in-place targets. A slot indexes
// an already validated, retained buffer, never an address. For the offscreen
// probe the consumer is the same Queue used by P4, local to the process.
class RenderTargets {
    SlotQueue<6> queue;
    uint32_t generation = 0;
    uint32_t writing = 0;
    uint32_t allowed = 0;
public:
    // All old display and GPU references must have retired before replacing
    // backing storage. A zero mask keeps the caller on the ordinary path.
    bool configure(uint32_t gen, uint32_t validSlots, uint32_t displayBusy) {
        if (!gen || writing || displayBusy) return false;
        queue.clear();
        queue.setCount(queue.kMaxSlots);
        generation = gen;
        allowed = validSlots;
        return true;
    }

    // Observe only after the consumer actually sees the original destination.
    void observe(uint32_t id) { queue.observe(id); }
    void forget(uint32_t id) { queue.forget(id); }
    bool knows(uint32_t id) const { return queue.knows(id); }
    // The real display has already qualified the plane. Queue::take
    // observes it exactly once, including on the first CPU presentation.
    uint32_t observeAndTake(uint32_t id, uint32_t seed) { return queue.take(id, seed); }

    // Empty lease means encode the original IOSurface render pass unchanged.
    RenderLease begin(const RenderRequest &r, uint32_t displayBusy, Publication *displaced = nullptr) {
        if (displaced) *displaced = {};
        if (!r.eligible() || r.generation != generation) return {};
        uint64_t token = 0;
        const uint32_t slot = queue.acquire(r.id, displayBusy | ~allowed, token, displaced);
        if (!slot) return {};
        writing |= 1u << slot;
        return {slot, generation, token};
    }

    // Finish only after the GPU has retired, or cancel before submission.
    // On error no ready frame is published. Never copy a stale host surface.
    bool finish(RenderLease lease, uint32_t seed, bool success) {
        if (lease.generation != generation ||
            !queue.finish(lease.slot, lease.token, seed, success)) return false;
        writing &= ~(1u << lease.slot);
        return true;
    }

    // Production DCN keeps unconsumed publications pinned. The isolated
    // simulator can still opt for the original superseding queue policy.
    bool completed(uint32_t slot, uint32_t &id, uint32_t &seed) const {
        return queue.completed(slot, id, seed);
    }
    uint32_t reservedMask() const { return queue.reservedMask(); }

    uint32_t take(uint32_t id, uint32_t seed) {
        // Queue::take normally doubles as observation in the real consumer.
        // A speculative lookup here must not qualify an unknown destination.
        return queue.knows(id) ? queue.take(id, seed) : 0;
    }
};

} // namespace rn_dcn_scanout
