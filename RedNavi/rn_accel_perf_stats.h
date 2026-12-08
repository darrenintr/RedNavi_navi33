// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026 Helemen7 and RedNavi contributors

#ifndef REDNAVI_RN_ACCEL_PERF_STATS_H
#define REDNAVI_RN_ACCEL_PERF_STATS_H

// Host-portable GPU telemetry snapshot and 1-second rolling utilization window shared between
// RedNaviProbe (platform function "rednavi-accel-perf-stats") and RedNaviAccel2
// (RedNaviStatistics2::writePerformanceStats -> macOS Activity Monitor / SafeEjectGPU).
// No kernel includes so host unit tests and both kexts share the exact same ABI and math.

#include <stdint.h>

namespace rn_accel_stats {

constexpr uint32_t kAbiVersion = 1u;

constexpr uint32_t kFlagUtilValid    = 1u << 0;
constexpr uint32_t kFlagVramValid    = 1u << 1;
constexpr uint32_t kFlagClocksValid  = 1u << 2;
constexpr uint32_t kFlagThermalValid = 1u << 3;
constexpr uint32_t kFlagPowerValid   = 1u << 4;
constexpr uint32_t kFlagFanValid     = 1u << 5;

// POD snapshot exchanged over IOService::callPlatformFunction("rednavi-accel-perf-stats", ...).
struct Snapshot {
    uint32_t abiVersion = kAbiVersion;
    uint32_t structSize = sizeof(Snapshot);
    uint32_t flags = 0u;
    uint32_t deviceUtilPct = 0u;    // 0..100 smoothed real GPU utilization
    uint32_t coreClockMhz = 0u;
    uint32_t memClockMhz = 0u;
    uint32_t tempEdgeC = 0u;
    uint32_t tempHotspotC = 0u;
    uint32_t totalPowerW = 0u;
    uint32_t fanRpm = 0u;
    uint32_t fanPct = 0u;
    uint32_t reserved = 0u;
    uint64_t vramTotalBytes = 0ull;
    uint64_t vramUsedBytes = 0ull;
    uint64_t vramFreeBytes = 0ull;
};

// Lightweight cached SMU scalar telemetry copied under a short spin/mutex lock so
// writePerformanceStats never blocks on SMU mailbox I/O.
struct SensorCache {
    uint32_t validFlags = 0u;
    uint32_t coreClockMhz = 0u;
    uint32_t memClockMhz = 0u;
    uint32_t tempEdgeC = 0u;
    uint32_t tempHotspotC = 0u;
    uint32_t totalPowerW = 0u;
    uint32_t fanRpm = 0u;
    uint32_t fanPct = 0u;
    uint64_t updatedNs = 0ull;
};

// Fixed-size rolling window over the last 50 governor ticks (50 * 20 ms = 1.0 s) so 1 Hz
// Activity Monitor polling reflects true sustained GPU duty cycle without 20 ms aliasing.
struct UtilWindow {
    static constexpr uint32_t kBuckets = 50u;
    static constexpr uint64_t kMaxBucketUs = 5000000ull; // clamp single tick to 5 s

    uint32_t dtUs[kBuckets]{};
    uint32_t busyUs[kBuckets]{};
    uint64_t sumDtUs = 0ull;
    uint64_t sumBusyUs = 0ull;
    uint32_t head = 0u;
    uint32_t count = 0u;
    uint64_t lastSampleNs = 0ull;

    inline void reset() {
        for (uint32_t i = 0u; i < kBuckets; ++i) {
            dtUs[i] = 0u;
            busyUs[i] = 0u;
        }
        sumDtUs = 0ull;
        sumBusyUs = 0ull;
        head = 0u;
        count = 0u;
        lastSampleNs = 0ull;
    }

    inline void record(uint64_t dtNs, uint64_t busyNs, uint64_t nowNs) {
        uint64_t d = dtNs / 1000ull;
        if (d == 0ull) return;
        if (d > kMaxBucketUs) d = kMaxBucketUs;
        uint64_t b = busyNs / 1000ull;
        if (b > d) b = d;

        if (count == kBuckets) {
            sumDtUs -= dtUs[head];
            sumBusyUs -= busyUs[head];
        } else {
            ++count;
        }
        dtUs[head] = static_cast<uint32_t>(d);
        busyUs[head] = static_cast<uint32_t>(b);
        sumDtUs += d;
        sumBusyUs += b;
        head = (head + 1u) % kBuckets;
        lastSampleNs = nowNs;
    }

    // Record a fallback percentage (0..100) when EOP timestamps were unavailable for a tick.
    inline void recordPct(uint64_t dtNs, uint32_t pct, uint64_t nowNs) {
        if (pct > 100u) pct = 100u;
        const uint64_t busyNs = (dtNs / 100ull) * static_cast<uint64_t>(pct);
        record(dtNs, busyNs, nowNs);
    }

    inline uint32_t percent() const {
        if (count == 0u || sumDtUs == 0ull) return 0u;
        uint64_t pct = (sumBusyUs * 100ull + (sumDtUs / 2ull)) / sumDtUs;
        if (pct > 100ull) pct = 100ull;
        return static_cast<uint32_t>(pct);
    }

    inline bool isFresh(uint64_t nowNs, uint64_t staleNs = 2500000000ull) const {
        return count > 0u && lastSampleNs > 0ull && nowNs >= lastSampleNs &&
               (nowNs - lastSampleNs) <= staleNs;
    }
};

// Populate Snapshot from VRAM pool totals, rolling utilization window, and cached SMU sensors.
inline void fillSnapshot(Snapshot &out,
                         uint32_t utilPct, bool utilValid,
                         uint64_t totalVramBytes, uint64_t freeVramBytes,
                         const SensorCache &sensors) {
    out = Snapshot{};
    out.abiVersion = kAbiVersion;
    out.structSize = sizeof(Snapshot);

    if (utilValid) {
        out.deviceUtilPct = (utilPct > 100u) ? 100u : utilPct;
        out.flags |= kFlagUtilValid;
    }

    if (totalVramBytes > 0ull) {
        const uint64_t clampedFree = (freeVramBytes > totalVramBytes) ? totalVramBytes : freeVramBytes;
        out.vramTotalBytes = totalVramBytes;
        out.vramFreeBytes = clampedFree;
        out.vramUsedBytes = totalVramBytes - clampedFree;
        out.flags |= kFlagVramValid;
    }

    if (sensors.validFlags & kFlagClocksValid) {
        out.coreClockMhz = sensors.coreClockMhz;
        out.memClockMhz = sensors.memClockMhz;
        out.flags |= kFlagClocksValid;
    }
    if (sensors.validFlags & kFlagThermalValid) {
        out.tempEdgeC = sensors.tempEdgeC;
        out.tempHotspotC = sensors.tempHotspotC;
        out.flags |= kFlagThermalValid;
    }
    if (sensors.validFlags & kFlagPowerValid) {
        out.totalPowerW = sensors.totalPowerW;
        out.flags |= kFlagPowerValid;
    }
    if (sensors.validFlags & kFlagFanValid) {
        out.fanRpm = sensors.fanRpm;
        out.fanPct = (sensors.fanPct > 100u) ? 100u : sensors.fanPct;
        out.flags |= kFlagFanValid;
    }
}

// Per-process GPU time accounting shared over "rednavi-accel-client-usage" so RedNaviAccel2
// can publish IOAccelSubmitter2 properties ("accumulatedGPUTime", "lastSubmittedTime") for
// Activity Monitor's per-process "% GPU" and "GPU Time" columns via SafeEjectGPU.
constexpr uint32_t kUsageAbiVersion = 1u;
constexpr uint32_t kMaxPidUsageEntries = 64u;
constexpr uint32_t kUsageCreatorBytes = 64u;

struct PidUsageEntry {
    int32_t pid = 0;
    uint32_t activeSubmits = 0u;
    uint64_t accumulatedGPUTimeNs = 0ull;
    uint64_t lastSubmittedAbs = 0ull;
    char creator[kUsageCreatorBytes]{};
};

struct ClientUsageSnapshot {
    uint32_t abiVersion = kUsageAbiVersion;
    uint32_t structSize = sizeof(ClientUsageSnapshot);
    uint32_t count = 0u;
    uint32_t reserved = 0u;
    PidUsageEntry entries[kMaxPidUsageEntries]{};
};

// Parse PID from IOKit's "IOUserClientCreator" format: "pid 201, WindowServer".
inline int32_t parseCreatorPid(const char *creator) {
    if (!creator) return 0;
    if (creator[0] != 'p' || creator[1] != 'i' || creator[2] != 'd' || creator[3] != ' ') return 0;
    const char *p = creator + 4;
    if (*p < '0' || *p > '9') return 0;
    uint64_t val = 0ull;
    while (*p >= '0' && *p <= '9') {
        val = val * 10ull + static_cast<uint64_t>(*p - '0');
        if (val > 0x7fffffffULL) return 0;
        ++p;
    }
    if (*p != ',' && *p != '\0') return 0;
    return static_cast<int32_t>(val);
}

inline void copyCreatorStr(char dst[kUsageCreatorBytes], const char *src) {
    if (!src || !src[0]) return;
    uint32_t i = 0u;
    while (i + 1u < kUsageCreatorBytes && src[i] != '\0') {
        dst[i] = src[i];
        ++i;
    }
    dst[i] = '\0';
}

// Fixed-capacity FIFO-attributed per-PID GPU execution timer (zero heap allocation).
// Credits GPU busy intervals sequentially to the head-of-FIFO in-flight PID, matching
// FIFO ring execution order and self-healing on missed EOPs after kStaleDrainNs.
struct PidUsageTable {
    static constexpr uint32_t kFifoCap = 64u;
    static constexpr uint64_t kStaleDrainNs = 1500000000ull;

    PidUsageEntry entries[kMaxPidUsageEntries]{};
    int32_t fifoPids[kFifoCap]{};
    uint32_t fifoHead = 0u;
    uint32_t fifoCount = 0u;
    uint64_t lastAccountNs = 0ull;
    uint64_t lastActivityNs = 0ull;

    inline int32_t findSlot(int32_t pid) const {
        for (uint32_t i = 0u; i < kMaxPidUsageEntries; ++i) {
            if (entries[i].pid == pid) return static_cast<int32_t>(i);
        }
        return -1;
    }

    inline int32_t ensureSlot(int32_t pid, const char *creator) {
        int32_t idx = findSlot(pid);
        if (idx >= 0) {
            if (creator && creator[0]) copyCreatorStr(entries[idx].creator, creator);
            return idx;
        }
        // Prefer an empty slot; otherwise evict the oldest idle slot (activeSubmits == 0).
        int32_t evict = -1;
        uint64_t oldestAbs = ~0ull;
        for (uint32_t i = 0u; i < kMaxPidUsageEntries; ++i) {
            if (entries[i].pid == 0) {
                evict = static_cast<int32_t>(i);
                break;
            }
            if (entries[i].activeSubmits == 0u && entries[i].lastSubmittedAbs < oldestAbs) {
                oldestAbs = entries[i].lastSubmittedAbs;
                evict = static_cast<int32_t>(i);
            }
        }
        if (evict < 0) return -1;
        entries[evict] = PidUsageEntry{};
        entries[evict].pid = pid;
        if (creator && creator[0]) copyCreatorStr(entries[evict].creator, creator);
        return evict;
    }

    inline void creditHead(uint64_t nowNs) {
        if (fifoCount == 0u || lastAccountNs == 0ull || nowNs <= lastAccountNs) return;
        const uint64_t delta = nowNs - lastAccountNs;
        const int32_t headPid = fifoPids[fifoHead];
        const int32_t slot = findSlot(headPid);
        if (slot >= 0) {
            entries[slot].accumulatedGPUTimeNs += delta;
        }
        lastAccountNs = nowNs;
    }

    inline void popOne() {
        if (fifoCount == 0u) return;
        const int32_t pid = fifoPids[fifoHead];
        fifoHead = (fifoHead + 1u) % kFifoCap;
        --fifoCount;
        const int32_t slot = findSlot(pid);
        if (slot >= 0 && entries[slot].activeSubmits > 0u) {
            --entries[slot].activeSubmits;
        }
    }

    inline void onSubmit(int32_t pid, const char *creator, uint64_t nowNs, uint64_t nowAbs) {
        if (pid <= 0) return;
        creditHead(nowNs);
        const int32_t slot = ensureSlot(pid, creator);
        if (slot < 0) return;
        entries[slot].lastSubmittedAbs = nowAbs;
        if (fifoCount == kFifoCap) {
            popOne();
        }
        const uint32_t tail = (fifoHead + fifoCount) % kFifoCap;
        fifoPids[tail] = pid;
        ++fifoCount;
        ++entries[slot].activeSubmits;
        if (lastAccountNs == 0ull) lastAccountNs = nowNs;
        lastActivityNs = nowNs;
    }

    inline void onEop(uint32_t eopDelta, uint64_t nowNs) {
        if (eopDelta == 0u || fifoCount == 0u) return;
        creditHead(nowNs);
        const uint32_t pops = (eopDelta > fifoCount) ? fifoCount : eopDelta;
        for (uint32_t i = 0u; i < pops; ++i) {
            popOne();
        }
        if (fifoCount == 0u) {
            lastAccountNs = 0ull;
        }
        lastActivityNs = nowNs;
    }

    inline void onTick(uint64_t nowNs) {
        if (fifoCount == 0u) return;
        if (lastActivityNs > 0ull && nowNs > lastActivityNs &&
            (nowNs - lastActivityNs) >= kStaleDrainNs) {
            while (fifoCount > 0u) popOne();
            lastAccountNs = 0ull;
            return;
        }
        creditHead(nowNs);
    }

    inline void exportSnapshot(ClientUsageSnapshot &out) const {
        out = ClientUsageSnapshot{};
        out.abiVersion = kUsageAbiVersion;
        out.structSize = sizeof(ClientUsageSnapshot);
        uint32_t n = 0u;
        for (uint32_t i = 0u; i < kMaxPidUsageEntries && n < kMaxPidUsageEntries; ++i) {
            const PidUsageEntry &e = entries[i];
            if (e.pid <= 0 || e.creator[0] == '\0') continue;
            if (e.accumulatedGPUTimeNs == 0ull && e.lastSubmittedAbs == 0ull) continue;
            out.entries[n++] = e;
        }
        out.count = n;
    }
};

} // namespace rn_accel_stats

#endif
