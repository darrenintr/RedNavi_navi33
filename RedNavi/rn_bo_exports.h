// SPDX-License-Identifier: BSD-3-Clause
#ifndef REDNAVI_RN_BO_EXPORTS_H
#define REDNAVI_RN_BO_EXPORTS_H

#include "rn_free_slot.h"

namespace rn_bo {

// Held under boLock. Each BO has at most one export, irrespective of how
// many clients imported it. The one-based link fits in the BO's tail padding.
// Only the export table stores the token and metadata.
template <uint32_t Capacity>
class ExportSlots {
    static_assert(Capacity && Capacity <= UINT16_MAX);
    rn_slots::FreeCursor free;
    uint32_t highWater {0};
public:
    uint32_t limit() const { return highWater; }

    template <typename Entry>
    uint32_t acquire(Entry *entries, int idx, uint16_t &link) {
        if (link) {
            const uint32_t i = link - 1u;
            return i < highWater && entries[i].used && entries[i].boIdx == idx ? i : Capacity;
        }
        const uint32_t i = free.find(highWater, [entries](uint32_t slot) { return entries[slot].used; });
        if (i == Capacity) return Capacity;
        if (i == highWater) ++highWater;
        entries[i].used = true;
        entries[i].boIdx = idx;
        link = static_cast<uint16_t>(i + 1);
        return i;
    }

    template <typename Entry>
    void erase(Entry *entries, uint32_t i) {
        entries[i] = {};
        free.released(i);
        while (highWater && !entries[highWater - 1].used) --highWater;
    }

    template <typename Entry>
    void drop(Entry *entries, int idx, uint16_t &link) {
        if (!link) return;
        const uint32_t i = link - 1u;
        if (i < highWater && entries[i].used && entries[i].boIdx == idx) erase(entries, i);
        link = 0;
    }
};

} // namespace rn_bo
#endif
