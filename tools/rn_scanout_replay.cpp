// SPDX-License-Identifier: BSD-3-Clause
// Deterministic host replay. Destination buffers are ordinary RAM. All
// readback, extra instrumentation and the oracle are outside the timed pass.
#include "../RedNaviAccel2/scanout_delta.h"
#include "../RedNavi/rn_dcn_bound_targets.h"
#include "rn_frame_stats.h"
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

#if defined(__x86_64__)
namespace {
using namespace rn_dcn_scanout;
using rn_scanout::ScanoutDelta;
constexpr size_t width = 1920, height = 1080, pitch = width * 4, bytes = pitch * height;
constexpr size_t capacity = ScanoutDelta::preferredStorage(bytes);
static_assert(bytes == BoundTargets::bytes && capacity <= (16u << 20));
constexpr unsigned warmup = 12;
enum Scene { Still, Small, Scroll, Motion, Three, Burst, Moving, Tail, Dividers };
const char *const scenes[] = {"still", "small64", "scroll8", "motion", "abc", "burst4", "move64", "tail1", "dividers"};
enum Path { Full, Delta, Repeat, Sparse, Paths };
const char *const paths[] = {"full", "delta", "repeat", "sparse"};
constexpr size_t capacityFor(Path path) {
    return path == Full ? 0 : path == Sparse ? capacity : ScanoutDelta::storageBytes(bytes);
}
alignas(64) uint8_t source[bytes], reference[bytes], prior[3][bytes];
struct Buffers {
    alignas(64) uint8_t slots[3][bytes], shadow[capacity];
} ram[Paths];

void require(bool ok, int line = __builtin_LINE()) {
    if (ok) return;
    std::fprintf(stderr,"scanout replay check failed at line %d\n",line);
    std::abort();
}

void paint(Scene scene, unsigned frame) {
    if (scene == Dividers) {
        std::memset(source,frame,bytes);
        for (unsigned y = 0; y < height; ++y)
            for (unsigned x = 240; x < width; x += 480)
                std::memset(source + y * pitch + x * 4,0x91,8);
        return;
    }
    if (scene == Moving) {
        auto square = [](unsigned f, int value) {
            size_t x = 11 * f % (width - 63), y = 7 * f % (height - 63);
            for (unsigned row = 0; row < 64; ++row)
                std::memset(source + (y + row) * pitch + x * 4, value, 64 * 4);
        };
        if (!frame) std::memset(source,0,bytes);
        else square(frame - 1,0);
        square(frame,0xc5);
        return;
    }
    if (!frame) {
        uint32_t random = 0x753171abu;
        for (size_t i = 0; i < bytes; i += 4) {
            random = 1664525u * random + 1013904223u;
            std::memcpy(source + i, &random, 4);
        }
    }
    if (scene == Still) return;
    if (scene == Tail) {
        source[bytes - 1] = uint8_t(frame);
        return;
    }
    if (scene == Scroll) {
        uint8_t top[8 * pitch];
        std::memcpy(top,source,sizeof(top));
        std::memmove(source,source + sizeof(top),bytes - sizeof(top));
        std::memcpy(source + bytes - sizeof(top),top,sizeof(top));
        return;
    }
    if (scene == Motion) {
        // Every pixel changes, including all of the conservative bypass samples.
        for (size_t i = 0; i < bytes; i += 4) source[i] ^= uint8_t(1 + frame % 251);
        return;
    }
    const unsigned value = scene == Three ? frame % 3 : scene == Burst ? frame / 4 : frame;
    for (size_t y = 508; y < 572; ++y)
        std::memset(source + y * pitch + 928 * 4, value, 64 * 4);
}

struct Totals {
    uint64_t written = 0, sampled = 0, compared = 0, shadow = 0;
    uint64_t warmupWritten = 0, warmupShadow = 0;
    unsigned redundant = 0, waits = 0, flips = 0, fullCopies = 0;
};

struct Replay {
    Buffers *data;
    ScanoutDelta delta;
    CpuWriter writer;
    BoundTargets targets;
    CpuScanoutLayout layout {width, height, pitch, 0, false};
    uint32_t front = 0, pending = 0, last = 0;
    uint64_t receipt = 0;
    Totals totals;
    void latch() {
        if (!pending) return;
        front = pending;
        pending = 0;
        targets.latched(front);
    }
    uint32_t pick() const {
        return pickCpuSlot(3,busyMask(front,pending) | targets.blockedCpu,last);
    }
    template<bool count>
    void step(Path path, bool edge, bool record) {
        if (edge) latch();
        if (path >= Repeat && receipt && delta.mayRepeat()) {
            rn_scanout::DeltaWork match;
            const bool same = delta.identical(source,bytes,count ? &match : nullptr);
            if (record && count) {
                totals.sampled += match.sampled;
                totals.compared += match.compared;
            }
            if (same) {
                __asm__ volatile("sfence" ::: "memory");
                if (writer.confirms(receipt,pending ? pending : front)) return;
            }
        }
        receipt = 0;
        auto slot = pick();
        if (!slot) {
            // A blocked lease waits for a confirmed display edge. Never
            // sleep in the benchmark or treat a model edge as a BAR timing.
            if (record) ++totals.waits;
            latch();
            slot = pick();
        }
        require(slot && slot != front && slot != pending && !(targets.blockedCpu & (1u << slot)));
        CpuScanoutSlot dst {slot,0,slot * bytes,bytes};
        require(writer.begin(dst,&layout) && layout.exclusive);
        size_t skipped = 0;
        rn_scanout::DeltaWork work;
        auto *out = data->slots[slot - 1];
        if (path == Full || !delta.copy<count>(out,source,bytes,dst,data->shadow,capacityFor(path),
                                               skipped,&work,path == Sparse))
            require(rn_scanout::copyPackedRows(out,pitch,source,pitch,pitch,height));
        __asm__ volatile("sfence" ::: "memory");
        require(skipped <= bytes && writer.finish(dst,skipped,
                path >= Repeat && delta.mayRepeat() ? &receipt : nullptr));
        if (pending) targets.supersede(pending);
        last = pending = slot;
        if (record) {
            totals.written += bytes - skipped;
            ++totals.flips;
            totals.fullCopies += !skipped;
            if constexpr (count) {
                totals.sampled += work.sampled;
                totals.compared += work.compared;
                totals.shadow += work.shadow;
                // Detect redundant stores using independent, complete
                // reference images. Never use this result for admission.
                if (skipped != bytes && !std::memcmp(prior[slot - 1],reference,bytes))
                    ++totals.redundant;
            }
        } else if constexpr (count) {
            totals.warmupWritten += bytes - skipped;
            totals.warmupShadow += work.shadow;
        }
        if constexpr (count) std::memcpy(prior[slot - 1],reference,bytes);
    }
    void verify() const {
        const uint32_t slot = pending ? pending : front;
        require(slot && !std::memcmp(reference,data->slots[slot - 1],bytes));
    }
};

void run(Scene scene, unsigned frames, unsigned trial) {
    Totals totals[Paths] {};
    for (unsigned p = 0; p < Paths; ++p) {
        Replay meter {};
        meter.data = &ram[p];
        std::memset(prior,0,sizeof(prior));
        for (unsigned f = 0; f < warmup + frames; ++f) {
            paint(scene,f);
            std::memcpy(reference,source,bytes);
            meter.step<true>(Path(p),scene != Burst || f % 4 == 0,f >= warmup);
            meter.verify();
        }
        totals[p] = meter.totals;
    }
    // Regression checks are on bytes and scheduler events, never elapsed
    // time. Do not hide a cold extra full write behind the warmup interval.
    const Totals &optimized = totals[Sparse];
    require(totals[Full].written == bytes * frames);
    require(optimized.warmupWritten <= totals[Delta].warmupWritten);
    require(optimized.written <= totals[Delta].written && !optimized.waits);
    if (scene == Motion || scene == Scroll || scene == Dividers) {
        require(optimized.fullCopies == frames && !optimized.compared && !optimized.shadow);
        require(optimized.sampled == frames * 256u);
    } else if (scene == Still || scene == Three) {
        require(!optimized.written && !optimized.redundant);
        require(optimized.flips == (scene == Still ? 0u : frames));
    } else if (scene == Small) {
        require(optimized.written == frames * 64u * 64u * 4u);
    } else if (scene == Burst) {
        require(optimized.flips == (frames + 3) / 4);
    } else if (scene == Moving || scene == Tail) {
        // Even an edit at the last pixel must not keep triggering a
        // second full-frame comparison on every transaction.
        require(optimized.flips == frames && optimized.compared <= totals[Delta].compared + frames * 128u);
        if (scene == Tail) require(optimized.written == frames * 64u);
    }
    Replay runs[Paths] {};
    std::vector<double> us[Paths];
    for (unsigned p = 0; p < Paths; ++p) {
        runs[p].data = &ram[(p + trial) % Paths];
        std::memset(runs[p].data,0xa5,sizeof(Buffers));
        us[p].resize(frames);
    }
    for (unsigned f = 0; f < warmup + frames; ++f) {
        paint(scene,f);
        std::memcpy(reference,source,bytes);
        for (unsigned order = 0; order < Paths; ++order) {
            // Rotate and reverse the order so a path isn't always preceded
            // by the same source-cache warmup, even for periodic inputs.
            unsigned p = ((f & 1 ? Paths - order : order) + f / 2 + trial) % Paths;
            const auto start = std::chrono::steady_clock::now();
            runs[p].step<false>(Path(p),scene != Burst || f % 4 == 0,f >= warmup);
            const auto end = std::chrono::steady_clock::now();
            if (f >= warmup)
                us[p][f - warmup] = std::chrono::duration<double, std::micro>(end - start).count();
        }
        for (const auto &r : runs) r.verify();
    }
    for (unsigned p = 0; p < Paths; ++p) {
        const auto &t = totals[p], &timed = runs[p].totals;
        require(t.written == timed.written && t.waits == timed.waits && t.flips == timed.flips);
        auto *times = us[p].data();
        std::qsort(times,frames,sizeof(*times),compareDouble);
        std::printf("%u,%s,%s,%u,%.1f,%.1f,%.1f,%zu,%zu,%zu,%zu,%u,%u,%u,%u,%zu,%zu,%zu\n",
                    trial,scenes[scene],paths[p],frames,percentile(times,frames,50),
                    percentile(times,frames,95),percentile(times,frames,99),
                    size_t(t.written),size_t(t.sampled),size_t(t.compared),size_t(t.shadow),
                    t.fullCopies,t.redundant,t.flips,t.waits,capacityFor(Path(p)),
                    size_t(t.warmupWritten),size_t(t.warmupShadow));
    }
    std::fflush(stdout);
}
}
#endif

int main(int argc, char **argv) {
#if defined(__x86_64__)
    const int frames = argc > 1 ? std::atoi(argv[1]) : 120;
    const int trials = argc > 2 ? std::atoi(argv[2]) : 1;
    if (argc > 3 || frames < 1 || frames > 10000 || trials < 1 || trials > 100) return 2;
    std::puts("trial,scene,path,frames,p50_us,p95_us,p99_us,written_B,sampled_B,compare_limit_B,"
              "shadow_B,full_copies,redundant_copies,submits,wait_events,shadow_capacity_B,"
              "warmup_written_B,warmup_shadow_B");
    for (int t = 0; t < trials; ++t)
        for (unsigned i = Still; i <= Dividers; ++i) run(Scene(i),unsigned(frames),unsigned(t));
    return 0;
#else
    (void)argc; (void)argv;
    std::fputs("Scanout streaming replay requires x86_64.\n",stderr);
    return 77;
#endif
}
