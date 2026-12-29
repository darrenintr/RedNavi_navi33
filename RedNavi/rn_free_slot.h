// SPDX-License-Identifier: BSD-3-Clause
#ifndef REDNAVI_RN_FREE_SLOT_H
#define REDNAVI_RN_FREE_SLOT_H

#include <stdint.h>

namespace rn_slots {

// Under the table's lock, all slots below next are occupied. Finding a
// candidate never reserves it. A preflight that drops the lock must search
// again, and an abandoned allocation needs no rollback.
class FreeCursor {
    uint32_t next {0};
public:
    template <typename Occupied>
    uint32_t find(uint32_t limit, Occupied occupied) {
        if (next > limit) next = limit;
        while (next < limit && occupied(next)) ++next;
        return next;
    }

    void released(uint32_t slot) {
        if (slot < next) next = slot;
    }
};

} // namespace rn_slots
#endif
