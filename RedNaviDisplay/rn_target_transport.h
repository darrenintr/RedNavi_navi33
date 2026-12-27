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
int rn_target_begin_native(struct rn_target_link *, uint32_t id, const uint64_t *addresses, struct rn_target_ticket *);
int rn_target_finish(struct rn_target_link *, struct rn_target_ticket, uint32_t seed, int publish);
void rn_target_close(struct rn_target_link *);
#ifdef __cplusplus
}
#endif
