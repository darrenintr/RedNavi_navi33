// SPDX-License-Identifier: BSD-3-Clause
#include "rn_dcn_render_target.h"
#include <cassert>
#include <cstdio>
#include <initializer_list>

using namespace rn_dcn_scanout;

static void displacementReport() {
    RenderTargets pool;
    const uint32_t all = busyMask(1,2,3);
    assert(pool.configure(7, all, 0));
    RenderRequest r {8,7,1920,1080,7680,true,true,true,true};
    Publication old {9,99};
    assert(!pool.begin(r,0,&old) && !old.id && !old.seed);
    for (uint32_t i = 1; i <= 3; ++i) {
        r.id = 7 + i;
        pool.observe(r.id);
        auto lease = pool.begin(r,0,&old);
        assert(lease.slot == i && !old.id && !old.seed);
        assert(pool.finish(lease,30+i,true));
    }
    // Skip the oldest publication while the display still owns it.
    auto replace = pool.begin(r,busyMask(1,0),&old);
    assert(replace.slot == 2 && old.id == 9 && old.seed == 32);
    assert(!pool.begin(r,busyMask(1,3),&old) && !old.id && !old.seed);
    assert(pool.finish(replace,0,false));
    auto empty = pool.begin(r,0,&old);
    assert(empty.slot == 2 && !old.id && !old.seed);
    assert(pool.take(8,31) == 1 && pool.take(10,33) == 3);
    assert(pool.finish(empty,0,false));
    ++r.generation;
    old = {12,34};
    assert(!pool.begin(r,0,&old) && !old.id && !old.seed);
}

int main() {
    displacementReport();
    RenderTargets pool;
    const uint32_t all = busyMask(1, 2, 3);
    const RenderRequest pass {7, 42, 1920, 1080, 7680, true, true, true, true};
    assert(!pool.begin(pass, 0));
    assert(!pool.configure(0, all, 0));
    assert(pool.configure(42, all, 0));
    assert(!pool.take(pass.id, 0));
    assert(!pool.begin(pass, 0)); // first presentation uses the host path
    pool.observe(7);
    for (auto field : {&RenderRequest::displayOnly, &RenderRequest::nativeBGRA8,
                       &RenderRequest::fullFrame, &RenderRequest::clearAndStore}) {
        auto other = pass;
        other.*field = false;
        assert(!pool.begin(other, 0));
    }
    for (auto field : {&RenderRequest::width, &RenderRequest::height,
                       &RenderRequest::pitch, &RenderRequest::generation, &RenderRequest::id}) {
        auto other = pass;
        ++(other.*field);
        assert(!pool.begin(other, 0));
    }
    assert(!pool.begin(pass, all));
    auto a = pool.begin(pass, 0);
    auto b = pool.begin(pass, 0);
    assert(a && b && a.slot != b.slot);
    assert(pool.finish(b, 0, false) && !pool.configure(43, all, 0));
    assert(pool.finish(a, 0, false));
    auto first = pool.begin(pass, busyMask(1, 2));
    assert(first.slot == 3 && first.token);
    assert(!pool.begin(pass, busyMask(1, 2)));
    assert(!pool.take(7, 5));
    assert(!pool.configure(43, all, 0));
    assert(pool.finish(first, 5, false));
    assert(!pool.take(7, 5));
    auto next = pool.begin(pass, busyMask(1, 2));
    assert(next.slot == 3 && next.token != first.token);
    assert(!pool.finish(first, 5, true));
    assert(!pool.configure(43, all, 0));
    assert(pool.finish(next, 6, true));
    assert(!pool.finish(next, 6, true));
    assert(!pool.take(7, 5));
    assert(pool.take(7, 6) == next.slot);
    assert(!pool.take(7, 6));
    assert(!pool.configure(43, all, busyMask(3, 0)));
    assert(pool.configure(43, 1u << 2, 0));
    auto current = pass;
    current.generation = 43;
    assert(!pool.begin(current, 0));
    pool.observe(7);
    assert(!pool.begin(pass, 0));
    assert(!pool.begin(current, busyMask(2, 0)));
    auto last = pool.begin(current, 0);
    assert(last.slot == 2 && !pool.finish(next, 6, false));
    assert(pool.finish(last, 7, false));
    assert(pool.configure(44, 0, 0));
    current.generation = 44;
    pool.observe(7);
    assert(!pool.begin(current, 0));
    std::puts("Navi 33 in-place target selection and fallback passed");
}
