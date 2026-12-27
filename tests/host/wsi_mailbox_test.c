// SPDX-License-Identifier: BSD-3-Clause
// Compiled by wsi_mailbox_test.py after inserting the production C snippets.
// The scheduler is deterministic: submit before running the worker and at VBlank.
#define _POSIX_C_SOURCE 200809L
#include "wsi_common_darwin_metal.h"
#include <assert.h>
#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

typedef int VkResult, VkFence, VkPresentModeKHR, thrd_t;
enum { VK_SUCCESS, VK_NOT_READY, VK_TIMEOUT, VK_ERROR_DEVICE_LOST = -4,
       VK_ERROR_OUT_OF_DATE_KHR = -100, VK_NULL_HANDLE = 0, VK_PRESENT_MODE_MAILBOX_KHR = 1 };
typedef pthread_mutex_t mtx_t;
typedef pthread_cond_t cnd_t;
#define mtx_lock pthread_mutex_lock
#define mtx_unlock pthread_mutex_unlock
#define cnd_signal pthread_cond_signal
#define cnd_broadcast pthread_cond_broadcast

/* ITEM */
struct rn_wsi_metal_surface { bool root_layer; };
struct rn_wsi_metal_swapchain {
    struct rn_wsi_metal_surface *surface;
    pthread_mutex_t lock;
    pthread_cond_t avail_cond;
    uint32_t image_count, next_acquire;
    int displayed_index;
    bool acquire_aborted;
    struct { bool acquired; } images[4];
};
struct wsi_device {
    VkResult (*WaitForFences)(int, unsigned, VkFence *, bool, uint64_t);
};
struct wsi_swapchain {
    const struct wsi_device *wsi;
    int device;
    VkFence *fences;
    bool present_wait_enabled;
};
struct wsi_metal_image {
    bool rn_pending_shared_vram;
    struct { void *cpu_map; uint32_t row_pitches[1]; } base;
};
struct wsi_metal_swapchain {
    struct wsi_swapchain base;
    struct rn_wsi_metal_swapchain *rn_swapchain;
    struct wsi_metal_image images[4];
    void *present_info;
/* FIELDS */
};

static int extent, waits, timeouts, fault, drops, presents, vblanks, completed;
enum { VK_ERROR_OUT_OF_HOST_MEMORY = -1 };
static bool inject, stopping, saturated;
static struct rn_wsi_metal_surface surface = {true};
static struct rn_wsi_metal_swapchain sc;
static struct wsi_metal_swapchain c;
static VkFence fences[] = {1, 2, 3, 4};
static int swapchain_check_extent(struct rn_wsi_metal_swapchain *s) {
    assert(s == &sc); return extent;
}
// Simulate Darwin's relative wait in the deterministic host scheduler.
// The first wake is spurious. The second wait must use the remaining budget.
static uint64_t fake_ns;
static uint64_t rn_wsi_now_ns(void) { return fake_ns; }
static int wait_relative(pthread_cond_t *cond, pthread_mutex_t *lock, const struct timespec *rel) {
    assert(cond == &sc.avail_cond && lock == &sc.lock);
    assert(rel->tv_sec == 0 && rel->tv_nsec == 1000 - (long)fake_ns);
    if (!fake_ns) { fake_ns = 250; return 0; }
    fake_ns += (uint64_t)rel->tv_nsec;
    return ETIMEDOUT;
}
#define pthread_cond_timedwait_relative_np wait_relative
/* ACQUIRE */
#undef pthread_cond_timedwait_relative_np
/* RELEASE */

static VkResult wait_for_fences(int dev, unsigned n, VkFence *f, bool all, uint64_t ns) {
    assert(dev == 1 && n == 1 && all && *f >= 1 && *f <= 4);
    assert(sc.images[*f - 1].acquired);
    assert(ns == 50000000ull || ns == UINT64_MAX);
    ++waits;
    if (timeouts > 0) { --timeouts; return VK_TIMEOUT; }
    int result = fault;
    fault = 0;  // one-shot error: retry must observe a completed fence
    return result;
}
static int rn_wsi_status_to_vk(int st, bool zero) {
    assert(!zero); return st;
}
static void wsi_metal_retain_present_info(void *info) { (void)info; }
static void wsi_metal_present_complete(void *info, uint64_t id) {
    (void)info; assert(id == (uint64_t)++completed);
}
static void cnd_wait(cnd_t *cond, mtx_t *lock) {
    assert(cond == &c.rn_async_cond && lock == &c.rn_async_mtx);
    assert(!c.rn_async_count || c.rn_async_count == WSI_METAL_ASYNC_QUEUE_CAP);
    saturated = c.rn_async_count != 0;
    c.rn_async_stop = true;  // simulate shutdown when idle or blocked at capacity
}
int rn_wsi_metal_swapchain_check_extent(struct rn_wsi_metal_swapchain *s) {
    return swapchain_check_extent(s);
}
void rn_wsi_metal_swapchain_record_drop(struct rn_wsi_metal_swapchain *s) {
    assert(s == &sc); ++drops;
}
static VkResult submit(uint32_t image_index, uint64_t present_id) {
    struct wsi_metal_swapchain *chain = &c;
    struct wsi_swapchain *wsi_chain = &c.base;
    struct wsi_metal_image *image = &chain->images[image_index];
    assert(!sc.images[image_index].acquired);
    sc.images[image_index].acquired = true;
/* SUBMIT */
    abort();
}
int rn_wsi_metal_swapchain_wait_vsync(struct rn_wsi_metal_swapchain *s) {
    assert(s == &sc);
    ++vblanks;
    if (inject) {
        inject = false;
        assert(submit(2, 0) == VK_SUCCESS);
    }
    return RN_WSI_SUCCESS;
}
int rn_wsi_metal_swapchain_present(struct rn_wsi_metal_swapchain *s, uint32_t i) {
    assert(s == &sc && !s->acquire_aborted);
    assert(rn_wsi_metal_swapchain_release_image(s, i) == RN_WSI_SUCCESS);
    ++presents;
    s->displayed_index = (int)i;
    if (inject && presents == 1) assert(submit(1, 0) == VK_SUCCESS);
    return RN_WSI_SUCCESS;
}
int rn_wsi_metal_swapchain_present_ex(struct rn_wsi_metal_swapchain *s, uint32_t i, bool shared) {
    assert(shared); return rn_wsi_metal_swapchain_present(s, i);
}
int rn_wsi_metal_swapchain_present_copy(struct rn_wsi_metal_swapchain *s, uint32_t i,
                                       const void *p, uint32_t pitch) {
    (void)p; (void)pitch; return rn_wsi_metal_swapchain_present(s, i);
}
/* WORKER */

static void reset(bool enable, bool present_wait) {
    static const struct wsi_device device = {wait_for_fences};
    struct wsi_metal_swapchain *chain = &c;
    memset(&c, 0, sizeof(c)); memset(&sc, 0, sizeof(sc));
    sc.image_count = 4; sc.displayed_index = -1; sc.surface = &surface;
    assert(!pthread_mutex_init(&sc.lock, NULL) && !pthread_cond_init(&sc.avail_cond, NULL));
    assert(!pthread_mutex_init(&c.rn_async_mtx, NULL) && !pthread_cond_init(&c.rn_async_cond, NULL));
    c.base = (struct wsi_swapchain){&device, 1, fences, present_wait};
    c.rn_swapchain = &sc; c.rn_async_active = true;
    c.rn_present_mode = VK_PRESENT_MODE_MAILBOX_KHR;
    if (enable) setenv("RN_WSI_DEFER_MAILBOX", "1", 1);
    else unsetenv("RN_WSI_DEFER_MAILBOX");
/* INIT */
    extent = waits = timeouts = fault = drops = presents = vblanks = completed = 0;
    inject = stopping = saturated = false;
}
static void drain(void) {
    if (stopping) c.rn_async_stop = true;
    assert(!wsi_metal_async_present_worker(&c));
}
static void done(void) {
    pthread_mutex_destroy(&sc.lock); pthread_cond_destroy(&sc.avail_cond);
    pthread_mutex_destroy(&c.rn_async_mtx); pthread_cond_destroy(&c.rn_async_cond);
}
int main(void) {
    uint32_t index;
    reset(true, false);
    for (unsigned i = 0; i < sc.image_count; ++i) sc.images[i].acquired = true;
    assert(rn_wsi_metal_swapchain_acquire_ex(&sc, 1000, &index) == RN_WSI_ERROR_TIMEOUT);
    assert(fake_ns == 1000);
    done();

    reset(true, false);
    c.rn_async_tail = c.rn_async_head = WSI_METAL_ASYNC_QUEUE_CAP - 1;
    assert(!submit(0, 0) && !submit(1, 0) && !submit(2, 0));
    assert(!waits && !drops && c.rn_async_count == 3);
    timeouts = 1; stopping = true; drain();
    assert(waits == 4 && drops == 2 && presents == 1 && sc.displayed_index == 2);
    assert(!sc.images[0].acquired && !sc.images[1].acquired && !vblanks);
    done();

    reset(true, false);
    inject = true; assert(!submit(0, 0)); drain();
    assert(presents == 2 && sc.displayed_index == 2 && vblanks == 1 && drops == 1);
    done();

    reset(true, false);
    c.rn_present_mode = RN_WSI_PRESENT_MODE_FIFO; assert(!submit(0, 0));
    c.rn_present_mode = RN_WSI_PRESENT_MODE_IMMEDIATE; assert(!submit(1, 0));
    c.rn_present_mode = VK_PRESENT_MODE_MAILBOX_KHR; assert(!submit(2, 0));
    c.images[3].rn_pending_shared_vram = true;
    extent = RN_WSI_SUBOPTIMAL; assert(submit(3, 0) == RN_WSI_SUBOPTIMAL);
    drain(); assert(presents == 3 && sc.displayed_index == 3 && drops == 1);
    done();

    for (int ids = 0; ids <= 1; ++ids) {
        reset(ids != 0, ids != 0); // no opt-in, or present-wait compatibility fallback
        assert(!c.rn_defer_mailbox);
        assert(!submit(0, 1) && !submit(1, 2));
        assert(drops == 1 && waits == 1 && completed == ids);
        drain(); assert(presents == 1 && completed == 2 * ids);
        done();
    }

    reset(true, false);
    assert(!submit(0, 0) && !submit(1, 0)); timeouts = 40; drain();
    assert(sc.acquire_aborted && !drops && !presents && waits == 42);
    assert(sc.images[0].acquired && sc.images[1].acquired);
    assert(rn_wsi_metal_swapchain_acquire_ex(&sc, UINT64_MAX, &index) == RN_WSI_OUT_OF_DATE);
    assert(submit(2, 0) == VK_ERROR_OUT_OF_DATE_KHR);
    done();

    reset(true, false);
    assert(!submit(0, 0) && !submit(1, 0)); fault = VK_ERROR_DEVICE_LOST; drain();
    assert(sc.acquire_aborted && !drops && !presents && sc.images[0].acquired);
    assert(submit(2, 0) == VK_ERROR_DEVICE_LOST);
    done();

    reset(true, false);
    assert(!submit(0, 0) && !submit(1, 0)); fault = VK_ERROR_OUT_OF_HOST_MEMORY; drain();
    assert(sc.acquire_aborted && !drops && !presents && waits == 3);
    assert(sc.images[0].acquired && sc.images[1].acquired);
    assert(submit(2, 0) == VK_ERROR_OUT_OF_HOST_MEMORY);
    done();

    reset(true, false);
    c.rn_async_count = WSI_METAL_ASYNC_QUEUE_CAP;
    assert(submit(0, 0) == VK_ERROR_OUT_OF_DATE_KHR && saturated);
    assert(c.rn_async_count == WSI_METAL_ASYNC_QUEUE_CAP);
    done();
    puts("wsi_mailbox: deferred retirement, mode/ID fallback, pacing and fence failures PASS");
    return 0;
}
