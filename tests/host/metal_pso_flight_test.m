// SPDX-License-Identifier: BSD-3-Clause
// Foundation only: no GPU, translator, dynamic libraries or Metal required.
#include <assert.h>
#include <stdatomic.h>
#include <stdio.h>
#import "rn_pso_flight.h"

static dispatch_semaphore_t joined, releaseWaiters;
static atomic_uint duplicates, timeouts, builds;
static atomic_bool published;

// Synchronize synthetic cold callers at the actual duplicate-miss tracepoint.
// No sleeps or racing "wait for workers to start" assumptions.
uint64_t rn_profile_now(void) { return 2; }
uint64_t rn_profile_start(void) { return 1; }
static void take(dispatch_semaphore_t sem) {
    assert(dispatch_semaphore_wait(sem, dispatch_time(DISPATCH_TIME_NOW, 5 * NSEC_PER_SEC)) == 0);
}

void rn_profile_emit(const char *stage, const char *path, uint64_t duration,
                     uint64_t bytes, int result, int64_t depth) {
    (void)stage; (void)duration; (void)bytes; (void)depth;
    if (strstr(path, "_pso_duplicate")) {
        atomic_fetch_add(&duplicates, 1);
        if (joined) dispatch_semaphore_signal(joined);
        if (releaseWaiters) take(releaseWaiters);
    }
    if (strstr(path, "_pso_join") && result) atomic_fetch_add(&timeouts, 1);
}

#define GUARD dispatch_block_t leave __attribute__((cleanup(rn_pso_flight_finish))) = nil
static NSData *key(int number) { return [NSData dataWithBytes:&number length:sizeof(number)]; }

static void collision(unsigned count, BOOL compute, BOOL success) {
    joined = dispatch_semaphore_create(0);
    releaseWaiters = dispatch_semaphore_create(0);
    atomic_store(&published, false);
    atomic_store(&builds, 0);
    atomic_store(&duplicates, 0);
    dispatch_group_t done = dispatch_group_create();
    {
        GUARD;
        assert(rn_pso_flight_retry(key(5), compute, 1, &leave) && leave);
        atomic_fetch_add(&builds, 1);
        for (unsigned i = 1; i < count; ++i) {
            dispatch_group_async(done, dispatch_get_global_queue(QOS_CLASS_DEFAULT, 0), ^{
                @autoreleasepool {
                    GUARD;
                    assert(rn_pso_flight_retry(key(5), compute, 1, &leave) && !leave);
                    // A failed owner must allow the caller's normal miss/error path.
                    if (!atomic_load(&published)) atomic_fetch_add(&builds, 1);
                }
            });
        }
        for (unsigned i = 1; i < count; ++i) take(joined);
        if (success) atomic_store(&published, true);
    }
    for (unsigned i = 1; i < count; ++i) dispatch_semaphore_signal(releaseWaiters);
    assert(!dispatch_group_wait(done, dispatch_time(DISPATCH_TIME_NOW, 5 * NSEC_PER_SEC)));
    assert(atomic_load(&duplicates) == count - 1);
    assert(atomic_load(&builds) == (success ? 1 : count));
    assert(!atomic_load(&timeouts));
    joined = releaseWaiters = nil;
}

static void independent_owner(int number, BOOL compute) {
    GUARD;
    assert(rn_pso_flight_retry(key(number), compute, 1, &leave) && leave);
}

static void nested_and_independent(void) {
    GUARD;
    assert(rn_pso_flight_retry(key(5), YES, 1, &leave) && leave);
    {
        GUARD;
        assert(!rn_pso_flight_retry(key(5), YES, 1, &leave) && !leave);
        assert(!rn_pso_flight_retry(key(6), NO, 1, &leave) && !leave);
    }
    dispatch_semaphore_t done = dispatch_semaphore_create(0);
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_DEFAULT, 0), ^{
        @autoreleasepool {
            independent_owner(5, NO);  // Separate render and compute maps.
            independent_owner(6, YES); // No key-wide serialization.
            GUARD;
            assert(rn_pso_flight_retry(key(5), YES, 1, &leave) && !leave);
        }
        dispatch_semaphore_signal(done);
    });
    take(done);
    assert(atomic_load(&timeouts) == 1); // Bounded wait when the owner stalls.
}

static void exceptional_owner(void) {
    GUARD;
    assert(rn_pso_flight_retry(key(5), NO, 1, &leave) && leave);
    @throw [NSException exceptionWithName:@"test" reason:@"synthetic" userInfo:nil];
}

static void observe_only(void) {
    GUARD;
    assert(!rn_pso_flight_retry(key(5), YES, 0, &leave) && !leave);
    assert(!rn_pso_flight_retry(key(5), YES, 1, &leave) && leave);
    atomic_store(&duplicates, 0);
    dispatch_semaphore_t done = dispatch_semaphore_create(0);
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_DEFAULT, 0), ^{
        @autoreleasepool {
            GUARD;
            assert(!rn_pso_flight_retry(key(5), YES, 1, &leave) && !leave);
        }
        dispatch_semaphore_signal(done);
    });
    take(done);
    assert(atomic_load(&duplicates) == 1 && !atomic_load(&timeouts));
}

int main(void) {
    @autoreleasepool {
        unsetenv("RN_MTL_PSO_SINGLE_FLIGHT");
        observe_only();
        setenv("RN_MTL_PSO_SINGLE_FLIGHT", "1", 1);
        collision(4, YES, YES);
        collision(8, NO, YES);
        collision(4, YES, NO);
        @try { exceptional_owner(); }
        @catch (NSException *e) { assert([e.name isEqual:@"test"]); }
        independent_owner(5, NO); // No stale group or recursion guard.
        nested_and_independent();
    }
    puts("metal_pso_flight_test: PASS");
    return 0;
}
