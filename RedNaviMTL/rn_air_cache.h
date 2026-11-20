#pragma once
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#define RN_AIR_SHARED_CACHE "/Users/Shared/rednavi-air-cache"
#define RN_AIR_LL_SUBDIR "ll64"
#define RN_AIR_LL_OBJECTS ".objects"
#define RN_AIR_LL_MARKER "texts64"
#define RN_AIR_HASH_SEED 14695981039346656037ull

static inline uint64_t rn_air_hash(uint64_t h, const void *p, size_t n) {
    const uint8_t *b = p;
    for (size_t i = 0; i < n; i++) h = (h ^ b[i]) * 1099511628211ull;
    return h;
}

static inline int rn_air_cache_entry_name_ok(const char *entry) {
    return *entry && !strchr(entry, '/');
}

static inline int rn_air_fc_name_ok(const char *name) {
    static const char characters[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz_0123456789";
    return *name && (*name < '0' || *name > '9') && name[strspn(name, characters)] == '\0';
}
