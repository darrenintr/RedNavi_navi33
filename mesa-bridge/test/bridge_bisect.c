/*
 * bridge_test, with the steps of the bridge's work one at a time, so that the step that takes the fence away is found (checkpoint 0.0.93).
 *
 * The bridge's own test (mesa-bridge/test/bridge_test.c) sees the fence of its dispatch never come back. This program does the same work in the same order and
 * asks for the fence after every step, so that the step that takes it away is named. The steps can be left out:
 *
 *     ./bridge_bisect              # everything, the bridge's own order
 *     ./bridge_bisect many         # without the hundred small buffers
 *     ./bridge_bisect map64        # without the 64 MB buffer
 *     ./bridge_bisect fault        # without the dispatch into a page that is not mapped
 *     ./bridge_bisect many,fault   # without those two
 */
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "ac_apple_iokit.h"

#define GC_BASE 0x1260u
#define SHREG(reg) (GC_BASE + (reg) - 0x2c00u)
#define PACKET3(op, n) ((3u << 30) | (((n) & 0x3FFFu) << 16) | (((op) & 0xFFu) << 8))

static int failures;
#define CHECK(cond, ...) do { if (!(cond)) { printf("FAILED: "); printf(__VA_ARGS__); printf("\n"); failures++; } } while (0)

static uint64_t now_ns(void)
{
   struct timespec ts;
   clock_gettime(CLOCK_MONOTONIC, &ts);
   return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

static uint32_t build_dispatch(volatile uint32_t *cpu, uint64_t code_va, uint64_t store_va)
{
   const uint32_t shader[11] = {0xBE8000FFu, (uint32_t)store_va, 0xBE8100FFu, (uint32_t)(store_va >> 32), 0x7E020280u, 0x7E0402FFu, 0x600DC0DEu,
                                0xDC6A0000u, 0x00000201u, 0xBC7C0000u, 0xBFB00000u};
   for (int i = 0; i < 64; i++)
      cpu[0x100 / 4 + i] = i < 11 ? shader[i] : 0xBF9F0000u;
   uint32_t ib[48], n = 0;
   const uint64_t sva = code_va + 0x100;
   ib[n++] = PACKET3(0x76, 2); ib[n++] = SHREG(0x1bac); ib[n++] = (uint32_t)(sva >> 8); ib[n++] = (uint32_t)((sva >> 40) & 0xff);
   ib[n++] = PACKET3(0x76, 2); ib[n++] = SHREG(0x1bb2); ib[n++] = 0x002C0000u; ib[n++] = 0x80u;
   ib[n++] = PACKET3(0x76, 1); ib[n++] = SHREG(0x1bc8); ib[n++] = 0;
   ib[n++] = PACKET3(0x76, 3); ib[n++] = SHREG(0x1ba4); ib[n++] = 0; ib[n++] = 0; ib[n++] = 0;
   ib[n++] = PACKET3(0x76, 3); ib[n++] = SHREG(0x1ba7); ib[n++] = 1; ib[n++] = 1; ib[n++] = 1;
   ib[n++] = PACKET3(0x76, 6); ib[n++] = SHREG(0x1bb5);
   ib[n++] = 0; ib[n++] = 0xFFFFFFFFu; ib[n++] = 0xFFFFFFFFu; ib[n++] = 0; ib[n++] = 0xFFFFFFFFu; ib[n++] = 0xFFFFFFFFu;
   ib[n++] = PACKET3(0x15, 3); ib[n++] = 1; ib[n++] = 1; ib[n++] = 1; ib[n++] = 0x00000001u | 0x00000004u | 0x00000040u | 0x00008000u;
   for (uint32_t i = 0; i < n; i++)
      cpu[i] = ib[i];
   return n;
}

static int make_bo(ac_drm_device *dev, uint64_t size, ac_drm_bo *bo, uint32_t *handle, volatile uint32_t **cpu)
{
   struct amdgpu_bo_alloc_request req = {.alloc_size = size, .phys_alignment = 4096, .preferred_heap = AMDGPU_GEM_DOMAIN_GTT, .flags = 0};
   int r = ac_drm_bo_alloc(dev, &req, bo);
   if (r)
      return r;
   r = ac_drm_bo_export(dev, *bo, amdgpu_bo_handle_type_kms, handle);
   if (r)
      return r;
   void *p;
   r = ac_drm_bo_cpu_map(dev, *bo, &p);
   *cpu = p;
   return r;
}

static int submit(ac_drm_device *dev, uint32_t ctx, uint64_t ib_va, uint32_t dwords, uint32_t out_syncobj, uint64_t out_point, uint64_t *seq)
{
   struct drm_amdgpu_cs_chunk_ib ib = {.va_start = ib_va, .ib_bytes = dwords * 4, .ip_type = AMDGPU_HW_IP_COMPUTE, .ip_instance = 0, .ring = 0};
   struct drm_amdgpu_cs_chunk_sem sem = {.handle = out_syncobj};
   struct drm_amdgpu_cs_chunk_syncobj tl = {.handle = out_syncobj, .flags = 0, .point = out_point};
   struct drm_amdgpu_cs_chunk chunks[2];
   int n = 0;
   chunks[n++] = (struct drm_amdgpu_cs_chunk){.chunk_id = AMDGPU_CHUNK_ID_IB, .length_dw = sizeof(ib) / 4, .chunk_data = (uintptr_t)&ib};
   if (out_syncobj && out_point == 0)
      chunks[n++] = (struct drm_amdgpu_cs_chunk){.chunk_id = AMDGPU_CHUNK_ID_SYNCOBJ_OUT, .length_dw = sizeof(sem) / 4, .chunk_data = (uintptr_t)&sem};
   else if (out_syncobj)
      chunks[n++] = (struct drm_amdgpu_cs_chunk){.chunk_id = AMDGPU_CHUNK_ID_SYNCOBJ_TIMELINE_SIGNAL, .length_dw = sizeof(tl) / 4, .chunk_data = (uintptr_t)&tl};
   return ac_drm_cs_submit_raw2(dev, ctx, 0, n, chunks, seq);
}

/* One dispatch into the data buffer, and the fence that belongs to it. */
static int check_fence(ac_drm_device *dev, uint32_t ctx, uint64_t code_va, uint64_t data_va,
                       volatile uint32_t *code_cpu, volatile uint32_t *data_cpu, const char *what)
{
   uint32_t n = build_dispatch(code_cpu, code_va, data_va);
   data_cpu[0] = 0xDEAD0000u;
   uint64_t seq = 0;
   int r = submit(dev, ctx, code_va, n, 0, 0, &seq);
   uint32_t expired = 0;
   if (r == 0)
      r = ac_drm_cs_query_fence_status(dev, ctx, AMDGPU_HW_IP_COMPUTE, 0, 0, seq, 1000000000ull, 0, &expired);
   printf("%-34s: seq %llu, r %d, expired %u, value 0x%08x -> the fence %s\n", what,
          (unsigned long long)seq, r, expired, data_cpu[0], (r == 0 && expired) ? "is there" : "IS NOT THERE");
   return r == 0 && expired;
}

int main(int argc, char **argv)
{
   const char *skip = argc > 1 ? argv[1] : "";
   const int skip_many = strstr(skip, "many") != NULL;
   const int skip_map64 = strstr(skip, "map64") != NULL;
   const int skip_fault = strstr(skip, "fault") != NULL;
   printf("skipping: %s\n", skip_many ? "many " : "", skip_map64 ? "map64 " : "", skip_fault ? "fault" : "");

   ac_drm_device *dev;
   uint32_t major, minor;
   int r = ac_drm_device_initialize(-1, false, &major, &minor, &dev);
   if (r) {
      printf("device: %d\n", r);
      return 1;
   }
   printf("device %s\n", ac_drm_get_marketing_name(dev));

   ac_drm_bo code, data;
   uint32_t code_h, data_h;
   volatile uint32_t *code_cpu, *data_cpu;
   r = make_bo(dev, 4096, &code, &code_h, &code_cpu);
   r |= make_bo(dev, 4096, &data, &data_h, &data_cpu);
   if (r) {
      printf("buffers: %d\n", r);
      return 1;
   }
   uint64_t code_va, data_va;
   amdgpu_va_handle code_vah, data_vah;
   r = ac_drm_va_range_alloc(dev, amdgpu_gpu_va_range_general, 4096, 4096, 0, &code_va, &code_vah, AMDGPU_VA_RANGE_HIGH);
   r |= ac_drm_va_range_alloc(dev, amdgpu_gpu_va_range_general, 4096, 4096, 0, &data_va, &data_vah, AMDGPU_VA_RANGE_HIGH | AMDGPU_VA_RANGE_32_BIT);
   r |= ac_drm_bo_va_op_raw(dev, code_h, 0, 4096, code_va, AMDGPU_VM_PAGE_READABLE | AMDGPU_VM_PAGE_WRITEABLE | AMDGPU_VM_PAGE_EXECUTABLE, AMDGPU_VA_OP_MAP);
   r |= ac_drm_bo_va_op_raw(dev, data_h, 0, 4096, data_va, AMDGPU_VM_PAGE_READABLE | AMDGPU_VM_PAGE_WRITEABLE, AMDGPU_VA_OP_MAP);
   printf("code at 0x%llx, data at 0x%llx\n", (unsigned long long)code_va, (unsigned long long)data_va);

   uint32_t ctx;
   r = ac_drm_cs_ctx_create2(dev, 0, &ctx);
   printf("ctx %d\n", r);

   check_fence(dev, ctx, code_va, data_va, code_cpu, data_cpu, "after the maps");

   if (!skip_many) {
      ac_drm_bo many[100];
      uint32_t h;
      volatile uint32_t *c;
      int made = 0;
      for (; made < 100; made++)
         if (make_bo(dev, 4096, &many[made], &h, &c))
            break;
      printf("100 buffers: %d made\n", made);
      for (int i = 0; i < made; i++)
         ac_drm_bo_free(dev, many[i]);
      check_fence(dev, ctx, code_va, data_va, code_cpu, data_cpu, "after the hundred buffers");
   }

   uint64_t big_va = 0;
   amdgpu_va_handle big_vah = 0;
   ac_drm_bo bigbo;
   uint32_t big_h = 0;
   volatile uint32_t *big_cpu = NULL;
   if (!skip_map64) {
      r = make_bo(dev, 64ull << 20, &bigbo, &big_h, &big_cpu);
      printf("the 64 MB buffer: %d, handle %u\n", r, big_h);
      if (r == 0) {
         r = ac_drm_va_range_alloc(dev, amdgpu_gpu_va_range_general, 64ull << 20, 2ull << 20, 0, &big_va, &big_vah, AMDGPU_VA_RANGE_32_BIT);
         printf("the va for it: 0x%llx (%d)\n", (unsigned long long)big_va, r);
         r = ac_drm_bo_va_op_raw(dev, big_h, 0, 64ull << 20, big_va, AMDGPU_VM_PAGE_READABLE | AMDGPU_VM_PAGE_WRITEABLE, AMDGPU_VA_OP_MAP);
         printf("map 64 MB: %d\n", r);
         check_fence(dev, ctx, code_va, data_va, code_cpu, data_cpu, "after the 64 MB buffer");
      }
   }

   if (!skip_fault) {
      const uint64_t far_off = (64ull << 20) - 4096;
      uint32_t n = build_dispatch(code_cpu, code_va, (big_va ? big_va : 0xffff800000200000ull) + far_off);
      uint64_t seq = 0;
      r = submit(dev, ctx, code_va, n, 0, 0, &seq);
      uint32_t ex = 0;
      if (r == 0)
         r = ac_drm_cs_query_fence_status(dev, ctx, AMDGPU_HW_IP_COMPUTE, 0, 0, seq, 2000000000ull, 0, &ex);
      printf("%-34s: seq %llu, r %d, expired %u -> the fence %s\n", "the dispatch into a page not mapped",
             (unsigned long long)seq, r, ex, (r == 0 && ex) ? "is there" : "IS NOT THERE");
      check_fence(dev, ctx, code_va, data_va, code_cpu, data_cpu, "after the faulting dispatch");
   }

   /* what the bridge's own test does at the end */
   uint32_t so;
   r = ac_drm_cs_create_syncobj2(dev, 0, &so);
   uint32_t n = build_dispatch(code_cpu, code_va, data_va);
   data_cpu[0] = 0xDEAD0000u;
   uint64_t seq = 0;
   r = submit(dev, ctx, code_va, n, so, 0, &seq);
   struct util_sync_provider *sp = ac_drm_device_get_sync_provider(dev);
   uint32_t first = 99;
   int wr = sp->wait(sp, &so, 1, (int64_t)now_ns() + 3000000000ll, RN_UC_SYNCOBJ_WAIT_ALL | RN_UC_SYNCOBJ_WAIT_FOR_SUBMIT, &first);
   uint32_t expired = 0;
   r = ac_drm_cs_query_fence_status(dev, ctx, AMDGPU_HW_IP_COMPUTE, 0, 0, seq, 1000000000ull, 0, &expired);
   printf("%-34s: seq %llu, syncobj wait %d, expired %u, value 0x%08x -> the fence %s\n", "the submit with the syncobj",
          (unsigned long long)seq, wr, expired, data_cpu[0], (r == 0 && expired) ? "is there" : "IS NOT THERE");

   if (big_h)
      ac_drm_bo_free(dev, bigbo);
   ac_drm_cs_destroy_syncobj(dev, so);
   ac_drm_bo_free(dev, data);
   ac_drm_bo_free(dev, code);
   ac_drm_va_range_free(code_vah);
   ac_drm_va_range_free(data_vah);
   ac_drm_cs_ctx_free(dev, ctx);
   ac_drm_device_deinitialize(dev);
   printf("%s\n", failures ? "FAIL" : "PASS");
   return failures ? 2 : 0;
}
