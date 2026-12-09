// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026 Helemen7 and RedNavi contributors
#include "rn_vm_region_cache.h"
#include <assert.h>
#include <stdio.h>

int main(void) {
    rn_vm_region_cache c = {0};
    const uint64_t t0 = 1000000000ull;
    const uint64_t ttl = RN_VM_REGION_CACHE_TTL_NS;

    // 1. Empty cache misses; zero/overflowing ranges always miss.
    assert(!rn_vm_region_cache_lookup(&c, 0x100000, 4096, 0, t0, ttl));
    assert(!rn_vm_region_cache_lookup(&c, 0, 4096, 0, t0, ttl));
    assert(!rn_vm_region_cache_lookup(&c, 0x100000, 0, 0, t0, ttl));
    assert(!rn_vm_region_cache_lookup(&c, UINTPTR_MAX - 16u, 32u, 0, t0, ttl));

    // 2. Read-only insert hits RO queries inside [lo, hi), misses RW and out-of-bounds queries.
    rn_vm_region_cache_insert(&c, 0x100000, 0x110000, RN_VM_PROT_READ_BIT, t0);
    assert(rn_vm_region_cache_lookup(&c, 0x100000, 0x10000, 0, t0, ttl));
    assert(rn_vm_region_cache_lookup(&c, 0x104000, 0x2000, 0, t0 + ttl - 1u, ttl));
    assert(!rn_vm_region_cache_lookup(&c, 0x100000, 4096, 1, t0, ttl));
    assert(!rn_vm_region_cache_lookup(&c, 0x0ff000, 0x2000, 0, t0, ttl));
    assert(!rn_vm_region_cache_lookup(&c, 0x10f000, 0x2000, 0, t0, ttl));

    // 3. TTL expiry boundary and monotonic clock guard.
    assert(!rn_vm_region_cache_lookup(&c, 0x100000, 4096, 0, t0 + ttl, ttl));
    assert(!rn_vm_region_cache_lookup(&c, 0x100000, 4096, 0, t0 - 1u, ttl));

    // 4. Re-inserting identical [lo, hi) upgrades protection and refreshes timestamp in place.
    const unsigned nextBefore = c.next;
    rn_vm_region_cache_insert(&c, 0x100000, 0x110000, RN_VM_PROT_READ_BIT | RN_VM_PROT_WRITE_BIT, t0 + ttl);
    assert(c.next == nextBefore);
    assert(rn_vm_region_cache_lookup(&c, 0x100000, 4096, 1, t0 + ttl + 100u, ttl));

    // 5. Partial/enclosing invalidation clears overlapping entries and preserves disjoint ones.
    rn_vm_region_cache_insert(&c, 0x200000, 0x210000, RN_VM_PROT_READ_BIT | RN_VM_PROT_WRITE_BIT, t0 + ttl);
    rn_vm_region_cache_insert(&c, 0x300000, 0x310000, RN_VM_PROT_READ_BIT | RN_VM_PROT_WRITE_BIT, t0 + ttl);
    rn_vm_region_cache_invalidate(&c, 0x10f000, 0x2000);
    assert(!rn_vm_region_cache_lookup(&c, 0x100000, 4096, 0, t0 + ttl + 100u, ttl));
    assert(rn_vm_region_cache_lookup(&c, 0x200000, 4096, 1, t0 + ttl + 100u, ttl));
    assert(rn_vm_region_cache_lookup(&c, 0x300000, 4096, 1, t0 + ttl + 100u, ttl));

    // 6. Ring eviction after RN_VM_REGION_CACHE_SLOTS distinct regions.
    c = (rn_vm_region_cache){0};
    for (unsigned i = 0; i < RN_VM_REGION_CACHE_SLOTS + 2u; i++) {
        const uintptr_t lo = 0x1000000u + (uintptr_t)i * 0x10000u;
        rn_vm_region_cache_insert(&c, lo, lo + 0x8000u, RN_VM_PROT_READ_BIT, t0);
    }
    assert(!rn_vm_region_cache_lookup(&c, 0x1000000u, 4096, 0, t0, ttl));
    assert(!rn_vm_region_cache_lookup(&c, 0x1010000u, 4096, 0, t0, ttl));
    assert(rn_vm_region_cache_lookup(&c, 0x1020000u, 4096, 0, t0, ttl));
    assert(rn_vm_region_cache_lookup(&c, 0x1000000u + (uintptr_t)(RN_VM_REGION_CACHE_SLOTS + 1u) * 0x10000u, 4096, 0, t0, ttl));

    puts("rn_vm_region_cache_test: PASS");
    return 0;
}
