// SPDX-License-Identifier: BSD-3-Clause
#pragma once
#include <stdint.h>

// A desktop-only transport. No service or mapping escapes to the Metal ABI.
struct rn_target_link;
struct rn_target_ticket {
    uint64_t token;
    uint32_t slot; // zero-based in the caller's own immutable buffer array
    uint32_t epoch;
};
#ifdef __cplusplus
extern "C" {
#endif
struct rn_target_link *rn_target_open(void);
int rn_target_begin(struct rn_target_link *, uint32_t id, const uint64_t *addresses, struct rn_target_ticket *);
// Older probes and exclusive producers retain the original three-slot ABI.
#define RN_TARGET_MAX_SLOTS 6u
unsigned rn_target_native_count(const struct rn_target_link *);
int rn_target_begin_wide(struct rn_target_link *, uint32_t id, const uint64_t *addresses, struct rn_target_ticket *);
int rn_target_begin_native(struct rn_target_link *, uint32_t id, const uint64_t *addresses, struct rn_target_ticket *);
int rn_target_finish(struct rn_target_link *, struct rn_target_ticket, uint32_t seed, int publish);
// A comparison may be refused without refusing the write lease. In that
// case reference == RN_TARGET_MAX_SLOTS and the existing finish path applies.
#define RN_TARGET_DAMAGE_ABI 1
#define RN_TARGET_DAMAGE_LIMIT 1024u
int rn_target_begin_compare(struct rn_target_link *, uint32_t id, const uint64_t *addresses,
                            struct rn_target_ticket *, unsigned *reference);
int rn_target_finish_compared(struct rn_target_link *, struct rn_target_ticket, uint32_t seed,
                              unsigned changed);
void rn_target_close(struct rn_target_link *);
#ifdef __cplusplus
}
#endif
