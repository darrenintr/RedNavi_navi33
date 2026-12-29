// SPDX-License-Identifier: BSD-3-Clause
#pragma once
#include <stdint.h>

namespace rn_host_budget {

// Leave room for multiple scanout-size IOSurfaces and transient Metal work.
// Reduce the reserve on a small diagnostic budget. Never raise either limit.
constexpr uint64_t reserve(uint64_t cap) {
    constexpr uint64_t maximum = 128ull << 20;
    return (cap / 8 < maximum ? cap / 8 : maximum) & ~4095ull;
}

constexpr bool protect(bool navi33, bool scanout, bool internal, bool hasOwner, bool owner) {
    return navi33 && !internal && (scanout || hasOwner) && !owner;
}

struct Bytes {
    uint64_t total {0};
    uint64_t imported {0};
};

constexpr bool fits(uint64_t cap, uint64_t live, uint64_t pending, uint64_t size) {
    return live <= cap && pending <= cap - live && size <= cap - live - pending;
}

enum class Result { Ok, Total, Import, Display };
constexpr Result check(Bytes cap, Bytes live, Bytes pending, uint64_t size,
                       bool isImport, bool keepDisplay) {
    if (!fits(cap.total, live.total, pending.total, size)) return Result::Total;
    if (isImport && !fits(cap.imported, live.imported, pending.imported, size)) return Result::Import;
    if (keepDisplay &&
        (!fits(cap.total - reserve(cap.total), live.total, pending.total, size) ||
         (isImport && !fits(cap.imported - reserve(cap.imported), live.imported, pending.imported, size))))
        return Result::Display;
    return Result::Ok;
}

// Protected by boLock. Account once per backing, including imported pages, not
// once per handle. The creator slot stays valid across exports and client close
// until final release. Unconfirmed DMA continues to count against the budget.
struct Owner {
    int32_t pid {0};
    uint64_t bytes {0};
};

struct Tracker {
    static constexpr uint32_t capacity = 64;
    Owner owners[capacity] {};
    Owner peakOwner {};
    uint64_t peakBytes {0};
    uint32_t live {0}, blocked {0}, unattributed {0};
    Bytes pending {};

    void begin(uint64_t size, bool isImport) {
        pending.total += size;
        if (isImport) pending.imported += size;
    }
    void end(uint64_t size, bool isImport) {
        pending.total -= size;
        if (isImport) pending.imported -= size;
    }

    // Diagnostic attribution must never reject an allocation. Link 0 covers
    // kernel allocations, missing PIDs and more than 64 distinct creators.
    uint8_t charge(int32_t pid, uint64_t size, uint64_t total) {
        ++live;
        if (total > peakBytes) peakBytes = total;
        if (pid > 0) {
            uint32_t slot = capacity;
            for (uint32_t i = 0; i < capacity; ++i) {
                if (owners[i].pid == pid) { slot = i; break; }
                if (!owners[i].pid && slot == capacity) slot = i;
            }
            if (slot != capacity) {
                Owner &owner = owners[slot];
                owner.pid = pid;
                owner.bytes += size;
                if (owner.bytes > peakOwner.bytes) peakOwner = owner;
                return static_cast<uint8_t>(slot + 1);
            }
        }
        ++unattributed;
        return 0;
    }
    void release(uint8_t link, uint64_t size) {
        --live;
        if (!link) { --unattributed; return; }
        Owner &owner = owners[link - 1u];
        owner.bytes -= size;
        if (!owner.bytes) owner = {};
    }
    Owner largest() const {
        Owner top {};
        for (const Owner &owner : owners) if (owner.bytes > top.bytes) top = owner;
        return top;
    }
};

} // namespace rn_host_budget
