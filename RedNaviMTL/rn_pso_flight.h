// SPDX-License-Identifier: BSD-3-Clause
// Per-key coordination for ordinary, cacheable pipeline misses only. Included by
// compute.m and by the host test. No pipeline/error objects live in this table.
#pragma once
#import <Foundation/Foundation.h>
#include <dispatch/dispatch.h>
#include <os/lock.h>
#include <stdlib.h>
#include <string.h>
#include "rn_profile.h"

// One cleanup for every exit from the builder, including early failures and
// Objective-C exceptions. The cache, NOT this group, publishes successful PSOs.
static inline void rn_pso_flight_finish(dispatch_block_t _Nullable __strong * _Nonnull leave) {
    if (*leave) (*leave)();
}

static inline dispatch_group_t _Nullable rn_pso_flight_claim(NSData * _Nullable key, BOOL compute,
                                                             dispatch_block_t _Nullable __strong * _Nonnull leave) {
    static os_unfair_lock lock = OS_UNFAIR_LOCK_INIT;
    static NSMutableDictionary<NSData *, dispatch_group_t> *tables[2];
    static __thread BOOL building;
    // Never join from a nested compilation (even for a different key).
    if (building || !key) return nil;
    const unsigned which = compute ? 1 : 0;
    dispatch_group_t group;
    os_unfair_lock_lock(&lock);
    @try {
        if (!tables[which]) tables[which] = [NSMutableDictionary new];
        group = tables[which][key];
        if (!group) {
            group = dispatch_group_create();
            dispatch_group_enter(group);
            tables[which][key] = group;
            building = YES;
            *leave = ^{
                os_unfair_lock_lock(&lock);
                [tables[which] removeObjectForKey:key];
                os_unfair_lock_unlock(&lock);
                building = NO;
                dispatch_group_leave(group);
            };
        }
    } @finally {
        os_unfair_lock_unlock(&lock);
    }
    return group;
}

// Return YES to retry the existing cache lookup. The owner must recheck too:
// a prior owner may have published and left between our first lookup and claim.
// A timeout, a failed compile, or eviction can never become a false cache hit.
static inline BOOL rn_pso_flight_retry(NSData * _Nullable key, BOOL compute, uint64_t traceStart,
                                       dispatch_block_t _Nullable __strong * _Nonnull leave) {
    const char *mode = getenv("RN_MTL_PSO_SINGLE_FLIGHT");
    const BOOL join = mode && !strcmp(mode, "1");
    if (!join && !traceStart) return NO;

    dispatch_group_t group = rn_pso_flight_claim(key, compute, leave);
    if (!group) return NO;
    if (*leave) {
        rn_profile_end("pipeline", compute ? "compute_pso_owner" : "render_pso_owner", traceStart, 0, 0);
        return join;
    }
    // With tracing alone, observe duplicate cold misses without delaying callers.
    rn_profile_end("pipeline", compute ? "compute_pso_duplicate" : "render_pso_duplicate", traceStart, 0, 0);
    if (!join) return NO;
    const uint64_t waitStart = rn_profile_start();
    const long expired = dispatch_group_wait(group, dispatch_time(DISPATCH_TIME_NOW, 200 * NSEC_PER_MSEC));
    rn_profile_end("pipeline", compute ? "compute_pso_join" : "render_pso_join", waitStart, 0, expired ? -1 : 0);
    return YES;
}
