#ifndef REDNAVI_NAVI33_BO_LIFETIME_H
#define REDNAVI_NAVI33_BO_LIFETIME_H
// SPDX-License-Identifier: BSD-3-Clause
//
// Reference lifetime of a buffer object shared by its creator and any number
// of importing connections. extraRefs counts references after the first one;
// every close/eviction drops one total reference through rn_bo_drop_ref. The
// final drop returns true and the backing may be unmapped and released.
#include <stdint.h>

static inline int rn_bo_add_ref(uint32_t *extraRefs) {
    if (!extraRefs || *extraRefs == UINT32_MAX) return 0;
    ++*extraRefs;
    return 1;
}

static inline int rn_bo_drop_ref(uint32_t *extraRefs) {
    if (!extraRefs) return 1;
    if (*extraRefs) {
        --*extraRefs;
        return 0;
    }
    return 1;
}

#endif
