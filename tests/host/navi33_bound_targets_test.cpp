// SPDX-License-Identifier: BSD-3-Clause
#include <thread> // Linux system types precede the DRM UAPI integer aliases.
#include <cassert>
#include <chrono>
#include <cinttypes>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iterator>
#include <random>
#include <vector>
#include "rn_dcn_bound_targets.h"

using namespace rn_dcn_scanout;

namespace {
// The 48-byte request always binds three private targets (4..6). Only
// the independent CPU fallback ring varies between two and three slots.
enum Op { Native, Exclusive, BadVA, Ready, Abort, Denied, Stale, BadFinish,
          Present, Crop, Repeat, Match, Drop, Latch, Invalidate, Close };
struct Step { Op op; uint32_t id, surface, seed; };
struct Counts {
    unsigned native = 0, exclusive = 0, refused = 0, evicted = 0, ready = 0, aborted = 0;
    unsigned rejected = 0, unpublished = 0, staleBusy = 0, direct = 0, repeat = 0;
    unsigned offTarget = 0, dropped = 0, lost = 0, repaired = 0;
    unsigned cpu = 0, full = 0, hold = 0, superseded = 0, resets = 0;
};

struct Display {
    // Indexed by physical surface. An occupied target with no seed is a
    // writer, including a writer that outlived its original generation.
    struct Target { uint32_t id, gen, seed; uint64_t order; bool host; };
    Target slot[7] {};
    struct History { uint32_t published, rejected; bool unknown; } history[4] {};
    bool known[4] {}, blocked[7] {};
    uint32_t epoch = UINT32_MAX, front = 0, pending = 0, cpu = 0;
    uint32_t last = 0, lastId = 0, lastSeed = 0;
    bool lastHost = false;
    uint64_t issued = 0, retired[7] {};

    bool writing(uint32_t id) const {
        for (auto &s : slot) if (s.id == id && !s.seed) return true;
        return false;
    }
    bool waiting(uint32_t id) const {
        for (auto &s : slot) if (s.id == id && !s.host && s.seed) return true;
        return false;
    }
    bool stale(uint32_t id, uint32_t seed) const {
        const auto &h = history[id];
        if (h.unknown) return true;
        if (seed) return seed == h.published || seed == h.rejected;
        for (auto &s : slot) if (s.id == id && !s.host) return true;
        return h.published || h.rejected;
    }
    bool busy(unsigned i) const { return i == front || i == pending || blocked[i]; }
    unsigned choose(uint32_t id, bool host) const {
        if (!host && history[id].unknown) return 0;
        if (!known[id] || writing(id) || waiting(id)) return 0;
        unsigned oldest = 0;
        for (unsigned i = 4; i <= 6; ++i) {
            if (busy(i)) continue;
            const auto &s = slot[i];
            if (!s.id) return i;
            if (s.host && s.seed && (!oldest || s.order < slot[oldest].order)) oldest = i;
        }
        return oldest;
    }
    unsigned match(uint32_t id, uint32_t seed) const {
        unsigned best = 0;
        for (unsigned i = 4; i <= 6; ++i) {
            const auto &s = slot[i];
            if (s.id == id && seed && s.seed == seed && s.order > slot[best].order) best = i;
        }
        return best;
    }
    unsigned fallback(unsigned n) const {
        unsigned i = cpu;
        for (unsigned left = n; left; --left) {
            i = i == n ? 1 : i + 1;
            if (!busy(i)) return i;
        }
        return 0;
    }
};

static int replay(unsigned n, const std::vector<Step> &steps, Counts &c, bool log = false) {
    const unsigned previousEvictions = c.evicted;
    Display d;
    BoundTargets t;
    t.epoch = UINT32_MAX;
    t.init();
    rn_uc_dcn_targets req {0,1920,1080,7680,RN_DCN_TARGET_BGRA8,0,{}};
    uint32_t producer = 0;
    auto bind = [&] {
        t.producerTag = ++producer;
        for (unsigned i = 0; i < 3; ++i) {
            const uint64_t va = 0x30000000u + i * 0x800000u;
            req.gpu_va[i] = va;
            t.pins[i] = {int(i),va,va};
        }
    };
    bind();

#define EXPECT(expr, value) do { \
    const uint64_t got = (expr), want = (value); \
    if (got != want) { \
        if (log) std::fprintf(stderr, "// line %d %s got %" PRIu64 " expected %" PRIu64 "\n", \
                             __LINE__, #expr, got, want); \
        return __LINE__; \
    } \
} while (false)

    for (const auto &step : steps) {
        auto [op, id, surface, seed] = step;
        auto &s = d.slot[surface];
        const bool finish = op == Ready || op == Abort || op == Denied || op == Stale || op == BadFinish;
        if (op == Repeat && d.last) { id = d.lastId; seed = d.lastSeed; }
        if ((op == Match || op == Drop) && s.seed) { id = s.id; seed = s.seed; }
        if (op == Abort) seed = 0;
        if (log) {
            const char *names[] = {"Native","Exclusive","BadVA","Ready","Abort","Denied","Stale",
                                   "BadFinish","Present","Crop","Repeat","Match","Drop","Latch","Invalidate","Close"};
            std::fprintf(stderr, "  {%s,%u,%u,%uu}, // epoch=%u front=%u pending=%u id=%u seed=%u token=%" PRIu64 "\n",
                         names[op], step.id, surface, step.seed, d.epoch, d.front, d.pending,
                         finish ? s.id : id, seed, op == Stale ? d.retired[surface] : s.order);
        }
        if (op == Native || op == Exclusive || op == BadVA) {
            auto r = req;
            r.iosurface_id = id;
            r.reserved = op == Native ? RN_DCN_TARGET_HOST_VALID : 0;
            if (op == BadVA) ++r.gpu_va[surface - 4];
            const unsigned pick = op == BadVA ? 0 : d.choose(id, op == Native);
            rn_uc_dcn_lease out {};
            EXPECT(t.begin(r,d.front,d.pending,out), pick != 0);
            EXPECT(out.surface, pick);
            EXPECT(out.reserved, pick ? d.epoch : 0);
            EXPECT(out.token, pick ? d.issued + 1 : 0);
            if (pick) {
                if (op == Native) ++c.native;
                else ++c.exclusive;
                if (d.slot[pick].id) ++c.evicted;
                d.slot[pick] = {id,d.epoch,0,++d.issued,op == Native};
                if (d.last == pick) d.last = 0;
            } else ++c.refused;
        } else if (finish) {
            const uint64_t token = op == Stale ? d.retired[surface] : s.order;
            if (op == Stale && token && s.id && !s.seed) ++c.staleBusy;
            const unsigned flag = op == BadFinish ? RN_DCN_FINISH_PENDING_GPU : unsigned(op != Abort);
            // A malformed ticket leaves the writer live. A genuine late
            // READY retires its writer but cannot publish into the new mode.
            const bool owns = s.id && !s.seed && op != Stale && op != BadFinish;
            const bool publish = owns && op == Ready && seed && s.gen == d.epoch;
            EXPECT(t.finish({token,surface,seed,flag,0},op != Denied), publish || (owns && op == Abort));
            if (!owns) ++c.rejected;
            else {
                d.retired[surface] = s.order;
                auto &h = d.history[s.id];
                if (!s.host) {
                    if (publish) h = {seed,0,false};
                    else if (seed) h.rejected = seed;
                } else if (publish && h.unknown) {
                    h = {};
                    ++c.repaired;
                }
                if (publish) { ++c.ready; s.seed = seed; }
                else {
                    if (op == Abort) ++c.aborted;
                    else ++c.unpublished;
                    s = {};
                }
            }
        } else if (op == Invalidate || op == Close) {
            ++c.resets;
            if (op == Close) {
                // Restore the framebuffer and drain the exact producer
                // before rebinding. Lost exclusive unlocks have no safe seed.
                d.front = d.pending = d.cpu = 0;
                for (auto &b : d.blocked) b = false;
                t.latched();
                int unpin[RN_DCN_TARGET_COUNT] {-1,-1,-1,-1,-1,-1};
                const bool active = d.writing(1) || d.writing(2) || d.writing(3);
                t.disconnect(unpin);
                EXPECT(t.awaitingProducer, active);
                if (active) for (int bo : unpin) EXPECT(bo == -1, true);
                t.producerDrained(producer,unpin);
                EXPECT(t.awaitingProducer || t.revoked, false);
                for (unsigned i = 0; i < 3; ++i) EXPECT(unpin[i], i);
                bind();
            } else t.invalidate();
            d.epoch = d.epoch == UINT32_MAX ? 1 : d.epoch + 1;
            d.last = 0;
            for (auto &k : d.known) k = false;
            for (unsigned i = 4; i <= 6; ++i) {
                auto &p = d.slot[i];
                if (p.seed) p = {};
                else if (p.id && op == Close) {
                    if (!p.host) { d.history[p.id].unknown = true; ++c.lost; }
                    d.retired[i] = p.order;
                    p = {};
                } else if (p.id) d.blocked[i] = true;
            }
        } else if (op == Latch) {
            d.front = d.pending;
            d.pending = 0;
            for (auto &b : d.blocked) b = false;
            t.latched(d.front);
        } else {
            const bool eligible = op != Crop, writing = d.writing(id);
            if (!eligible || !writing) d.known[id] = eligible;
            const unsigned actual = d.pending ? d.pending : d.front;
            const bool same = d.last && d.lastId == id && d.lastSeed == seed && !writing &&
                (d.lastHost || (d.history[id].published == seed && !d.waiting(id)));
            EXPECT(t.repeated(id,seed,actual), same && d.last == actual);
            const unsigned hit = eligible && !writing ? d.match(id,seed) : 0;
            const bool repeat = eligible && !hit && same;
            const bool host = hit ? d.slot[hit].host : repeat ? d.lastHost : !writing && !d.stale(id,seed);
            const auto plan = t.plan(id,seed,eligible);
            EXPECT(plan.surface, repeat ? d.last : hit);
            EXPECT(plan.repeat, repeat);
            EXPECT(plan.hostValid, host);
            if (hit) {
                const auto through = d.slot[hit].order;
                for (auto &p : d.slot) if (p.id == id && p.seed && p.order <= through) p = {};
            }

            // A plan consumes READY even on failed submission. A repeat
            // must still refer to the actual pending or front surface.
            unsigned submit = 0;
            if (hit && op != Drop) {
                ++c.direct;
                d.last = submit = hit;
                d.lastId = id;
                d.lastSeed = seed;
                d.lastHost = host;
                t.didPresent(id,seed,hit);
            } else if (repeat && d.last == actual) ++c.repeat;
            else {
                c.offTarget += repeat;
                c.dropped += hit != 0;
                if (!host) ++c.hold;
                else {
                    submit = d.fallback(n);
                    const auto busy = busyMask(d.front,d.pending) | t.blockedCpu;
                    EXPECT(pickCpuSlot(n,busy,d.cpu), submit);
                    if (submit) { ++c.cpu; d.cpu = submit; }
                    else ++c.full;
                }
            }
            if (submit) {
                if (d.pending) {
                    ++c.superseded;
                    t.supersede(d.pending);
                    d.blocked[d.pending] = true;
                }
                d.pending = submit;
            }
        }

        EXPECT(t.epoch, d.epoch);
        EXPECT(t.lastSurface, d.last);
        EXPECT(t.nativeEvicted, c.evicted - previousEvictions);
        uint32_t reserved = 0, unknown = 0;
        for (unsigned i = 1; i <= 3; ++i) {
            unknown += d.history[i].unknown;
            const auto &p = d.slot[i+3];
            if (p.id) EXPECT(t.native(i+3), p.host);
            if (p.id && p.gen == d.epoch) reserved |= 1u << i;
            uint32_t dest = 0, published = 0;
            EXPECT(t.pool.completed(i,dest,published), p.seed != 0);
            if (p.seed) {
                EXPECT(dest, p.id);
                EXPECT(published, p.seed);
            }
            EXPECT((t.blocked >> i) & 1u, d.blocked[i+3]);
            EXPECT((t.blockedCpu >> i) & 1u, d.blocked[i]);
            EXPECT(t.pool.knows(i), d.known[i]);
            EXPECT(t.writing(i), d.writing(i));
            for (auto key : {0u,1u,2u,UINT32_MAX}) EXPECT(t.hostStale(i,key), d.stale(i,key));
        }
        EXPECT(t.unknownHosts, unknown);
        EXPECT(t.pool.reservedMask(), reserved);
    }
#undef EXPECT
    return 0;
}

static void boundTraces(unsigned n) {
    constexpr Op ops[] = {Native, Native, Native, Exclusive, Exclusive, BadVA, Ready, Ready, Ready,
                          Ready, Ready, Abort, Denied, Stale, BadFinish, Present, Present, Crop,
                          Repeat, Match, Match, Drop, Latch, Latch, Latch, Invalidate, Close};
    constexpr uint32_t seeds[] = {UINT32_MAX, 0, 1, 2};
    const uint32_t seed = 0xb0d30000u + n;
    std::mt19937 rng(seed);
    Counts c;
    constexpr unsigned runs = 1024, length = 128;
    std::vector<Step> steps(length);
    for (unsigned run = 0; run < runs; ++run) {
        for (auto &s : steps)
            s = {ops[rng() % std::size(ops)], 1 + uint32_t(rng() % 3),
                 4 + uint32_t(rng() % 3), seeds[rng() % 4]};
        if (int failure = replay(n, steps, c)) {
            Counts scratch;
            for (size_t i = 0; i < steps.size();) {
                auto shorter = steps;
                shorter.erase(shorter.begin() + i);
                if (replay(n, shorter, scratch) == failure) { steps.swap(shorter); i = 0; }
                else ++i;
            }
            std::fprintf(stderr, "bound cpu=%u rng=%#x run=%u line=%d minimized (op,id,surface,seed)\n",
                         n, seed, run, failure);
            std::fprintf(stderr, "// Paste at the start of main\n{ Counts repro; return replay(%u, {\n", n);
            replay(n, steps, scratch, true);
            std::fprintf(stderr, "}, repro, true) != 0; }\n");
            std::exit(EXIT_FAILURE);
        }
    }
    assert(c.native && c.exclusive && c.refused && c.evicted && c.ready && c.aborted &&
           c.rejected && c.staleBusy && c.unpublished && c.direct && c.repeat && c.offTarget && c.dropped &&
           c.cpu && c.full && c.hold && c.superseded && c.resets && c.lost && c.repaired);
    std::printf("bound private=3 cpu=%u rng=%#x steps=%u native=%u exclusive=%u refused=%u "
                "evict=%u ready=%u abort=%u rejected=%u unpublished=%u direct=%u repeat=%u "
                "staleBusy=%u offTarget=%u drop=%u fallback=%u full=%u hold=%u supersede=%u "
                "reset=%u lost=%u repaired=%u\n",
                n,seed,runs*length,c.native,c.exclusive,c.refused,c.evicted,c.ready,c.aborted,
                c.rejected,c.unpublished,c.direct,c.repeat,c.staleBusy,c.offTarget,c.dropped,c.cpu,c.full,
                c.hold,c.superseded,c.resets,c.lost,c.repaired);
}

// Occupy 4 and 5. A malformed FINISH on 6 must not lend it to another ID.
static void boundEdges(BoundTargets t, rn_uc_dcn_targets r) {
    t.epoch = UINT32_MAX;
    t.init();
    auto other = r;
    const auto id = r.iosurface_id;
    ++other.iosurface_id;
    t.pool.observe(id);
    t.pool.observe(other.iosurface_id);
    rn_uc_dcn_lease a {}, b {};
    assert(!t.distinct(t.pins,2));
    auto bad = r;
    bad.iosurface_id = 0;
    assert(!t.begin(bad,4,5,b) && !t.plan(0,0,true).surface && !t.writing(0));
    bad = r;
    bad.reserved = 2;
    assert(!t.begin(bad,4,5,b));
    uint64_t extra[3] {};
    assert(!t.begin(r,4,5,b,extra));
    bad.reserved = RN_DCN_TARGET_HOST_VALID;
    assert(!t.begin(bad,4,5,b,extra));
    assert(t.begin(r,4,5,a) && a.surface == 6 && a.reserved == UINT32_MAX);
    for (uint32_t surface : {0u,3u,4u,5u,7u,10u,UINT32_MAX}) {
        assert(!t.finish({a.token,surface,1,1,0},true));
        assert(!t.begin(other,4,5,b) && t.writing(id) && !t.plan(id,1,true).hostValid);
    }
    assert(!t.finish({0,6,0,0,0},true) && !t.finish({UINT64_MAX,6,1,1,0},true));
    assert(!t.begin(other,4,5,b));
    t.invalidate();
    t.latched();
    t.pool.observe(other.iosurface_id);
    assert(t.epoch == 1 && !t.begin(other,4,5,b));
    assert(!t.finish({a.token,6,UINT32_MAX,1,0},true));
    assert(!t.plan(id,UINT32_MAX,true).hostValid && !t.hostOnly(id,0));
    t.pool.observe(id);
    assert(t.begin(r,4,5,b) && b.surface == 6 && b.token != a.token);
    assert(!t.finish({a.token,6,0,0,0},true) && !t.begin(other,4,5,a));
    assert(t.finish({b.token,6,0,0,0},true));
    assert(!t.plan(id,UINT32_MAX,true).hostValid && t.plan(id,1,true).hostValid);

    // Cross both the journal boundary and unsigned cursor wrap. Only
    // the latest 16 displacements should classify a subsequent miss.
    other.reserved = RN_DCN_TARGET_HOST_VALID;
    t.cursor = ~0u;
    for (uint32_t seed = 1; seed <= 18; ++seed) {
        assert(t.begin(other,4,5,b) && t.finish({b.token,6,seed,1,0},true));
    }
    assert(t.nativeEvicted == 17 && t.cursor == 16);
    const auto dst = other.iosurface_id;
    assert(t.plan(dst,1,true).hostValid && t.nativeOtherSeed == 1);
    assert(t.plan(dst,2,true).hostValid && t.nativeDisplaced == 1);
    assert(t.plan(dst,18,true).surface == 6);
}
} // namespace

static void planeEligibility() {
    constexpr uint32_t bgra = kPackedBgraPlane, l10r = 0x6c313072u;
    // Use the effective source window from performTransaction. A damage
    // rectangle on a 1:1 image does not change this window.
    auto plane = [](uint32_t sw, uint32_t sh, uint64_t x, uint64_t y, uint64_t w, uint64_t h,
                    uint32_t sp = 7680, uint64_t pitch = 7680, uint64_t depth = 0,
                    uint32_t fmt = kPackedBgraPlane, bool convert = false,
                    uint64_t width = 1920, uint64_t height = 1080) {
        const bool full = isFullSurfaceDirectEligible(sw, sh, x, y, w, h, width, height);
        const PlaneSource src {sw, sh, sp, fmt, x, y, w, h, convert};
        const auto tx = transactionPlane(src, width, height, pitch, depth, true);
        assert(tx.native == (full && nativePlane(src, width, height, pitch, depth)));
        return full && nativePlane(src, width, height, pitch, depth);
    };
    assert(plane(1920,1080,0,0,1920,1080));
    // VisibleShape handles damage before transactionPlane. An explicit
    // source crop cannot be sent to a whole-surface copy, even at 1:1.
    assert(!isFullSurfaceDirectEligible(1920,1080,23,7,64,64,1920,1080));
    assert(!plane(1920,1080,23,7,64,64));
    // A padded row can pass the upstream pitch >= sw*4 check. Both
    // directions of whole-surface scaling are still valid for general GPU copies.
    assert(isFullSurfaceDirectEligible(1280,720,0,0,1280,720,1920,1080));
    assert(!plane(1280,720,0,0,1280,720));
    assert(isFullSurfaceDirectEligible(3200,1800,0,0,3200,1800,1920,1080));
    assert(!plane(3200,1800,0,0,3200,1800,12800));
    assert(!plane(1920,720,0,0,1920,720));
    assert(!plane(1280,1080,0,0,1280,1080));
    assert(!plane(1920,1080,1,0,1919,1080));
    assert(!plane(1920,1080,0,1,1920,1079));
    assert(!plane(1920,1080,0,0,1919,1080));
    assert(!plane(1920,1080,0,0,1920,1079));
    assert(!plane(1920,1080,1,0,1920,1080));
    assert(!plane(1920,1080,0,1,1920,1080));
    assert(!plane(1920,1080,0,0,0,1080));
    assert(!plane(8192,4320,0,0,1920,1080,32768));
    assert(!plane(1920,1080,0,0,1920,1080,8192));
    assert(!plane(1920,1080,0,0,1920,1080,7680,8192));
    assert(!plane(1920,1080,0,0,1920,1080,7680,7680,0,l10r,true));
    assert(!plane(1920,1080,0,0,1920,1080,7680,7680,0,bgra,true));
    assert(!plane(1920,1080,0,0,1920,1080,7680,7680,0,0x52474241u));
    assert(!plane(1920,1080,0,0,1920,1080,7680,7680,1,bgra));
    assert(!plane(1920,1080,0,0,1920,1080,7680,7680,1,l10r));
    assert(!plane(1920,1080,0,0,1920,1080,7680,7680,0,bgra,false,1280,720));

    auto check = [](PlaneSource s, bool supported, bool direct, bool native,
                    uint64_t depth = 0, bool known = true, uint64_t pitch = 7680) {
        const auto tx = transactionPlane(s,1920,1080,pitch,depth,known);
        assert(tx.supported == supported && tx.fullSurfaceDirect == direct && tx.native == native);
    };
    const PlaneSource exact {1920,1080,7680,bgra,0,0,1920,1080,false};
    check(exact,true,true,true);
    check({1920,1200,7680,bgra,0,0,1920,1200,false},true,true,false);
    check(exact,true,true,false,0,false); // no initial depth proof
    check(exact,true,true,false,0,true,8192);
    check(exact,false,false,false,0,true,7676);
    check(exact,false,false,false,0,true,UINT64_MAX - 3);
    check({1280,720,7680,bgra,0,0,1280,720,false},true,true,false);
    check({1280,720,5116,bgra,0,0,1280,720,false},false,false,false);
    check({1280,720,5137,bgra,0,0,1280,720,false},false,false,false);
    check({1920,1080,7680,bgra,8,0,1912,1080,false},true,false,false);
    check({1920,1080,7680,bgra,8,0,1920,1080,false},false,false,false);
    check({8192,4320,32768,bgra,512,8,1920,1080,false},true,false,false);
    check({8192,4320,32768,bgra,UINT64_MAX,8,1,1,false},false,false,false);
    check({1920,1080,7680,l10r,0,0,1920,1080,true},true,true,false);
    check({1920,1080,7680,l10r,0,0,1920,1080,false},true,true,false,1);
    check({1920,1080,7680,l10r,0,0,1920,1080,false},false,false,false);
    check({1920,1080,7680,0,0,0,1920,1080,false},false,false,false);

    // Use the actual source selection made before transactionPlane.
    // Empty shapes cannot qualify a scaled surface. A different surface's
    // shape or a small damage rectangle cannot crop a matching 1:1 image.
    VisibleShape shape;
    auto padded = [&] { return shape.source(1280,720,7680,bgra,1920,1080,0); };
    auto same = [&] { return shape.source(1920,1080,7680,bgra,1920,1080,0); };
    check(padded(),false,false,false);
    check(same(),true,true,true);
    const int16_t bounds[] = {-100,-40,1280,720}, full[] = {-100,-40,1280,720};
    const int16_t damage[] = {-77,-33,64,64}, negative[] = {-101,-40,1280,720};
    shape.update(bounds,full);
    check(padded(),true,true,false);
    shape.update(bounds,damage);
    assert(padded().x == 23 && padded().y == 7 && padded().w == 64 && padded().h == 64);
    check(padded(),true,false,false);
    check(same(),true,true,true);
    check(shape.source(1920,1080,7680,l10r,1920,1080,0),true,true,false);
    check(shape.source(1920,1080,7680,l10r,1920,1080,1),true,true,false,1);
    shape.update(bounds,negative);
    check(padded(),false,false,false);
    shape.update(bounds,nullptr);
    check(padded(),false,false,false);
    check(same(),true,true,true);
    const int16_t origin[] = {INT16_MIN,INT16_MIN,1,1}, far[] = {INT16_MAX,INT16_MAX,1,1};
    shape.update(origin,far);
    assert(padded().x == 65535 && padded().y == 65535);
    check(padded(),false,false,false);
}

static void concurrentShapes() {
    VisibleShape shape;
    const int16_t bounds[] = {-150,-300,1920,1080};
    const int16_t a[] = {-90,60,1200,710}, b[] = {50,0,1680,720};
    shape.update(bounds,a);
    std::thread writer([&] {
        for (unsigned i = 0; i < 1000000; ++i) shape.update(bounds,(i & 1) ? b : a);
    });
    for (unsigned i = 0; i < 1000000; ++i) {
        const auto s = shape.source(1920,1080,7680,kPackedBgraPlane,1280,720,0);
        assert((s.x == 60 && s.y == 360 && s.w == 1200 && s.h == 710) ||
               (s.x == 200 && s.y == 300 && s.w == 1680 && s.h == 720));
    }
    writer.join();
    const auto last = shape.source(1920,1080,7680,kPackedBgraPlane,1280,720,0);
    assert(last.x == 200 && last.y == 300 && last.w == 1680 && last.h == 720);
}

static void presentationAndRetirement(BoundTargets targets, rn_uc_dcn_targets req) {
    const auto id = req.iosurface_id;
    auto first = targets.plan(id,1,true);
    assert(first.hostValid && !first.surface && !first.repeat);
    req.reserved = RN_DCN_TARGET_HOST_VALID;
    rn_uc_dcn_lease a {}, b {}, c {};
    assert(targets.begin(req,0,0,a));
    auto writing = targets.plan(id,2,true);
    assert(!writing.hostValid && !writing.surface);
    assert(!targets.finish({a.token,a.surface,2,1,1},true) && targets.writing(id));
    assert(targets.finish({a.token,a.surface,2,1,0},true));
    auto wrong = targets.plan(id,3,true);
    assert(wrong.hostValid && !wrong.surface && !wrong.repeat);
    auto converted = targets.plan(id,2,false);
    assert(converted.hostValid && !converted.surface);
    auto coherent = targets.plan(id,2,true);
    assert(coherent.hostValid && !coherent.repeat && coherent.surface == a.surface);
    targets.didPresent(id,2,a.surface);
    assert(targets.nativePresented == 1 && !targets.nativeLatched);
    auto repeat = targets.plan(id,2,true);
    assert(repeat.repeat && repeat.hostValid && repeat.surface == a.surface);
    assert(!targets.plan(id,2,false).surface);
    assert(!targets.begin(req,0,0,b)); // last plane is no longer eligible
    assert(targets.plan(id,2,true).repeat); // requalification keeps the resident frame
    // Two CPU requests, then a private request overtake each other.
    // Even with a system front all three old addresses remain reserved.
    targets.supersede(1);
    targets.supersede(2);
    targets.supersede(a.surface);
    assert(!pickCpuSlot(3,targets.blockedCpu | busyMask(0,3),0));
    assert(targets.begin(req,0,0,b) && b.surface != a.surface);
    assert(targets.finish({b.token,b.surface,4,1,0},true));
    assert(targets.plan(id,4,true).surface == b.surface);
    targets.didPresent(id,4,b.surface);
    assert(!targets.nativeLatched);
    targets.latched(b.surface);
    assert(targets.nativeLatched == 1 && !targets.blocked && !targets.blockedCpu);
    assert(targets.begin(req,b.surface,0,c) && c.surface != b.surface);
    const uint32_t oldEpoch = c.reserved;
    targets.invalidate();
    targets.latched(); // DCN release alone cannot retire GPU work.
    assert(!targets.plan(id,5,true).hostValid && targets.epoch != oldEpoch);
    req.iosurface_id = id + 1;
    assert(!targets.plan(id + 1,1,true).surface);
    const uint32_t other = 4 + 5 + 6 - c.surface - b.surface;
    assert(!targets.begin(req,b.surface,other,a));
    assert(!targets.finish({c.token + 1,c.surface,5,1,0},true));
    assert(!targets.begin(req,b.surface,other,a));
    assert(!targets.finish({c.token,c.surface,5,1,0},true));
    assert(targets.plan(id,5,true).hostValid);
    assert(targets.begin(req,b.surface,other,a) && a.surface == c.surface && a.reserved != oldEpoch);
    assert(!targets.finish({c.token,c.surface,0,0,0},true));
    assert(targets.finish({a.token,a.surface,0,0,0},true));
    // An exclusive lease may never fall back to the stale host seed.
    req.reserved = 0;
    assert(targets.begin(req,b.surface,other,a));
    assert(targets.finish({a.token,a.surface,6,1,0},true));
    auto mismatch = targets.plan(id + 1,6,false);
    assert(!mismatch.hostValid && !mismatch.surface);
    auto exclusive = targets.plan(id + 1,6,true);
    assert(!exclusive.hostValid && exclusive.surface == a.surface && !exclusive.repeat);
    targets.didPresent(id + 1,6,a.surface);
    assert(!targets.plan(id + 1,6,false).surface);
    assert(!targets.plan(id + 1,6,false).hostValid);
    assert(!targets.hostOnly(id + 1,0) && !targets.hostOnly(id + 1,6) && targets.hostOnly(id + 1,7));
    assert(targets.plan(id + 1,6,true).repeat);
    targets.latched(a.surface);
    assert(targets.nativeLatched == 1); // exclusive is counted separately
    assert(targets.acquired == 5 && targets.nativeAcquired == 4);
    assert(targets.plan(id + 1,7,true).hostValid);
}

static void connectionOrder(const BoundTargets &base, rn_uc_dcn_targets req) {
    constexpr uint32_t tag = 123;
    for (unsigned order = 0; order < 2; ++order) for (unsigned host = 0; host < 2; ++host) {
        auto t = base;
        t.producerTag = tag;
        req.reserved = host ? RN_DCN_TARGET_HOST_VALID : 0;
        rn_uc_dcn_lease lease {}, other {};
        const auto id = req.iosurface_id;
        assert(!t.take(id,1) && t.begin(req,0,0,lease));
        int unpin[RN_DCN_TARGET_COUNT] = {-1,-1,-1,-1,-1,-1};
        t.producerDrained(0,unpin);
        t.producerDrained(tag + 1,unpin);
        assert(!t.revoked && t.producerTag == tag);
        if (order) t.producerDrained(tag,unpin);
        else t.disconnect(unpin);
        t.producerDrained(tag + 1,unpin);
        assert(t.revoked && t.awaitingProducer == !order);
        assert(t.writing(id) && t.matches(req) && !t.plan(id,2,true).hostValid);
        assert(!t.begin(req,0,0,other));
        for (auto ref : unpin) assert(ref == -1);
        if (order) t.disconnect(unpin);
        else t.producerDrained(tag,unpin);
        assert(!t.revoked && !t.awaitingProducer && !t.producerTag && !t.matches(req));
        for (unsigned i = 0; i < 3; ++i) assert(unpin[i] == base.pins[i].bo);
        assert(!t.finish({lease.token,lease.surface,2,1,0},true));
        assert(!t.writing(id) && t.hostStale(id,2) == !host);
        assert(t.unknownHosts == (host ? 0u : 1u));
        if (host) continue;
        // Neither a new seed nor an ABORT can prove that an unreported
        // display-only generation was written back to the IOSurface.
        t.invalidate();
        Queue general;
        assert(!t.plan(id,77,false,&general).hostValid && !general.knows(id) && !t.pool.knows(id));
        assert(!t.plan(id,78,true,&general).hostValid && general.knows(id) && t.pool.knows(id));
        for (unsigned i = 0; i < 3; ++i) t.pins[i] = base.pins[i];
        t.producerTag = tag + 2;
        assert(!t.begin(req,0,0,other));
        req.reserved = RN_DCN_TARGET_HOST_VALID;
        assert(t.begin(req,0,0,other) && t.finish({other.token,other.surface,0,0,0},true));
        assert(t.hostStale(id,79) && t.unknownHosts == 1);
        assert(t.begin(req,0,0,other) && t.finish({other.token,other.surface,80,1,0},true));
        assert(!t.hostStale(id,80) && !t.unknownHosts);
        int done[RN_DCN_TARGET_COUNT] = {-1,-1,-1,-1,-1,-1};
        t.disconnect(done);
        assert(!t.awaitingProducer && !t.revoked && !t.matches(req));
        for (unsigned i = 0; i < 3; ++i) assert(done[i] == base.pins[i].bo);
    }
}

// Same delayed consumer, same front and pending slots. Three targets
// evict the next READY. Six keep four queued frames in arbitrary order.
static void delayedConsumer(bool wide) {
    BoundTargets t;
    t.init();
    rn_uc_dcn_targets r {0,1920,1080,7680,RN_DCN_TARGET_BGRA8,RN_DCN_TARGET_HOST_VALID,{}};
    uint64_t extra[3] {};
    for (unsigned i = 0; i < (wide ? 6u : 3u); ++i) {
        const uint64_t va = 0x30000000u + i * 0x800000u;
        (i < 3 ? r.gpu_va[i] : extra[i-3]) = va;
        t.pins[i] = {int(i), va, va};
    }
    for (unsigned i = 0; i < 4; ++i) {
        r.iosurface_id = 100 + i;
        t.pool.observe(r.iosurface_id);
        rn_uc_dcn_lease l {};
        assert(t.begin(r,4,5,l,wide ? extra : nullptr));
        assert(l.surface == (wide ? 6+i : 6));
        assert(!t.plan(100+i,200+i,true).hostValid);
        assert(t.finish({l.token,l.surface,200+i,RN_DCN_FINISH_READY,0},true));
    }
    assert(t.nativeHeld == 4 && t.nativeEvicted == (wide ? 0u : 3u));
    assert(!t.plan(103,111,true).surface && t.nativeOtherSeed == 1);
    unsigned hits = 0;
    const unsigned order[] = {1,0,3,2};
    for (auto i : order) {
        auto f = t.plan(100+i,200+i,true);
        assert(f.hostValid);
        if (f.surface) {
            ++hits;
            assert(f.surface == (wide ? 6+i : 6));
        }
    }
    assert(hits == (wide ? 4u : 1u));
    assert(t.nativeDisplaced == 4 - hits && !t.nativeAbsent);
    assert(!t.plan(95,1,true).surface && t.nativeAbsent == 1);
}

// WindowServer can commit a second stored pass before the first
// completion runs. A single displayed plane then carries the second seed.
static void consecutiveWrites() {
    BoundTargets base;
    base.init();
    base.producerTag = 48;
    constexpr uint32_t id = 77;
    rn_uc_dcn_targets r {id,1920,1080,7680,RN_DCN_TARGET_BGRA8,RN_DCN_TARGET_HOST_VALID,{}};
    uint64_t extra[3] {};
    for (unsigned i = 0; i < 6; ++i) {
        const uint64_t va = 0x30000000u + i * 0x800000u;
        (i < 3 ? r.gpu_va[i] : extra[i-3]) = va;
        base.pins[i] = {int(i),va,va};
    }
    base.pool.observe(id);
    rn_uc_dcn_lease first {}, next {}, other {};
    assert(base.begin(r,4,5,first,extra) && first.surface == 6);
    assert(!base.admitsWriter(id,false));
    auto stale = base;
    stale.invalidate();
    stale.pool.observe(id);
    assert(!stale.begin(r,4,5,next,extra));
    stale = base;
    stale.producerTag = 0;
    assert(!stale.begin(r,4,5,next,extra));
    stale = base;
    stale.supersede(7); stale.supersede(8); stale.supersede(9);
    assert(!stale.begin(r,4,5,next,extra)); // never overwrite a real writer
    assert(base.begin(r,4,5,next,extra) && next.surface == 7 && next.token != first.token);
    assert(!base.begin(r,4,5,other,extra));
    const rn_uc_dcn_finish a {first.token,6,134,1,0}, b {next.token,7,135,1,0};
    auto t = base;
    assert(!t.finish({next.token,6,135,1,0},true));
    assert(t.finish(a,true) && t.writing(id));
    assert(!t.plan(id,134,true).hostValid && !t.take(id,134));
    assert(!t.hostOnly(id,134));
    assert(t.finish(b,true) && !t.writing(id));
    assert(!t.plan(id,136,true).surface && t.nativeOtherSeed == 1);
    assert(t.plan(id,135,true).surface == 7 && !t.take(id,134));
    assert(!t.nativeFollowerLatched && t.nativeFollowers == 1);
    t.didPresent(id,135,7);
    assert(!t.nativeFollowerLatched);
    t.latched(7);
    assert(t.nativeFollowerLatched == 1 && t.nativeLatched == 1);
    assert(t.begin(r,4,5,other,extra));
    assert(t.finish({other.token,other.surface,136,1,0},true));
    assert(t.plan(id,136,true).surface == other.surface);
    t.latched(other.surface);
    assert(t.nativeFollowerLatched == 1 && t.nativeLatched == 2);

    t = base;
    assert(t.finish(b,true) && t.nativeOutOfOrder == 1 && !t.nativeReady);
    assert(!t.plan(id,135,true).hostValid && !t.begin(r,4,5,other,extra));
    assert(t.finish(a,true) && !t.nativeReady && !t.writing(id));
    assert(!t.take(id,134) && !t.take(id,135) && t.plan(id,135,true).hostValid);
    assert(t.begin(r,4,5,other,extra) && t.finish({other.token,other.surface,136,1,0},true));
    assert(t.take(id,136) == other.surface && t.nativeReady == 1);

    t = base;
    assert(t.finish({next.token,7,0,0,0},true) && !t.nativeOutOfOrder);
    assert(t.finish(a,true) && t.take(id,134) == 6);
    t = base;
    assert(t.finish({first.token,6,0,0,0},true) && t.finish(b,true));
    assert(t.take(id,135) == 7 && t.nativeReady == 1);
    t = base;
    t.invalidate();
    assert(!t.finish(a,true) && !t.finish(b,true));
    assert(!t.nativeReady && !t.writing(id) && !t.take(id,135));
    t = base;
    int unpin[6] = {-1,-1,-1,-1,-1,-1};
    t.disconnect(unpin);
    assert(t.awaitingProducer && t.revoked && t.writing(id));
    for (auto n : unpin) assert(n == -1);
    t.producerDrained(48,unpin);
    for (unsigned i=0; i<6; ++i) assert(unpin[i] == int(i));
    assert(!t.writing(id) && !t.nativeReady);
}

static void exclusiveHistory(BoundTargets t, rn_uc_dcn_targets r) {
    rn_uc_dcn_lease a {}, b {}, c {};
    const auto id = r.iosurface_id;
    t.pool.observe(id);
    t.pool.observe(id+1);
    t.pool.observe(id+2);
    r.reserved = RN_DCN_TARGET_HOST_VALID;
    assert(t.begin(r,0,0,a) && t.finish({a.token,a.surface,97,1,0},true));
    assert(t.take(id,97) && !t.hostStale(id,97));
    r.reserved = 0;
    assert(t.begin(r,0,0,a));
    r.iosurface_id = id+1;
    assert(t.begin(r,0,0,b));
    // Cancelling the first reservation leaves a hole before a later READY.
    assert(t.finish({a.token,a.surface,0,0,0},true));
    assert(t.finish({b.token,b.surface,98,1,0},true));
    r.reserved = RN_DCN_TARGET_HOST_VALID;
    assert(!t.begin(r,0,0,c));
    assert(t.hostStale(id+1,98) && t.take(id+1,98) == b.surface);
    r.reserved = 0;
    r.iosurface_id = id+2;
    assert(t.begin(r,0,0,c) && t.finish({c.token,c.surface,99,1,0},true));
    assert(!t.hostStale(id,0) && t.hostStale(id+1,0) && t.hostStale(id+2,99));
    t.invalidate();
    int unpin[RN_DCN_TARGET_COUNT] {};
    t.disconnect(unpin);
    assert(t.hostStale(id+1,98) && t.hostStale(id+2,99));
    assert(!t.hostStale(id+1,99) && !t.hostStale(id+2,100));
}

// CPU-only queue costs. Use a release build with assertions enabled.
// No driver calls, image transfers, display interrupts or hardware timings.
static void benchmarkQueue(bool wide, unsigned writers, bool consume) {
    BoundTargets t;
    t.init();
    t.producerTag = 7;
    rn_uc_dcn_targets r {0,1920,1080,7680,RN_DCN_TARGET_BGRA8,RN_DCN_TARGET_HOST_VALID,{}};
    uint64_t extra[3] {};
    const unsigned count = wide ? 6u : 3u;
    for (unsigned i = 0; i < count; ++i) {
        const uint64_t va = 0x30000000u + i * 0x800000u;
        (i < 3 ? r.gpu_va[i] : extra[i-3]) = va;
        t.pins[i] = {int(i),va,va};
    }
    for (uint32_t id = 1; id <= 8; ++id) t.pool.observe(id);
    uint32_t front = 4, pending = 5;
    constexpr unsigned warmup = 4096, iterations = 262144;
    using Clock = std::chrono::steady_clock;
    auto start = Clock::now();
    for (unsigned frame = 0; frame < iterations + warmup; ++frame) {
        if (frame == warmup) start = Clock::now();
        r.iosurface_id = 1 + frame % 8;
        rn_uc_dcn_lease lease[2] {};
        const uint32_t seed = frame * 2 + 1;
        for (unsigned j = 0; j < writers; ++j) {
            const bool ok = t.begin(r, front, pending, lease[j], wide ? extra : nullptr);
            assert(ok && lease[j].surface != front && lease[j].surface != pending);
        }
        for (unsigned j = 0; j < writers; ++j) {
            const bool ok = t.finish({lease[j].token, lease[j].surface, seed+j, RN_DCN_FINISH_READY, 0}, true);
            assert(ok);
        }
        if (consume) {
            const auto p = t.plan(r.iosurface_id, seed + writers - 1, true);
            assert(p.hostValid && !p.repeat && p.surface == lease[writers-1].surface);
            t.didPresent(r.iosurface_id,seed + writers - 1,p.surface);
            front = pending;
            pending = p.surface;
            t.latched(front);
        }
    }
    const auto ns = std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now()-start).count();
    assert(t.nativeReady == writers * (warmup + iterations));
    assert(t.nativeEvicted == (consume ? 0 : t.nativeReady - (count - 2)));
    std::printf("slots=%u writers=%u consume=%u frames=%u evictions=%u ns_per_frame=%.2f\n",
                count,writers,unsigned(consume),iterations,t.nativeEvicted,double(ns) / iterations);
}

int main(int argc, char **argv) {
    if (argc == 2 && !std::strcmp(argv[1], "--bench")) {
        benchmarkQueue(false,1,true);
        benchmarkQueue(true,1,true);
        benchmarkQueue(true,2,true);
        benchmarkQueue(true,1,false);
        return 0;
    }
    assert(argc == 1);
    for (unsigned n : {2u,3u}) boundTraces(n);
    consecutiveWrites();
    delayedConsumer(false);
    delayedConsumer(true);
    planeEligibility();
    concurrentShapes();
    static_assert(sizeof(rn_uc_dcn_targets) == 48 && sizeof(rn_uc_dcn_lease) == 16);
    BoundTargets targets;
    targets.init();
    uint64_t off = 0;
    const uint64_t base = 0x20000000, start = 0x100000, span = 1u << 24;
    assert(targets.bounds(start + 4096, start, span, 4096, span + 4096, base, off));
    assert(off == base + 8192);
    assert(!targets.bounds(start - 1, start, span, 0, span, base, off));
    assert(!targets.bounds(start + 1, start, span, 0, span, base, off));
    assert(!targets.bounds(start, start, span, 1, span, base, off));
    assert(!targets.bounds(start, start, span, 0, span, UINT64_MAX - 3, off));
    assert(!targets.bounds(start + span - targets.bytes + 1, start, span, 0, span, base, off));
    assert(!targets.bounds(UINT64_MAX, start, span, 0, span, base, off));
    assert(!targets.bounds(start, start, targets.bytes - 1, 0, span, base, off));
    rn_uc_dcn_targets req {11,1920,1080,7680,RN_DCN_TARGET_BGRA8,0,{}};
    for (unsigned i = 0; i < 3; ++i) {
        req.gpu_va[i] = start + i * span;
        targets.pins[i] = {int(i),req.gpu_va[i],base + i * span};
    }
    assert(targets.distinct(targets.pins));
    boundEdges(targets,req);
    exclusiveHistory(targets,req);
    presentationAndRetirement(targets,req);
    connectionOrder(targets,req);
    int unpin[RN_DCN_TARGET_COUNT] = {-1,-1,-1,-1,-1,-1};
    static_assert(kPackedBgraPlane == RN_DCN_TARGET_BGRA8);
    {
        auto native = targets;
        auto pass = req;
        pass.reserved = RN_DCN_TARGET_HOST_VALID;
        rn_uc_dcn_lease lease{}, next{};
        assert(!native.take(11,1,false) && !native.begin(pass,4,5,lease));
        assert(!native.take(11,1,true) && native.begin(pass,4,5,lease));
        assert(lease.surface == 6 && native.native(6) && !native.begin(pass,4,5,next));
        assert(!native.take(11,2));
        assert(native.finish({lease.token,6,2,1,0},true));
        assert(!native.take(11,2,false) && !native.hostStale(11,2));
        assert(native.take(11,2,true) == 6);
        native.didPresent(11,2,6);
        assert(native.nativeReady == 1 && native.nativePresented == 1);
        assert(native.repeated(11,2,6) && !native.repeated(11,2,1));
        native.supersede(4);
        assert(!native.begin(pass,6,5,next));
        native.latched();
        for (uint32_t seed = 3; seed < 70; ++seed) {
            assert(native.begin(pass,6,5,next) && next.surface == 4);
            assert(!native.repeated(11,2,6));
            assert(native.finish({next.token,4,seed,1,0},true));
            assert(!native.hostStale(11,seed));
        }
        assert(!native.take(11,68) && native.take(11,69) == 4);
        assert(native.begin(pass,6,4,next) && next.surface == 5);
        native.invalidate();
        assert(!native.finish({next.token,5,70,1,0},true) && !native.hostStale(11,70));
        native.disconnect(unpin);
        assert(!native.native(4) && !native.native(5) && !native.native(6));
    }
    assert(!targets.overlaps(0, start));
    assert(!targets.overlaps(start + targets.bytes, span - targets.bytes));
    assert(targets.overlaps(start - 1, 2));
    assert(targets.overlaps(start + targets.bytes - 1, 1));
    assert(targets.overlaps(0, UINT64_MAX));
    assert(!targets.overlaps(UINT64_MAX, 1));
    targets.supersede(2);
    targets.supersede(3);
    targets.supersede(5);
    assert(targets.blockedCpu == busyMask(2,3) && targets.blocked == targets.bit(5));
    targets.latched();
    assert(!targets.blockedCpu && !targets.blocked);
    auto temp = targets.pins[1];
    targets.pins[1].off = targets.pins[0].off + targets.bytes - 256;
    assert(!targets.distinct(targets.pins));
    targets.pins[1] = temp;
    rn_uc_dcn_lease a{}, b{}, c{};
    assert(!targets.begin(req,0,0,a)); // unknown destination
    assert(!targets.take(req.iosurface_id,1));
    auto wrong = req;
    wrong.gpu_va[2] += 4096;
    assert(!targets.begin(wrong,0,0,a));
    wrong = req;
    wrong.format = 0;
    assert(!targets.begin(wrong,0,0,a));
    assert(targets.begin(req,4,5,a) && a.surface == 6);
    assert(!targets.finish({a.token,6,2,RN_DCN_FINISH_PENDING_GPU,0},true));
    assert(!targets.finish({a.token + 1,6,2,1,0},true));
    assert(!targets.take(11,2)); // never present in-flight work
    assert(targets.finish({a.token,6,2,1,0},true));
    assert(!targets.begin(req,4,5,b)); // ready but not consumed
    assert(!targets.begin(req,0,0,b)); // no second READY for the same destination
    assert(!targets.take(11,3) && targets.take(11,2) == 6);
    targets.didPresent(11,2,6);
    assert(targets.repeated(11,2,6) && !targets.repeated(11,3,6));
    // Direct A -> CPU B -> old A must neither report reuse nor copy stale pages.
    assert(!targets.repeated(11,2,1) && targets.hostStale(11,2));
    assert(!targets.hostStale(11,3));
    targets.blocked = targets.bit(4);
    assert(!targets.begin(req,5,6,b));
    targets.blocked = 0;
    assert(targets.begin(req,5,6,b) && b.surface == 4);
    assert(targets.writing(11) && !targets.repeated(11,2,6)); // new producer in flight
    targets.invalidate();
    assert(!targets.finish({b.token,4,3,1,0},true)); // GPU retired in a new mode
    assert(!targets.take(11,3));
    assert(targets.hostStale(11,3) && !targets.hostStale(11,4)); // until repair unlock
    targets.blocked = 0;
    assert(targets.begin(req,5,6,c) && c.token != b.token);
    assert(!targets.finish({b.token,4,3,0,0},true));
    assert(targets.finish({c.token,4,0,0,0},true));
    assert(targets.begin(req,0,0,c));
    assert(!targets.finish({c.token,c.surface,5,1,0},false)); // display role revoked
    // One unchanged hostless generation must survive arbitrary traffic
    // from another destination, even across mode invalidation.
    uint32_t front = 0;
    auto draw = [&](uint32_t id, uint32_t seed) {
        req.iosurface_id = id;
        rn_uc_dcn_lease ticket {};
        targets.take(id, 0);
        if (!targets.begin(req, front, 0, ticket)) return false;
        assert(!targets.begin(req, front, 0, c));
        assert(targets.finish({ticket.token,ticket.surface,seed,1,0},true));
        front = targets.take(id,seed);
        assert(front == ticket.surface);
        targets.didPresent(id,seed,front);
        return true;
    };
    for (uint32_t i=0;i<96;i++) {
        assert(draw(12,i+1));
        assert(targets.hostStale(11,2));
    }
    for (uint32_t id=13;id<43;id++) assert(draw(id,1));
    assert(!draw(43,1) && targets.hostStale(11,2));
    assert(draw(12,98));
    targets.supersede(2);
    targets.disconnect(unpin);
    assert(targets.blockedCpu == busyMask(2,0));
    assert(targets.hostStale(11,2) && targets.hostStale(12,98));
    assert(!targets.writing(11) && !targets.matches(req));
    targets.revoked = true;
    assert(!targets.begin(req,0,0,c));
    std::puts("Navi 33 mapped render targets: bounds, leases, generation and CPU fallback passed");
}
