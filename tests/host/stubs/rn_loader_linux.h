// SPDX-License-Identifier: BSD-3-Clause
// Build the same loader export test as ELF without a Darwin SDK.
#pragma once
#include <errno.h>
#include <string.h>

#define getprogname() program_invocation_short_name
#if !__GLIBC_PREREQ(2, 38)
static inline size_t rn_host_strlcpy(char *dst, const char *src, size_t size) {
    const size_t length = strlen(src);
    if (size) {
        const size_t copy = length < size ? length : size - 1;
        memcpy(dst, src, copy);
        dst[copy] = 0;
    }
    return length;
}
#define strlcpy rn_host_strlcpy
#endif
