// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026 Helemen7 and RedNavi contributors

#include "rn_accel_perf_stats.h"

#include <cassert>
#include <cstdio>

using namespace rn_accel_stats;

int main() {
    // 1. Empty window reports 0% and is not fresh.
    UtilWindow win{};
    assert(win.percent() == 0u);
    assert(!win.isFresh(1000000000ull));

    // 2. Half-busy ticks over 1 second (50 * 20 ms) average cleanly to 50%.
    uint64_t nowNs = 1000000000ull;
    for (uint32_t i = 0u; i < UtilWindow::kBuckets; ++i) {
        nowNs += 20000000ull;
        win.record(20000000ull, 10000000ull, nowNs);
    }
    assert(win.count == UtilWindow::kBuckets);
    assert(win.percent() == 50u);
    assert(win.isFresh(nowNs));
    assert(win.isFresh(nowNs + 2000000000ull));
    assert(!win.isFresh(nowNs + 3000000000ull));

    // 3. Wrap-around replaces old 50% buckets with 0% idle buckets accurately.
    for (uint32_t i = 0u; i < UtilWindow::kBuckets; ++i) {
        nowNs += 20000000ull;
        win.record(20000000ull, 0ull, nowNs);
    }
    assert(win.percent() == 0u);

    // 4. Busy > dt clamps to 100%; recordPct clamps above 100%.
    win.reset();
    nowNs += 20000000ull;
    win.record(20000000ull, 50000000ull, nowNs);
    assert(win.percent() == 100u);
    win.reset();
    nowNs += 20000000ull;
    win.recordPct(20000000ull, 150u, nowNs);
    assert(win.percent() == 100u);

    // 5. Fallback heuristic percentage mixes smoothly with real ticks.
    win.reset();
    nowNs += 20000000ull;
    win.recordPct(20000000ull, 60u, nowNs);
    nowNs += 20000000ull;
    win.record(20000000ull, 0ull, nowNs);
    assert(win.percent() == 30u);

    // 6. Snapshot builder clamps VRAM free <= total, util <= 100, fanPct <= 100, and sets exact flags.
    SensorCache sc{};
    sc.validFlags = kFlagClocksValid | kFlagThermalValid | kFlagPowerValid | kFlagFanValid;
    sc.coreClockMhz = 1500u;
    sc.memClockMhz = 1124u;
    sc.tempEdgeC = 52u;
    sc.tempHotspotC = 55u;
    sc.totalPowerW = 49u;
    sc.fanRpm = 945u;
    sc.fanPct = 150u;

    Snapshot snap{};
    fillSnapshot(snap, 120u, true, 8ull * 1024ull * 1024ull * 1024ull, 6ull * 1024ull * 1024ull * 1024ull, sc);
    assert(snap.abiVersion == kAbiVersion);
    assert(snap.structSize == sizeof(Snapshot));
    assert(snap.deviceUtilPct == 100u);
    assert(snap.vramTotalBytes == 8ull * 1024ull * 1024ull * 1024ull);
    assert(snap.vramFreeBytes == 6ull * 1024ull * 1024ull * 1024ull);
    assert(snap.vramUsedBytes == 2ull * 1024ull * 1024ull * 1024ull);
    assert(snap.coreClockMhz == 1500u && snap.memClockMhz == 1124u);
    assert(snap.tempEdgeC == 52u && snap.tempHotspotC == 55u);
    assert(snap.totalPowerW == 49u);
    assert(snap.fanRpm == 945u && snap.fanPct == 100u);
    assert(snap.flags == (kFlagUtilValid | kFlagVramValid | kFlagClocksValid | kFlagThermalValid | kFlagPowerValid | kFlagFanValid));

    // Free > total clamps safely without underflow.
    SensorCache emptySc{};
    fillSnapshot(snap, 0u, false, 4096ull, 8192ull, emptySc);
    assert(snap.flags == kFlagVramValid);
    assert(snap.vramFreeBytes == 4096ull && snap.vramUsedBytes == 0ull);

    // 7. IOUserClientCreator parser handles valid and malformed strings cleanly.
    assert(parseCreatorPid("pid 201, WindowServer") == 201);
    assert(parseCreatorPid("pid 456, Terminal") == 456);
    assert(parseCreatorPid("pid 99999") == 99999);
    assert(parseCreatorPid(nullptr) == 0);
    assert(parseCreatorPid("") == 0);
    assert(parseCreatorPid("uid 201, foo") == 0);
    assert(parseCreatorPid("pid abc, foo") == 0);
    assert(parseCreatorPid("pid 999999999999, overflow") == 0);

    // 8. PidUsageTable attributes FIFO submit->EOP intervals accurately across multiple PIDs.
    PidUsageTable pt{};
    uint64_t t = 1000000000ull;
    // PID 201 submits at t=1.000s, PID 456 submits at t=1.004s.
    // EOP #1 finishes PID 201 at t=1.010s -> PID 201 gets 10 ms.
    // EOP #2 finishes PID 456 at t=1.016s -> PID 456 gets 6 ms (1.010s -> 1.016s).
    pt.onSubmit(201, "pid 201, WindowServer", t, t);
    pt.onSubmit(456, "pid 456, Terminal", t + 4000000ull, t + 4000000ull);
    pt.onEop(1u, t + 10000000ull);
    pt.onEop(1u, t + 16000000ull);

    ClientUsageSnapshot u{};
    pt.exportSnapshot(u);
    assert(u.abiVersion == kUsageAbiVersion);
    assert(u.structSize == sizeof(ClientUsageSnapshot));
    assert(u.count == 2u);
    uint64_t acc201 = 0, acc456 = 0, last456 = 0;
    for (uint32_t i = 0u; i < u.count; ++i) {
        if (u.entries[i].pid == 201) acc201 = u.entries[i].accumulatedGPUTimeNs;
        if (u.entries[i].pid == 456) {
            acc456 = u.entries[i].accumulatedGPUTimeNs;
            last456 = u.entries[i].lastSubmittedAbs;
        }
    }
    assert(acc201 == 10000000ull);
    assert(acc456 == 6000000ull);
    assert(last456 == t + 4000000ull);

    // 9. Long-running work updates live on 20 ms ticks and self-heals if EOP is lost > 1.5 s.
    t += 50000000ull;
    pt.onSubmit(777, "pid 777, Game", t, t);
    pt.onTick(t + 20000000ull);
    pt.exportSnapshot(u);
    uint64_t acc777 = 0;
    for (uint32_t i = 0u; i < u.count; ++i) {
        if (u.entries[i].pid == 777) acc777 = u.entries[i].accumulatedGPUTimeNs;
    }
    assert(acc777 == 20000000ull);
    // Stale > 1.5 s drains FIFO without runaway accumulation.
    pt.onTick(t + 2000000000ull);
    assert(pt.fifoCount == 0u);
    pt.onTick(t + 3000000000ull);
    pt.exportSnapshot(u);
    for (uint32_t i = 0u; i < u.count; ++i) {
        if (u.entries[i].pid == 777) acc777 = u.entries[i].accumulatedGPUTimeNs;
    }
    assert(acc777 == 20000000ull);

    // 10. Eviction when table exceeds 64 PIDs replaces oldest idle slot cleanly.
    for (int32_t p = 1000; p < 1070; ++p) {
        t += 1000000ull;
        pt.onSubmit(p, "pid 1000, App", t, t);
        pt.onEop(1u, t + 500000ull);
    }
    pt.exportSnapshot(u);
    assert(u.count == kMaxPidUsageEntries);

    // 11. Extended v2 snapshot (VCN4 + SDMA6 utilization/submit counts) & per-PID VRAM/engine metrics.
    SnapshotV2 snap2{};
    fillSnapshotV2(snap2, 65u, true, 8ull << 30, 5ull << 30, sc, 130u, true, 42ull, 25u, true, 99ull);
    assert(snap2.abiVersion == kAbiVersionV2 && snap2.structSize == sizeof(SnapshotV2));
    assert((snap2.flags & (kFlagVcnValid | kFlagSdmaValid)) == (kFlagVcnValid | kFlagSdmaValid));
    assert(snap2.vcnUtilPct == 100u && snap2.vcnSubmitCount == 42ull);
    assert(snap2.sdmaUtilPct == 25u && snap2.sdmaSubmitCount == 99ull);

    PidUsageTable pt2{};
    pt2.adjustVram(303, "pid 303, VideoApp", 16ll << 20);
    pt2.adjustVram(303, "pid 303, VideoApp", -(4ll << 20));
    pt2.onEngineSubmit(303, "pid 303, VideoApp", 2u, 1000ull, 1000ull); // VCN
    pt2.onEngineSubmit(303, "pid 303, VideoApp", 3u, 2000ull, 2000ull); // SDMA
    pt2.onEngineSubmit(303, "pid 303, VideoApp", 1u, 3000ull, 3000ull); // GFX
    assert(pt2.totalVcnSubmits == 1ull && pt2.totalSdmaSubmits == 1ull);
    ClientUsageSnapshotV2 u2{};
    pt2.exportSnapshotV2(u2);
    assert(u2.abiVersion == kUsageAbiVersionV2 && u2.structSize == sizeof(ClientUsageSnapshotV2));
    assert(u2.count == 1u);
    assert(u2.entries[0].pid == 303 && u2.entries[0].vramBytes == (12ull << 20));
    assert(u2.entries[0].vcnSubmits == 1ull && u2.entries[0].sdmaSubmits == 1ull && u2.entries[0].gfxSubmits == 1ull);
    // VRAM subtraction clamps cleanly at 0 without underflow.
    pt2.adjustVram(303, "pid 303, VideoApp", -(64ll << 20));
    pt2.exportSnapshotV2(u2);
    assert(u2.entries[0].vramBytes == 0ull);

    // 12. Oscillation-adaptive UtilWindow smoothing flattens sawtooth/square waves while
    //     preserving fast sustained step response, rawPercent(), and early-wakeup accuracy.
    UtilWindow saw{};
    uint64_t ts = 1000000000ull;
    uint32_t sawMin = 100u, sawMax = 0u;
    for (int i = 0; i < 500; ++i) {
        ts += 20000000ull;
        const uint32_t pct = (i % 2 == 0) ? 50u : 0u;
        saw.recordPct(20000000ull, pct, ts);
        if (i >= 300) {
            const uint32_t p = saw.percent();
            if (p < sawMin) sawMin = p;
            if (p > sawMax) sawMax = p;
        }
    }
    assert(sawMin >= 24u && sawMax <= 26u && saw.oscPercent() >= 90u);

    // 1-second square wave (50% on / 0% off): rawPercent() swings 0..50%, smoothed stays tightly damped.
    UtilWindow sq{};
    ts = 1000000000ull;
    uint32_t sqMin = 100u, sqMax = 0u, rawMin = 100u, rawMax = 0u;
    for (int i = 0; i < 1000; ++i) {
        ts += 20000000ull;
        const uint32_t pct = ((i / 50) % 2 == 0) ? 50u : 0u;
        sq.recordPct(20000000ull, pct, ts);
        if (i >= 800) {
            const uint32_t p = sq.percent();
            const uint32_t r = sq.rawPercent();
            if (p < sqMin) sqMin = p;
            if (p > sqMax) sqMax = p;
            if (r < rawMin) rawMin = r;
            if (r > rawMax) rawMax = r;
        }
    }
    assert(rawMax - rawMin >= 45u);
    assert(sqMin >= 19u && sqMax <= 31u);
    // Sustained idle after oscillation settles cleanly back to 0% within 3.5 s.
    for (int i = 0; i < 175; ++i) {
        ts += 20000000ull;
        sq.recordPct(20000000ull, 0u, ts);
    }
    assert(sq.percent() == 0u);

    // Early sub-20 ms wakeups (2 ms @ 50% + 18 ms @ 0% -> true average 5%).
    UtilWindow wake{};
    ts = 1000000000ull;
    for (int i = 0; i < 250; ++i) {
        ts += 2000000ull;
        wake.recordPct(2000000ull, 50u, ts);
        ts += 18000000ull;
        wake.recordPct(18000000ull, 0u, ts);
    }
    assert(wake.percent() >= 4u && wake.percent() <= 6u);

    // Single 20 ms 90% spike on 10% baseline stays damped and returns to 10%.
    UtilWindow sp{};
    ts = 1000000000ull;
    for (int i = 0; i < 20; ++i) {
        ts += 20000000ull;
        sp.recordPct(20000000ull, 10u, ts);
    }
    ts += 20000000ull;
    sp.recordPct(20000000ull, 90u, ts);
    assert(sp.percent() <= 20u);
    for (int i = 0; i < 50; ++i) {
        ts += 20000000ull;
        sp.recordPct(20000000ull, 10u, ts);
    }
    assert(sp.percent() == 10u);

    // Sustained step change (10% -> 90%) tracks crisply within 500 ms.
    UtilWindow st{};
    ts = 1000000000ull;
    for (int i = 0; i < 50; ++i) {
        ts += 20000000ull;
        st.recordPct(20000000ull, 10u, ts);
    }
    for (int i = 0; i < 25; ++i) {
        ts += 20000000ull;
        st.recordPct(20000000ull, 90u, ts);
    }
    assert(st.percent() >= 80u);

    std::puts("rn_accel_perf_stats_test: PASS");
    return 0;
}
