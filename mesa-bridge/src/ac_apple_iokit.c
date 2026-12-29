// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026 Helemen7 and RedNavi contributors

/*
 * ac_apple_iokit: Mesa's ac_drm_* layer over the RedNavi user client.
 *
 * Written for the Mesa fork that RADV runs on macOS through (docs/M5_MESA_BUILD.md), where it takes the place of ac_linux_drm.c: every function below has the signature
 * of its namesake in src/amd/common/ac_linux_drm.h and does what the DRM ioctl does, with one IOConnectCallStructMethod to the kext (RedNavi/rn_uapi.h) in between.
 * Mesa is MIT licensed and so is this file when it lives in that tree; in the RedNavi repository it is under the licence of the project.
 *
 * What the kext does not have yet, and what that means here:
 *   - memory is wired host memory for every domain (VRAM requests are served from it): up to 1 GB per buffer, 2 GB in all (the kext's boot-arg rednavi_bo_budget_mb), 1024 buffers per connection;
 *   - one compute queue: every context shares it and its sequence numbers; graphics and SDMA submits are refused;
 *   - a command buffer must lie in the lower half of the address space (a command buffer in the upper half hangs the queue); only 32-bit buffers get upper-half addresses;
 *   - no user queues and no sensors.
 *
 * The optional interfaces of the kext are asked for with RN_UC_CAPS and each is off unless its boot-arg is set on the probe:
 *   - RN_CAP_GPU_CLOCK (rednavi_navi33_gpu_clock=1): AMDGPU_INFO_TIMESTAMP answers the SMUIO golden TSC;
 *   - RN_CAP_PRT (rednavi_navi33_prt=1, and only to a connection with a VMID): sparse (PRT) mappings and the replace/clear of VA ranges, what the virtual-BO path of RADV needs;
 *   - RN_CAP_SHARE (rednavi_share=1): cross-connection buffers and syncobjs. The fds of dma-buf, syncobj and sync-file handles are token fds: an AF_UNIX socket pair whose one
 *     end carries a small record naming the object. They work only between processes that use this bridge, a token is valid while some connection holds the object and does
 *     not keep it alive by itself, and a sync-file fd is not pollable.
 * An older kext that lacks RN_UC_CAPS keeps the optional paths disabled. Other query failures abort initialization.
 */
#include "ac_apple_iokit.h"

#include <IOKit/IOKitLib.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <stdatomic.h>
#include <sys/socket.h>
#include <unistd.h>
#include <mach/mach.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

/* The prototype of the function below is in ac_apple_iokit.h. In the Mesa tree that header stands in for ac_linux_drm.h and carries no prototype of the bridge's own
 * functions, so it is repeated here and the file compiles in both places. */
int ac_apple_pci_bus_info(ac_drm_device *dev, uint16_t *domain, uint8_t *bus, uint8_t *device, uint8_t *function);
uint32_t ac_apple_caps(ac_drm_device *dev);

#define RN_WAIT_SLICE_MS 5000u                                /* the kext waits at most 10 s per call; longer waits are made of slices */
#ifndef ARRAY_SIZE
#define ARRAY_SIZE(a) (sizeof(a) / sizeof((a)[0]))
#endif
#ifndef AMDGPU_CTX_QUERY2_FLAGS_RESET
#define AMDGPU_CTX_QUERY2_FLAGS_RESET    (1u << 0)
#define AMDGPU_CTX_QUERY2_FLAGS_VRAMLOST (1u << 1)
#define AMDGPU_CTX_QUERY2_FLAGS_GUILTY   (1u << 2)
#endif
#ifndef DRM_SYNCOBJ_QUERY_FLAGS_LAST_SUBMITTED
#define DRM_SYNCOBJ_QUERY_FLAGS_LAST_SUBMITTED (1u << 0)
#endif

struct rn_va_track {
   uint32_t handle;
   uint64_t va, offset, size;
};

struct rn_sync_submitted {
   uint32_t handle;
   uint64_t point;
};

/* The current kernel assigns syncobj handles 1 through kMaxSync (512). */
#define RN_SYNC_SUBMITTED_CAP 512u

struct amdgpu_bo {
   uint32_t handle;
   uint32_t placement;                                        /* what the kext gave: 0 host memory, RN_BO_VRAM device-local, RN_BO_VRAM_VISIBLE CPU-visible VRAM */
   uint64_t size;
   void *cpu;
   mach_vm_size_t cpu_len;
   struct rn_uc_bo_metadata meta;                             /* the metadata last pushed to the kext; meta.valid says it is set */
   bool exported;                                             /* a share token was handed out for this buffer (RN_CAP_SHARE) */
   bool vm_always_valid;                                      /* AMDGPU_GEM_CREATE_VM_ALWAYS_VALID: implicitly fenced by every CS on this VM */
   _Atomic uint32_t last_seq[4];                              /* last submitted seq touching this BO per ring: 0=compute, 1=gfx, 2=vcn, 3=sdma */
};

struct vamgr_seg {
   uint64_t base, size;
};

struct vamgr {
   struct vamgr_seg *free_list;                               /* sorted by base, no two adjacent */
   uint32_t n, cap;
   uint64_t start, end;
};

struct amdgpu_va {
   struct ac_drm_device *dev;
   struct vamgr *mgr;
   uint64_t base, size;
};

struct ac_drm_device {
   io_connect_t conn;
   struct rn_uc_info info;
   uint32_t caps;                                             /* RN_CAP_* of the kext (RN_UC_CAPS); 0 when omitted by a legacy kext */
   uint8_t prt_wa_bit;                                        /* control bit splitting lower VA when RN_CAP_PRT is on, or 0xff when off */
   struct drm_amdgpu_info_device dev_info;
   uint16_t pci_domain;                                         /* where the card sits on the bus, as macOS numbers it */
   uint8_t pci_bus, pci_device, pci_function;
   pthread_mutex_t lock;
   struct vamgr low;
   struct amdgpu_bo **bos;                                    /* indexed by the kext's buffer handle, 1 to info.bo_limit */
   uint32_t nbos;
   uint32_t next_ctx;
   struct rn_va_track *maps;                                  /* dynamically grown map tracker (RN_BRIDGE_DUMP) */
   uint32_t nmaps, maps_cap;
   uint64_t submitted_points[RN_SYNC_SUBMITTED_CAP];          /* last submitted timeline point for each kernel handle, under lock */
   struct rn_sync_submitted *submitted_syncs;                 /* fallback for handles above RN_SYNC_SUBMITTED_CAP, under lock */
   uint32_t nsubmitted_syncs, submitted_syncs_cap;
   uint32_t last_submitted_seq[4];                            /* last submitted seq per ring: 0=compute, 1=gfx, 2=vcn, 3=sdma */
   uint32_t untracked_seq[4];                                 /* last seq per ring from submits without AMDGPU_CHUNK_ID_BO_HANDLES */
   uint32_t initial_vram_lost;                                /* AMDGPU_INFO_VRAM_LOST_COUNTER at device init */
   bool vram_lost_known;
   int refs;                                                  /* the device and every clone of its sync provider (vk_device keeps one past the winsys) */
   void *scan_cpu[4];                                         /* the display surfaces, once rn_bridge_scanout mapped them: a host-pointer import of such a range gets the surface itself */
   size_t scan_len[4];
   mach_port_t notify_port;                                   /* optional Mach port registered via RN_UC_NOTIFY_FENCE for EOP wakeups */
   pthread_mutex_t notify_lock;
   pthread_cond_t notify_cond;
   bool notify_sync_init;
   bool notify_waiting;
   uint64_t notify_gen;
   const volatile uint32_t *fence_page;                       /* optional read-only RN_UC_MEMORY_FENCE_PAGE mapping (dw0 compute, dw2 gfx) */
   mach_vm_address_t fence_page_addr;
   mach_vm_size_t fence_page_len;
   uint64_t vis_vram_used;                                    /* tracked RN_BO_VRAM_VISIBLE allocations to keep headroom for scanout/small BOs */
   _Atomic uint64_t sync_shadow[4096];                        /* lock-free binary/timeline syncobj shadow cache for zero-syscall fence_page waits */
   _Atomic(struct rn_tl_shadow *) tl_shadow;                  /* lazily allocated per-handle timeline shadow entries (4096 slots) */
   struct util_sync_provider sync;
};

#define RN_SYNC_SHADOW_CAP 4096u
#define RN_TL_SHADOW_SLOTS 8u
#define RN_SHADOW_STATE_SHIFT 32u
#define RN_SHADOW_STATE_MASK (3ull << RN_SHADOW_STATE_SHIFT)
#define RN_SHADOW_SIGNALED (1ull << RN_SHADOW_STATE_SHIFT)
#define RN_SHADOW_BOUND_SEQ (2ull << RN_SHADOW_STATE_SHIFT)
#define RN_SHADOW_TIMELINE (3ull << RN_SHADOW_STATE_SHIFT)
#define RN_SHADOW_EXPORTED (1ull << 34u)
#define RN_SHADOW_TL_CLEAN (1ull << 35u)
#define RN_SHADOW_GEN_SHIFT 36u
#define RN_SHADOW_GEN_MASK (~((1ull << RN_SHADOW_GEN_SHIFT) - 1ull))
#define RN_SHADOW_GEN_INC (1ull << RN_SHADOW_GEN_SHIFT)

struct rn_tl_shadow {
   _Atomic uint64_t ver;                                      /* seqlock: odd = writer active, even = stable */
   uint64_t done_point;                                       /* highest timeline point guaranteed signaled */
   uint64_t pts[RN_TL_SHADOW_SLOTS];                          /* in-flight GPU timeline points in ascending order */
   uint32_t seqs[RN_TL_SHADOW_SLOTS];                         /* hardware fence seqno for each pts[i] */
   uint32_t count;                                            /* live entries in pts[] / seqs[] (0..RN_TL_SHADOW_SLOTS) */
   uint32_t valid;                                            /* 1 when exact local timeline state is tracked */
};

/* The display geometry as the last opened device saw it. RADV opens a device to probe the physical device and closes it again before the logical device exists, but the surface
 * queries of a swapchain come in between. */
static struct { uint32_t width, height, pitch, surfaces; } display_info;
static struct ac_drm_device *last_dev;                        /* the device the scanout helper below works on: the process has one Vulkan device */

/* ---------------------------------------------------------------------------------------------------------------------------------------------- errors, time */

static int errno_of(IOReturn kr)
{
   switch (kr) {
   case kIOReturnSuccess: return 0;
   case kIOReturnBadArgument: return -EINVAL;
   case kIOReturnTimeout: return -ETIME;
   case kIOReturnNoResources: case kIOReturnNoMemory: return -ENOMEM;
   case kIOReturnNoSpace: return -ENOSPC;
   case kIOReturnBusy: return -EBUSY;
   case kIOReturnUnsupported: return -EOPNOTSUPP;
   case kIOReturnNotPrivileged: case kIOReturnNotPermitted: return -EPERM;
   case kIOReturnNotReady: return -EAGAIN;
   case kIOReturnNotFound: return -ENOENT;
   default: return -EIO;
   }
}

static uint64_t now_ns(void)
{
   struct timespec ts;
   clock_gettime(CLOCK_MONOTONIC, &ts);
   return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

static inline uint32_t seq_ring(uint32_t seq)
{
   const uint32_t tag = seq >> 30u;
   if (tag == 0u) return 0u;
   if (tag == 1u) return 3u;
   return tag == 2u ? 1u : 2u;
}

static inline uint32_t seq_newer(uint32_t a, uint32_t b)
{
   if (a == 0u) return b;
   if (b == 0u) return a;
   return (((a - b) & 0x3fffffffu) < 0x20000000u) ? a : b;
}

static bool fence_seq_done(const struct ac_drm_device *dev, uint32_t seq)
{
   if (!dev || !dev->fence_page)
      return false;
   const uint32_t ring = seq_ring(seq);
   const uint32_t cur = dev->fence_page[ring * 2u];
   return ((cur - seq) & 0x3fffffffu) < 0x20000000u;
}

static void drain_notify_port_once(mach_port_t port, uint32_t timeout_ms)
{
   struct {
      mach_msg_header_t hdr;
      uint8_t body[128];
   } msg;
   memset(&msg, 0, sizeof(msg));
   mach_msg_return_t mr = mach_msg(&msg.hdr, MACH_RCV_MSG | MACH_RCV_TIMEOUT | MACH_RCV_LARGE,
                                   0, (mach_msg_size_t)sizeof(msg), port, timeout_ms, MACH_PORT_NULL);
   if (mr == MACH_MSG_SUCCESS) {
      for (unsigned i = 0; i < 8; i++) {
         memset(&msg, 0, sizeof(msg));
         if (mach_msg(&msg.hdr, MACH_RCV_MSG | MACH_RCV_TIMEOUT | MACH_RCV_LARGE,
                      0, (mach_msg_size_t)sizeof(msg), port, 0, MACH_PORT_NULL) != MACH_MSG_SUCCESS)
            break;
      }
   }
}

static void wait_notify_port(struct ac_drm_device *dev, uint32_t timeout_ms)
{
   if (!dev || dev->notify_port == MACH_PORT_NULL)
      return;
   if (!dev->notify_sync_init) {
      drain_notify_port_once(dev->notify_port, timeout_ms);
      return;
   }
   pthread_mutex_lock(&dev->notify_lock);
   if (!dev->notify_waiting) {
      dev->notify_waiting = true;
      pthread_mutex_unlock(&dev->notify_lock);
      drain_notify_port_once(dev->notify_port, timeout_ms);
      pthread_mutex_lock(&dev->notify_lock);
      dev->notify_gen++;
      dev->notify_waiting = false;
      pthread_cond_broadcast(&dev->notify_cond);
      pthread_mutex_unlock(&dev->notify_lock);
      return;
   }
   const uint64_t seen = dev->notify_gen;
   const uint64_t start = now_ns();
   const uint64_t limit = (uint64_t)timeout_ms * 1000000ull;
   while (dev->notify_gen == seen) {
      const uint64_t elapsed = now_ns() - start;
      if (elapsed >= limit)
         break;
      const uint64_t rem = limit - elapsed;
      struct timespec rel = {
         .tv_sec = (time_t)(rem / 1000000000ull),
         .tv_nsec = (long)(rem % 1000000000ull),
      };
      if (pthread_cond_timedwait_relative_np(&dev->notify_cond, &dev->notify_lock, &rel) == ETIMEDOUT)
         break;
   }
   pthread_mutex_unlock(&dev->notify_lock);
}

static pthread_once_t bridge_env_once = PTHREAD_ONCE_INIT;
static bool trace_sync;
static bool bridge_debug;
static bool bridge_no_vram;
static bool bridge_vram_first;
static const char *bridge_dump_dir;
static bool bridge_dump_after;
static uint64_t bridge_user_spin_ns;
static atomic_uint_least64_t trace_submit_id, trace_wait_id;

static void configure_bridge_env(void)
{
   const char *value = getenv("RN_BRIDGE_TRACE_SYNC");
   trace_sync = value && strcmp(value, "1") == 0;
   bridge_debug = getenv("RN_BRIDGE_DEBUG") != NULL;
   bridge_no_vram = getenv("RN_BRIDGE_NO_VRAM") != NULL;
   bridge_vram_first = getenv("RN_BRIDGE_VRAM_FIRST") != NULL;
   const char *dump = getenv("RN_BRIDGE_DUMP");
   bridge_dump_dir = (dump && *dump) ? dump : NULL;
   bridge_dump_after = getenv("RN_BRIDGE_DUMP_AFTER") != NULL;
   const char *spin = getenv("RN_BRIDGE_USER_SPIN_US");
   unsigned long spin_us = 50ul;
   if (spin && *spin) {
      char *end = NULL;
      unsigned long v = strtoul(spin, &end, 10);
      if (end != spin)
         spin_us = v > 5000ul ? 5000ul : v;
   }
   bridge_user_spin_ns = (uint64_t)spin_us * 1000ull;
}

static inline void ensure_bridge_env(void)
{
   pthread_once(&bridge_env_once, configure_bridge_env);
}

static inline bool sync_trace_enabled(void)
{
   ensure_bridge_env();
   return trace_sync;
}

static inline bool bridge_debug_enabled(void)
{
   ensure_bridge_env();
   return bridge_debug;
}

static inline void rn_cpu_pause(void)
{
#if defined(__x86_64__) || defined(__i386__)
   __builtin_ia32_pause();
#elif defined(__aarch64__)
   __asm__ volatile("yield" ::: "memory");
#else
   __asm__ volatile("" ::: "memory");
#endif
}

static inline uint64_t sync_shadow_next_gen(uint64_t cur)
{
   return (cur & RN_SHADOW_GEN_MASK) + RN_SHADOW_GEN_INC;
}

static struct rn_tl_shadow *tl_shadow_ensure(struct ac_drm_device *dev)
{
   if (!dev)
      return NULL;
   struct rn_tl_shadow *tbl = atomic_load_explicit(&dev->tl_shadow, memory_order_acquire);
   if (tbl)
      return tbl;
   struct rn_tl_shadow *fresh = calloc(RN_SYNC_SHADOW_CAP, sizeof(*fresh));
   if (!fresh)
      return NULL;
   struct rn_tl_shadow *expected = NULL;
   if (atomic_compare_exchange_strong_explicit(&dev->tl_shadow, &expected, fresh,
                                               memory_order_acq_rel, memory_order_acquire))
      return fresh;
   free(fresh);
   return expected;
}

static void tl_shadow_reset_entry(struct ac_drm_device *dev, uint32_t handle, bool mark_valid)
{
   if (!dev || handle >= RN_SYNC_SHADOW_CAP)
      return;
   struct rn_tl_shadow *tbl = atomic_load_explicit(&dev->tl_shadow, memory_order_acquire);
   if (!tbl)
      return;
   pthread_mutex_lock(&dev->lock);
   struct rn_tl_shadow *e = &tbl[handle];
   const uint64_t v = atomic_load_explicit(&e->ver, memory_order_relaxed);
   atomic_store_explicit(&e->ver, v + 1ull, memory_order_relaxed);
   atomic_thread_fence(memory_order_release);
   e->done_point = 0;
   e->count = 0;
   e->valid = mark_valid ? 1u : 0u;
   atomic_store_explicit(&e->ver, v + 2ull, memory_order_release);
   pthread_mutex_unlock(&dev->lock);
}

static bool tl_shadow_read(const struct ac_drm_device *dev, uint32_t handle, struct rn_tl_shadow *out)
{
   if (!dev || handle >= RN_SYNC_SHADOW_CAP)
      return false;
   const struct rn_tl_shadow *tbl = atomic_load_explicit(&dev->tl_shadow, memory_order_acquire);
   if (!tbl)
      return false;
   const struct rn_tl_shadow *e = &tbl[handle];
   for (unsigned tries = 0; tries < 8u; tries++) {
      const uint64_t v0 = atomic_load_explicit(&e->ver, memory_order_acquire);
      if (v0 & 1ull) {
         rn_cpu_pause();
         continue;
      }
      out->done_point = e->done_point;
      out->count = e->count;
      out->valid = e->valid;
      const uint32_t n = out->count <= RN_TL_SHADOW_SLOTS ? out->count : RN_TL_SHADOW_SLOTS;
      for (uint32_t i = 0; i < n; i++) {
         out->pts[i] = e->pts[i];
         out->seqs[i] = e->seqs[i];
      }
      atomic_thread_fence(memory_order_acquire);
      const uint64_t v1 = atomic_load_explicit(&e->ver, memory_order_relaxed);
      if (v0 == v1)
         return out->valid != 0 && out->count <= RN_TL_SHADOW_SLOTS;
   }
   return false;
}

static void tl_shadow_retire_locked(const struct ac_drm_device *dev, struct rn_tl_shadow *e)
{
   uint32_t retired = 0;
   while (retired < e->count && fence_seq_done(dev, e->seqs[retired])) {
      if (e->pts[retired] > e->done_point)
         e->done_point = e->pts[retired];
      retired++;
   }
   if (retired > 0) {
      const uint32_t rem = e->count - retired;
      for (uint32_t i = 0; i < rem; i++) {
         e->pts[i] = e->pts[retired + i];
         e->seqs[i] = e->seqs[retired + i];
      }
      e->count = rem;
   }
}

static inline void sync_shadow_clear(struct ac_drm_device *dev, uint32_t handle)
{
   if (!dev || handle >= RN_SYNC_SHADOW_CAP)
      return;
   uint64_t cur = atomic_load_explicit(&dev->sync_shadow[handle], memory_order_relaxed);
   for (;;) {
      const uint64_t next = sync_shadow_next_gen(cur);
      if (atomic_compare_exchange_weak_explicit(&dev->sync_shadow[handle], &cur, next,
                                                memory_order_acq_rel, memory_order_relaxed)) {
         tl_shadow_reset_entry(dev, handle, false);
         return;
      }
   }
}

static inline void sync_shadow_init_new(struct ac_drm_device *dev, uint32_t handle, bool signaled)
{
   if (!dev || handle >= RN_SYNC_SHADOW_CAP)
      return;
   tl_shadow_reset_entry(dev, handle, !signaled);
   uint64_t cur = atomic_load_explicit(&dev->sync_shadow[handle], memory_order_relaxed);
   for (;;) {
      const uint64_t next = sync_shadow_next_gen(cur) | (signaled ? RN_SHADOW_SIGNALED : RN_SHADOW_TL_CLEAN);
      if (atomic_compare_exchange_weak_explicit(&dev->sync_shadow[handle], &cur, next,
                                                memory_order_acq_rel, memory_order_relaxed))
         return;
   }
}

static inline uint64_t sync_shadow_invalidate(struct ac_drm_device *dev, uint32_t handle)
{
   if (!dev || handle >= RN_SYNC_SHADOW_CAP)
      return 0ull;
   uint64_t cur = atomic_load_explicit(&dev->sync_shadow[handle], memory_order_relaxed);
   for (;;) {
      const uint64_t next = sync_shadow_next_gen(cur) | (cur & RN_SHADOW_EXPORTED);
      if (atomic_compare_exchange_weak_explicit(&dev->sync_shadow[handle], &cur, next,
                                                memory_order_acq_rel, memory_order_relaxed)) {
         tl_shadow_reset_entry(dev, handle, false);
         return next;
      }
   }
}

/* Begins a timeline update on `handle`: bumps generation and clears active state so concurrent readers
 * fall back to the kernel while the syscall is in flight, while preserving RN_SHADOW_TL_CLEAN / EXPORTED. */
static inline uint64_t sync_shadow_tl_begin(struct ac_drm_device *dev, uint32_t handle)
{
   if (!dev || handle >= RN_SYNC_SHADOW_CAP)
      return 0ull;
   uint64_t cur = atomic_load_explicit(&dev->sync_shadow[handle], memory_order_relaxed);
   for (;;) {
      const uint64_t next = sync_shadow_next_gen(cur) | (cur & (RN_SHADOW_EXPORTED | RN_SHADOW_TL_CLEAN));
      if (atomic_compare_exchange_weak_explicit(&dev->sync_shadow[handle], &cur, next,
                                                memory_order_acq_rel, memory_order_relaxed))
         return next;
   }
}

static void sync_shadow_tl_commit_cpu_if(struct ac_drm_device *dev, uint32_t handle, uint64_t point, uint64_t expected)
{
   if (!dev || handle >= RN_SYNC_SHADOW_CAP || !point ||
       (expected & RN_SHADOW_EXPORTED) || !(expected & RN_SHADOW_TL_CLEAN))
      return;
   struct rn_tl_shadow *tbl = tl_shadow_ensure(dev);
   if (!tbl)
      return;
   pthread_mutex_lock(&dev->lock);
   if (atomic_load_explicit(&dev->sync_shadow[handle], memory_order_acquire) != expected) {
      pthread_mutex_unlock(&dev->lock);
      return;
   }
   struct rn_tl_shadow *e = &tbl[handle];
   const uint64_t v = atomic_load_explicit(&e->ver, memory_order_relaxed);
   atomic_store_explicit(&e->ver, v + 1ull, memory_order_relaxed);
   atomic_thread_fence(memory_order_release);
   if (!e->valid) {
      e->done_point = 0;
      e->count = 0;
      e->valid = 1u;
   }
   tl_shadow_retire_locked(dev, e);
   if (point > e->done_point) {
      e->done_point = point;
      uint32_t drop = 0;
      while (drop < e->count && e->pts[drop] <= point)
         drop++;
      if (drop > 0) {
         const uint32_t rem = e->count - drop;
         for (uint32_t i = 0; i < rem; i++) {
            e->pts[i] = e->pts[drop + i];
            e->seqs[i] = e->seqs[drop + i];
         }
         e->count = rem;
      }
   }
   atomic_store_explicit(&e->ver, v + 2ull, memory_order_release);
   const uint64_t next = sync_shadow_next_gen(expected) | RN_SHADOW_TL_CLEAN | RN_SHADOW_TIMELINE;
   (void)atomic_compare_exchange_strong_explicit(&dev->sync_shadow[handle], &expected, next,
                                                 memory_order_acq_rel, memory_order_relaxed);
   pthread_mutex_unlock(&dev->lock);
}

static void sync_shadow_tl_commit_seq_locked(struct ac_drm_device *dev, struct rn_tl_shadow *e,
                                            uint32_t handle, uint64_t point, uint32_t seq, uint64_t expected)
{
   if (atomic_load_explicit(&dev->sync_shadow[handle], memory_order_acquire) != expected)
      return;
   const uint64_t v = atomic_load_explicit(&e->ver, memory_order_relaxed);
   atomic_store_explicit(&e->ver, v + 1ull, memory_order_relaxed);
   atomic_thread_fence(memory_order_release);
   if (!e->valid) {
      e->done_point = 0;
      e->count = 0;
      e->valid = 1u;
   }
   tl_shadow_retire_locked(dev, e);
   const bool monotonic = point > e->done_point && (e->count == 0 || point > e->pts[e->count - 1u]);
   if (monotonic && e->count < RN_TL_SHADOW_SLOTS) {
      e->pts[e->count] = point;
      e->seqs[e->count] = seq;
      e->count++;
      atomic_store_explicit(&e->ver, v + 2ull, memory_order_release);
      const uint64_t next = sync_shadow_next_gen(expected) | RN_SHADOW_TL_CLEAN | RN_SHADOW_TIMELINE;
      (void)atomic_compare_exchange_strong_explicit(&dev->sync_shadow[handle], &expected, next,
                                                    memory_order_acq_rel, memory_order_relaxed);
   } else {
      /* Non-monotonic point or >8 concurrent in-flight points: drop timeline shadow until destroyed. */
      e->done_point = 0;
      e->count = 0;
      e->valid = 0u;
      atomic_store_explicit(&e->ver, v + 2ull, memory_order_release);
      const uint64_t next = sync_shadow_next_gen(expected);
      (void)atomic_compare_exchange_strong_explicit(&dev->sync_shadow[handle], &expected, next,
                                                    memory_order_acq_rel, memory_order_relaxed);
   }
}

static inline void sync_shadow_mark_exported(struct ac_drm_device *dev, uint32_t handle)
{
   if (!dev || handle >= RN_SYNC_SHADOW_CAP)
      return;
   uint64_t cur = atomic_load_explicit(&dev->sync_shadow[handle], memory_order_relaxed);
   for (;;) {
      const uint64_t next = sync_shadow_next_gen(cur) | RN_SHADOW_EXPORTED;
      if (atomic_compare_exchange_weak_explicit(&dev->sync_shadow[handle], &cur, next,
                                                memory_order_acq_rel, memory_order_relaxed)) {
         tl_shadow_reset_entry(dev, handle, false);
         return;
      }
   }
}

static inline void sync_shadow_set_signaled_if(struct ac_drm_device *dev, uint32_t handle, uint64_t expected)
{
   if (!dev || handle >= RN_SYNC_SHADOW_CAP || (expected & RN_SHADOW_EXPORTED))
      return;
   const uint64_t next = sync_shadow_next_gen(expected) | RN_SHADOW_SIGNALED;
   (void)atomic_compare_exchange_strong_explicit(&dev->sync_shadow[handle], &expected, next,
                                                 memory_order_acq_rel, memory_order_relaxed);
}

static inline void sync_shadow_bind_seq_if(struct ac_drm_device *dev, uint32_t handle, uint32_t seq, uint64_t expected)
{
   if (!dev || handle >= RN_SYNC_SHADOW_CAP || !seq || (expected & RN_SHADOW_EXPORTED))
      return;
   const uint64_t next = sync_shadow_next_gen(expected) | RN_SHADOW_BOUND_SEQ | (uint64_t)seq;
   (void)atomic_compare_exchange_strong_explicit(&dev->sync_shadow[handle], &expected, next,
                                                 memory_order_acq_rel, memory_order_relaxed);
}

static inline bool sync_shadow_is_exported(struct ac_drm_device *dev, uint32_t handle)
{
   if (!dev || handle >= RN_SYNC_SHADOW_CAP)
      return true;
   return (atomic_load_explicit(&dev->sync_shadow[handle], memory_order_acquire) & RN_SHADOW_EXPORTED) != 0;
}

static bool sync_shadow_eval_one(const struct ac_drm_device *dev, uint32_t h, uint64_t req_pt, bool *is_done)
{
   if (h >= RN_SYNC_SHADOW_CAP)
      return false;
   const uint64_t v = atomic_load_explicit(&dev->sync_shadow[h], memory_order_acquire);
   const uint64_t st = v & RN_SHADOW_STATE_MASK;
   if ((v & RN_SHADOW_EXPORTED) || st == 0)
      return false;
   if (req_pt == 0) {
      if (st == RN_SHADOW_SIGNALED) {
         *is_done = true;
         return true;
      }
      if (st == RN_SHADOW_BOUND_SEQ) {
         *is_done = fence_seq_done(dev, (uint32_t)v);
         return true;
      }
      return false;
   }
   if (st != RN_SHADOW_TIMELINE)
      return false;
   struct rn_tl_shadow snap;
   if (!tl_shadow_read(dev, h, &snap))
      return false;
   if (atomic_load_explicit(&dev->sync_shadow[h], memory_order_acquire) != v)
      return false;
   if (req_pt <= snap.done_point) {
      *is_done = true;
      return true;
   }
   const uint64_t max_pt = snap.count ? snap.pts[snap.count - 1u] : snap.done_point;
   if (req_pt > max_pt)
      return false;
   for (uint32_t k = 0; k < snap.count; k++) {
      if (!fence_seq_done(dev, snap.seqs[k])) {
         *is_done = false;
         return true;
      }
      if (req_pt <= snap.pts[k]) {
         *is_done = true;
         return true;
      }
   }
   *is_done = false;
   return true;
}

static int call(struct ac_drm_device *dev, uint32_t selector, const void *in, size_t in_size, void *out, size_t out_size)
{
   size_t n = out_size;
   kern_return_t kr = IOConnectCallStructMethod(dev->conn, selector, in, in_size, out, out ? &n : NULL);
   const int result = kr == KERN_SUCCESS && n != out_size ? -EPROTO : errno_of(kr);
   if (result != 0 && (bridge_debug_enabled() ||
       (sync_trace_enabled() && (selector == RN_UC_SUBMIT || selector == RN_UC_WAIT_SEQ ||
                                (selector == RN_UC_SYNCOBJ_WAIT && kr != kIOReturnTimeout)))))
      fprintf(stderr, "rn-bridge: pid=%d vmid=%u mono_ns=%" PRIu64 " selector %u returned 0x%x (errno %d, reply %zu/%zu bytes)\n",
              getpid(), dev->info.vmid, now_ns(), selector, kr, result, n, out_size);
   if ((selector == RN_UC_VA_MAP || selector == RN_UC_VA_UNMAP) && sync_trace_enabled()) {
      const struct rn_uc_va_map *map = in;
      const struct rn_uc_va_unmap *unmap = in;
      const bool mapped = selector == RN_UC_VA_MAP;
      fprintf(stderr, "rn_bridge stage=%s pid=%d vmid=%u mono_ns=%" PRIu64
              " va=0x%" PRIx64 " bytes=%" PRIu64 " bo=%u flags=0x%x result=%d\n",
              mapped ? "va_map" : "va_unmap", getpid(), dev->info.vmid, now_ns(),
              mapped ? map->va : unmap->va, mapped ? map->size : unmap->size,
              mapped ? map->handle : 0, mapped ? map->flags : 0u, result);
   }
   return result;
}

/* ---------------------------------------------------------------------------------------------------------------------------------------------- token fds */

/* macOS has no dma-buf, syncobj or sync-file fds. The stand-in for all three is a token fd: one end of an AF_UNIX socket pair that carries a fixed-size
 * record naming the shared object. The record is read with MSG_PEEK, so the fd stays valid for any number of imports and dup()s; the bridge never
 * consumes or closes it (the Vulkan runtime owns closing). The payload is the kext's token (a buffer or a syncobj) or fence reference (a sync file). */
struct rn_token_record {
   char magic[4];                                             /* "RNXH" */
   uint32_t version;                                          /* 1 */
   uint32_t kind;
   uint32_t pad;
   uint8_t payload[32];
};
_Static_assert(sizeof(struct rn_token_record) == 48, "the token record is one fixed 48-byte write");

enum {
   RN_TOKEN_BUF = 1,                                          /* rn_uc_share_token of a buffer */
   RN_TOKEN_SYNCOBJ = 2,                                      /* rn_uc_share_token of a syncobj */
   RN_TOKEN_SYNCFILE = 3,                                     /* rn_uc_fence_ref */
};

/* Makes a token fd for `kind`/`payload`: the returned descriptor is the reading end of a fresh socket pair, the writing end is closed. Negative errno on failure. */
static int token_fd_make(uint32_t kind, const void *payload, size_t n)
{
   int sv[2];
   if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) != 0)
      return -errno;
   for (unsigned i = 0; i < 2; i++) {
      int fl = fcntl(sv[i], F_GETFD, 0);
      if (fl < 0 || fcntl(sv[i], F_SETFD, fl | FD_CLOEXEC) != 0) {
         int e = errno;
         close(sv[0]);
         close(sv[1]);
         return -e;
      }
   }
   struct rn_token_record rec;
   memset(&rec, 0, sizeof(rec));
   memcpy(rec.magic, "RNXH", 4);
   rec.version = 1;
   rec.kind = kind;
   if (n > sizeof(rec.payload))
      n = sizeof(rec.payload);
   memcpy(rec.payload, payload, n);
   size_t done = 0;
   int werr = 0;
   while (done < sizeof(rec)) {
      ssize_t w = write(sv[1], (const char *)&rec + done, sizeof(rec) - done);
      if (w <= 0) { werr = errno; break; }
      done += (size_t)w;
   }
   const int keep = sv[0];
   close(sv[1]);
   if (werr || done != sizeof(rec)) {
      close(keep);
      return werr ? -werr : -EIO;
   }
   return keep;
}

/* Reads the record a token fd carries without consuming it: exactly one 48-byte record with the right magic, version and kind, else -EINVAL. A pipe,
 * a regular file or a closed descriptor all fail the recv and land here too. */
static int token_fd_read(int fd, uint32_t kind, void *payload, size_t n)
{
   struct rn_token_record rec;
   ssize_t r = recv(fd, &rec, sizeof(rec), MSG_PEEK | MSG_DONTWAIT);
   if (r != (ssize_t)sizeof(rec))
      return -EINVAL;
   if (memcmp(rec.magic, "RNXH", 4) != 0 || rec.version != 1 || rec.kind != kind)
      return -EINVAL;
   if (n > sizeof(rec.payload))
      n = sizeof(rec.payload);
   memcpy(payload, rec.payload, n);
   return 0;
}

/* ---------------------------------------------------------------------------------------------------------------------------------------------- virtual addresses */

/* The kernel does not hand out addresses (the user does, DRM_AMDGPU_GEM_VA maps at an address given), libdrm keeps a manager per range in user space. Same here: a sorted list of free segments. */
static void vamgr_init(struct vamgr *m, uint64_t start, uint64_t end)
{
   m->start = start;
   m->end = end;
   m->n = 1;
   m->cap = 16;
   m->free_list = calloc(m->cap, sizeof(*m->free_list));
   m->free_list[0].base = start;
   m->free_list[0].size = end - start;
}

static int vamgr_alloc(struct vamgr *m, uint64_t size, uint64_t align, uint64_t required, uint64_t *out)
{
   if (align == 0)
      align = 1;
   for (uint32_t i = 0; i < m->n; i++) {
      struct vamgr_seg *s = &m->free_list[i];
      uint64_t base = required ? required : (s->base + align - 1) / align * align;
      if (base < s->base || base + size > s->base + s->size || base + size < base)
         continue;
      uint64_t head = base - s->base, tail = s->base + s->size - (base + size);
      if (head && tail) {                                      /* split: the tail becomes a new segment */
         if (m->n == m->cap) {
            m->cap *= 2;
            m->free_list = realloc(m->free_list, m->cap * sizeof(*m->free_list));
            s = &m->free_list[i];
         }
         memmove(&m->free_list[i + 2], &m->free_list[i + 1], (m->n - i - 1) * sizeof(*m->free_list));
         m->free_list[i + 1].base = base + size;
         m->free_list[i + 1].size = tail;
         s->size = head;
         m->n++;
      } else if (head) {
         s->size = head;
      } else if (tail) {
         s->base = base + size;
         s->size = tail;
      } else {
         memmove(s, s + 1, (m->n - i - 1) * sizeof(*s));
         m->n--;
      }
      *out = base;
      return 0;
   }
   return -ENOMEM;
}

static void vamgr_free(struct vamgr *m, uint64_t base, uint64_t size)
{
   uint32_t i = 0;
   while (i < m->n && m->free_list[i].base < base)
      i++;
   int merge_prev = i > 0 && m->free_list[i - 1].base + m->free_list[i - 1].size == base;
   int merge_next = i < m->n && base + size == m->free_list[i].base;
   if (merge_prev && merge_next) {
      m->free_list[i - 1].size += size + m->free_list[i].size;
      memmove(&m->free_list[i], &m->free_list[i + 1], (m->n - i - 1) * sizeof(*m->free_list));
      m->n--;
   } else if (merge_prev) {
      m->free_list[i - 1].size += size;
   } else if (merge_next) {
      m->free_list[i].base = base;
      m->free_list[i].size += size;
   } else {
      if (m->n == m->cap) {
         m->cap *= 2;
         m->free_list = realloc(m->free_list, m->cap * sizeof(*m->free_list));
      }
      memmove(&m->free_list[i + 1], &m->free_list[i], (m->n - i) * sizeof(*m->free_list));
      m->free_list[i].base = base;
      m->free_list[i].size = size;
      m->n++;
   }
}

/* ---------------------------------------------------------------------------------------------------------------------------------------------- sync provider */

#define PROVIDER_DEV(p) ((struct ac_drm_device *)((char *)(p) - offsetof(struct ac_drm_device, sync)))

/* DRM's syncobj wait takes an absolute CLOCK_MONOTONIC deadline in nanoseconds; the kext takes a relative timeout of at most 10 s. A longer wait is a loop of slices. */
static int syncobj_wait_chunk(struct ac_drm_device *dev, uint32_t *handles, const uint64_t *points, unsigned n, int64_t deadline_ns, unsigned flags,
                              uint32_t *first_signaled);

/* The kext takes RN_UC_SYNC_MAX objects per wait; a video decode job with many reference pictures waits for more. A wait for all of them is
 * done chunk by chunk; a wait for any of them polls the chunks in turn. */
static int syncobj_wait_points(struct ac_drm_device *dev, uint32_t *handles, const uint64_t *points, unsigned n, int64_t deadline_ns, unsigned flags,
                               uint32_t *first_signaled)
{
   if (n <= RN_UC_SYNC_MAX)
      return syncobj_wait_chunk(dev, handles, points, n, deadline_ns, flags, first_signaled);
   if (flags & RN_UC_SYNCOBJ_WAIT_ALL) {
      for (unsigned done = 0; done < n; done += RN_UC_SYNC_MAX) {
         unsigned c = n - done < RN_UC_SYNC_MAX ? n - done : RN_UC_SYNC_MAX;
         int r = syncobj_wait_chunk(dev, handles + done, points ? points + done : NULL, c, deadline_ns, flags, NULL);
         if (r)
            return r;
      }
      if (first_signaled)
         *first_signaled = 0;
      return 0;
   }
   for (;;) {
      for (unsigned done = 0; done < n; done += RN_UC_SYNC_MAX) {
         unsigned c = n - done < RN_UC_SYNC_MAX ? n - done : RN_UC_SYNC_MAX;
         int64_t slice = (int64_t)now_ns() + 1000000;
         uint32_t first = 0;
         int r = syncobj_wait_chunk(dev, handles + done, points ? points + done : NULL, c, slice < deadline_ns ? slice : deadline_ns, flags, &first);
         if (r == 0) {
            if (first_signaled)
               *first_signaled = done + first;
            return 0;
         }
         if (r != -ETIME)
            return r;
      }
      if ((int64_t)now_ns() >= deadline_ns)
         return -ETIME;
   }
}

static int syncobj_wait_chunk(struct ac_drm_device *dev, uint32_t *handles, const uint64_t *points, unsigned n, int64_t deadline_ns, unsigned flags,
                              uint32_t *first_signaled)
{
   if (n == 0 || n > RN_UC_SYNC_MAX)
      return -EINVAL;
   const bool trace = sync_trace_enabled();
   /* Zero-syscall fast path for local binary and timeline syncobjs backed by the read-only hardware fence page. */
   if (!trace && dev->fence_page && !(flags & RN_UC_SYNCOBJ_WAIT_AVAILABLE)) {
      const bool wait_all = (flags & RN_UC_SYNCOBJ_WAIT_ALL) != 0;
      bool all_tracked = true;
      unsigned n_done = 0;
      uint32_t first_done = UINT32_MAX;
      for (unsigned i = 0; i < n; i++) {
         bool done = false;
         if (!sync_shadow_eval_one(dev, handles[i], points ? points[i] : 0ull, &done)) {
            all_tracked = false;
            break;
         }
         if (done) {
            n_done++;
            if (first_done == UINT32_MAX)
               first_done = i;
         }
      }
      if (all_tracked && (wait_all ? (n_done == n) : (n_done > 0))) {
         if (first_signaled)
            *first_signaled = first_done;
         return 0;
      }
      if (all_tracked) {
         if (deadline_ns <= 0)
            return -ETIME;
         const uint64_t start = now_ns();
         if ((int64_t)start >= deadline_ns)
            return -ETIME;
         const uint64_t spin_budget = bridge_user_spin_ns;
         if (spin_budget) {
            const uint64_t rem = (uint64_t)deadline_ns - start;
            const uint64_t spin_until = start + (rem < spin_budget ? rem : spin_budget);
            bool fell_back = false;
            for (;;) {
               for (unsigned iter = 0; iter < 32; iter++) {
                  rn_cpu_pause();
                  n_done = 0;
                  first_done = UINT32_MAX;
                  for (unsigned i = 0; i < n; i++) {
                     bool done = false;
                     if (!sync_shadow_eval_one(dev, handles[i], points ? points[i] : 0ull, &done)) {
                        fell_back = true;
                        break;
                     }
                     if (done) {
                        n_done++;
                        if (first_done == UINT32_MAX)
                           first_done = i;
                     }
                  }
                  if (fell_back)
                     break;
                  if (wait_all ? (n_done == n) : (n_done > 0)) {
                     if (first_signaled)
                        *first_signaled = first_done;
                     return 0;
                  }
               }
               if (fell_back)
                  break;
               const uint64_t cur = now_ns();
               if (cur >= spin_until) {
                  if ((int64_t)cur >= deadline_ns)
                     return -ETIME;
                  break;
               }
            }
         }
      }
   }
   struct rn_uc_syncobj_wait in;
   struct rn_uc_syncobj_wait_result out;
   for (;;) {
      int64_t now = (int64_t)now_ns();
      int64_t rel = deadline_ns > now ? deadline_ns - now : 0;
      if (rel > (int64_t)RN_WAIT_SLICE_MS * 1000000)
         rel = (int64_t)RN_WAIT_SLICE_MS * 1000000;
      memset(&in, 0, sizeof(in));
      in.timeout_nsec = rel;
      in.count = n;
      in.flags = flags & (RN_UC_SYNCOBJ_WAIT_ALL | RN_UC_SYNCOBJ_WAIT_FOR_SUBMIT | RN_UC_SYNCOBJ_WAIT_AVAILABLE);
      for (unsigned i = 0; i < n; i++) {
         in.handles[i] = handles[i];
         in.points[i] = points ? points[i] : 0;
      }
      const uint64_t ticket = trace ? atomic_fetch_add_explicit(&trace_wait_id, 1, memory_order_relaxed) + 1 : 0;
      if (trace) {
         for (unsigned i = 0; i < n; i++)
            fprintf(stderr, "rn_bridge stage=wait_begin pid=%d vmid=%u mono_ns=%" PRIu64
                    " wait=%" PRIu64 " index=%u count=%u handle=%u point=%" PRIu64 " flags=%u timeout_ns=%" PRId64 "\n",
                    getpid(), dev->info.vmid, now_ns(), ticket, i, n, handles[i], points ? points[i] : 0, in.flags, rel);
      }
      int r = call(dev, RN_UC_SYNCOBJ_WAIT, &in, sizeof(in), &out, sizeof(out));
      if (trace)
         fprintf(stderr, "rn_bridge stage=wait_end pid=%d vmid=%u mono_ns=%" PRIu64 " wait=%" PRIu64 " result=%d first=%u\n",
                 getpid(), dev->info.vmid, now_ns(), ticket, r, r ? UINT32_MAX : out.first_signaled);
      if (r == 0) {
         if (first_signaled)
            *first_signaled = out.first_signaled;
         return 0;
      }
      if (r != -ETIME)
         return r;
      if ((int64_t)now_ns() >= deadline_ns)
         return -ETIME;
   }
}

static int sp_create(struct util_sync_provider *p, uint32_t flags, uint32_t *handle)
{
   struct ac_drm_device *dev = PROVIDER_DEV(p);
   struct rn_uc_syncobj_create in = {flags & RN_UC_SYNCOBJ_CREATE_SIGNALED, 0};
   struct rn_uc_syncobj_create_result out;
   int r = call(dev, RN_UC_SYNCOBJ_CREATE, &in, sizeof(in), &out, sizeof(out));
   if (r == 0) {
      *handle = out.handle;
      sync_shadow_init_new(dev, out.handle, (flags & RN_UC_SYNCOBJ_CREATE_SIGNALED) != 0);
   }
   return r;
}

static void track_sync_submitted_locked(struct ac_drm_device *dev, uint32_t handle, uint64_t point)
{
   if (!handle || !point)
      return;
   if (handle <= RN_SYNC_SUBMITTED_CAP) {
      uint64_t *submitted = &dev->submitted_points[handle - 1];
      if (point > *submitted)
         *submitted = point;
      return;
   }
   for (uint32_t i = 0; i < dev->nsubmitted_syncs; i++) {
      if (dev->submitted_syncs[i].handle == handle) {
         if (point > dev->submitted_syncs[i].point)
            dev->submitted_syncs[i].point = point;
         return;
      }
   }
   if (dev->nsubmitted_syncs == dev->submitted_syncs_cap) {
      uint32_t next_cap = dev->submitted_syncs_cap ? dev->submitted_syncs_cap * 2u : 64u;
      struct rn_sync_submitted *next = realloc(dev->submitted_syncs, next_cap * sizeof(*next));
      if (next) {
         dev->submitted_syncs = next;
         dev->submitted_syncs_cap = next_cap;
      }
   }
   if (dev->nsubmitted_syncs < dev->submitted_syncs_cap) {
      dev->submitted_syncs[dev->nsubmitted_syncs].handle = handle;
      dev->submitted_syncs[dev->nsubmitted_syncs].point = point;
      dev->nsubmitted_syncs++;
   }
}

static void track_sync_submitted(struct ac_drm_device *dev, uint32_t handle, uint64_t point)
{
   if (!dev || !handle || !point)
      return;
   pthread_mutex_lock(&dev->lock);
   track_sync_submitted_locked(dev, handle, point);
   pthread_mutex_unlock(&dev->lock);
}

static void untrack_sync_submitted(struct ac_drm_device *dev, uint32_t handle)
{
   if (!dev || !handle)
      return;
   pthread_mutex_lock(&dev->lock);
   if (handle <= RN_SYNC_SUBMITTED_CAP) {
      dev->submitted_points[handle - 1] = 0;
   } else {
      for (uint32_t i = 0; i < dev->nsubmitted_syncs; i++) {
         if (dev->submitted_syncs[i].handle == handle) {
            dev->submitted_syncs[i] = dev->submitted_syncs[--dev->nsubmitted_syncs];
            break;
         }
      }
   }
   pthread_mutex_unlock(&dev->lock);
}

static uint64_t lookup_sync_submitted_locked(const struct ac_drm_device *dev, uint32_t handle)
{
   if (!handle)
      return 0;
   if (handle <= RN_SYNC_SUBMITTED_CAP)
      return dev->submitted_points[handle - 1];
   for (uint32_t i = 0; i < dev->nsubmitted_syncs; i++) {
      if (dev->submitted_syncs[i].handle == handle)
         return dev->submitted_syncs[i].point;
   }
   return 0;
}

static int sp_destroy(struct util_sync_provider *p, uint32_t handle)
{
   struct ac_drm_device *dev = PROVIDER_DEV(p);
   untrack_sync_submitted(dev, handle);
   (void)sync_shadow_invalidate(dev, handle);
   struct rn_uc_syncobj_destroy in = {handle, 0};
   int r = call(dev, RN_UC_SYNCOBJ_DESTROY, &in, sizeof(in), NULL, 0);
   if (r == 0)
      sync_shadow_clear(dev, handle);
   return r;
}

static int sync_provider_result(int result);

static int syncobj_export_fd(struct ac_drm_device *dev, uint32_t handle, int *out_fd)
{
   if (!dev || !out_fd)
      return -EINVAL;
   if (!(dev->caps & RN_CAP_SHARE))
      return -ENOSYS;
   sync_shadow_mark_exported(dev, handle);
   struct rn_uc_syncobj_destroy in = {handle, 0};
   struct rn_uc_share_token tok;
   int r = call(dev, RN_UC_SYNCOBJ_EXPORT, &in, sizeof(in), &tok, sizeof(tok));
   if (r)
      return r;
   int fd = token_fd_make(RN_TOKEN_SYNCOBJ, &tok, sizeof(tok));
   if (fd < 0)
      return fd;
   *out_fd = fd;
   return 0;
}

static int sp_handle_to_fd(struct util_sync_provider *p, uint32_t handle, int *fd)
{
   return sync_provider_result(syncobj_export_fd(PROVIDER_DEV(p), handle, fd));
}

static int sp_fd_to_handle(struct util_sync_provider *p, int fd, uint32_t *handle)
{
   return sync_provider_result(ac_drm_cs_import_syncobj(PROVIDER_DEV(p), fd, handle));
}

static int sp_import_sync_file(struct util_sync_provider *p, uint32_t handle, int fd)
{
   return sync_provider_result(ac_drm_cs_syncobj_import_sync_file(PROVIDER_DEV(p), handle, fd));
}

static int sp_export_sync_file(struct util_sync_provider *p, uint32_t handle, int *fd)
{
   return sync_provider_result(ac_drm_cs_syncobj_export_sync_file(PROVIDER_DEV(p), handle, fd));
}

/* Vulkan's DRM syncobj code uses errno to recognize ETIME, following
 * drmSyncobjWait. The native ac_drm_* wrappers still return negative errno. */
static int sync_provider_result(int result)
{
   if (result == 0)
      return 0;
   errno = -result;
   return -1;
}

static int sp_wait(struct util_sync_provider *p, uint32_t *handles, unsigned n, int64_t timeout_nsec, unsigned flags, uint32_t *first)
{
   return sync_provider_result(syncobj_wait_points(PROVIDER_DEV(p), handles, NULL, n, timeout_nsec, flags, first));
}

static int sp_timeline_wait(struct util_sync_provider *p, uint32_t *handles, uint64_t *points, unsigned n, int64_t timeout_nsec, unsigned flags,
                            uint32_t *first)
{
   return sync_provider_result(syncobj_wait_points(PROVIDER_DEV(p), handles, points, n, timeout_nsec, flags, first));
}

static int sp_array(struct ac_drm_device *dev, uint32_t selector, const uint32_t *handles, const uint64_t *points, uint32_t count)
{
   for (uint32_t done = 0; done < count; done += RN_UC_SYNC_MAX) {
      struct rn_uc_syncobj_array in;
      uint32_t n = count - done < RN_UC_SYNC_MAX ? count - done : RN_UC_SYNC_MAX;
      memset(&in, 0, sizeof(in));
      in.count = n;
      for (uint32_t i = 0; i < n; i++) {
         in.handles[i] = handles[done + i];
         in.points[i] = points ? points[done + i] : 0;
      }
      int r = call(dev, selector, &in, sizeof(in), NULL, 0);
      if (r)
         return r;
   }
   return 0;
}

static int sp_reset(struct util_sync_provider *p, const uint32_t *handles, uint32_t count)
{
   struct ac_drm_device *dev = PROVIDER_DEV(p);
   for (uint32_t i = 0; i < count; i++) {
      untrack_sync_submitted(dev, handles[i]);
      sync_shadow_invalidate(dev, handles[i]);
   }
   return sp_array(dev, RN_UC_SYNCOBJ_RESET, handles, NULL, count);
}
static int sp_signal(struct util_sync_provider *p, const uint32_t *handles, uint32_t count)
{
   struct ac_drm_device *dev = PROVIDER_DEV(p);
   for (uint32_t done = 0; done < count; done += RN_UC_SYNC_MAX) {
      uint32_t n = count - done < RN_UC_SYNC_MAX ? count - done : RN_UC_SYNC_MAX;
      uint64_t expected[RN_UC_SYNC_MAX];
      for (uint32_t i = 0; i < n; i++)
         expected[i] = sync_shadow_invalidate(dev, handles[done + i]);
      int r = sp_array(dev, RN_UC_SYNCOBJ_SIGNAL, handles + done, NULL, n);
      if (r)
         return r;
      for (uint32_t i = 0; i < n; i++)
         sync_shadow_set_signaled_if(dev, handles[done + i], expected[i]);
   }
   return 0;
}
static int sp_timeline_signal(struct util_sync_provider *p, const uint32_t *handles, uint64_t *points, uint32_t count)
{
   struct ac_drm_device *dev = PROVIDER_DEV(p);
   for (uint32_t done = 0; done < count; done += RN_UC_SYNC_MAX) {
      uint32_t n = count - done < RN_UC_SYNC_MAX ? count - done : RN_UC_SYNC_MAX;
      uint64_t expected[RN_UC_SYNC_MAX];
      for (uint32_t i = 0; i < n; i++) {
         const uint64_t pt = points ? points[done + i] : 0ull;
         expected[i] = pt ? sync_shadow_tl_begin(dev, handles[done + i])
                          : sync_shadow_invalidate(dev, handles[done + i]);
      }
      int r = sp_array(dev, RN_UC_SYNCOBJ_SIGNAL, handles + done, points ? points + done : NULL, n);
      if (r) {
         for (uint32_t i = 0; i < n; i++)
            sync_shadow_invalidate(dev, handles[done + i]);
         return r;
      }
      for (uint32_t i = 0; i < n; i++) {
         const uint64_t pt = points ? points[done + i] : 0ull;
         track_sync_submitted(dev, handles[done + i], pt);
         if (pt)
            sync_shadow_tl_commit_cpu_if(dev, handles[done + i], pt, expected[i]);
         else
            sync_shadow_set_signaled_if(dev, handles[done + i], expected[i]);
      }
   }
   return 0;
}

static int sp_query(struct util_sync_provider *p, uint32_t *handles, uint64_t *points, uint32_t count, uint32_t flags)
{
   /* Bypass the shadow cache when query flags are set (e.g. DRM_SYNCOBJ_QUERY_FLAGS_LAST_SUBMITTED). */
   struct ac_drm_device *dev = PROVIDER_DEV(p);
   const bool want_submitted = (flags & DRM_SYNCOBJ_QUERY_FLAGS_LAST_SUBMITTED) != 0;
   if (flags == 0 && count > 0 && dev->fence_page && !sync_trace_enabled()) {
      bool all_tracked = true;
      for (uint32_t i = 0; i < count; i++) {
         const uint32_t h = handles[i];
         const uint64_t v = h < RN_SYNC_SHADOW_CAP
            ? atomic_load_explicit(&dev->sync_shadow[h], memory_order_acquire) : 0ull;
         const uint64_t st = v & RN_SHADOW_STATE_MASK;
         if ((v & RN_SHADOW_EXPORTED) || st == 0) {
            all_tracked = false;
            break;
         }
         if (st == RN_SHADOW_TIMELINE) {
            struct rn_tl_shadow snap;
            if (!tl_shadow_read(dev, h, &snap) ||
                atomic_load_explicit(&dev->sync_shadow[h], memory_order_acquire) != v) {
               all_tracked = false;
               break;
            }
            uint64_t cur_pt = snap.done_point;
            for (uint32_t k = 0; k < snap.count; k++) {
               if (!fence_seq_done(dev, snap.seqs[k]))
                  break;
               cur_pt = snap.pts[k];
            }
            points[i] = cur_pt;
         } else {
            /* Purely binary syncobjs have timeline value 0 (matching kernel RN_UC_SYNCOBJ_QUERY and Linux drm_syncobj_query_ioctl). */
            points[i] = 0ull;
         }
      }
      if (all_tracked)
         return 0;
   }
   for (uint32_t done = 0; done < count; done += RN_UC_SYNC_MAX) {
      struct rn_uc_syncobj_array in, out;
      uint32_t n = count - done < RN_UC_SYNC_MAX ? count - done : RN_UC_SYNC_MAX;
      memset(&in, 0, sizeof(in));
      in.count = n;
      in.flags = flags;
      for (uint32_t i = 0; i < n; i++)
         in.handles[i] = handles[done + i];
      int r = call(dev, RN_UC_SYNCOBJ_QUERY, &in, sizeof(in), &out, sizeof(out));
      if (r)
         return r;
      if (want_submitted) {
         pthread_mutex_lock(&dev->lock);
         for (uint32_t i = 0; i < n; i++) {
            uint64_t sub_pt = lookup_sync_submitted_locked(dev, in.handles[i]);
            if (sub_pt > out.points[i])
               out.points[i] = sub_pt;
         }
         pthread_mutex_unlock(&dev->lock);
      }
      memcpy(points + done, out.points, n * sizeof(out.points[0]));
   }
   return 0;
}

static int sp_transfer(struct util_sync_provider *p, uint32_t dst, uint64_t dst_point, uint32_t src, uint64_t src_point, uint32_t flags)
{
   struct ac_drm_device *dev = PROVIDER_DEV(p);
   sync_shadow_invalidate(dev, dst);
   struct rn_uc_syncobj_transfer in = {src, dst, src_point, dst_point, flags, 0};
   return call(dev, RN_UC_SYNCOBJ_TRANSFER, &in, sizeof(in), NULL, 0);
}

static void dev_release(struct ac_drm_device *dev);

static void sp_finalize(struct util_sync_provider *p) { dev_release(PROVIDER_DEV(p)); }

/* vk_device owns a clone and finalizes it after the winsys is gone, so a clone is a reference to the same device */
static struct util_sync_provider *sp_clone(struct util_sync_provider *p)
{
   struct ac_drm_device *dev = PROVIDER_DEV(p);
   __atomic_add_fetch(&dev->refs, 1, __ATOMIC_RELAXED);
   return &dev->sync;
}

/* ---------------------------------------------------------------------------------------------------------------------------------------------- device */

static int read_client_info(struct ac_drm_device *dev)
{
   const struct rn_uc_info_request request = {RN_INFO_SCANOUT_THIRD_SLOT};
   int r = call(dev, RN_UC_INFO, &request, sizeof(request), &dev->info, sizeof(dev->info));
   if (r == -EINVAL || r == -EOPNOTSUPP)
      r = call(dev, RN_UC_INFO, NULL, 0, &dev->info, sizeof(dev->info));
   if (r == 0 && dev->info.version != RN_UAPI_VERSION)
      return -EPROTO;
   return r;
}

static int read_client_caps(struct ac_drm_device *dev)
{
   struct rn_uc_caps caps = {0};
   const int r = call(dev, RN_UC_CAPS, NULL, 0, &caps, sizeof(caps));
   if (r == 0) {
      dev->caps = caps.caps;
      return 0;
   }
   /* Early v15 kernels predate this selector and return BadArgument for an
    * unknown method. This request is always issued with the fixed ABI shape. */
   if (r == -EOPNOTSUPP || r == -EINVAL) {
      dev->caps = 0;
      return 0;
   }
   return r;
}

static int info_query(struct ac_drm_device *dev, unsigned id, unsigned size, void *value, const struct drm_amdgpu_info *extra)
{
   struct drm_amdgpu_info req;
   if (extra)
      req = *extra;
   else
      memset(&req, 0, sizeof(req));
   req.return_pointer = 0;                                    /* the answer comes back in the output structure, not through a pointer */
   req.return_size = size;
   req.query = id;
   if (size == 0 || size > 4096)
      return -EINVAL;
   return call(dev, RN_UC_INFO_QUERY, &req, sizeof(req), value, size);
}

static void card_location(io_service_t svc, uint16_t *domain, uint8_t *bus, uint8_t *device, uint8_t *function);

int ac_drm_device_initialize(int fd, bool is_virtio, uint32_t *major_version, uint32_t *minor_version, ac_drm_device **device_handle)
{
   (void)fd;
   (void)is_virtio;
   io_service_t svc = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("RedNaviProbe"));
   struct ac_drm_device *dev = calloc(1, sizeof(*dev));
   if (!dev) {
      if (svc) IOObjectRelease(svc);
      return -ENOMEM;
   }
   kern_return_t kr = KERN_FAILURE;
   if (svc) {
      kr = IOServiceOpen(svc, mach_task_self(), 0, &dev->conn);
      card_location(svc, &dev->pci_domain, &dev->pci_bus, &dev->pci_device, &dev->pci_function);
      IOObjectRelease(svc);
   }
   if (kr != KERN_SUCCESS) {
      /* Sandboxed GPU processes (Chrome, App Sandbox) allow (iokit-connection "IOAccelerator")
       * on RedNaviAccel2 but deny direct IOServiceOpen on RedNaviProbe; retry via the bridge type. */
      io_service_t accel = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("RedNaviAccel2"));
      if (accel) {
         kr = IOServiceOpen(accel, mach_task_self(), RN_UC_TYPE_ACCEL_BRIDGE, &dev->conn);
         if (kr == KERN_SUCCESS && dev->pci_bus == 0 && dev->pci_device == 0)
            card_location(accel, &dev->pci_domain, &dev->pci_bus, &dev->pci_device, &dev->pci_function);
         IOObjectRelease(accel);
      }
   }
   if (kr != KERN_SUCCESS) {
      free(dev);
      return svc ? errno_of(kr) : -ENODEV;
   }
   pthread_mutex_init(&dev->lock, NULL);
   int r = read_client_info(dev);
   if (r == 0)
      r = info_query(dev, AMDGPU_INFO_DEV_INFO, sizeof(dev->dev_info), &dev->dev_info, NULL);
   /* The upper half of the address space that the kext publishes is withdrawn here. It cannot be reached on this card: the page table of a VMID of the Navi 33 covers the low 36
    * bits of an address only, so an address of the upper half is walked as the address of the lower half with the same low bits and the two alias each other. Nothing is placed
    * there (see ac_drm_va_range_alloc), and the shader builds the 64-bit address of a 32-bit pointer out of the high dword of that range (address32_hi), which then has to be
    * the high dword of the addresses that are handed out: zero. */
   dev->dev_info.high_va_offset = 0;
   dev->dev_info.high_va_max = 0;
   if (r == 0)
      r = read_client_caps(dev);
   if (r == 0) {
      uint32_t vram_lost = 0;
      if (info_query(dev, AMDGPU_INFO_VRAM_LOST_COUNTER, sizeof(vram_lost), &vram_lost, NULL) == 0) {
         dev->initial_vram_lost = vram_lost;
         dev->vram_lost_known = true;
      }
   }
   if (r == 0) {
      dev->nbos = dev->info.bo_limit + 1;
      dev->bos = calloc(dev->nbos, sizeof(*dev->bos));
      if (!dev->bos)
         r = -ENOMEM;
   }
   if (r) {
      IOServiceClose(dev->conn);
      pthread_mutex_destroy(&dev->lock);
      free(dev);
      return r;
   }
   /* The lower range from where DEV_INFO says it starts to its maximum. The kext publishes an upper half as well, but no range goes there (see ac_drm_va_range_alloc).
    * When RN_CAP_PRT is on, split the lower half in two so the SMEM-with-NULL-PRT workaround has a valid control bit inside the lower half. */
   uint64_t va_end = dev->dev_info.virtual_address_max;
   dev->prt_wa_bit = 0xffu;
   if ((dev->caps & RN_CAP_PRT) && va_end >= (1ull << 34)) {
      const uint64_t half = va_end >> 1;
      if ((half & (half - 1)) == 0 && half > dev->dev_info.virtual_address_offset) {
         dev->prt_wa_bit = (uint8_t)__builtin_ctzll(half);
         va_end = half;
      }
   }
   vamgr_init(&dev->low, dev->dev_info.virtual_address_offset, va_end);
   dev->next_ctx = 1;
   dev->refs = 1;
   pthread_mutex_init(&dev->notify_lock, NULL);
   pthread_cond_init(&dev->notify_cond, NULL);
   dev->notify_sync_init = true;
   const char *irq_wait_env = getenv("RN_BRIDGE_IRQ_WAIT");
   if (!irq_wait_env || strcmp(irq_wait_env, "0") != 0) {
      mach_port_t port = MACH_PORT_NULL;
      if (mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE, &port) == KERN_SUCCESS) {
         mach_port_limits_t limits = {.mpl_qlimit = 4};
         mach_port_set_attributes(mach_task_self(), port, MACH_PORT_LIMITS_INFO,
                                  (mach_port_info_t)&limits, MACH_PORT_LIMITS_INFO_COUNT);
         if (mach_port_insert_right(mach_task_self(), port, port, MACH_MSG_TYPE_MAKE_SEND) != KERN_SUCCESS) {
            mach_port_destruct(mach_task_self(), port, 0, 0);
         } else if (IOConnectSetNotificationPort(dev->conn, RN_UC_NOTIFY_FENCE, port, 0) == KERN_SUCCESS) {
            dev->notify_port = port;
            mach_port_deallocate(mach_task_self(), port);
         } else {
            mach_port_destruct(mach_task_self(), port, -1, 0);
         }
      }
      mach_vm_address_t faddr = 0;
      mach_vm_size_t flen = 0;
      if (IOConnectMapMemory64(dev->conn, RN_UC_MEMORY_FENCE_PAGE, mach_task_self(),
                               &faddr, &flen, kIOMapAnywhere | kIOMapReadOnly) == KERN_SUCCESS &&
          faddr && flen >= 16) {
         dev->fence_page = (const volatile uint32_t *)(uintptr_t)faddr;
         dev->fence_page_addr = faddr;
         dev->fence_page_len = flen;
      }
   }
   __atomic_store_n(&last_dev, dev, __ATOMIC_RELEASE);
   display_info.width = dev->info.fb_width; display_info.height = dev->info.fb_height; display_info.pitch = dev->info.fb_pitch; display_info.surfaces = dev->info.fb_surfaces;
   dev->sync = (struct util_sync_provider) {
      .create = sp_create, .destroy = sp_destroy, .handle_to_fd = sp_handle_to_fd, .fd_to_handle = sp_fd_to_handle,
      .import_sync_file = sp_import_sync_file, .export_sync_file = sp_export_sync_file, .wait = sp_wait, .reset = sp_reset, .signal = sp_signal,
      .timeline_signal = sp_timeline_signal, .timeline_wait = sp_timeline_wait, .query = sp_query, .transfer = sp_transfer, .finalize = sp_finalize,
      .clone = sp_clone,
   };
   *major_version = 3;                                        /* what a DRM_AMDGPU_INFO user checks before it trusts the interface */
   *minor_version = 64;
   *device_handle = dev;
   return 0;
}

struct util_sync_provider *ac_drm_device_get_sync_provider(ac_drm_device *dev) { return &dev->sync; }
uintptr_t ac_drm_device_get_cookie(ac_drm_device *dev) { return (uintptr_t)dev; }
int ac_drm_device_get_fd(ac_drm_device *dev) { (void)dev; return -1; }

void ac_drm_device_deinitialize(ac_drm_device *dev)
{
   if (dev)
      dev_release(dev);
}

static void dev_release(struct ac_drm_device *dev)
{
   if (__atomic_sub_fetch(&dev->refs, 1, __ATOMIC_ACQ_REL) != 0)
      return;
   if (__atomic_load_n(&last_dev, __ATOMIC_ACQUIRE) == dev)
      __atomic_store_n(&last_dev, NULL, __ATOMIC_RELEASE);
   if (dev->fence_page_addr)
      IOConnectUnmapMemory64(dev->conn, RN_UC_MEMORY_FENCE_PAGE, mach_task_self(), dev->fence_page_addr);
   if (dev->notify_port != MACH_PORT_NULL) {
      IOConnectSetNotificationPort(dev->conn, RN_UC_NOTIFY_FENCE, MACH_PORT_NULL, 0);
      mach_port_destruct(mach_task_self(), dev->notify_port, 0, 0);
   }
   IOServiceClose(dev->conn);                                 /* the kext frees the buffers, the address space and the syncobjs of a closed connection */
   if (dev->notify_sync_init) {
      pthread_cond_destroy(&dev->notify_cond);
      pthread_mutex_destroy(&dev->notify_lock);
   }
   free(dev->low.free_list);
   free(dev->maps);
   free(dev->submitted_syncs);
   free(dev->bos);
   free(atomic_load_explicit(&dev->tl_shadow, memory_order_relaxed));
   pthread_mutex_destroy(&dev->lock);
   free(dev);
}

/* The name the card is sold under. The PCI device id the kext answers with in the device info says which
 * card this is; the name follows from it, so the name of one card is never reported for another. */
static const char *card_name(uint32_t device_id)
{
   switch (device_id) {
   case 0x747E: return "AMD Radeon RX 7800 XT";
   case 0x7480: return "AMD Radeon RX 7600";
   default: return "AMD Radeon";
   }
}

const char *ac_drm_get_marketing_name(ac_drm_device *device)
{
   if (!device)
      return "AMD Radeon";
   return card_name(device->dev_info.device_id);
}

/* Where the card sits on the bus. macOS numbers the buses behind the bridges on its own, so these are not the
 * numbers Linux prints: they are the ones macOS gives the device, in the "pcidebug" property of the PCI node
 * ("bus:device:function"). The domain is 0, macOS has no PCI domains. */
static void card_location(io_service_t svc, uint16_t *domain, uint8_t *bus, uint8_t *device, uint8_t *function)
{
   *domain = 0;
   *bus = 0;
   *device = 0;
   *function = 0;
   io_registry_entry_t parent = 0;
   if (IORegistryEntryGetParentEntry(svc, kIOServicePlane, &parent) != KERN_SUCCESS)
      return;
   CFTypeRef v = IORegistryEntryCreateCFProperty(parent, CFSTR("pcidebug"), kCFAllocatorDefault, 0);
   if (v) {
      if (CFGetTypeID(v) == CFStringGetTypeID()) {
         char buf[64] = {0};
         CFStringGetCString((CFStringRef)v, buf, sizeof(buf), kCFStringEncodingUTF8);
         unsigned b = 0, d = 0, f = 0;
         if (sscanf(buf, "%u:%u:%u", &b, &d, &f) == 3) {
            *bus = (uint8_t)b;
            *device = (uint8_t)d;
            *function = (uint8_t)f;
         }
      }
      CFRelease(v);
   }
   IOObjectRelease(parent);
}

int ac_apple_pci_bus_info(ac_drm_device *dev, uint16_t *domain, uint8_t *bus, uint8_t *device, uint8_t *function)
{
   if (!dev)
      return -EINVAL;
   *domain = dev->pci_domain;
   *bus = dev->pci_bus;
   *device = dev->pci_device;
   *function = dev->pci_function;
   return 0;
}

uint32_t ac_apple_caps(ac_drm_device *dev)
{
   return dev ? dev->caps : 0;
}

/* ---------------------------------------------------------------------------------------------------------------------------------------------- queries */

int ac_drm_query_info(ac_drm_device *dev, unsigned info_id, unsigned size, void *value)
{
   /* The kext takes one IB per submit and says so, but this layer sends the IBs of a RADV submission one after the other, so RADV may use its own default (124 for compute).
    * With the kext's 1, a submission that has a preamble and a command buffer never fits and RADV's submit loop does not end. */
   if (info_id == AMDGPU_INFO_MAX_IBS)
      return -EINVAL;
   return info_query(dev, info_id, size, value, NULL);
}

int ac_drm_read_mm_registers(ac_drm_device *dev, unsigned dword_offset, unsigned count, uint32_t instance, uint32_t flags, uint32_t *values)
{
   struct drm_amdgpu_info req;
   memset(&req, 0, sizeof(req));
   req.read_mmr_reg.dword_offset = dword_offset;
   req.read_mmr_reg.count = count;
   req.read_mmr_reg.instance = instance;
   req.read_mmr_reg.flags = flags;
   return info_query(dev, AMDGPU_INFO_READ_MMR_REG, count * sizeof(uint32_t), values, &req);
}

int ac_drm_query_hw_ip_count(ac_drm_device *dev, unsigned type, uint32_t *count)
{
   struct drm_amdgpu_info req;
   memset(&req, 0, sizeof(req));
   req.query_hw_ip.type = type;
   return info_query(dev, AMDGPU_INFO_HW_IP_COUNT, sizeof(*count), count, &req);
}

int ac_drm_query_hw_ip_info(ac_drm_device *dev, unsigned type, unsigned ip_instance, struct drm_amdgpu_info_hw_ip *info)
{
   struct drm_amdgpu_info req;
   memset(&req, 0, sizeof(req));
   req.query_hw_ip.type = type;
   req.query_hw_ip.ip_instance = ip_instance;
   int r = info_query(dev, AMDGPU_INFO_HW_IP_INFO, sizeof(*info), info, &req);
   if (r || type != AMDGPU_HW_IP_GFX || info->ip_discovery_version)
      return r;
   /* The kext has no graphics queue and answers all zero. Mesa takes the GFX level from the GFX IP version, so give it that of the compute engine (the same GC block) with no rings:
    * num_queues stays 0 and RADV offers compute queues only. */
   req.query_hw_ip.type = AMDGPU_HW_IP_COMPUTE;
   r = info_query(dev, AMDGPU_INFO_HW_IP_INFO, sizeof(*info), info, &req);
   info->available_rings = 0;
   return r;
}

int ac_drm_query_firmware_version(ac_drm_device *dev, unsigned fw_type, unsigned ip_instance, unsigned index, uint32_t *version, uint32_t *feature)
{
   struct drm_amdgpu_info req;
   struct drm_amdgpu_info_firmware fw;
   memset(&req, 0, sizeof(req));
   req.query_fw.fw_type = fw_type;
   req.query_fw.ip_instance = ip_instance;
   req.query_fw.index = index;
   int r = info_query(dev, AMDGPU_INFO_FW_VERSION, sizeof(fw), &fw, &req);
   if (r)
      return r;
   *version = fw.ver;
   *feature = fw.feature;
   return 0;
}

int ac_drm_query_uq_fw_area_info(ac_drm_device *dev, unsigned type, unsigned ip_instance, struct drm_amdgpu_info_uq_metadata *info)
{
   (void)dev; (void)type; (void)ip_instance; (void)info;
   return -EOPNOTSUPP;                                        /* user queues */
}

/* As libdrm's amdgpu_query_gpu_info and Mesa's ac_drm_query_gpu_info: DEV_INFO and, below GFX9 only, registers. The one register read left is GB_ADDR_CONFIG. */
int ac_drm_query_gpu_info(ac_drm_device *dev, struct amdgpu_gpu_info *info)
{
   const struct drm_amdgpu_info_device *d = &dev->dev_info;
   memset(info, 0, sizeof(*info));
   info->asic_id = d->device_id;
   info->chip_rev = d->chip_rev;
   info->chip_external_rev = d->external_rev;
   info->family_id = d->family;
   info->max_engine_clk = d->max_engine_clock;
   info->max_memory_clk = d->max_memory_clock;
   info->gpu_counter_freq = d->gpu_counter_freq;
   info->enabled_rb_pipes_mask = d->enabled_rb_pipes_mask;
   info->rb_pipes = d->num_rb_pipes;
   info->ids_flags = d->ids_flags;
   info->num_hw_gfx_contexts = d->num_hw_gfx_contexts;
   info->num_shader_engines = d->num_shader_engines;
   info->num_shader_arrays_per_engine = d->num_shader_arrays_per_engine;
   info->vram_type = d->vram_type;
   info->vram_bit_width = d->vram_bit_width;
   info->ce_ram_size = d->ce_ram_size;
   info->vce_harvest_config = d->vce_harvest_config;
   info->pci_rev_id = d->pci_rev;
   int r = ac_drm_read_mm_registers(dev, 0x263e, 1, 0xffffffff, 0, &info->gb_addr_cfg);
   if (r)
      return r;
   info->cu_active_number = d->cu_active_number;
   info->cu_ao_mask = d->cu_ao_mask;
   memcpy(&info->cu_bitmap[0][0], &d->cu_bitmap[0][0], sizeof(info->cu_bitmap));
   return 0;
}

int ac_drm_query_heap_info(ac_drm_device *dev, uint32_t heap, uint32_t flags, struct amdgpu_heap_info *info)
{
   struct drm_amdgpu_memory_info mem;
   memset(&mem, 0, sizeof(mem));
   if (ac_drm_query_info(dev, AMDGPU_INFO_MEMORY, sizeof(mem), &mem) == 0) {
      const struct drm_amdgpu_heap_info *h = NULL;
      switch (heap) {
      case AMDGPU_GEM_DOMAIN_VRAM:
         h = (flags & AMDGPU_GEM_CREATE_CPU_ACCESS_REQUIRED) ? &mem.cpu_accessible_vram : &mem.vram;
         break;
      case AMDGPU_GEM_DOMAIN_GTT:
         h = &mem.gtt;
         break;
      default:
         return -EINVAL;
      }
      info->heap_size = h->usable_heap_size ? h->usable_heap_size : h->total_heap_size;
      info->max_allocation = h->max_allocation ? h->max_allocation : info->heap_size;
      info->heap_usage = h->heap_usage;
      return 0;
   }
   struct drm_amdgpu_info_vram_gtt vg;
   int r = ac_drm_query_info(dev, AMDGPU_INFO_VRAM_GTT, sizeof(vg), &vg);
   if (r)
      return r;
   switch (heap) {
   case AMDGPU_GEM_DOMAIN_VRAM:
      info->heap_size = (flags & AMDGPU_GEM_CREATE_CPU_ACCESS_REQUIRED) ? vg.vram_cpu_accessible_size : vg.vram_size;
      info->max_allocation = info->heap_size;
      return ac_drm_query_info(dev, (flags & AMDGPU_GEM_CREATE_CPU_ACCESS_REQUIRED) ? AMDGPU_INFO_VIS_VRAM_USAGE : AMDGPU_INFO_VRAM_USAGE,
                               sizeof(info->heap_usage), &info->heap_usage);
   case AMDGPU_GEM_DOMAIN_GTT:
      info->heap_size = vg.gtt_size;
      info->max_allocation = vg.gtt_size;
      return ac_drm_query_info(dev, AMDGPU_INFO_GTT_USAGE, sizeof(info->heap_usage), &info->heap_usage);
   default:
      return -EINVAL;
   }
}

int ac_drm_query_sensor_info(ac_drm_device *dev, unsigned sensor_type, unsigned size, void *value)
{
   if (!dev || !value || size == 0)
      return -EINVAL;
   struct drm_amdgpu_info req;
   memset(&req, 0, sizeof(req));
   req.sensor_info.type = sensor_type;
   return info_query(dev, AMDGPU_INFO_SENSOR, size, value, &req);
}

int ac_drm_query_video_caps_info(ac_drm_device *dev, unsigned cap_type, unsigned size, void *value)
{
   struct drm_amdgpu_info req;
   memset(&req, 0, sizeof(req));
   req.video_cap.type = cap_type;
   return info_query(dev, AMDGPU_INFO_VIDEO_CAPS, size, value, &req);
}

int ac_drm_query_gpuvm_fault_info(ac_drm_device *dev, unsigned size, void *value)
{
   return ac_drm_query_info(dev, AMDGPU_INFO_GPUVM_FAULT, size, value);
}

int ac_drm_vm_reserve_vmid(ac_drm_device *dev, uint32_t flags) { (void)dev; (void)flags; return 0; }
int ac_drm_vm_unreserve_vmid(ac_drm_device *dev, uint32_t flags) { (void)dev; (void)flags; return 0; }

int ac_drm_query_sw_info(ac_drm_device *dev, enum amdgpu_sw_info info, void *value)
{
   switch (info) {
   case amdgpu_sw_info_address32_hi:
      *(uint32_t *)value = (uint32_t)(dev->dev_info.high_va_offset >> 32);
      return 0;
   case amdgpu_sw_info_address_prt_wa_control_bit:
      *(uint8_t *)value = dev->prt_wa_bit;                    /* 46 when RN_CAP_PRT splits the 47-bit lower half; 0xff (~0) when ignored */
      return 0;
   default:
      return -EINVAL;
   }
}

/* ---------------------------------------------------------------------------------------------------------------------------------------------- buffers */

int ac_drm_bo_alloc(ac_drm_device *dev, struct amdgpu_bo_alloc_request *req, ac_drm_bo *bo)
{
   /* GDS, GWS and OA do not exist. VRAM requests come from the kext's VRAM allocator: a request that says NO_CPU_ACCESS gets the device-local pool the CPU cannot touch, any other the small
    * CPU-visible part of the aperture; a request for VRAM|GTT falls back to host memory when VRAM has no room.
    * RN_BRIDGE_NO_VRAM=1 serves everything from host memory, for comparison. */
   if (req->alloc_size == 0 || (req->preferred_heap & ~(uint32_t)(AMDGPU_GEM_DOMAIN_VRAM | AMDGPU_GEM_DOMAIN_GTT)))
      return -EINVAL;
   /* A VRAM|GTT buffer the CPU may map (command buffers, shader code, descriptors, uploads) goes to host memory: the CPU-visible VRAM is small and a write-combined mapping is slow
    * to read. The device-local pool is for NO_CPU_ACCESS buffers, the visible part for what asks for VRAM alone. */
   const int cpu_may_map = !(req->flags & AMDGPU_GEM_CREATE_NO_CPU_ACCESS) || (req->flags & AMDGPU_GEM_CREATE_CPU_ACCESS_REQUIRED);
   ensure_bridge_env();
   /* Prioritize 220 MiB CPU-visible VRAM for small/medium write-combined (USWC) shader/upload
    * slabs when headroom remains (>= 64 MiB reserved for scanout and explicit VRAM allocations). */
   static int vis_uswc_mode = -1;
   if (vis_uswc_mode < 0) {
      const char *v = getenv("RN_BRIDGE_VIS_USWC");
      vis_uswc_mode = (!v || strcmp(v, "0") != 0) ? 1 : 0;
   }
   const uint64_t vis_reserve = 64ull << 20;
   const uint64_t vis_used = __atomic_load_n(&dev->vis_vram_used, __ATOMIC_RELAXED);
   const int want_vis_uswc = vis_uswc_mode && cpu_may_map &&
                             (req->flags & AMDGPU_GEM_CREATE_CPU_GTT_USWC) &&
                             req->alloc_size <= (4ull << 20) &&
                             dev->info.vram_vis_bytes > vis_reserve + (32ull << 20) &&
                             vis_used + req->alloc_size <= dev->info.vram_vis_bytes - vis_reserve;
   const int want_vram = (req->preferred_heap & AMDGPU_GEM_DOMAIN_VRAM) && !bridge_no_vram &&
                         (!(cpu_may_map && (req->preferred_heap & AMDGPU_GEM_DOMAIN_GTT) && !bridge_vram_first) || want_vis_uswc);
   const int allow_gtt = (req->preferred_heap & AMDGPU_GEM_DOMAIN_GTT) || !(req->preferred_heap & AMDGPU_GEM_DOMAIN_VRAM) || !want_vram;
   struct rn_uc_bo_info out;
   int r = -ENOMEM;
   if (want_vram) {
      /* Linux may place a VRAM buffer anywhere and moves it to the visible part when the CPU maps it; this kext cannot move buffers, so only a buffer that says NO_CPU_ACCESS goes
       * to the device-local pool (the CPU never maps it); every other VRAM buffer gets the CPU-visible part of the aperture. */
      const uint32_t kind = (req->flags & AMDGPU_GEM_CREATE_NO_CPU_ACCESS) && !(req->flags & AMDGPU_GEM_CREATE_CPU_ACCESS_REQUIRED) ? RN_BO_VRAM : RN_BO_VRAM_VISIBLE;
      struct rn_uc_bo_create in = {req->alloc_size, kind, 0};
      r = call(dev, RN_UC_BO_CREATE, &in, sizeof(in), &out, sizeof(out));
   }
   if (r && allow_gtt) {
      struct rn_uc_bo_create in = {req->alloc_size, 0, 0};
      r = call(dev, RN_UC_BO_CREATE, &in, sizeof(in), &out, sizeof(out));
   }
   if (r)
      return r;
   struct amdgpu_bo *b = calloc(1, sizeof(*b));
   if (!b || out.handle >= dev->nbos) {
      struct rn_uc_bo_free f = {out.handle, 0};
      call(dev, RN_UC_BO_FREE, &f, sizeof(f), NULL, 0);
      free(b);
      return -ENOMEM;
   }
   b->handle = out.handle;
   b->size = out.size;
   b->placement = out.flags;
   b->vm_always_valid = (req->flags & AMDGPU_GEM_CREATE_VM_ALWAYS_VALID) != 0;
   if (b->placement == RN_BO_VRAM_VISIBLE)
      __atomic_fetch_add(&dev->vis_vram_used, b->size, __ATOMIC_RELAXED);
   if (bridge_debug_enabled())
      fprintf(stderr, "rn-bridge: bo %u, %llu bytes, domain 0x%x flags 0x%llx -> placement %u\n", b->handle, (unsigned long long)out.size, req->preferred_heap, (unsigned long long)req->flags, b->placement);
   pthread_mutex_lock(&dev->lock);
   dev->bos[b->handle] = b;
   pthread_mutex_unlock(&dev->lock);
   bo->abo = b;
   return 0;
}

int ac_drm_bo_free(ac_drm_device *dev, ac_drm_bo bo)
{
   struct amdgpu_bo *b = bo.abo;
   if (!b)
      return -EINVAL;
   if (b->cpu)
      ac_drm_bo_cpu_unmap(dev, bo);
   struct rn_uc_bo_free f = {b->handle, 0};
   int r = call(dev, RN_UC_BO_FREE, &f, sizeof(f), NULL, 0);
   if (b->placement == RN_BO_VRAM_VISIBLE)
      __atomic_fetch_sub(&dev->vis_vram_used, b->size, __ATOMIC_RELAXED);
   pthread_mutex_lock(&dev->lock);
   dev->bos[b->handle] = NULL;
   pthread_mutex_unlock(&dev->lock);
   free(b);
   return r;
}

int ac_drm_bo_cpu_map(ac_drm_device *dev, ac_drm_bo bo, void **cpu)
{
   struct amdgpu_bo *b = bo.abo;
   if (b->placement == RN_BO_VRAM)
      return -EINVAL;                                          /* device-local VRAM: only the GPU reaches it */
   pthread_mutex_lock(&dev->lock);
   if (!b->cpu) {
      const uint32_t handle = b->handle;
      pthread_mutex_unlock(&dev->lock);
      mach_vm_address_t addr = 0;
      mach_vm_size_t len = 0;
      kern_return_t kr = IOConnectMapMemory64(dev->conn, handle, mach_task_self(), &addr, &len, kIOMapAnywhere);
      if (kr != KERN_SUCCESS)
         return errno_of(kr);
      pthread_mutex_lock(&dev->lock);
      if (!b->cpu) {
         b->cpu = (void *)(uintptr_t)addr;
         b->cpu_len = len;
      } else {
         pthread_mutex_unlock(&dev->lock);
         IOConnectUnmapMemory64(dev->conn, handle, mach_task_self(), addr);
         pthread_mutex_lock(&dev->lock);
      }
   }
   *cpu = b->cpu;
   pthread_mutex_unlock(&dev->lock);
   return 0;
}

int ac_drm_bo_cpu_unmap(ac_drm_device *dev, ac_drm_bo bo)
{
   struct amdgpu_bo *b = bo.abo;
   pthread_mutex_lock(&dev->lock);
   void *cpu = b->cpu;
   const uint32_t handle = b->handle;
   b->cpu = NULL;
   b->cpu_len = 0;
   pthread_mutex_unlock(&dev->lock);
   if (!cpu)
      return 0;
   kern_return_t kr = IOConnectUnmapMemory64(dev->conn, handle, mach_task_self(), (mach_vm_address_t)(uintptr_t)cpu);
   return errno_of(kr);
}

int ac_drm_bo_export(ac_drm_device *dev, ac_drm_bo bo, enum amdgpu_bo_handle_type type, uint32_t *shared_handle)
{
   if (!dev || !bo.abo || !shared_handle)
      return -EINVAL;
   if (type == amdgpu_bo_handle_type_kms || type == amdgpu_bo_handle_type_kms_noimport) {
      *shared_handle = bo.abo->handle;
      return 0;
   }
   if (type != amdgpu_bo_handle_type_dma_buf_fd)
      return -EOPNOTSUPP;
   if (!(dev->caps & RN_CAP_SHARE))
      return -EOPNOTSUPP;
   struct rn_uc_bo_export in;
   memset(&in, 0, sizeof(in));
   pthread_mutex_lock(&dev->lock);
   in.handle = bo.abo->handle;
   if (bo.abo->meta.valid) {
      in.flags = RN_BO_EXPORT_SET_META;
      in.meta = bo.abo->meta;
   }
   pthread_mutex_unlock(&dev->lock);
   struct rn_uc_share_token tok;
   int r = call(dev, RN_UC_BO_EXPORT, &in, sizeof(in), &tok, sizeof(tok));
   if (r)
      return r;
   int fd = token_fd_make(RN_TOKEN_BUF, &tok, sizeof(tok));
   if (fd < 0)
      return fd;
   pthread_mutex_lock(&dev->lock);
   bo.abo->exported = true;
   pthread_mutex_unlock(&dev->lock);
   *shared_handle = (uint32_t)fd;
   return 0;
}

int ac_drm_bo_import(ac_drm_device *dev, enum amdgpu_bo_handle_type type, uint32_t shared_handle, struct ac_drm_bo_import_result *output)
{
   if (!dev || !output)
      return -EINVAL;
   if (type == amdgpu_bo_handle_type_kms || type == amdgpu_bo_handle_type_kms_noimport) {
      pthread_mutex_lock(&dev->lock);
      struct amdgpu_bo *b = (dev->bos && shared_handle > 0 && shared_handle < dev->nbos) ? dev->bos[shared_handle] : NULL;
      if (b) {
         output->bo.abo = b;
         output->alloc_size = b->size;
      }
      pthread_mutex_unlock(&dev->lock);
      return b ? 0 : -EOPNOTSUPP;
   }
   if (type != amdgpu_bo_handle_type_dma_buf_fd || !(dev->caps & RN_CAP_SHARE))
      return -EOPNOTSUPP;
   struct rn_uc_share_token tok;
   int r = token_fd_read((int)shared_handle, RN_TOKEN_BUF, &tok, sizeof(tok));
   if (r)
      return r;
   struct rn_uc_bo_import_result res;
   memset(&res, 0, sizeof(res));
   r = call(dev, RN_UC_BO_IMPORT, &tok, sizeof(tok), &res, sizeof(res));
   if (r)
      return r;
   struct amdgpu_bo *b = calloc(1, sizeof(*b));
   if (!b || !dev->bos || !res.bo.handle || res.bo.handle >= dev->nbos) {
      if (res.bo.handle) {
         struct rn_uc_bo_free f = {res.bo.handle, 0};
         call(dev, RN_UC_BO_FREE, &f, sizeof(f), NULL, 0);
      }
      free(b);
      return -ENOMEM;
   }
   b->handle = res.bo.handle;
   b->size = res.bo.size;
   b->placement = res.bo.flags;
   if (b->placement == RN_BO_VRAM_VISIBLE)
      __atomic_fetch_add(&dev->vis_vram_used, b->size, __ATOMIC_RELAXED);
   b->meta = res.meta;
   b->exported = true;
   pthread_mutex_lock(&dev->lock);
   dev->bos[b->handle] = b;
   pthread_mutex_unlock(&dev->lock);
   output->bo.abo = b;
   output->alloc_size = b->size;
   return 0;
}

/* A buffer that is the display surface: VRAM at a fixed place, the same memory whichever connection holds it. */
static int scanout_bo_new(struct ac_drm_device *dev, uint32_t surface, struct amdgpu_bo **out)
{
   struct rn_uc_bo_create in = {0, RN_BO_SCANOUT, surface};
   struct rn_uc_bo_info info;
   int r = call(dev, RN_UC_BO_CREATE, &in, sizeof(in), &info, sizeof(info));
   if (r)
      return r;
   struct amdgpu_bo *b = calloc(1, sizeof(*b));
   if (!b || info.handle >= dev->nbos) {
      struct rn_uc_bo_free f = {info.handle, 0};
      call(dev, RN_UC_BO_FREE, &f, sizeof(f), NULL, 0);
      free(b);
      return -ENOMEM;
   }
   b->handle = info.handle;
   b->size = info.size;
   b->placement = info.flags;
   pthread_mutex_lock(&dev->lock);
   dev->bos[b->handle] = b;
   pthread_mutex_unlock(&dev->lock);
   *out = b;
   return 0;
}


/* For a program that shows what it renders: maps display surface number `surface` (0 is the desktop's; 1 and 2 when the mode leaves room: XRGB8888, linear) and returns the pointer, its size
 * and the geometry. A Vulkan program imports the pointer with VK_EXT_external_memory_host and the GPU then writes the surface itself (ac_drm_create_bo_from_user_mem below); the
 * pointer is also good for the CPU (write-combined). rn_bridge_present makes the display scan out a surface. */
__attribute__((visibility("default")))
int rn_bridge_scanout(uint32_t surface, uint32_t *width, uint32_t *height, uint32_t *pitch_bytes, void **cpu, size_t *len);
__attribute__((visibility("default")))
int rn_bridge_scanout(uint32_t surface, uint32_t *width, uint32_t *height, uint32_t *pitch_bytes, void **cpu, size_t *len)
{
   struct ac_drm_device *dev = __atomic_load_n(&last_dev, __ATOMIC_ACQUIRE);
   if (!dev || !dev->info.fb_pitch || surface >= dev->info.fb_surfaces || surface >= ARRAY_SIZE(dev->scan_cpu))
      return -ENODEV;
   pthread_mutex_lock(&dev->lock);
   void *cached_cpu = dev->scan_cpu[surface];
   size_t cached_len = dev->scan_len[surface];
   pthread_mutex_unlock(&dev->lock);
   if (!cached_cpu) {
      struct amdgpu_bo *b;
      int r = scanout_bo_new(dev, surface, &b);
      if (r)
         return r;
      ac_drm_bo bo = {.abo = b};
      void *p;
      r = ac_drm_bo_cpu_map(dev, bo, &p);
      if (r) {
         ac_drm_bo_free(dev, bo);
         return r;
      }
      pthread_mutex_lock(&dev->lock);
      bool won = false;
      if (!dev->scan_cpu[surface]) {
         dev->scan_cpu[surface] = p;
         dev->scan_len[surface] = b->size;
         won = true;
      }
      cached_cpu = dev->scan_cpu[surface];
      cached_len = dev->scan_len[surface];
      pthread_mutex_unlock(&dev->lock);
      if (!won)
         ac_drm_bo_free(dev, bo);
   }
   *width = dev->info.fb_width;
   *height = dev->info.fb_height;
   *pitch_bytes = dev->info.fb_pitch;
   *cpu = cached_cpu;
   *len = cached_len;
   return 0;
}

/* The display's geometry and how many display surfaces exist (0 is the desktop's), without mapping any: what the swapchain's surface capabilities are made of. */
__attribute__((visibility("default")))
int rn_bridge_scanout_info(uint32_t *width, uint32_t *height, uint32_t *pitch_bytes, uint32_t *surfaces);
__attribute__((visibility("default")))
int rn_bridge_scanout_info(uint32_t *width, uint32_t *height, uint32_t *pitch_bytes, uint32_t *surfaces)
{
   if (!display_info.pitch)
      return -ENODEV;
   *width = display_info.width;
   *height = display_info.height;
   *pitch_bytes = display_info.pitch;
   *surfaces = display_info.surfaces;
   return 0;
}

/* Page flip: the display scans out `surface` from the next vertical blank. With wait set, returns when it does (0), or 1 if that took more than 50 ms. */
__attribute__((visibility("default")))
int rn_bridge_present(uint32_t surface, int wait);
__attribute__((visibility("default")))
int rn_bridge_present(uint32_t surface, int wait)
{
   struct ac_drm_device *dev = last_dev;
   if (!dev)
      return -ENODEV;
   struct rn_uc_present in = {surface, wait ? RN_PRESENT_WAIT : 0};
   struct rn_uc_present_result out;
   int r = call(dev, RN_UC_PRESENT, &in, sizeof(in), &out, sizeof(out));
   return r ? r : (int)out.status;
}

// Only the Metal transfer-source allocation may request a read-only import.
// The public Vulkan host-allocation path must not receive read-only memory.
static _Thread_local const void *read_only_host_pointer;
static _Thread_local size_t read_only_host_bytes;

__attribute__((visibility("default")))
void rn_bridge_read_only_host_import(const void *cpu, size_t bytes);
void rn_bridge_read_only_host_import(const void *cpu, size_t bytes)
{
   read_only_host_pointer = cpu;
   read_only_host_bytes = bytes;
}

/* Shared-VRAM registry operations on the same user client that imports the
 * backing. The kernel owns cross-client admission: unpublished backing belongs
 * to the reserving connection, so these calls must not come from a second
 * control connection. */
__attribute__((visibility("default")))
int rn_bridge_caps(uint32_t *out_caps);
__attribute__((visibility("default")))
int rn_bridge_caps(uint32_t *out_caps)
{
   struct ac_drm_device *dev = last_dev;
   if (!dev || !out_caps)
      return -ENODEV;
   *out_caps = dev->caps;
   return 0;
}

__attribute__((visibility("default")))
int rn_bridge_shared_surface(const struct rn_uc_shared_surface_req *in, struct rn_uc_shared_surface_resp *out);
__attribute__((visibility("default")))
int rn_bridge_shared_surface(const struct rn_uc_shared_surface_req *in, struct rn_uc_shared_surface_resp *out)
{
   struct ac_drm_device *dev = last_dev;
   if (!dev || !in || !out)
      return -ENODEV;
   memset(out, 0, sizeof(*out));
   return call(dev, RN_UC_SHARED_SURFACE, in, sizeof(*in), out, sizeof(*out));
}

__attribute__((visibility("default")))
int rn_bridge_shared_surface_v2(const struct rn_uc_shared_surface_req_v2 *in, struct rn_uc_shared_surface_resp_v2 *out);
__attribute__((visibility("default")))
int rn_bridge_shared_surface_v2(const struct rn_uc_shared_surface_req_v2 *in, struct rn_uc_shared_surface_resp_v2 *out)
{
   struct ac_drm_device *dev = last_dev;
   if (!dev || !in || !out)
      return -ENODEV;
   if (!(dev->caps & RN_CAP_SHARED_SURFACE))
      return -ENOTSUP;
   memset(out, 0, sizeof(*out));
   return call(dev, RN_UC_SHARED_SURFACE, in, sizeof(*in), out, sizeof(*out));
}

int ac_drm_create_bo_from_user_mem(ac_drm_device *dev, void *cpu, uint64_t size, ac_drm_bo *bo)
{
   /* Fixed VRAM surfaces use the scanout path even when host import is unavailable. */
   for (uint32_t i = 0; i < ARRAY_SIZE(dev->scan_cpu); i++) {
      if (dev->scan_cpu[i] && cpu == dev->scan_cpu[i] && size != 0 && size <= dev->scan_len[i]) {
         struct amdgpu_bo *b;
         int r = scanout_bo_new(dev, i, &b);
         if (r)
            return r;
         bo->abo = b;
         return 0;
      }
   }
   struct amdgpu_bo *b = calloc(1, sizeof(*b));
   if (!b)
      return -ENOMEM;
   struct rn_uc_bo_info out;
   int r;
   if (cpu && cpu == read_only_host_pointer && size && size <= read_only_host_bytes) {
      struct rn_uc_bo_import_host in = {(uintptr_t)cpu, size};
      r = call(dev, RN_UC_BO_IMPORT_HOST, &in, sizeof(in), &out, sizeof(out));
      if (!r && (!out.handle || out.handle >= dev->nbos || out.size != size)) {
         struct rn_uc_bo_free release = {out.handle, 0};
         call(dev, RN_UC_BO_FREE, &release, sizeof(release), NULL, 0);
         r = -EINVAL;
      }
   } else {
      /* A page-aligned range of this process's own memory (an IOSurface's, for the Metal plug-in): the kext wires the pages and maps them for the GPU, nothing is copied. */
      if (!cpu || ((uintptr_t)cpu & 4095) || (size & 4095) || size == 0) {
         free(b);
         return -EINVAL;
      }
      struct rn_uc_bo_userptr in = {(uint64_t)(uintptr_t)cpu, size, 0, 0};
      r = call(dev, RN_UC_BO_USERPTR, &in, sizeof(in), &out, sizeof(out));
   }
   if (r) {
      free(b);
      return r;
   }
   if (!out.handle || out.handle >= dev->nbos) {
      struct rn_uc_bo_free rel = {out.handle, 0};
      call(dev, RN_UC_BO_FREE, &rel, sizeof(rel), NULL, 0);
      free(b);
      return -ENOMEM;
   }
   b->handle = out.handle;
   b->size = out.size;
   b->placement = out.flags;                                  /* 0: host memory; there is no kext mapping (b->cpu stays NULL: the caller has the memory) */
   pthread_mutex_lock(&dev->lock);
   dev->bos[b->handle] = b;
   pthread_mutex_unlock(&dev->lock);
   bo->abo = b;
   return 0;
}

int ac_drm_bo_set_metadata(ac_drm_device *dev, uint32_t bo_handle, struct amdgpu_bo_metadata *info)
{
   if (!dev || !info || !dev->bos || bo_handle == 0 || bo_handle >= dev->nbos)
      return -EINVAL;
   if (info->size_metadata > sizeof(info->umd_metadata))
      return -EINVAL;
   pthread_mutex_lock(&dev->lock);
   struct amdgpu_bo *b = dev->bos[bo_handle];
   if (!b) {
      pthread_mutex_unlock(&dev->lock);
      return -EINVAL;
   }
   memset(&b->meta, 0, sizeof(b->meta));
   b->meta.flags = info->flags;
   b->meta.tiling_info = info->tiling_info;
   b->meta.size_metadata = info->size_metadata;
   b->meta.valid = 1;
   if (info->size_metadata)
      memcpy(b->meta.umd_metadata, info->umd_metadata, info->size_metadata);
   const bool push = b->exported && (dev->caps & RN_CAP_SHARE);
   struct rn_uc_bo_export exp;
   if (push) {
      exp.handle = b->handle;
      exp.flags = RN_BO_EXPORT_SET_META;
      exp.meta = b->meta;
   }
   pthread_mutex_unlock(&dev->lock);
   if (push) {
      struct rn_uc_share_token tok;
      return call(dev, RN_UC_BO_EXPORT, &exp, sizeof(exp), &tok, sizeof(tok));
   }
   return 0;
}

int ac_drm_bo_query_info(ac_drm_device *dev, uint32_t bo_handle, struct amdgpu_bo_info *info)
{
   if (!dev || !info || !dev->bos || bo_handle == 0 || bo_handle >= dev->nbos)
      return -EINVAL;
   pthread_mutex_lock(&dev->lock);
   struct amdgpu_bo *b = dev->bos[bo_handle];
   if (!b) {
      pthread_mutex_unlock(&dev->lock);
      return -EINVAL;
   }
   const uint64_t size = b->size;
   const uint32_t placement = b->placement;
   const struct rn_uc_bo_metadata meta = b->meta;
   pthread_mutex_unlock(&dev->lock);
   memset(info, 0, sizeof(*info));
   info->alloc_size = size;
   info->phys_alignment = 4096;
   if (placement == RN_BO_VRAM) {
      info->preferred_heap = AMDGPU_GEM_DOMAIN_VRAM;
      info->alloc_flags = AMDGPU_GEM_CREATE_NO_CPU_ACCESS;
   } else if (placement == RN_BO_VRAM_VISIBLE || placement == RN_BO_SCANOUT) {
      info->preferred_heap = AMDGPU_GEM_DOMAIN_VRAM;
      info->alloc_flags = AMDGPU_GEM_CREATE_CPU_ACCESS_REQUIRED;
   } else {
      info->preferred_heap = AMDGPU_GEM_DOMAIN_GTT;
      info->alloc_flags = 0;
   }
   if (meta.valid) {
      info->metadata.flags = meta.flags;
      info->metadata.tiling_info = meta.tiling_info;
      const uint32_t sz = meta.size_metadata <= sizeof(info->metadata.umd_metadata)
                            ? meta.size_metadata
                            : (uint32_t)sizeof(info->metadata.umd_metadata);
      info->metadata.size_metadata = sz;
      if (sz)
         memcpy(info->metadata.umd_metadata, meta.umd_metadata, sz);
   }
   return 0;
}

/* Per-BO idle check across active rings (compute, graphics, VCN, SDMA): non-exported,
 * explicitly-listed BOs wait only on rings that actually touched them (plus any untracked submits). */
int ac_drm_bo_wait_for_idle(ac_drm_device *dev, ac_drm_bo bo, uint64_t timeout_ns, bool *busy)
{
   if (!dev || !busy)
      return -EINVAL;
   static const uint32_t ring_ips[4] = {
      AMDGPU_HW_IP_COMPUTE, AMDGPU_HW_IP_GFX, AMDGPU_HW_IP_VCN_DEC, AMDGPU_HW_IP_DMA
   };
   const uint64_t deadline = timeout_ns == AMDGPU_TIMEOUT_INFINITE ? UINT64_MAX : now_ns() + timeout_ns;
   uint32_t seqs[4];
   const bool per_bo = bo.abo && !bo.abo->vm_always_valid && !bo.abo->exported;
   pthread_mutex_lock(&dev->lock);
   if (per_bo) {
      for (unsigned r = 0; r < 4; r++)
         seqs[r] = seq_newer(atomic_load_explicit(&bo.abo->last_seq[r], memory_order_acquire), dev->untracked_seq[r]);
   } else {
      for (unsigned r = 0; r < 4; r++)
         seqs[r] = dev->last_submitted_seq[r];
   }
   pthread_mutex_unlock(&dev->lock);

   /* Fast path for local non-exported BOs when fence_page is mapped: skip RN_UC_DIAG and
    * return immediately when all relevant rings for this BO have retired on the hardware fence page. */
   if (dev->fence_page && (!bo.abo || !bo.abo->exported)) {
      uint32_t wait_ips[4];
      uint32_t wait_seqs[4];
      unsigned nwaits = 0;
      for (unsigned r = 0; r < 4; r++) {
         if (seqs[r] != 0u && !fence_seq_done(dev, seqs[r])) {
            wait_ips[nwaits] = ring_ips[r];
            wait_seqs[nwaits++] = seqs[r];
         }
      }
      if (!nwaits) {
         *busy = false;
         return 0;
      }
      for (unsigned i = 0; i < nwaits; i++) {
         uint64_t rem_ns;
         if (deadline == UINT64_MAX) {
            rem_ns = AMDGPU_TIMEOUT_INFINITE;
         } else {
            uint64_t now = now_ns();
            rem_ns = deadline > now ? deadline - now : 0;
         }
         uint32_t expired = 0;
         int wr = ac_drm_cs_query_fence_status(dev, 0, wait_ips[i], 0, 0, wait_seqs[i], rem_ns, 0, &expired);
         if (wr) {
            *busy = true;
            return wr;
         }
         if (!expired) {
            *busy = true;
            return 0;
         }
      }
      *busy = false;
      return 0;
   }

   struct rn_uc_diag_req req = {0, 0};
   struct rn_uc_diag d;
   memset(&d, 0, sizeof(d));
   int r = call(dev, RN_UC_DIAG, &req, sizeof(req), &d, sizeof(d));
   if (r)
      return r;

   uint32_t wait_ips[5];
   uint32_t wait_seqs[5];
   unsigned nwaits = 0;
   if (!per_bo && d.seq_submitted != d.seq_signaled && (int32_t)(d.seq_signaled - d.seq_submitted) < 0) {
      wait_ips[nwaits] = AMDGPU_HW_IP_COMPUTE;
      wait_seqs[nwaits++] = d.seq_submitted;
   }
   if (seqs[0] != 0 && (per_bo || (seqs[0] != d.seq_submitted && seqs[0] != d.seq_signaled))) {
      wait_ips[nwaits] = AMDGPU_HW_IP_COMPUTE;
      wait_seqs[nwaits++] = seqs[0];
   }
   for (unsigned ring = 1; ring < 4; ring++) {
      if (seqs[ring] != 0) {
         wait_ips[nwaits] = ring_ips[ring];
         wait_seqs[nwaits++] = seqs[ring];
      }
   }

   for (unsigned i = 0; i < nwaits; i++) {
      uint64_t rem_ns;
      if (deadline == UINT64_MAX) {
         rem_ns = AMDGPU_TIMEOUT_INFINITE;
      } else {
         uint64_t now = now_ns();
         rem_ns = deadline > now ? deadline - now : 0;
      }
      uint32_t expired = 0;
      r = ac_drm_cs_query_fence_status(dev, 0, wait_ips[i], 0, 0, wait_seqs[i], rem_ns, 0, &expired);
      if (r) {
         *busy = true;
         return r;
      }
      if (!expired) {
         *busy = true;
         return 0;
      }
   }
   *busy = false;
   return 0;
}

/* ---------------------------------------------------------------------------------------------------------------------------------------------- address ranges and mappings */

int ac_drm_va_range_alloc(ac_drm_device *dev, enum amdgpu_gpu_va_range va_range_type, uint64_t size, uint64_t va_base_alignment, uint64_t va_base_required,
                          uint64_t *va_base_allocated, amdgpu_va_handle *va_range_handle, uint64_t flags)
{
   if (va_range_type != amdgpu_gpu_va_range_general || size == 0)
      return -EINVAL;
   /* The kext maps whole 4 KB pages: a range is rounded to them, and so is its alignment (RADV asks for 256 bytes for some small buffers; the next range would then start inside a page). */
   size = (size + 4095) & ~4095ull;
   if (va_base_alignment < 4096)
      va_base_alignment = 4096;
   /* Every range goes into the lower half. The upper half (the canonical form the kext publishes) cannot be reached on this card: the page table of a VMID of the Navi 33 covers
    * the low 36 bits of an address only, so an address of the upper half is walked as the address of the lower half with the same low bits and the two alias each other. Linux
    * keeps the addresses of a user VM in the low bits for the same reason, and the shader program of the upper half is fetched through those low bits as well. */
   (void)flags;
   struct vamgr *m = &dev->low;
   uint64_t va;
   pthread_mutex_lock(&dev->lock);
   int r = vamgr_alloc(m, size, va_base_alignment, va_base_required, &va);
   pthread_mutex_unlock(&dev->lock);
   if (r)
      return r;
   struct amdgpu_va *h = calloc(1, sizeof(*h));
   if (!h) {
      pthread_mutex_lock(&dev->lock);
      vamgr_free(m, va, size);
      pthread_mutex_unlock(&dev->lock);
      return -ENOMEM;
   }
   h->dev = dev;
   h->mgr = m;
   h->base = va;
   h->size = size;
   *va_base_allocated = va;
   *va_range_handle = h;
   return 0;
}

int ac_drm_va_range_free(amdgpu_va_handle h)
{
   if (!h)
      return 0;
   pthread_mutex_lock(&h->dev->lock);
   vamgr_free(h->mgr, h->base, h->size);
   pthread_mutex_unlock(&h->dev->lock);
   free(h);
   return 0;
}

int ac_drm_va_range_query(ac_drm_device *dev, enum amdgpu_gpu_va_range type, uint64_t *start, uint64_t *end)
{
   if (type != amdgpu_gpu_va_range_general)
      return -EINVAL;
   *start = dev->low.start;
   *end = dev->low.end;
   return 0;
}

/* DRM_AMDGPU_GEM_VA. The kext maps and unmaps exactly one range at a time: an unmap names the range of a map (RADV does that), and the page flags are always read, write and execute. */
static bool ensure_maps_cap_locked(struct ac_drm_device *dev, uint32_t need)
{
   if (need <= dev->maps_cap)
      return true;
   uint32_t cap = dev->maps_cap ? dev->maps_cap : 64u;
   while (cap < need) {
      if (cap > (1u << 20))
         return false;
      cap *= 2u;
   }
   struct rn_va_track *p = realloc(dev->maps, (size_t)cap * sizeof(*p));
   if (!p)
      return false;
   dev->maps = p;
   dev->maps_cap = cap;
   return true;
}

static void track_map(struct ac_drm_device *dev, uint32_t handle, uint64_t va, uint64_t offset, uint64_t size)
{
   pthread_mutex_lock(&dev->lock);
   if (ensure_maps_cap_locked(dev, dev->nmaps + 1u)) {
      dev->maps[dev->nmaps].handle = handle;
      dev->maps[dev->nmaps].va = va;
      dev->maps[dev->nmaps].offset = offset;
      dev->maps[dev->nmaps].size = size;
      dev->nmaps++;
   }
   pthread_mutex_unlock(&dev->lock);
}

static void track_unmap(struct ac_drm_device *dev, uint64_t va)
{
   pthread_mutex_lock(&dev->lock);
   for (uint32_t i = 0; i < dev->nmaps; i++) {
      if (dev->maps[i].va == va) {
         dev->maps[i] = dev->maps[--dev->nmaps];
         break;
      }
   }
   pthread_mutex_unlock(&dev->lock);
}

static void track_clear_range(struct ac_drm_device *dev, uint64_t va, uint64_t size)
{
   if (!size || va > UINT64_MAX - size)
      return;
   const uint64_t r_end = va + size;
   pthread_mutex_lock(&dev->lock);
   uint32_t i = 0;
   while (i < dev->nmaps) {
      const uint64_t m_va = dev->maps[i].va;
      const uint64_t m_offset = dev->maps[i].offset;
      const uint64_t m_size = dev->maps[i].size;
      const uint32_t m_handle = dev->maps[i].handle;
      const uint64_t m_end = m_va + m_size;
      const uint64_t lo = m_va > va ? m_va : va;
      const uint64_t hi = m_end < r_end ? m_end : r_end;
      if (lo >= hi) {
         i++;
         continue;
      }
      const bool has_head = lo > m_va;
      const bool has_tail = hi < m_end;
      if (!has_head && !has_tail) {
         dev->maps[i] = dev->maps[--dev->nmaps];
         continue;
      }
      if (has_head && has_tail) {
         dev->maps[i].size = lo - m_va;
         if (ensure_maps_cap_locked(dev, dev->nmaps + 1u)) {
            dev->maps[dev->nmaps].handle = m_handle;
            dev->maps[dev->nmaps].va = hi;
            dev->maps[dev->nmaps].offset = m_offset + (hi - m_va);
            dev->maps[dev->nmaps].size = m_end - hi;
            dev->nmaps++;
         }
      } else if (has_head) {
         dev->maps[i].size = lo - m_va;
      } else {
         dev->maps[i].va = hi;
         dev->maps[i].offset = m_offset + (hi - m_va);
         dev->maps[i].size = m_end - hi;
      }
      i++;
   }
   pthread_mutex_unlock(&dev->lock);
}

/* RN_BRIDGE_DUMP=dir: write every mapped range (up to 16 MB each) as dir/va_<hex>.bin at each submit, to replay a submission with tools/rn_test.c rawib. The suffix tells the
 * two dumps of a round apart: the first one is the state before the command stream runs, the second one (RN_BRIDGE_DUMP_AFTER=1) the state after it. The buffer behind every range
 * is named as well, because a range says nothing about the buffer it belongs to. The bytes are the ones the CPU sees: the mapping of the buffer in this process, not what the GPU
 * reads. */
static void dump_maps(struct ac_drm_device *dev, const char *dir, const char *suffix)
{
   struct rn_dump_entry {
      uint64_t va;
      uint64_t offset;
      uint64_t size;
      uint32_t handle;
   };
   pthread_mutex_lock(&dev->lock);
   uint32_t snap_n = 0;
   struct rn_dump_entry *snap = dev->nmaps ? malloc((size_t)dev->nmaps * sizeof(*snap)) : NULL;
   if (snap) {
      for (uint32_t i = 0; i < dev->nmaps; i++) {
         if (dev->maps[i].size > (16u << 20) || dev->maps[i].handle >= dev->nbos || !dev->bos[dev->maps[i].handle])
            continue;
         snap[snap_n].va = dev->maps[i].va;
         snap[snap_n].offset = dev->maps[i].offset;
         snap[snap_n].size = dev->maps[i].size;
         snap[snap_n].handle = dev->maps[i].handle;
         snap_n++;
      }
   }
   pthread_mutex_unlock(&dev->lock);
   if (!snap)
      return;
   for (uint32_t i = 0; i < snap_n; i++) {
      mach_vm_address_t addr = 0;
      mach_vm_size_t len = 0;
      if (IOConnectMapMemory64(dev->conn, snap[i].handle, mach_task_self(), &addr, &len, kIOMapAnywhere) != KERN_SUCCESS)
         continue;
      if (snap[i].offset <= len && snap[i].size <= len - snap[i].offset) {
         char path[512];
         snprintf(path, sizeof(path), "%s/va_%llx%s.bin", dir, (unsigned long long)snap[i].va, suffix);
         FILE *f = fopen(path, "wb");
         if (f) {
            fwrite((char *)(uintptr_t)addr + snap[i].offset, 1, snap[i].size, f);
            fclose(f);
         }
         if (bridge_debug_enabled())
            fprintf(stderr, "rn-bridge: dump va 0x%llx, %llu bytes, bo %u, offset 0x%llx (%s)\n", (unsigned long long)snap[i].va, (unsigned long long)snap[i].size, snap[i].handle, (unsigned long long)snap[i].offset, suffix[0] ? suffix : "before");
      }
      IOConnectUnmapMemory64(dev->conn, snap[i].handle, mach_task_self(), addr);
   }
   free(snap);
}

int ac_drm_bo_va_op_raw(ac_drm_device *dev, uint32_t bo_handle, uint64_t offset, uint64_t size, uint64_t addr, uint64_t flags, uint32_t ops)
{
   const uint32_t uc_flag =
      ((dev->caps & RN_CAP_VA_MTYPE_UC) &&
       ((flags & AMDGPU_VM_MTYPE_MASK) == AMDGPU_VM_MTYPE_UC))
         ? RN_VA_MAP_MTYPE_UC : 0u;
   if (!(dev->caps & RN_CAP_PRT)) {
      /* No buffer: a sparse (PRT) range. The kext has no page-fault-as-zero mapping, so the range is only reserved in the VA manager; touching it faults. Nothing to map or unmap. */
      if (bo_handle == 0 && (ops == AMDGPU_VA_OP_MAP || ops == AMDGPU_VA_OP_REPLACE || ops == AMDGPU_VA_OP_UNMAP || ops == AMDGPU_VA_OP_CLEAR))
         return 0;
      struct rn_uc_va_unmap un = {addr, size};
      struct rn_uc_va_map map = {bo_handle, uc_flag, addr, offset, size};
      int r;
      switch (ops) {
      case AMDGPU_VA_OP_MAP:
         r = call(dev, RN_UC_VA_MAP, &map, sizeof(map), NULL, 0);
         if (!r) track_map(dev, bo_handle, addr, offset, size);
         else if (bridge_debug_enabled())
            fprintf(stderr, "rn-bridge: map failed: bo %u offset 0x%llx size 0x%llx at 0x%llx\n", bo_handle, (unsigned long long)offset, (unsigned long long)size, (unsigned long long)addr);
         return r;
      case AMDGPU_VA_OP_UNMAP:
      case AMDGPU_VA_OP_CLEAR:
         r = call(dev, RN_UC_VA_UNMAP, &un, sizeof(un), NULL, 0);
         if (!r) track_unmap(dev, addr);
         return r;
      case AMDGPU_VA_OP_REPLACE:
         call(dev, RN_UC_VA_UNMAP, &un, sizeof(un), NULL, 0);     /* nothing mapped there is not an error for a replace */
         track_unmap(dev, addr);
         r = call(dev, RN_UC_VA_MAP, &map, sizeof(map), NULL, 0);
         if (!r) track_map(dev, bo_handle, addr, offset, size);
         return r;
      default:
         return -EINVAL;
      }
   }

   const bool prt = (flags & AMDGPU_VM_PAGE_PRT) != 0;
   struct rn_uc_va_unmap un = {addr, size};
   struct rn_uc_va_map map = {bo_handle, 0, addr, offset, size};
   int r;
   switch (ops) {
   case AMDGPU_VA_OP_MAP:
      if (bo_handle == 0) {
         if (!prt)
            return -EINVAL;
         map.flags = RN_VA_MAP_PRT;
         return call(dev, RN_UC_VA_MAP, &map, sizeof(map), NULL, 0);
      }
      if (prt)
         return -EINVAL;
      map.flags = uc_flag;
      r = call(dev, RN_UC_VA_MAP, &map, sizeof(map), NULL, 0);
      if (!r) track_map(dev, bo_handle, addr, offset, size);
      else if (bridge_debug_enabled())
         fprintf(stderr, "rn-bridge: map failed: bo %u offset 0x%llx size 0x%llx at 0x%llx\n", bo_handle, (unsigned long long)offset, (unsigned long long)size, (unsigned long long)addr);
      return r;
   case AMDGPU_VA_OP_REPLACE:
      if (bo_handle == 0) {
         if (!prt)
            return -EINVAL;
         map.flags = RN_VA_MAP_PRT | RN_VA_MAP_REPLACE;
         r = call(dev, RN_UC_VA_MAP, &map, sizeof(map), NULL, 0);
         if (!r) track_clear_range(dev, addr, size);
         return r;
      }
      if (prt)
         return -EINVAL;
      map.flags = RN_VA_MAP_REPLACE | uc_flag;
      r = call(dev, RN_UC_VA_MAP, &map, sizeof(map), NULL, 0);
      if (!r) {
         track_clear_range(dev, addr, size);
         track_map(dev, bo_handle, addr, offset, size);
      }
      return r;
   case AMDGPU_VA_OP_CLEAR: {
      struct rn_uc_va_map clr = {0, RN_VA_MAP_CLEAR, addr, 0, size};
      r = call(dev, RN_UC_VA_MAP, &clr, sizeof(clr), NULL, 0);
      if (!r) track_clear_range(dev, addr, size);
      return r;
   }
   case AMDGPU_VA_OP_UNMAP:
      r = call(dev, RN_UC_VA_UNMAP, &un, sizeof(un), NULL, 0);
      if (!r) track_unmap(dev, addr);
      return r;
   default:
      return -EINVAL;
   }
}

int ac_drm_bo_va_op(ac_drm_device *dev, uint32_t bo_handle, uint64_t offset, uint64_t size, uint64_t addr, uint64_t flags, uint32_t ops)
{
   return ac_drm_bo_va_op_raw(dev, bo_handle, offset, size, addr, flags, ops);
}

/* Wait for all input syncobjs together, execute the VA op, and signal the output timeline point. */
int ac_drm_bo_va_op_raw2(ac_drm_device *dev, uint32_t bo_handle, uint64_t offset, uint64_t size, uint64_t addr, uint64_t flags, uint32_t ops,
                         uint32_t vm_timeline_syncobj_out, uint64_t vm_timeline_point, uint64_t input_fence_syncobj_handles, uint32_t num_syncobj_handles)
{
   if (num_syncobj_handles) {
      const struct drm_amdgpu_cs_chunk_sem *in = (const struct drm_amdgpu_cs_chunk_sem *)(uintptr_t)input_fence_syncobj_handles;
      if (!in)
         return -EINVAL;
      uint32_t stack_h[RN_UC_SYNC_MAX];
      uint32_t *handles = num_syncobj_handles <= RN_UC_SYNC_MAX
                              ? stack_h
                              : (uint32_t *)malloc((size_t)num_syncobj_handles * sizeof(uint32_t));
      if (!handles)
         return -ENOMEM;
      for (uint32_t i = 0; i < num_syncobj_handles; i++)
         handles[i] = in[i].handle;
      int r = syncobj_wait_points(dev, handles, NULL, num_syncobj_handles, (int64_t)now_ns() + 10000000000ll,
                                  RN_UC_SYNCOBJ_WAIT_ALL | RN_UC_SYNCOBJ_WAIT_FOR_SUBMIT, NULL);
      if (handles != stack_h)
         free(handles);
      if (r)
         return r;
   }
   int r = ac_drm_bo_va_op_raw(dev, bo_handle, offset, size, addr, flags, ops);
   if (r == 0 && vm_timeline_syncobj_out) {
      const uint64_t expected = vm_timeline_point ? sync_shadow_tl_begin(dev, vm_timeline_syncobj_out)
                                                  : sync_shadow_invalidate(dev, vm_timeline_syncobj_out);
      struct rn_uc_syncobj_array a;
      memset(&a, 0, sizeof(a));
      a.count = 1;
      a.handles[0] = vm_timeline_syncobj_out;
      a.points[0] = vm_timeline_point;
      r = call(dev, RN_UC_SYNCOBJ_SIGNAL, &a, sizeof(a), NULL, 0);
      if (r == 0) {
         track_sync_submitted(dev, vm_timeline_syncobj_out, vm_timeline_point);
         if (vm_timeline_point == 0)
            sync_shadow_set_signaled_if(dev, vm_timeline_syncobj_out, expected);
         else
            sync_shadow_tl_commit_cpu_if(dev, vm_timeline_syncobj_out, vm_timeline_point, expected);
      } else {
         (void)sync_shadow_invalidate(dev, vm_timeline_syncobj_out);
      }
   }
   return r;
}

/* ---------------------------------------------------------------------------------------------------------------------------------------------- contexts, submission, fences */

int ac_drm_cs_ctx_create2(ac_drm_device *dev, uint32_t priority, uint32_t *ctx_id)
{
   (void)priority;
   pthread_mutex_lock(&dev->lock);
   *ctx_id = dev->next_ctx++;                                  /* all contexts share the connection's queue and sequence numbers */
   pthread_mutex_unlock(&dev->lock);
   return 0;
}

int ac_drm_cs_ctx_free(ac_drm_device *dev, uint32_t ctx_id) { (void)dev; (void)ctx_id; return 0; }

int ac_drm_cs_ctx_stable_pstate(ac_drm_device *dev, uint32_t ctx_id, uint32_t op, uint32_t flags, uint32_t *out_flags)
{
   (void)dev; (void)ctx_id; (void)op; (void)flags;
   if (out_flags)
      *out_flags = 0;                                          /* AMDGPU_CTX_STABLE_PSTATE_NONE */
   return 0;
}

/* Query per-connection reset attribution (RN_INFO_QUERY_RESET_STATE) and global VRAM-lost generation counter. */
int ac_drm_cs_query_reset_state2(ac_drm_device *dev, uint32_t ctx_id, uint64_t *flags)
{
   (void)ctx_id;
   if (!dev || !flags)
      return -EINVAL;
   *flags = 0;
   struct rn_uc_reset_state st;
   memset(&st, 0, sizeof(st));
   int r1 = ac_drm_query_info(dev, RN_INFO_QUERY_RESET_STATE, sizeof(st), &st);
   if (r1 == 0) {
      if (st.flags != 0) {
         *flags |= AMDGPU_CTX_QUERY2_FLAGS_RESET;
         if (st.flags == 1u)
            *flags |= AMDGPU_CTX_QUERY2_FLAGS_GUILTY;
      }
      if (dev->vram_lost_known && st.vram_lost != dev->initial_vram_lost)
         *flags |= AMDGPU_CTX_QUERY2_FLAGS_VRAMLOST;
      return 0;
   }
   uint32_t vram_lost = 0;
   if (dev->vram_lost_known) {
      int r2 = ac_drm_query_info(dev, AMDGPU_INFO_VRAM_LOST_COUNTER, sizeof(vram_lost), &vram_lost);
      if (r2 == 0) {
         if (vram_lost != dev->initial_vram_lost)
            *flags |= AMDGPU_CTX_QUERY2_FLAGS_RESET | AMDGPU_CTX_QUERY2_FLAGS_VRAMLOST;
         return 0;
      }
   }
   return r1;
}

int ac_drm_cs_query_fence_status(ac_drm_device *dev, uint32_t ctx_id, uint32_t ip_type, uint32_t ip_instance, uint32_t ring, uint64_t fence_seq_no,
                                 uint64_t timeout_ns, uint64_t flags, uint32_t *expired)
{
   (void)ctx_id; (void)ip_instance; (void)ring;
   const bool valid_ip = ip_type == AMDGPU_HW_IP_COMPUTE || ip_type == AMDGPU_HW_IP_GFX ||
                         ip_type == AMDGPU_HW_IP_VCN_ENC || ip_type == AMDGPU_HW_IP_VCN_DEC ||
                         ip_type == AMDGPU_HW_IP_DMA;
   if (!valid_ip || fence_seq_no == 0 || fence_seq_no > 0xffffffffull)   /* the queue is in bits 31:30 of the number */
      return -EINVAL;
   uint64_t deadline;                                          /* libdrm: relative unless AMDGPU_QUERY_FENCE_TIMEOUT_IS_ABSOLUTE, AMDGPU_TIMEOUT_INFINITE for ever */
   if (timeout_ns == AMDGPU_TIMEOUT_INFINITE)
      deadline = UINT64_MAX;
   else if (flags & AMDGPU_QUERY_FENCE_TIMEOUT_IS_ABSOLUTE)
      deadline = timeout_ns;
   else
      deadline = now_ns() + timeout_ns;
   if (dev->fence_page && fence_seq_done(dev, (uint32_t)fence_seq_no) && !sync_trace_enabled()) {
      *expired = 1;
      return 0;
   }
   if (dev->fence_page && dev->notify_port != MACH_PORT_NULL) {
      ensure_bridge_env();
      const uint64_t start = now_ns();
      const uint64_t user_wait_cap = 2000000000ull; /* fall through to RN_UC_WAIT_SEQ for kernel validation & hang watchdog */
      if (bridge_user_spin_ns && !fence_seq_done(dev, (uint32_t)fence_seq_no) && start < deadline) {
         const uint64_t rem = deadline - start;
         const uint64_t spin_until = start + (rem < bridge_user_spin_ns ? rem : bridge_user_spin_ns);
         while (!fence_seq_done(dev, (uint32_t)fence_seq_no)) {
            for (unsigned iter = 0; iter < 32; iter++) {
               rn_cpu_pause();
               if (fence_seq_done(dev, (uint32_t)fence_seq_no))
                  break;
            }
            if (fence_seq_done(dev, (uint32_t)fence_seq_no) || now_ns() >= spin_until)
               break;
         }
      }
      while (!fence_seq_done(dev, (uint32_t)fence_seq_no)) {
         uint64_t now = now_ns();
         if (now >= deadline || now - start >= user_wait_cap)
            break;
         uint64_t rem = deadline - now;
         uint64_t cap_rem = user_wait_cap - (now - start);
         if (rem > cap_rem)
            rem = cap_rem;
         uint64_t rem_ms = (rem + 999999ull) / 1000000ull;
         if (rem_ms > 10u)
            rem_ms = 10u;
         wait_notify_port(dev, (uint32_t)rem_ms);
      }
      if (fence_seq_done(dev, (uint32_t)fence_seq_no) && !sync_trace_enabled()) {
         *expired = 1;
         return 0;
      }
      if (fence_seq_done(dev, (uint32_t)fence_seq_no) || now_ns() >= deadline) {
         struct rn_uc_wait_seq in = {(uint32_t)fence_seq_no, 0};
         struct rn_uc_wait_seq_result out;
         int r = call(dev, RN_UC_WAIT_SEQ, &in, sizeof(in), &out, sizeof(out));
         if (r)
            return r;
         if (sync_trace_enabled())
            fprintf(stderr, "rn_bridge stage=fence_status pid=%d vmid=%u mono_ns=%" PRIu64
                    " seq=%u signaled=%u reached=%u status=%u\n", getpid(), dev->info.vmid, now_ns(),
                    in.seq, out.signaled, out.reached, out.status);
         if (out.status != RN_UC_SEQ_DONE) {
            *expired = 0;
            return -EIO;
         }
         *expired = out.reached ? 1 : 0;
         return 0;
      }
   }
   for (;;) {
      uint64_t now = now_ns();
      uint64_t rel_ms = deadline > now ? ((deadline - now) + 999999ull) / 1000000ull : 0;
      if (rel_ms > RN_WAIT_SLICE_MS)
         rel_ms = RN_WAIT_SLICE_MS;
      struct rn_uc_wait_seq in = {(uint32_t)fence_seq_no, (uint32_t)rel_ms};
      struct rn_uc_wait_seq_result out;
      int r = call(dev, RN_UC_WAIT_SEQ, &in, sizeof(in), &out, sizeof(out));
      if (r)
         return r;
      if (sync_trace_enabled())
         fprintf(stderr, "rn_bridge stage=fence_status pid=%d vmid=%u mono_ns=%" PRIu64
                 " seq=%u signaled=%u reached=%u status=%u\n", getpid(), dev->info.vmid, now_ns(),
                 in.seq, out.signaled, out.reached, out.status);
      if (out.status != RN_UC_SEQ_DONE) {
         *expired = 0;
         return -EIO;                                         /* a reset can advance the fence for work that did not run */
      }
      if (out.reached) {
         *expired = 1;
         return 0;
      }
      if (now_ns() >= deadline) {
         *expired = 0;
         return 0;
      }
   }
}

int ac_drm_cs_create_syncobj2(ac_drm_device *dev, uint32_t flags, uint32_t *handle) { return sp_create(&dev->sync, flags, handle); }
int ac_drm_cs_destroy_syncobj(ac_drm_device *dev, uint32_t handle) { return sp_destroy(&dev->sync, handle); }
int ac_drm_cs_syncobj_wait(ac_drm_device *dev, uint32_t *handles, unsigned n, int64_t timeout_nsec, unsigned flags, uint32_t *first)
{
   return syncobj_wait_points(dev, handles, NULL, n, timeout_nsec, flags, first);
}
int ac_drm_cs_syncobj_timeline_wait(ac_drm_device *dev, uint32_t *handles, uint64_t *points, unsigned n, int64_t timeout_nsec, unsigned flags, uint32_t *first)
{
   return syncobj_wait_points(dev, handles, points, n, timeout_nsec, flags, first);
}
int ac_drm_cs_syncobj_query2(ac_drm_device *dev, uint32_t *handles, uint64_t *points, unsigned n, uint32_t flags) { return sp_query(&dev->sync, handles, points, n, flags); }
int ac_drm_cs_syncobj_transfer(ac_drm_device *dev, uint32_t dst, uint64_t dst_point, uint32_t src, uint64_t src_point, uint32_t flags)
{
   return sp_transfer(&dev->sync, dst, dst_point, src, src_point, flags);
}
int ac_drm_cs_import_syncobj(ac_drm_device *dev, int shared_fd, uint32_t *handle)
{
   if (!dev || !handle)
      return -EINVAL;
   if (!(dev->caps & RN_CAP_SHARE))
      return -ENOSYS;
   struct rn_uc_share_token tok;
   int r = token_fd_read(shared_fd, RN_TOKEN_SYNCOBJ, &tok, sizeof(tok));
   if (r)
      return r;
   struct rn_uc_syncobj_create_result out;
   memset(&out, 0, sizeof(out));
   r = call(dev, RN_UC_SYNCOBJ_IMPORT, &tok, sizeof(tok), &out, sizeof(out));
   if (r == 0) {
      *handle = out.handle;
      sync_shadow_mark_exported(dev, out.handle);
   }
   return r;
}

int ac_drm_cs_syncobj_export_sync_file2(ac_drm_device *dev, uint32_t syncobj, uint64_t point, uint32_t flags, int *sync_file_fd)
{
   if (!dev || !sync_file_fd)
      return -EINVAL;
   if (!(dev->caps & RN_CAP_SHARE))
      return -ENOSYS;
   if (flags != 0)
      return -EINVAL;
   sync_shadow_mark_exported(dev, syncobj);
   struct rn_uc_syncobj_fence_export in = {syncobj, 0, point};
   struct rn_uc_fence_ref ref;
   memset(&ref, 0, sizeof(ref));
   int r = call(dev, RN_UC_SYNCOBJ_EXPORT_FENCE, &in, sizeof(in), &ref, sizeof(ref));
   if (r)
      return r;
   int fd = token_fd_make(RN_TOKEN_SYNCFILE, &ref, sizeof(ref));
   if (fd < 0)
      return fd;
   *sync_file_fd = fd;
   return 0;
}

int ac_drm_cs_syncobj_export_sync_file(ac_drm_device *dev, uint32_t syncobj, int *sync_file_fd)
{
   return ac_drm_cs_syncobj_export_sync_file2(dev, syncobj, 0, 0, sync_file_fd);
}

int ac_drm_cs_syncobj_import_sync_file(ac_drm_device *dev, uint32_t syncobj, int sync_file_fd)
{
   if (!dev)
      return -EINVAL;
   if (!(dev->caps & RN_CAP_SHARE))
      return -ENOSYS;
   sync_shadow_mark_exported(dev, syncobj);
   struct rn_uc_fence_ref ref;
   memset(&ref, 0, sizeof(ref));
   if (sync_file_fd == -1) {
      ref.state = RN_FENCE_SIGNALED;
   } else {
      int r = token_fd_read(sync_file_fd, RN_TOKEN_SYNCFILE, &ref, sizeof(ref));
      if (r)
         return r;
   }
   struct rn_uc_syncobj_fence_import in = {syncobj, 0, ref};
   return call(dev, RN_UC_SYNCOBJ_IMPORT_FENCE, &in, sizeof(in), NULL, 0);
}

void ac_drm_cs_chunk_fence_info_to_data(uint32_t bo_handle, uint64_t offset, struct drm_amdgpu_cs_chunk_data *data)
{
   data->fence_data.handle = bo_handle;
   data->fence_data.offset = offset * sizeof(uint64_t);
}

static void record_submit_ring_seq(struct ac_drm_device *dev, uint32_t submit_flags, uint32_t seq,
                                   const struct drm_amdgpu_bo_list_in *bo_list)
{
   const unsigned ring = (submit_flags & RN_SUBMIT_SDMA) ? 3u
                       : (submit_flags & RN_SUBMIT_GFX) ? 1u
                       : ((submit_flags & RN_SUBMIT_VCN) ? 2u : 0u);
   pthread_mutex_lock(&dev->lock);
   dev->last_submitted_seq[ring] = seq;
   if (bo_list && bo_list->bo_info_size >= sizeof(struct drm_amdgpu_bo_list_entry) &&
       (bo_list->bo_number == 0u || bo_list->bo_info_ptr != 0ull)) {
      struct amdgpu_bo *const *bos = dev->bos;
      const uint32_t bo_limit = dev->nbos;
      const uint8_t *entries = (const uint8_t *)(uintptr_t)bo_list->bo_info_ptr;
      const uint32_t stride = bo_list->bo_info_size;
      const uint32_t count = bos ? bo_list->bo_number : 0;
      for (uint32_t k = 0; k < count; k++) {
         const struct drm_amdgpu_bo_list_entry *e =
            (const struct drm_amdgpu_bo_list_entry *)(entries + (size_t)k * stride);
         const uint32_t h = e->bo_handle;
         struct amdgpu_bo *bo = h > 0u && h < bo_limit ? bos[h] : NULL;
         if (bo)
            atomic_store_explicit(&bo->last_seq[ring], seq, memory_order_release);
      }
   } else {
      dev->untracked_seq[ring] = seq;
   }
   pthread_mutex_unlock(&dev->lock);
}

static void begin_submit_out_shadows(struct ac_drm_device *dev, const rn_uc_sync_ref *out,
                                     unsigned count, uint64_t *expected)
{
   for (unsigned i = 0; i < count; i++) {
      const uint32_t handle = out[i].handle;
      bool timeline = out[i].point != 0;
      if (timeline) {
         for (unsigned j = 0; j < count; j++) {
            if (j != i && out[j].handle == handle) {
               timeline = false;
               break;
            }
         }
      }
      expected[i] = timeline ? sync_shadow_tl_begin(dev, handle) : sync_shadow_invalidate(dev, handle);
   }
}

static void commit_submit_out_shadows(struct ac_drm_device *dev, const rn_uc_sync_ref *out,
                                      unsigned count, uint32_t seq, const uint64_t *expected)
{
   // Binary signals use the generation CAS alone. Allocate the table and take
   // its device lock only when the batch contains an eligible timeline signal.
   struct rn_tl_shadow *tbl = NULL;
   for (unsigned i = 0; i < count; i++) {
      const uint32_t handle = out[i].handle;
      if (!out[i].point) {
         sync_shadow_bind_seq_if(dev, handle, seq, expected[i]);
      } else if (handle < RN_SYNC_SHADOW_CAP && seq &&
                 (expected[i] & (RN_SHADOW_EXPORTED | RN_SHADOW_TL_CLEAN)) == RN_SHADOW_TL_CLEAN) {
         if (!tbl) {
            tbl = tl_shadow_ensure(dev);
            if (!tbl)
               continue;
            pthread_mutex_lock(&dev->lock);
         }
         // An intervening reset, export, or reuse can invalidate this entry.
         sync_shadow_tl_commit_seq_locked(dev, &tbl[handle], handle, out[i].point, seq, expected[i]);
      }
   }
   if (tbl)
      pthread_mutex_unlock(&dev->lock);
}

static void record_submit_out_syncs(struct ac_drm_device *dev, const rn_uc_sync_ref *out, unsigned n_out_all)
{
   unsigned j = 0;
   while (j < n_out_all && !out[j].point)
      j++;
   if (j == n_out_all)
      return;

   pthread_mutex_lock(&dev->lock);
   for (; j < n_out_all; j++)
      track_sync_submitted_locked(dev, out[j].handle, out[j].point);
   pthread_mutex_unlock(&dev->lock);
}

/* DRM_AMDGPU_CS: the chunks of one submit. GFX chains are batched in atomic RN_UC_SUBMIT_MAX_IB-sized groups; compute/VCN IBs run sequentially.
 * Input waits go with the first batch, output signals with the last, and the returned sequence number is the last one. */
int ac_drm_cs_submit_raw2(ac_drm_device *dev, uint32_t ctx_id, uint32_t bo_list_handle, int num_chunks, struct drm_amdgpu_cs_chunk *chunks, uint64_t *seq_no)
{
   (void)bo_list_handle;
   const struct drm_amdgpu_cs_chunk_ib *ibs[64];
   const struct drm_amdgpu_bo_list_in *bo_list = NULL;
   unsigned n_ibs = 0, n_in = 0, n_out = 0;
   /* A video decode job waits for and signals every reference picture in the DPB, which can exceed RN_UC_SUBMIT_SYNC_MAX.
    * Excess waits are drained via RN_UC_SYNCOBJ_WAIT before submission; excess signals take the first output's fence via RN_UC_SYNCOBJ_TRANSFER. */
   enum { RN_BRIDGE_SYNC_MAX = 64 };
   rn_uc_sync_ref in[RN_BRIDGE_SYNC_MAX], out[RN_BRIDGE_SYNC_MAX];

   for (int i = 0; i < num_chunks; i++) {
      const struct drm_amdgpu_cs_chunk *c = &chunks[i];
      const void *data = (const void *)(uintptr_t)c->chunk_data;
      switch (c->chunk_id) {
      case AMDGPU_CHUNK_ID_IB:
         if (n_ibs == ARRAY_SIZE(ibs))
            return -EINVAL;
         ibs[n_ibs++] = data;
         break;
      case AMDGPU_CHUNK_ID_BO_HANDLES:
         if (data && (size_t)c->length_dw * 4u >= sizeof(struct drm_amdgpu_bo_list_in))
            bo_list = (const struct drm_amdgpu_bo_list_in *)data;
         break;
      case AMDGPU_CHUNK_ID_FENCE:
      case AMDGPU_CHUNK_ID_CP_GFX_SHADOW:
         break;
      case AMDGPU_CHUNK_ID_DEPENDENCIES:
      case AMDGPU_CHUNK_ID_SCHEDULED_DEPENDENCIES: {
         const struct drm_amdgpu_cs_chunk_dep *dep = data;
         for (uint32_t k = 0; k < c->length_dw * 4 / sizeof(*dep); k++) {
            uint32_t expired = 0;
            int r = ac_drm_cs_query_fence_status(dev, dep[k].ctx_id, dep[k].ip_type, dep[k].ip_instance, dep[k].ring, dep[k].handle, 10000000000ull, 0, &expired);
            if (r || !expired)
               return r ? r : -ETIME;
         }
         break;
      }
      case AMDGPU_CHUNK_ID_SYNCOBJ_IN:
      case AMDGPU_CHUNK_ID_SYNCOBJ_OUT: {
         const struct drm_amdgpu_cs_chunk_sem *sem = data;
         unsigned *n = c->chunk_id == AMDGPU_CHUNK_ID_SYNCOBJ_IN ? &n_in : &n_out;
         rn_uc_sync_ref *a = c->chunk_id == AMDGPU_CHUNK_ID_SYNCOBJ_IN ? in : out;
         for (uint32_t k = 0; k < c->length_dw * 4 / sizeof(*sem); k++) {
            if (*n == RN_BRIDGE_SYNC_MAX)
               return -EINVAL;
            a[(*n)++] = (rn_uc_sync_ref){sem[k].handle, 0, 0};
         }
         break;
      }
      case AMDGPU_CHUNK_ID_SYNCOBJ_TIMELINE_WAIT:
      case AMDGPU_CHUNK_ID_SYNCOBJ_TIMELINE_SIGNAL: {
         const struct drm_amdgpu_cs_chunk_syncobj *so = data;
         unsigned *n = c->chunk_id == AMDGPU_CHUNK_ID_SYNCOBJ_TIMELINE_WAIT ? &n_in : &n_out;
         rn_uc_sync_ref *a = c->chunk_id == AMDGPU_CHUNK_ID_SYNCOBJ_TIMELINE_WAIT ? in : out;
         for (uint32_t k = 0; k < c->length_dw * 4 / sizeof(*so); k++) {
            if (*n == RN_BRIDGE_SYNC_MAX)
               return -EINVAL;
            a[(*n)++] = (rn_uc_sync_ref){so[k].handle, 0, so[k].point};
         }
         break;
      }
      default:
         return -EINVAL;
      }
   }
   if (n_ibs == 0)
      return -EINVAL;
   if (n_in > RN_UC_SUBMIT_SYNC_MAX) {
      const unsigned n_extra = n_in - RN_UC_SUBMIT_SYNC_MAX;
      uint32_t extra_h[RN_BRIDGE_SYNC_MAX];
      uint64_t extra_pt[RN_BRIDGE_SYNC_MAX];
      for (unsigned k = 0; k < n_extra; k++) {
         extra_h[k] = in[RN_UC_SUBMIT_SYNC_MAX + k].handle;
         extra_pt[k] = in[RN_UC_SUBMIT_SYNC_MAX + k].point;
      }
      int r = syncobj_wait_points(dev, extra_h, extra_pt, n_extra, (int64_t)now_ns() + 10000000000ll,
                                  RN_UC_SYNCOBJ_WAIT_ALL | RN_UC_SYNCOBJ_WAIT_FOR_SUBMIT, NULL);
      if (r)
         return r;
      n_in = RN_UC_SUBMIT_SYNC_MAX;
   }
   const unsigned n_out_all = n_out;
   if (n_out > RN_UC_SUBMIT_SYNC_MAX)
      n_out = RN_UC_SUBMIT_SYNC_MAX;
#define RN_BRIDGE_EXTRA_OUT(seq_) do { \
      const bool src_local_ = n_out > 0 && out[0].point == 0 && !sync_shadow_is_exported(dev, out[0].handle); \
      int extra_err_ = 0; \
      for (unsigned e_ = n_out; e_ < n_out_all; e_++) { \
         const uint64_t exp_ = sync_shadow_invalidate(dev, out[e_].handle); \
         struct rn_uc_syncobj_transfer t_ = {out[0].handle, out[e_].handle, out[0].point, out[e_].point, 0, 0}; \
         int tr_ = call(dev, RN_UC_SYNCOBJ_TRANSFER, &t_, sizeof(t_), NULL, 0); \
         if (tr_) { if (!extra_err_) extra_err_ = tr_; continue; } \
         if (src_local_ && out[e_].point == 0 && !sync_shadow_is_exported(dev, out[0].handle)) \
            sync_shadow_bind_seq_if(dev, out[e_].handle, (seq_), exp_); \
      } \
      if (extra_err_) { \
         record_submit_out_syncs(dev, out, n_out); \
         *seq_no = (seq_); \
         return extra_err_; \
      } \
   } while (0)

   ensure_bridge_env();
   const bool trace = trace_sync, debug = bridge_debug;
   const char *dump_dir = bridge_dump_dir;
   uint32_t last_seq = 0;
   if (dump_dir) {
      dump_maps(dev, dump_dir, "");
      for (unsigned i = 0; i < n_ibs; i++)
         fprintf(stderr, "rn-bridge: dumped, ib %u at 0x%llx, %u bytes\n", i, (unsigned long long)ibs[i]->va_start, ibs[i]->ib_bytes);
   }
   const uint32_t first_ip = ibs[0]->ip_type;
   bool same_ip = true;
   for (unsigned i = 0; i < n_ibs; i++) {
      const uint32_t t = ibs[i]->ip_type;
      const bool ok_ip = t == AMDGPU_HW_IP_COMPUTE || t == AMDGPU_HW_IP_GFX ||
                         t == AMDGPU_HW_IP_VCN_ENC || t == AMDGPU_HW_IP_VCN_DEC ||
                         t == AMDGPU_HW_IP_DMA;
      if (!ok_ip || ibs[i]->ib_bytes == 0 || (ibs[i]->ib_bytes & 3))
         return -EINVAL;
      same_ip &= t == first_ip;
   }

   const uint64_t batch = trace ? atomic_fetch_add_explicit(&trace_submit_id, 1, memory_order_relaxed) + 1 : 0;

   /* The IBs of one job are one job (see RedNavi/rn_uapi.h): the preamble and the command stream go into the ring as one frame, so that no job
    * of another client can come between them. Sent one by one, a job of another client came between the two, and the command stream then ran
    * under the context of the other client: the ring carries a CONTEXT_CONTROL per job, and its load flags are only set when the VMID changed
    * since the last job. The frame came out empty (252 frames of the concurrent run, the two that had such a job between them, both empty).
    * The graphics queue takes the whole chain in one submit; the compute queue also chains up to RN_UC_SUBMIT_MAX_IB when RN_CAP_COMPUTE_CHAIN is set. */
   const bool gfxChain = same_ip && first_ip == AMDGPU_HW_IP_GFX;
   const bool computeChain = same_ip && first_ip == AMDGPU_HW_IP_COMPUTE && (dev->caps & RN_CAP_COMPUTE_CHAIN);
   uint64_t out_expected[RN_UC_SUBMIT_SYNC_MAX];
   if (gfxChain || computeChain) {
      const uint32_t chainFlags = gfxChain ? RN_SUBMIT_GFX : 0u;
      for (unsigned base = 0; base < n_ibs; base += RN_UC_SUBMIT_MAX_IB) {
         const unsigned chunk_n = (n_ibs - base < RN_UC_SUBMIT_MAX_IB) ? (n_ibs - base) : RN_UC_SUBMIT_MAX_IB;
         const bool is_first = (base == 0);
         const bool is_last = (base + chunk_n == n_ibs);
         struct rn_uc_submit sub;
         memset(&sub, 0, sizeof(sub));
         sub.ib_va = ibs[base]->va_start;
         sub.ib_dwords = ibs[base]->ib_bytes / 4;
         sub.flags = chainFlags;
         sub.ib_count = chunk_n;
         for (unsigned i = 1; i < chunk_n; i++) {
            sub.chain_va[i - 1] = ibs[base + i]->va_start;
            sub.chain_dwords[i - 1] = ibs[base + i]->ib_bytes / 4;
         }
         if (is_first) {
            sub.in_count = n_in;
            memcpy(sub.in, in, n_in * sizeof(in[0]));
         }
         if (is_last) {
            sub.out_count = n_out;
            memcpy(sub.out, out, n_out * sizeof(out[0]));
            begin_submit_out_shadows(dev, out, n_out, out_expected);
         }
         struct rn_uc_submit_result res;
         if (debug)
            fprintf(stderr, "rn-bridge: submit a %s chain of %u IBs (%u..%u of %u), %u waits, %u signals\n",
                    gfxChain ? "gfx" : "compute", chunk_n, base, base + chunk_n - 1, n_ibs, sub.in_count, sub.out_count);
         if (trace) {
            for (unsigned i = 0; i < chunk_n; i++)
               fprintf(stderr, "rn_bridge stage=ib_begin pid=%d vmid=%u mono_ns=%" PRIu64
                       " batch=%" PRIu64 " ctx=%u ib=%u count=%u ring=%s va=0x%" PRIx64 " dwords=%u flags=0x%x\n",
                       getpid(), dev->info.vmid, now_ns(), batch, ctx_id, base + i, n_ibs,
                       gfxChain ? "gfx" : "compute",
                       i ? sub.chain_va[i - 1] : sub.ib_va, i ? sub.chain_dwords[i - 1] : sub.ib_dwords, ibs[base + i]->flags);
            for (unsigned j = 0; j < sub.out_count; j++)
               fprintf(stderr, "rn_bridge stage=ib_signal pid=%d vmid=%u mono_ns=%" PRIu64
                       " batch=%" PRIu64 " ib=%u handle=%u point=%" PRIu64 "\n",
                       getpid(), dev->info.vmid, now_ns(), batch, n_ibs - 1, sub.out[j].handle, sub.out[j].point);
         }
         int r = call(dev, RN_UC_SUBMIT, &sub, sizeof(sub), &res, sizeof(res));
         if (trace)
            for (unsigned i = 0; i < chunk_n; i++)
               fprintf(stderr, "rn_bridge stage=ib_end pid=%d vmid=%u mono_ns=%" PRIu64
                       " batch=%" PRIu64 " ib=%u seq=%u result=%d\n",
                       getpid(), dev->info.vmid, now_ns(), batch, base + i, r ? 0 : res.seq, r);
         if (r) {
            if (is_last) {
               for (unsigned j = 0; j < n_out; j++)
                  (void)sync_shadow_invalidate(dev, out[j].handle);
            }
            return r;
         }
         last_seq = res.seq;
         record_submit_ring_seq(dev, chainFlags, res.seq, bo_list);
         if (is_last)
            commit_submit_out_shadows(dev, out, n_out, last_seq, out_expected);
      }
      RN_BRIDGE_EXTRA_OUT(last_seq);
      record_submit_out_syncs(dev, out, n_out_all);
      *seq_no = last_seq;
      return 0;
   }

   for (unsigned i = 0; i < n_ibs; i++) {
      /* The kext holds at most RN_UC_SUBMIT_SYNC_MAX = 8 of each per submit; more than that is split nowhere, it is refused. */
      struct rn_uc_submit sub;
      memset(&sub, 0, sizeof(sub));
      sub.ib_va = ibs[i]->va_start;
      sub.ib_dwords = ibs[i]->ib_bytes / 4;
      sub.flags = ibs[i]->ip_type == AMDGPU_HW_IP_GFX ? RN_SUBMIT_GFX
                : (ibs[i]->ip_type == AMDGPU_HW_IP_VCN_ENC || ibs[i]->ip_type == AMDGPU_HW_IP_VCN_DEC) ? RN_SUBMIT_VCN
                : ibs[i]->ip_type == AMDGPU_HW_IP_DMA ? RN_SUBMIT_SDMA
                : 0u;
      if (i == 0) {
         sub.in_count = n_in;
         memcpy(sub.in, in, n_in * sizeof(in[0]));
      }
      if (i == n_ibs - 1) {
         sub.out_count = n_out;
         memcpy(sub.out, out, n_out * sizeof(out[0]));
         begin_submit_out_shadows(dev, out, n_out, out_expected);
      }
      struct rn_uc_submit_result res;
      if (debug)
         fprintf(stderr, "rn-bridge: submit ib_va 0x%llx, %u dwords, %u waits, %u signals (ib %u of %u)\n", (unsigned long long)sub.ib_va, sub.ib_dwords, sub.in_count, sub.out_count, i + 1, n_ibs);
      if (trace) {
         const char *ring_name = sub.flags == RN_SUBMIT_GFX ? "gfx"
                               : sub.flags == RN_SUBMIT_VCN ? "vcn"
                               : sub.flags == RN_SUBMIT_SDMA ? "sdma" : "compute";
         fprintf(stderr, "rn_bridge stage=ib_begin pid=%d vmid=%u mono_ns=%" PRIu64
                 " batch=%" PRIu64 " ctx=%u ib=%u count=%u ring=%s va=0x%" PRIx64 " dwords=%u flags=0x%x\n",
                 getpid(), dev->info.vmid, now_ns(), batch, ctx_id, i, n_ibs, ring_name,
                 sub.ib_va, sub.ib_dwords, ibs[i]->flags);
         for (unsigned j = 0; j < sub.out_count; j++)
            fprintf(stderr, "rn_bridge stage=ib_signal pid=%d vmid=%u mono_ns=%" PRIu64
                    " batch=%" PRIu64 " ib=%u handle=%u point=%" PRIu64 "\n",
                    getpid(), dev->info.vmid, now_ns(), batch, i, sub.out[j].handle, sub.out[j].point);
      }
      int r = call(dev, RN_UC_SUBMIT, &sub, sizeof(sub), &res, sizeof(res));
      if (trace)
         fprintf(stderr, "rn_bridge stage=ib_end pid=%d vmid=%u mono_ns=%" PRIu64
                 " batch=%" PRIu64 " ib=%u seq=%u result=%d\n",
                 getpid(), dev->info.vmid, now_ns(), batch, i, r ? 0 : res.seq, r);
      if (r) {
         if (i == n_ibs - 1) {
            for (unsigned j = 0; j < n_out; j++)
               (void)sync_shadow_invalidate(dev, out[j].handle);
         }
         return r;
      }
      last_seq = res.seq;
      record_submit_ring_seq(dev, sub.flags, res.seq, bo_list);
      if (i == n_ibs - 1)
         commit_submit_out_shadows(dev, out, n_out, last_seq, out_expected);
   }
   if (dump_dir && bridge_dump_after) {
      /* What the GPU wrote while the command stream ran: the ring of the attributes above all. The fence of the queue cannot be waited for (the kext has no interrupt for it),
       * so the wait is a pause. */
      struct timespec wait = {0, 300000000};
      nanosleep(&wait, NULL);
      dump_maps(dev, dump_dir, "_after");
   }
   RN_BRIDGE_EXTRA_OUT(last_seq);
   record_submit_out_syncs(dev, out, n_out_all);
#undef RN_BRIDGE_EXTRA_OUT
   *seq_no = last_seq;
   return 0;
}
