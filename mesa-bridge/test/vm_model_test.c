#include <IOKit/IOKitLib.h>
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "ac_apple_iokit.h"

#define VM_PAGE_SIZE 4096u
#define GC_BASE_DEFAULT 0x1260u
#define SHREG_DEFAULT(reg) (GC_BASE_DEFAULT + (reg) - 0x2c00u)
#define PACKET3(op, n) ((3u << 30) | (((n) & 0x3FFFu) << 16) | (((op) & 0xFFu) << 8))

static int failures;
#define CHECK(cond, ...)                                                                        \
   do {                                                                                         \
      if (!(cond)) {                                                                            \
         fprintf(stderr, "FAILED: " __VA_ARGS__);                                               \
         fprintf(stderr, "\n");                                                                 \
         failures++;                                                                            \
      }                                                                                         \
   } while (0)

static uint64_t monotonic_ns(void)
{
   struct timespec ts;
   clock_gettime(CLOCK_MONOTONIC, &ts);
   return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

static struct rn_uc_compute_caps get_compute_caps(void)
{
   struct rn_uc_compute_caps caps = {
      .pgm_lo = SHREG_DEFAULT(0x1bacu),
      .pgm_rsrc1 = SHREG_DEFAULT(0x1bb2u),
      .pgm_rsrc3 = SHREG_DEFAULT(0x1bc8u),
      .start_x = SHREG_DEFAULT(0x1ba4u),
      .num_workgroups_x = SHREG_DEFAULT(0x1ba7u),
      .resource_limits = SHREG_DEFAULT(0x1bb5u),
      .gc_base = GC_BASE_DEFAULT,
   };
   io_service_t svc = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("RedNaviProbe"));
   if (!svc)
      return caps;
   io_connect_t conn = IO_OBJECT_NULL;
   if (IOServiceOpen(svc, mach_task_self(), RN_UC_TYPE_CONTROL, &conn) == KERN_SUCCESS) {
      struct rn_uc_compute_caps queried = {0};
      size_t out_sz = sizeof(queried);
      if (IOConnectCallStructMethod(conn, RN_UC_COMPUTE_CAPS, NULL, 0, &queried, &out_sz) == KERN_SUCCESS &&
          out_sz == sizeof(queried) && queried.pgm_lo)
         caps = queried;
      IOServiceClose(conn);
   }
   IOObjectRelease(svc);
   return caps;
}

static void fill_store_shader(uint32_t *code, uint64_t target_va, uint32_t val)
{
   uint32_t n = 0;
   code[n++] = 0xBE8000FFu;
   code[n++] = (uint32_t)(target_va & 0xffffffffu);
   code[n++] = 0xBE8100FFu;
   code[n++] = (uint32_t)(target_va >> 32);
   code[n++] = 0x7E020280u; /* v_mov_b32 v1, 0 */
   code[n++] = 0x7E0402FFu;
   code[n++] = val;         /* v_mov_b32 v2, val */
   code[n++] = 0xDC6A0000u; /* global_store_b32 v1, v2, s[0:1] */
   code[n++] = 0x00000201u;
   code[n++] = 0xBC7C0000u; /* s_waitcnt_vscnt null, 0x0 */
   code[n++] = 0xBFB00000u; /* s_endpgm */
   while (n < 64)
      code[n++] = 0xBF9F0000u;
}

static void fill_load_store_shader(uint32_t *code, uint64_t src_va, uint64_t dst_va)
{
   uint32_t n = 0;
   code[n++] = 0xBE8000FFu;
   code[n++] = (uint32_t)(src_va & 0xffffffffu);
   code[n++] = 0xBE8100FFu;
   code[n++] = (uint32_t)(src_va >> 32);
   code[n++] = 0x7E020280u; /* v_mov_b32 v1, 0 */
   code[n++] = 0xDC520000u; /* global_load_b32 v2, v1, s[0:1] */
   code[n++] = 0x02000001u;
   code[n++] = 0xBF8903F7u; /* s_waitcnt vmcnt(0) */
   code[n++] = 0xBE8000FFu;
   code[n++] = (uint32_t)(dst_va & 0xffffffffu);
   code[n++] = 0xBE8100FFu;
   code[n++] = (uint32_t)(dst_va >> 32);
   code[n++] = 0xDC6A0000u; /* global_store_b32 v1, v2, s[0:1] */
   code[n++] = 0x00000201u;
   code[n++] = 0xBC7C0000u; /* s_waitcnt_vscnt null, 0x0 */
   code[n++] = 0xBFB00000u; /* s_endpgm */
   while (n < 64)
      code[n++] = 0xBF9F0000u;
}

static uint32_t fill_dispatch_ib(uint32_t *ib, const struct rn_uc_compute_caps *cc, uint64_t shader_va)
{
   uint32_t n = 0;
   ib[n++] = PACKET3(0x76, 2);
   ib[n++] = cc->pgm_lo;
   ib[n++] = (uint32_t)(shader_va >> 8);
   ib[n++] = (uint32_t)((shader_va >> 40) & 0xffu);
   ib[n++] = PACKET3(0x76, 2);
   ib[n++] = cc->pgm_rsrc1;
   ib[n++] = 0x002C0000u;
   ib[n++] = 0x00000080u;
   ib[n++] = PACKET3(0x76, 1);
   ib[n++] = cc->pgm_rsrc3;
   ib[n++] = 0;
   ib[n++] = PACKET3(0x76, 3);
   ib[n++] = cc->start_x;
   ib[n++] = 0;
   ib[n++] = 0;
   ib[n++] = 0;
   ib[n++] = PACKET3(0x76, 3);
   ib[n++] = cc->num_workgroups_x;
   ib[n++] = 1;
   ib[n++] = 1;
   ib[n++] = 1;
   ib[n++] = PACKET3(0x76, 6);
   ib[n++] = cc->resource_limits;
   ib[n++] = 0;
   ib[n++] = 0xFFFFFFFFu;
   ib[n++] = 0xFFFFFFFFu;
   ib[n++] = 0;
   ib[n++] = 0xFFFFFFFFu;
   ib[n++] = 0xFFFFFFFFu;
   ib[n++] = PACKET3(0x15, 3);
   ib[n++] = 1;
   ib[n++] = 1;
   ib[n++] = 1;
   ib[n++] = 0x00000001u | 0x00000004u | 0x00000040u | 0x00008000u;
   return n;
}

static int submit_compute(ac_drm_device *dev, uint32_t ctx_id, uint64_t ib_va, uint32_t ib_dwords,
                          uint32_t in_syncobj, uint32_t out_syncobj, bool wait_fence)
{
   struct drm_amdgpu_cs_chunk chunks[3];
   struct drm_amdgpu_cs_chunk_ib ib_chunk = {
      .va_start = ib_va,
      .ib_bytes = ib_dwords * 4u,
      .ip_type = AMDGPU_HW_IP_COMPUTE,
   };
   struct drm_amdgpu_cs_chunk_sem sem_in = {.handle = in_syncobj};
   struct drm_amdgpu_cs_chunk_sem sem_out = {.handle = out_syncobj};
   int nchunks = 0;
   chunks[nchunks++] = (struct drm_amdgpu_cs_chunk){
      .chunk_id = AMDGPU_CHUNK_ID_IB,
      .length_dw = sizeof(ib_chunk) / 4u,
      .chunk_data = (uintptr_t)&ib_chunk,
   };
   if (in_syncobj) {
      chunks[nchunks++] = (struct drm_amdgpu_cs_chunk){
         .chunk_id = AMDGPU_CHUNK_ID_SYNCOBJ_IN,
         .length_dw = sizeof(sem_in) / 4u,
         .chunk_data = (uintptr_t)&sem_in,
      };
   }
   if (out_syncobj) {
      chunks[nchunks++] = (struct drm_amdgpu_cs_chunk){
         .chunk_id = AMDGPU_CHUNK_ID_SYNCOBJ_OUT,
         .length_dw = sizeof(sem_out) / 4u,
         .chunk_data = (uintptr_t)&sem_out,
      };
   }
   uint64_t seq = 0;
   int r = ac_drm_cs_submit_raw2(dev, ctx_id, 0, nchunks, chunks, &seq);
   if (r)
      return r;
   if (!wait_fence)
      return 0;
   uint32_t expired = 0;
   r = ac_drm_cs_query_fence_status(dev, ctx_id, AMDGPU_HW_IP_COMPUTE, 0, 0, seq, 5000000000ull, 0, &expired);
   if (r)
      return r;
   return expired ? 0 : -ETIME;
}

static void test_gpu_clock(ac_drm_device *dev, uint32_t caps)
{
   if (!(caps & RN_CAP_GPU_CLOCK)) {
      printf("gpu_clock: SKIP (RN_CAP_GPU_CLOCK unset)\n");
      return;
   }
   uint64_t t1 = 0, t2 = 0;
   int r1 = ac_drm_query_info(dev, AMDGPU_INFO_TIMESTAMP, sizeof(t1), &t1);
   usleep(1000);
   int r2 = ac_drm_query_info(dev, AMDGPU_INFO_TIMESTAMP, sizeof(t2), &t2);
   CHECK(r1 == 0 && r2 == 0 && t2 > t1, "gpu_clock: r1=%d r2=%d t1=%llu t2=%llu", r1, r2,
         (unsigned long long)t1, (unsigned long long)t2);
   if (r1 == 0 && r2 == 0 && t2 > t1)
      printf("gpu_clock: PASS (delta=%llu ticks)\n", (unsigned long long)(t2 - t1));
}

static uint32_t bo_handle(ac_drm_device *dev, ac_drm_bo bo)
{
   uint32_t h = 0;
   CHECK(ac_drm_bo_export(dev, bo, amdgpu_bo_handle_type_kms, &h) == 0 && h != 0, "bo_export kms");
   return h;
}

static void test_prt(ac_drm_device *dev, uint32_t caps, const struct rn_uc_compute_caps *cc)
{
   uint64_t va_start = 0, va_end = 0;
   CHECK(ac_drm_va_range_query(dev, amdgpu_gpu_va_range_general, &va_start, &va_end) == 0,
         "va_range_query failed");

   uint64_t prt_va = 0;
   amdgpu_va_handle prt_vah = NULL;
   CHECK(ac_drm_va_range_alloc(dev, amdgpu_gpu_va_range_general, 3u * VM_PAGE_SIZE, VM_PAGE_SIZE, 0,
                               &prt_va, &prt_vah, 0) == 0,
         "va_range_alloc prt failed");

   if (!(caps & RN_CAP_PRT)) {
      int r = ac_drm_bo_va_op_raw(dev, 0, 0, VM_PAGE_SIZE, prt_va, AMDGPU_VM_PAGE_PRT, AMDGPU_VA_OP_MAP);
      CHECK(r == 0, "expected legacy no-op 0 for PRT map without RN_CAP_PRT, got %d", r);
      ac_drm_va_range_free(prt_vah);
      printf("prt: SKIP (RN_CAP_PRT unset; fallback verified)\n");
      return;
   }

   /* Wait until RN_CAP_PRT boot-arg splits the 47-bit window at 1<<46 */
   if (va_end == (1ull << 46)) {
      uint8_t wa_buf[5] = {0, 0xaa, 0xaa, 0xaa, 0xaa};
      CHECK(ac_drm_query_sw_info(dev, amdgpu_sw_info_address_prt_wa_control_bit, wa_buf) == 0 &&
               wa_buf[0] == 46u && wa_buf[1] == 0xaa,
            "prt_wa_bit expected 46, got %u", wa_buf[0]);
   }

   ac_drm_bo ctrl_bo = {0}, data_bo = {0};
   void *ctrl_cpu = NULL, *data_cpu = NULL;
   uint64_t ctrl_va = 0;
   amdgpu_va_handle ctrl_vah = NULL;
   uint32_t ctx = 0;

   CHECK(ac_drm_bo_alloc(dev, &(struct amdgpu_bo_alloc_request){.alloc_size = 8u * VM_PAGE_SIZE, .preferred_heap = AMDGPU_GEM_DOMAIN_GTT}, &ctrl_bo) == 0,
         "ctrl_bo alloc");
   CHECK(ac_drm_bo_alloc(dev, &(struct amdgpu_bo_alloc_request){.alloc_size = 3u * VM_PAGE_SIZE, .preferred_heap = AMDGPU_GEM_DOMAIN_GTT}, &data_bo) == 0,
         "data_bo alloc");
   uint32_t ctrl_h = bo_handle(dev, ctrl_bo);
   uint32_t data_h = bo_handle(dev, data_bo);
   CHECK(ac_drm_bo_cpu_map(dev, ctrl_bo, &ctrl_cpu) == 0 && ac_drm_bo_cpu_map(dev, data_bo, &data_cpu) == 0,
         "bo cpu_map");
   CHECK(ac_drm_va_range_alloc(dev, amdgpu_gpu_va_range_general, 8u * VM_PAGE_SIZE, VM_PAGE_SIZE, 0, &ctrl_va, &ctrl_vah, 0) == 0,
         "ctrl va_range_alloc");
   CHECK(ac_drm_bo_va_op_raw(dev, ctrl_h, 0, 8u * VM_PAGE_SIZE, ctrl_va,
                             AMDGPU_VM_PAGE_READABLE | AMDGPU_VM_PAGE_WRITEABLE | AMDGPU_VM_PAGE_EXECUTABLE,
                             AMDGPU_VA_OP_MAP) == 0,
         "ctrl bo_va_op_raw MAP");
   CHECK(ac_drm_cs_ctx_create2(dev, 0, &ctx) == 0, "cs_ctx_create2");

   uint32_t *ctrl_dw = ctrl_cpu;
   volatile uint32_t *dst_dw = (volatile uint32_t *)((char *)ctrl_cpu + 4u * VM_PAGE_SIZE);
   uint32_t *data_dw = data_cpu;
   const uint64_t store_shader_va = ctrl_va + 0u * VM_PAGE_SIZE;
   const uint64_t load_shader_va = ctrl_va + 1u * VM_PAGE_SIZE;
   const uint64_t store_ib_va = ctrl_va + 2u * VM_PAGE_SIZE;
   const uint64_t load_ib_va = ctrl_va + 3u * VM_PAGE_SIZE;
   const uint64_t dst_va = ctrl_va + 4u * VM_PAGE_SIZE;
   const uint64_t p0_va = prt_va + 0u * VM_PAGE_SIZE;
   const uint64_t p1_va = prt_va + 1u * VM_PAGE_SIZE;
   const uint64_t p2_va = prt_va + 2u * VM_PAGE_SIZE;

   /* 1. Map 3 pages as PRT; verify read returns 0 and write is dropped cleanly */
   CHECK(ac_drm_bo_va_op_raw(dev, 0, 0, 3u * VM_PAGE_SIZE, prt_va, AMDGPU_VM_PAGE_PRT, AMDGPU_VA_OP_MAP) == 0,
         "PRT map 3 pages");
   dst_dw[0] = 0xDEAD0000u;
   fill_load_store_shader(ctrl_dw + (1u * VM_PAGE_SIZE) / 4u, p1_va, dst_va);
   uint32_t load_ib_n = fill_dispatch_ib(ctrl_dw + (3u * VM_PAGE_SIZE) / 4u, cc, load_shader_va);
   CHECK(submit_compute(dev, ctx, load_ib_va, load_ib_n, 0, 0, true) == 0, "PRT load dispatch");
   CHECK(dst_dw[0] == 0x00000000u, "PRT page read expected 0, got 0x%08x", dst_dw[0]);

   fill_store_shader(ctrl_dw, p1_va, 0xCAFEBABEu);
   uint32_t store_ib_n = fill_dispatch_ib(ctrl_dw + (2u * VM_PAGE_SIZE) / 4u, cc, store_shader_va);
   CHECK(submit_compute(dev, ctx, store_ib_va, store_ib_n, 0, 0, true) == 0, "PRT store dispatch");
   dst_dw[0] = 0xDEAD0000u;
   CHECK(submit_compute(dev, ctx, load_ib_va, load_ib_n, 0, 0, true) == 0, "PRT post-store load dispatch");
   CHECK(dst_dw[0] == 0x00000000u, "PRT page after store expected 0, got 0x%08x", dst_dw[0]);

   /* 2. REPLACE 3 pages with data_bo, verify stores/loads, then REPLACE middle page with PRT */
   data_dw[0] = 0x11111111u;
   data_dw[VM_PAGE_SIZE / 4u] = 0x22222222u;
   data_dw[(2u * VM_PAGE_SIZE) / 4u] = 0x33333333u;
   CHECK(ac_drm_bo_va_op_raw(dev, data_h, 0, 3u * VM_PAGE_SIZE, prt_va,
                             AMDGPU_VM_PAGE_READABLE | AMDGPU_VM_PAGE_WRITEABLE, AMDGPU_VA_OP_REPLACE) == 0,
         "REPLACE 3 pages with BO");
   fill_store_shader(ctrl_dw, p0_va, 0x600DC0DEu);
   CHECK(submit_compute(dev, ctx, store_ib_va, store_ib_n, 0, 0, true) == 0, "BO page 0 store dispatch");
   CHECK(data_dw[0] == 0x600DC0DEu, "BO page 0 expected 0x600DC0DE, got 0x%08x", data_dw[0]);

   CHECK(ac_drm_bo_va_op_raw(dev, 0, 0, VM_PAGE_SIZE, p1_va, AMDGPU_VM_PAGE_PRT, AMDGPU_VA_OP_REPLACE) == 0,
         "REPLACE middle page with PRT");
   dst_dw[0] = 0xDEAD0000u;
   CHECK(submit_compute(dev, ctx, load_ib_va, load_ib_n, 0, 0, true) == 0, "mid PRT load dispatch");
   CHECK(dst_dw[0] == 0x00000000u, "mid PRT expected 0, got 0x%08x", dst_dw[0]);

   fill_store_shader(ctrl_dw, p1_va, 0xCAFEBABEu);
   CHECK(submit_compute(dev, ctx, store_ib_va, store_ib_n, 0, 0, true) == 0, "mid PRT store dispatch");
   CHECK(data_dw[VM_PAGE_SIZE / 4u] == 0x22222222u, "backing page 1 corrupted: 0x%08x", data_dw[VM_PAGE_SIZE / 4u]);

   fill_load_store_shader(ctrl_dw + (1u * VM_PAGE_SIZE) / 4u, p2_va, dst_va);
   dst_dw[0] = 0xDEAD0000u;
   CHECK(submit_compute(dev, ctx, load_ib_va, load_ib_n, 0, 0, true) == 0, "page 2 post-split load");
   CHECK(dst_dw[0] == 0x33333333u, "page 2 expected 0x33333333, got 0x%08x", dst_dw[0]);

   /* 3. CLEAR the 3-page window */
   CHECK(ac_drm_bo_va_op_raw(dev, 0, 0, 3u * VM_PAGE_SIZE, prt_va, 0, AMDGPU_VA_OP_CLEAR) == 0,
         "CLEAR 3-page window");

   CHECK(ac_drm_bo_va_op_raw(dev, 0, 0, 8u * VM_PAGE_SIZE, ctrl_va, 0, AMDGPU_VA_OP_UNMAP) == 0,
         "unmap ctrl_bo");
   ac_drm_cs_ctx_free(dev, ctx);
   ac_drm_va_range_free(ctrl_vah);
   ac_drm_va_range_free(prt_vah);
   ac_drm_bo_cpu_unmap(dev, data_bo);
   ac_drm_bo_cpu_unmap(dev, ctrl_bo);
   ac_drm_bo_free(dev, data_bo);
   ac_drm_bo_free(dev, ctrl_bo);
   printf("prt: PASS\n");
}

static void test_share(ac_drm_device *dev1, uint32_t caps, const struct rn_uc_compute_caps *cc)
{
   struct util_sync_provider *sp1 = ac_drm_device_get_sync_provider(dev1);
   if (!(caps & RN_CAP_SHARE)) {
      ac_drm_bo bo = {0};
      CHECK(ac_drm_bo_alloc(dev1, &(struct amdgpu_bo_alloc_request){.alloc_size = VM_PAGE_SIZE, .preferred_heap = AMDGPU_GEM_DOMAIN_GTT}, &bo) == 0,
            "share fallback bo_alloc");
      uint32_t sh = 0, s_handle = 0;
      CHECK(ac_drm_bo_export(dev1, bo, amdgpu_bo_handle_type_dma_buf_fd, &sh) == -EOPNOTSUPP,
            "expected -EOPNOTSUPP for bo_export without RN_CAP_SHARE");
      CHECK(ac_drm_cs_create_syncobj2(dev1, 0, &s_handle) == 0, "create syncobj fallback");
      int fd = -1;
      errno = 0;
      CHECK(sp1->handle_to_fd(sp1, s_handle, &fd) == -1 && errno == ENOSYS,
            "expected handle_to_fd -1/ENOSYS without RN_CAP_SHARE (errno=%d)", errno);
      CHECK(ac_drm_cs_syncobj_export_sync_file(dev1, s_handle, &fd) == -ENOSYS,
            "expected export_sync_file -ENOSYS without RN_CAP_SHARE");
      ac_drm_cs_destroy_syncobj(dev1, s_handle);
      ac_drm_bo_free(dev1, bo);
      sp1->finalize(sp1);
      printf("share: SKIP (RN_CAP_SHARE unset; fallback verified)\n");
      return;
   }

   uint32_t maj = 0, min = 0;
   ac_drm_device *dev2 = NULL;
   CHECK(ac_drm_device_initialize(-1, false, &maj, &min, &dev2) == 0 && dev2, "open second device");
   if (!dev2) {
      sp1->finalize(sp1);
      return;
   }
   struct util_sync_provider *sp2 = ac_drm_device_get_sync_provider(dev2);

   ac_drm_bo bo1 = {0}, ib_bo = {0};
   void *bo1_cpu = NULL, *bo2_cpu = NULL, *ib_cpu = NULL;
   CHECK(ac_drm_bo_alloc(dev1, &(struct amdgpu_bo_alloc_request){.alloc_size = 2u * VM_PAGE_SIZE, .preferred_heap = AMDGPU_GEM_DOMAIN_GTT}, &bo1) == 0,
         "alloc shared bo1");
   CHECK(ac_drm_bo_alloc(dev1, &(struct amdgpu_bo_alloc_request){.alloc_size = 2u * VM_PAGE_SIZE, .preferred_heap = AMDGPU_GEM_DOMAIN_GTT}, &ib_bo) == 0,
         "alloc ib_bo");
   uint32_t bo1_h = bo_handle(dev1, bo1);
   uint32_t ib_h = bo_handle(dev1, ib_bo);
   CHECK(ac_drm_bo_cpu_map(dev1, bo1, &bo1_cpu) == 0 && ac_drm_bo_cpu_map(dev1, ib_bo, &ib_cpu) == 0,
         "map dev1 BOs");

   struct amdgpu_bo_metadata meta = {.flags = 0x55AA1122ull, .tiling_info = 0x87654321ull, .size_metadata = 8};
   meta.umd_metadata[0] = 0x12345678u;
   meta.umd_metadata[1] = 0x9abcdef0u;
   CHECK(ac_drm_bo_set_metadata(dev1, bo1_h, &meta) == 0, "set metadata");

   uint32_t bo_fd = 0;
   CHECK(ac_drm_bo_export(dev1, bo1, amdgpu_bo_handle_type_dma_buf_fd, &bo_fd) == 0 && (int)bo_fd >= 0,
         "bo_export dma_buf_fd");

   struct ac_drm_bo_import_result imp_a = {0}, imp_b = {0};
   CHECK(ac_drm_bo_import(dev2, amdgpu_bo_handle_type_dma_buf_fd, bo_fd, &imp_a) == 0, "import 1");
   CHECK(ac_drm_bo_import(dev2, amdgpu_bo_handle_type_dma_buf_fd, bo_fd, &imp_b) == 0, "import 2 (MSG_PEEK)");
   uint32_t imp_a_h = bo_handle(dev2, imp_a.bo);
   struct amdgpu_bo_info qinfo = {0};
   CHECK(ac_drm_bo_query_info(dev2, imp_a_h, &qinfo) == 0 &&
            qinfo.metadata.flags == meta.flags && qinfo.metadata.tiling_info == meta.tiling_info &&
            qinfo.metadata.size_metadata == 8 && qinfo.metadata.umd_metadata[0] == 0x12345678u,
         "imported metadata mismatch");
   uint32_t bad_sync = 0;
   CHECK(ac_drm_cs_import_syncobj(dev2, (int)bo_fd, &bad_sync) == -EINVAL, "wrong-kind bo->syncobj");

   CHECK(ac_drm_bo_cpu_map(dev2, imp_a.bo, &bo2_cpu) == 0, "map dev2 imported bo");

   /* Syncobj + sync-file sharing and cross-VMID compute signaling */
   uint32_t sync1 = 0, sync2 = 0;
   int sync_fd = -1, sf_fd = -1;
   CHECK(ac_drm_cs_create_syncobj2(dev1, 0, &sync1) == 0, "create sync1");
   CHECK(sp1->handle_to_fd(sp1, sync1, &sync_fd) == 0 && sync_fd >= 0, "syncobj handle_to_fd");
   CHECK(ac_drm_cs_import_syncobj(dev2, sync_fd, &sync2) == 0 && sync2 != 0, "import sync2");

   uint64_t va_bo1 = 0, va_ib1 = 0;
   amdgpu_va_handle vah_bo1 = NULL, vah_ib1 = NULL;
   uint32_t ctx1 = 0;
   CHECK(ac_drm_va_range_alloc(dev1, amdgpu_gpu_va_range_general, 2u * VM_PAGE_SIZE, VM_PAGE_SIZE, 0, &va_bo1, &vah_bo1, 0) == 0 &&
            ac_drm_va_range_alloc(dev1, amdgpu_gpu_va_range_general, 2u * VM_PAGE_SIZE, VM_PAGE_SIZE, 0, &va_ib1, &vah_ib1, 0) == 0,
         "alloc va dev1");
   CHECK(ac_drm_bo_va_op_raw(dev1, bo1_h, 0, 2u * VM_PAGE_SIZE, va_bo1,
                             AMDGPU_VM_PAGE_READABLE | AMDGPU_VM_PAGE_WRITEABLE, AMDGPU_VA_OP_MAP) == 0 &&
            ac_drm_bo_va_op_raw(dev1, ib_h, 0, 2u * VM_PAGE_SIZE, va_ib1,
                                AMDGPU_VM_PAGE_READABLE | AMDGPU_VM_PAGE_WRITEABLE | AMDGPU_VM_PAGE_EXECUTABLE,
                                AMDGPU_VA_OP_MAP) == 0,
         "map va dev1");
   CHECK(ac_drm_cs_ctx_create2(dev1, 0, &ctx1) == 0, "ctx dev1");

   *(volatile uint32_t *)bo1_cpu = 0xDEAD0000u;
   fill_store_shader((uint32_t *)ib_cpu, va_bo1, 0x600DC0DEu);
   uint32_t ib_n = fill_dispatch_ib((uint32_t *)((char *)ib_cpu + VM_PAGE_SIZE), cc, va_ib1);
   CHECK(submit_compute(dev1, ctx1, va_ib1 + VM_PAGE_SIZE, ib_n, 0, sync1, false) == 0,
         "submit dev1 signaling shared syncobj");
   CHECK(ac_drm_cs_syncobj_wait(dev2, &sync2, 1, (int64_t)(monotonic_ns() + 5000000000ull), 0, NULL) == 0,
         "dev2 wait on shared sync2");
   CHECK(*(volatile uint32_t *)bo2_cpu == 0x600DC0DEu, "dev2 saw 0x%08x expected 0x600DC0DE",
         *(volatile uint32_t *)bo2_cpu);

   CHECK(ac_drm_cs_syncobj_export_sync_file(dev1, sync1, &sf_fd) == 0 && sf_fd >= 0, "export sync_file");
   uint32_t sync2_sf = 0;
   CHECK(ac_drm_cs_create_syncobj2(dev2, 0, &sync2_sf) == 0, "create sync2_sf");
   CHECK(ac_drm_cs_syncobj_import_sync_file(dev2, sync2_sf, sf_fd) == 0, "import sync_file");
   CHECK(ac_drm_cs_syncobj_wait(dev2, &sync2_sf, 1, (int64_t)(monotonic_ns() + 5000000000ull), 0, NULL) == 0,
         "wait imported sync_file");
   CHECK(sp2->reset(sp2, &sync2_sf, 1) == 0, "reset sync2_sf");
   CHECK(ac_drm_cs_syncobj_import_sync_file(dev2, sync2_sf, -1) == 0, "import -1 sync_file");
   CHECK(ac_drm_cs_syncobj_wait(dev2, &sync2_sf, 1, 0, 0, NULL) == 0, "wait signaled(-1) sync_file");

   close((int)bo_fd);
   close(sync_fd);
   close(sf_fd);
   ac_drm_cs_destroy_syncobj(dev2, sync2_sf);
   ac_drm_cs_destroy_syncobj(dev2, sync2);
   ac_drm_cs_destroy_syncobj(dev1, sync1);
   ac_drm_bo_va_op_raw(dev1, 0, 0, 2u * VM_PAGE_SIZE, va_bo1, 0, AMDGPU_VA_OP_UNMAP);
   ac_drm_bo_va_op_raw(dev1, 0, 0, 2u * VM_PAGE_SIZE, va_ib1, 0, AMDGPU_VA_OP_UNMAP);
   ac_drm_cs_ctx_free(dev1, ctx1);
   ac_drm_va_range_free(vah_bo1);
   ac_drm_va_range_free(vah_ib1);
   ac_drm_bo_cpu_unmap(dev2, imp_a.bo);
   ac_drm_bo_cpu_unmap(dev1, ib_bo);
   ac_drm_bo_cpu_unmap(dev1, bo1);
   ac_drm_bo_free(dev2, imp_a.bo);
   ac_drm_bo_free(dev2, imp_b.bo);
   ac_drm_bo_free(dev1, ib_bo);
   ac_drm_bo_free(dev1, bo1);
   sp2->finalize(sp2);
   ac_drm_device_deinitialize(dev2);
   sp1->finalize(sp1);
   printf("share: PASS\n");
}

int main(void)
{
   uint32_t maj = 0, min = 0;
   ac_drm_device *dev = NULL;
   int r = ac_drm_device_initialize(-1, false, &maj, &min, &dev);
   if (r || !dev) {
      fprintf(stderr, "ac_drm_device_initialize failed: %d\n", r);
      return 1;
   }

   uint32_t caps = ac_apple_caps(dev);
   uint8_t wa_buf[5] = {0, 0xaa, 0xaa, 0xaa, 0xaa};
   CHECK(ac_drm_query_sw_info(dev, amdgpu_sw_info_address_prt_wa_control_bit, wa_buf) == 0,
         "query_sw_info prt_wa_bit failed");
   CHECK(wa_buf[1] == 0xaa && wa_buf[2] == 0xaa && wa_buf[3] == 0xaa && wa_buf[4] == 0xaa,
         "prt_wa_bit overwrote neighbor bytes");
   if (!(caps & RN_CAP_PRT))
      CHECK(wa_buf[0] == 0xffu, "expected prt_wa_bit=0xff when RN_CAP_PRT off, got 0x%x", wa_buf[0]);

   printf("RedNavi VM model caps=0x%x (gpu_clock=%u prt=%u share=%u) prt_wa_bit=0x%x\n",
          caps, !!(caps & RN_CAP_GPU_CLOCK), !!(caps & RN_CAP_PRT), !!(caps & RN_CAP_SHARE), wa_buf[0]);

   struct rn_uc_compute_caps cc = get_compute_caps();
   test_gpu_clock(dev, caps);
   test_prt(dev, caps, &cc);
   test_share(dev, caps, &cc);

   ac_drm_device_deinitialize(dev);
   printf("vm_model_test: %s (%d failures)\n", failures ? "FAIL" : "PASS", failures);
   return failures ? 1 : 0;
}
