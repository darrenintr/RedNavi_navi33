// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026 Helemen7 and RedNavi contributors
//
// Short-TTL VM region cache for rn_range_live() in WindowServer: avoids
// walking thousands of task VM map entries via mach_vm_region() on every
// client-storage texture or NoCopy buffer commit.

#ifndef REDNAVI_RN_VM_REGION_CACHE_H
#define REDNAVI_RN_VM_REGION_CACHE_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define RN_VM_REGION_CACHE_SLOTS  16u
#define RN_VM_REGION_CACHE_TTL_NS (200ULL * 1000000ULL)
#define RN_VM_PROT_READ_BIT       (1u << 0)
#define RN_VM_PROT_WRITE_BIT      (1u << 1)

typedef struct {
    uintptr_t lo;
    uintptr_t hi;
    uint32_t prot;
    uint64_t atNs;
} rn_vm_region_entry;

typedef struct {
    rn_vm_region_entry entries[RN_VM_REGION_CACHE_SLOTS];
    unsigned next;
} rn_vm_region_cache;

static inline int rn_vm_region_cache_lookup(const rn_vm_region_cache *cache,
                                            uintptr_t addr, size_t len, int needWrite,
                                            uint64_t nowNs, uint64_t ttlNs) {
    if (!cache || !addr || !len || len > UINTPTR_MAX - addr) return 0;
    const uintptr_t hi = addr + (uintptr_t)len;
    const uint32_t want = RN_VM_PROT_READ_BIT | (needWrite ? RN_VM_PROT_WRITE_BIT : 0u);
    for (unsigned i = 0; i < RN_VM_REGION_CACHE_SLOTS; i++) {
        const rn_vm_region_entry *e = &cache->entries[i];
        if (e->hi <= e->lo) continue;
        if (e->lo <= addr && hi <= e->hi && (e->prot & want) == want &&
            nowNs >= e->atNs && (nowNs - e->atNs) < ttlNs)
            return 1;
    }
    return 0;
}

static inline void rn_vm_region_cache_insert(rn_vm_region_cache *cache,
                                             uintptr_t regionLo, uintptr_t regionHi,
                                             uint32_t prot, uint64_t nowNs) {
    if (!cache || regionHi <= regionLo || !(prot & RN_VM_PROT_READ_BIT)) return;
    for (unsigned i = 0; i < RN_VM_REGION_CACHE_SLOTS; i++) {
        rn_vm_region_entry *e = &cache->entries[i];
        if (e->lo == regionLo && e->hi == regionHi) {
            e->prot = prot;
            e->atNs = nowNs;
            return;
        }
    }
    const unsigned slot = cache->next++ & (RN_VM_REGION_CACHE_SLOTS - 1u);
    cache->entries[slot] = (rn_vm_region_entry){regionLo, regionHi, prot, nowNs};
}

static inline void rn_vm_region_cache_invalidate(rn_vm_region_cache *cache,
                                                 uintptr_t addr, size_t len) {
    if (!cache || !addr || !len) return;
    const uintptr_t hi = len > UINTPTR_MAX - addr ? UINTPTR_MAX : addr + (uintptr_t)len;
    for (unsigned i = 0; i < RN_VM_REGION_CACHE_SLOTS; i++) {
        rn_vm_region_entry *e = &cache->entries[i];
        if (e->hi <= e->lo) continue;
        if (e->lo < hi && addr < e->hi) {
            e->lo = 0;
            e->hi = 0;
            e->prot = 0;
            e->atNs = 0;
        }
    }
}

#ifdef __cplusplus
}
#endif

#endif // REDNAVI_RN_VM_REGION_CACHE_H
