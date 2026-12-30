// SPDX-License-Identifier: BSD-3-Clause
// wsi_mailbox_test.py inserts the production callback, pacing and wait code.
#define _POSIX_C_SOURCE 200809L
#include "wsi_common_darwin_metal.h"
#include <assert.h>
#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <time.h>

#define RN_WSI_MAX_IMAGES 4
typedef void *IOSurfaceRef;
struct rn_wsi_metal_surface { pthread_mutex_t lock; uint32_t root_layer; };
/* STRUCTS */

static const uint64_t period = 10000000ull; // 100 Hz
static uint64_t now = 1000000000ull;
static bool link_available = true;
static struct rn_wsi_metal_swapchain sc;
static uint64_t rn_wsi_now_ns(void) { return now; }
static uint32_t rn_wsi_resolve_display_id(uint32_t layer) { return layer; }
static uint64_t rn_wsi_query_refresh_period_ns(uint32_t did, void *link) {
    assert(link == sc.display_link);
    return did == 2 ? 6944444u : period;
}
static void rn_wsi_sync_display_link(struct rn_wsi_metal_swapchain *s, uint32_t did, bool want) {
    s->display_id = did;
    s->vblank_active = want && link_available;
    s->vblank_stopping = !want;
    s->display_link = s->vblank_active ? s : NULL;
}
/* CONFIG */
/* CALLBACK */

static void mode(uint32_t value) {
    pthread_mutex_lock(&sc.lock);
    sc.present_mode = value;
    rn_wsi_configure_pacing(&sc, 1);
    pthread_mutex_unlock(&sc.lock);
}
static void tick(void) {
    assert(!rn_wsi_vblank_callback(&sc, NULL, NULL, 0, NULL, &sc));
}

// Deterministically deliver callbacks, spurious wakes and mode changes.
static uint64_t tick_at;
static uint64_t next_tick, oversleep;
static int early_wakes;
static bool switch_immediate;
static int relative_wait(pthread_cond_t *cond, pthread_mutex_t *lock, const struct timespec *rel) {
    assert(cond == &sc.vblank_cond && lock == &sc.vblank_lock);
    assert(rel->tv_sec == 0 && rel->tv_nsec > 0);
    assert(!pthread_mutex_trylock(&sc.lock));  // acquire can proceed during the wait
    pthread_mutex_unlock(&sc.lock);
    pthread_mutex_unlock(lock);
    const uint64_t end = now + (uint64_t)rel->tv_nsec;
    int rc = 0;
    if (early_wakes) {
        now += 250000;
        rc = --early_wakes ? EINTR : 0;
    } else if (switch_immediate) {
        switch_immediate = false;
        mode(RN_WSI_PRESENT_MODE_IMMEDIATE);
    } else if (tick_at && tick_at <= end) {
        assert(tick_at >= now);
        now = tick_at;
        tick_at = next_tick;
        next_tick = 0;
        tick();
    } else {
        now = end + oversleep;
        oversleep = 0;
        rc = ETIMEDOUT;
    }
    pthread_mutex_lock(lock);
    return rc;
}
#define pthread_cond_timedwait_relative_np relative_wait
/* PACING */
#undef pthread_cond_timedwait_relative_np

static void publish(void) {
    rn_wsi_note_present(&sc);
    sc.present_count++;
}
static void expect_wait(uint64_t delay) {
    const uint64_t start = now;
    assert(rn_wsi_metal_swapchain_wait_vsync(&sc) == RN_WSI_SUCCESS);
    assert(now == start + delay);
}

int main(void) {
    assert(!pthread_mutex_init(&sc.lock, NULL));
    assert(!pthread_mutex_init(&sc.vblank_lock, NULL));
    assert(!pthread_cond_init(&sc.vblank_cond, NULL));
    mode(RN_WSI_PRESENT_MODE_FIFO);
    for (unsigned i = 0; i < 10; ++i) { now += period; tick(); }
    publish(); // first FIFO flush, no preceding wait
    early_wakes = 2;
    tick_at = now + period;
    expect_wait(period);
    now += period;
    tick(); // crossed another VBlank before the CA flush
    publish();
    tick_at = now + period;
    expect_wait(period);
    publish();
    now += period;
    tick(); // new callback after the flush already available
    expect_wait(0);
    publish();

    // CVDisplayLink still claims to be active but delivers no more callbacks.
    early_wakes = 2;
    expect_wait(period + period / 2);
    const uint64_t start = now;
    for (int i = 0; i < 100; i++) {
        now += 200000; // publication cost must not accumulate
        publish();
        expect_wait(period - 200000);
    }
    assert(now - start == 100 * period);
    publish();
    now += 1;
    tick(); // delayed callback cannot trigger a burst just after a fallback present
    tick_at = now + 1; // repeated wake within the same overlap window
    next_tick = now + period;
    expect_wait(period);
    assert(!sc.fallback_tick_ns);
    publish();
    expect_wait(period + period / 2);
    now += period;
    tick(); // link recovered before publication, so use the next real callback
    publish();
    tick_at = now + period / 3;
    expect_wait(period / 3);

    mode(RN_WSI_PRESENT_MODE_MAILBOX);
    publish();
    tick_at = now + period;
    expect_wait(period);
    publish();
    switch_immediate = true;
    expect_wait(0);
    tick(); // late callback after stopping
    assert(sc.last_presented_vblank == sc.vblank_seq);
    expect_wait(0);

    link_available = false;
    mode(RN_WSI_PRESENT_MODE_FIFO);
    publish();
    oversleep = period - 1;
    expect_wait(2 * period - 1);
    publish();
    expect_wait(period); // a late timer cannot trigger a catch-up burst
    publish();
    expect_wait(period);
    now += 50 * period;
    expect_wait(0); // no catch-up after idle
    publish();
    expect_wait(period);
    sc.disable_fifo_pace = true;
    mode(RN_WSI_PRESENT_MODE_FIFO);
    expect_wait(0);
    sc.disable_fifo_pace = false;
    mode(RN_WSI_PRESENT_MODE_FIFO);
    struct rn_wsi_metal_surface surface = {.lock = PTHREAD_MUTEX_INITIALIZER, .root_layer = 2};
    sc.surface = &surface;
    sc.present_count = 29;
    publish();
    expect_wait(6944444u); // migrated to 144 Hz
    pthread_mutex_destroy(&surface.lock);
    pthread_cond_destroy(&sc.vblank_cond);
    pthread_mutex_destroy(&sc.vblank_lock);
    pthread_mutex_destroy(&sc.lock);
    puts("wsi_pacing: FIFO/MAILBOX flush, link loss/recovery and monotonic fallback PASS");
    return 0;
}
