// Exercise the real bridge with fake IOKit replies. No user client is opened.
#include <IOKit/IOKitLib.h>
#include <assert.h>

static kern_return_t mock_call(mach_port_t connection, uint32_t selector, const void *input,
                               size_t input_size, void *output, size_t *output_size);
#define IOConnectCallStructMethod mock_call
#include "../src/ac_apple_iokit.c"
#undef IOConnectCallStructMethod

static kern_return_t reply;
static struct rn_uc_wait_seq_result fence;
static unsigned submits;
static unsigned wait_calls;
static unsigned query_calls;
static unsigned mock_query_fail_call;
static uint32_t mock_last_query_flags;
static uint64_t mock_query_point;
static unsigned transfer_calls;
static kern_return_t extended_info_result = KERN_SUCCESS;
static unsigned extended_info_calls, legacy_info_calls;
static uint32_t info_version = RN_UAPI_VERSION;
static size_t info_size = sizeof(struct rn_uc_info);
static uint32_t mock_caps;
static uint32_t mock_next_bo = 1;
static uint32_t mock_next_sync = 120u;
static uint32_t mock_last_map_handle, mock_last_map_flags;
static uint64_t mock_last_map_va, mock_last_map_offset, mock_last_map_size;
static uint64_t mock_last_unmap_va, mock_last_unmap_size;
static unsigned mock_va_map_calls, mock_va_unmap_calls;
static size_t mock_caps_size = sizeof(struct rn_uc_caps);
static unsigned mock_bo_export_calls, mock_bo_import_calls;
static unsigned mock_syncobj_export_calls, mock_syncobj_import_calls;
static unsigned mock_syncobj_export_fence_calls, mock_syncobj_import_fence_calls;
static struct rn_uc_bo_export mock_last_bo_export;
static struct rn_uc_share_token mock_bo_token = {0x1122334455667788ull, 0x99aabbccddeeff00ull};
static struct rn_uc_share_token mock_sync_token = {0xaa00112233445566ull, 0xbb778899ccddeeffull};
static struct rn_uc_syncobj_fence_import mock_last_import_fence;
static struct rn_uc_fence_ref mock_export_fence = {0x42u, 0x1234u, RN_FENCE_PENDING, 0};
static unsigned mock_shared_v2_calls;
static struct rn_uc_shared_surface_req_v2 mock_last_shared_v2;
static struct rn_uc_shared_surface_resp_v2 mock_shared_v2_resp;
static bool mock_memory_info_supported = true;
static bool mock_reset_state_supported = true;
static size_t mock_reset_state_size = sizeof(struct rn_uc_reset_state);
static struct rn_uc_reset_state mock_reset_state;
static uint32_t mock_vram_lost_counter;
static uint32_t mock_sensor_reply = 55000u;
static kern_return_t mock_sensor_status = KERN_SUCCESS;
static struct rn_uc_diag mock_diag;
static uint64_t mock_syncobj_query_point = 5u;
static unsigned mock_wait_seq_calls;
static uint32_t mock_wait_seqs[8];
static unsigned mock_gfx_submit_calls;
static uint32_t mock_gfx_submit_ib_counts[8];
static uint32_t mock_gfx_submit_in_counts[8];
static uint32_t mock_gfx_submit_out_counts[8];
static bool mock_relax_gfx_chain_check;
static bool mock_relax_wait_seq_check;

struct submit_capture {
   struct ac_drm_device *dev;
   struct amdgpu_bo *tracked_bo;
   struct rn_uc_submit packets[2];
   unsigned count;
   uint32_t recycle_handle;
   bool fail_final;
};
static struct submit_capture *mock_capture;

static void *recycle_submit_output(void *data)
{
   struct submit_capture *capture = data;
   assert(ac_drm_cs_destroy_syncobj(capture->dev, capture->recycle_handle) == 0);
   mock_next_sync = capture->recycle_handle;
   uint32_t handle = 0;
   assert(ac_drm_cs_create_syncobj2(capture->dev, RN_UC_SYNCOBJ_CREATE_SIGNALED, &handle) == 0);
   assert(handle == capture->recycle_handle);
   return NULL;
}

static kern_return_t mock_call(mach_port_t connection, uint32_t selector, const void *input,
                               size_t input_size, void *output, size_t *output_size)
{
   assert((connection == 1 || connection == 2) && (!input_size || input));
   switch (selector) {
   case RN_UC_INFO: {
      assert(output && output_size && *output_size == sizeof(struct rn_uc_info));
      if (input_size) {
         const struct rn_uc_info_request *request = input;
         assert(input_size == sizeof(*request) && request->flags == RN_INFO_SCANOUT_THIRD_SLOT);
         extended_info_calls++;
         if (extended_info_result != KERN_SUCCESS)
            return extended_info_result;
      } else {
         assert(!input);
         legacy_info_calls++;
      }
      const struct rn_uc_info info = {.version = info_version};
      memcpy(output, &info, info_size < sizeof(info) ? info_size : sizeof(info));
      *output_size = info_size;
      return KERN_SUCCESS;
   }
   case RN_UC_SYNCOBJ_WAIT: {
      const struct rn_uc_syncobj_wait *wait = input;
      assert(output && output_size);
      assert(input_size == sizeof(*wait) && *output_size == sizeof(struct rn_uc_syncobj_wait_result));
      assert(wait->count >= 1 && wait->count <= RN_UC_SYNC_MAX);
      wait_calls++;
      if (reply == KERN_SUCCESS) *(struct rn_uc_syncobj_wait_result *)output = (struct rn_uc_syncobj_wait_result){0};
      return reply;
   }
   case RN_UC_SYNCOBJ_QUERY: {
      const struct rn_uc_syncobj_array *in = input;
      struct rn_uc_syncobj_array *out = output;
      assert(input_size == sizeof(*in) && output && output_size && *output_size == sizeof(*out));
      assert(in->count >= 1 && in->count <= RN_UC_SYNC_MAX);
      query_calls++;
      mock_last_query_flags = in->flags;
      if (query_calls == mock_query_fail_call)
         return kIOReturnBadArgument;
      memcpy(out, in, sizeof(*out));
      const uint64_t pt = mock_query_point ? mock_query_point : mock_syncobj_query_point;
      for (uint32_t i = 0; i < in->count; i++)
         out->points[i] = pt;
      return reply;
   }
   case RN_UC_SYNCOBJ_TRANSFER: {
      const struct rn_uc_syncobj_transfer *t = input;
      assert(input_size == sizeof(*t));
      assert(t->src_handle != 0 && t->dst_handle != 0);
      transfer_calls++;
      return reply;
   }
   case RN_UC_SYNCOBJ_CREATE: {
      assert(input_size == sizeof(struct rn_uc_syncobj_create) && output && output_size && *output_size == sizeof(struct rn_uc_syncobj_create_result));
      *(struct rn_uc_syncobj_create_result *)output = (struct rn_uc_syncobj_create_result){mock_next_sync++, 0};
      return reply;
   }
   case RN_UC_SYNCOBJ_SIGNAL:
   case RN_UC_SYNCOBJ_RESET:
      assert(input_size == sizeof(struct rn_uc_syncobj_array));
      return reply;
   case RN_UC_SYNCOBJ_DESTROY:
      assert(input_size == sizeof(struct rn_uc_syncobj_destroy));
      return reply;
   case RN_UC_INFO_QUERY: {
      const struct drm_amdgpu_info *req = input;
      assert(input_size == sizeof(*req));
      if (req->query == AMDGPU_INFO_VIDEO_CAPS) {
         assert(req->video_cap.type == AMDGPU_INFO_VIDEO_CAPS_DECODE);
         assert(*output_size == sizeof(struct drm_amdgpu_info_video_caps));
         struct drm_amdgpu_info_video_caps caps;
         memset(&caps, 0, sizeof(caps));
         caps.codec_info[AMDGPU_INFO_VIDEO_CAPS_CODEC_IDX_MPEG4_AVC].valid = 1;
         caps.codec_info[AMDGPU_INFO_VIDEO_CAPS_CODEC_IDX_HEVC].valid = 1;
         caps.codec_info[AMDGPU_INFO_VIDEO_CAPS_CODEC_IDX_AV1].valid = 1;
         memcpy(output, &caps, sizeof(caps));
         return reply;
      }
      if (req->query == AMDGPU_INFO_MEMORY) {
         if (!mock_memory_info_supported)
            return kIOReturnUnsupported;
         assert(*output_size == sizeof(struct drm_amdgpu_memory_info));
         struct drm_amdgpu_memory_info mem;
         memset(&mem, 0, sizeof(mem));
         mem.vram.total_heap_size = 8ull << 30;
         mem.vram.usable_heap_size = 7ull << 30;
         mem.vram.heap_usage = 128ull << 20;
         mem.vram.max_allocation = 2ull << 30;
         mem.cpu_accessible_vram.total_heap_size = 256ull << 20;
         mem.cpu_accessible_vram.usable_heap_size = 256ull << 20;
         mem.cpu_accessible_vram.heap_usage = 16ull << 20;
         mem.cpu_accessible_vram.max_allocation = 256ull << 20;
         mem.gtt.total_heap_size = 4ull << 30;
         mem.gtt.usable_heap_size = 4ull << 30;
         mem.gtt.heap_usage = 64ull << 20;
         mem.gtt.max_allocation = 2ull << 30;
         memcpy(output, &mem, sizeof(mem));
         return reply;
      }
      if (req->query == AMDGPU_INFO_VRAM_GTT) {
         assert(*output_size == sizeof(struct drm_amdgpu_info_vram_gtt));
         struct drm_amdgpu_info_vram_gtt vg = {
            .vram_size = 8ull << 30,
            .vram_cpu_accessible_size = 256ull << 20,
            .gtt_size = 4ull << 30,
         };
         memcpy(output, &vg, sizeof(vg));
         return reply;
      }
      if (req->query == AMDGPU_INFO_VRAM_USAGE || req->query == AMDGPU_INFO_VIS_VRAM_USAGE ||
          req->query == AMDGPU_INFO_GTT_USAGE) {
         uint64_t u = (req->query == AMDGPU_INFO_VRAM_USAGE) ? (128ull << 20)
                    : (req->query == AMDGPU_INFO_VIS_VRAM_USAGE) ? (16ull << 20) : (64ull << 20);
         memcpy(output, &u, sizeof(u));
         return reply;
      }
      if (req->query == AMDGPU_INFO_SENSOR) {
         if (mock_sensor_status != KERN_SUCCESS)
            return mock_sensor_status;
         uint32_t v = (req->sensor_info.type == AMDGPU_INFO_SENSOR_GFX_SCLK) ? 2200u : mock_sensor_reply;
         assert(*output_size >= sizeof(v));
         memcpy(output, &v, sizeof(v));
         return KERN_SUCCESS;
      }
      if (req->query == RN_INFO_QUERY_RESET_STATE) {
         if (!mock_reset_state_supported)
            return kIOReturnUnsupported;
         assert(*output_size == sizeof(struct rn_uc_reset_state));
         size_t copy_n = mock_reset_state_size < sizeof(mock_reset_state) ? mock_reset_state_size : sizeof(mock_reset_state);
         if (copy_n)
            memcpy(output, &mock_reset_state, copy_n);
         *output_size = mock_reset_state_size;
         return KERN_SUCCESS;
      }
      if (req->query == AMDGPU_INFO_VRAM_LOST_COUNTER) {
         assert(*output_size == sizeof(uint32_t));
         memcpy(output, &mock_vram_lost_counter, sizeof(mock_vram_lost_counter));
         return KERN_SUCCESS;
      }
      abort();
   }
   case RN_UC_DIAG: {
      assert(input_size == sizeof(struct rn_uc_diag_req) && output_size && *output_size == sizeof(struct rn_uc_diag));
      *(struct rn_uc_diag *)output = mock_diag;
      return reply;
   }
   case RN_UC_WAIT_SEQ: {
      const struct rn_uc_wait_seq *wait = input;
      assert(input_size == sizeof(*wait) && *output_size == sizeof(fence));
      if (!mock_relax_wait_seq_check)
         assert((wait->seq == 0x80000007u || wait->seq == 0xc0000001u) && !wait->timeout_ms);
      if (mock_wait_seq_calls < ARRAY_SIZE(mock_wait_seqs))
         mock_wait_seqs[mock_wait_seq_calls] = wait->seq;
      mock_wait_seq_calls++;
      *(struct rn_uc_wait_seq_result *)output = fence;
      return reply;
   }
   case RN_UC_SUBMIT: {
      const struct rn_uc_submit *submit = input;
      assert(input_size == sizeof(*submit) && *output_size == sizeof(struct rn_uc_submit_result));
      if (mock_capture) {
         struct submit_capture *capture = mock_capture;
         assert(capture->count < ARRAY_SIZE(capture->packets));
         capture->packets[capture->count++] = *submit;
         if (capture->count == ARRAY_SIZE(capture->packets)) {
            const uint32_t accepted = 0x80000000u | submits;
            pthread_mutex_lock(&capture->dev->lock);
            assert(capture->dev->last_submitted_seq[1] == accepted);
            assert(atomic_load_explicit(&capture->tracked_bo->last_seq[1], memory_order_acquire) == accepted);
            pthread_mutex_unlock(&capture->dev->lock);
            if (capture->fail_final)
               return kIOReturnBadArgument;
            if (capture->recycle_handle) {
               pthread_t thread;
               assert(pthread_create(&thread, NULL, recycle_submit_output, capture) == 0);
               assert(pthread_join(thread, NULL) == 0);
            }
         }
      }
      if (submit->flags == RN_SUBMIT_VCN) {
         assert(submit->ib_dwords == 16 && submit->ib_count == 0);
         *(struct rn_uc_submit_result *)output = (struct rn_uc_submit_result){0xc0000000u | ++submits, 0};
         return reply;
      }
      if (submit->flags == RN_SUBMIT_SDMA) {
         assert(submit->ib_dwords == 16 && (submit->ib_va & 31ull) == 0);
         *(struct rn_uc_submit_result *)output = (struct rn_uc_submit_result){0x40000000u | ++submits, 0};
         return reply;
      }
      assert(submit->flags == RN_SUBMIT_GFX && submit->ib_dwords == 16);
      if (!mock_relax_gfx_chain_check) {
         // The chain of a job: the preamble and the command stream are one submit, so that no job of another client can come between them.
         assert(submit->ib_count == 2 && submit->chain_va[0] == 0x31000 && submit->chain_dwords[0] == 16);
      } else {
         assert(submit->ib_count >= 1 && submit->ib_count <= RN_UC_SUBMIT_MAX_IB);
      }
      if (mock_gfx_submit_calls < ARRAY_SIZE(mock_gfx_submit_ib_counts)) {
         mock_gfx_submit_ib_counts[mock_gfx_submit_calls] = submit->ib_count;
         mock_gfx_submit_in_counts[mock_gfx_submit_calls] = submit->in_count;
         mock_gfx_submit_out_counts[mock_gfx_submit_calls] = submit->out_count;
      }
      mock_gfx_submit_calls++;
      *(struct rn_uc_submit_result *)output = (struct rn_uc_submit_result){0x80000000u | ++submits, 0};
      return reply;
   }
   case RN_UC_CAPS: {
      assert(input_size == 0 && output_size && *output_size == sizeof(struct rn_uc_caps));
      memset(output, 0, sizeof(struct rn_uc_caps));
      ((struct rn_uc_caps *)output)->caps = mock_caps;
      *output_size = mock_caps_size;
      return reply;
   }
   case RN_UC_BO_CREATE: {
      const struct rn_uc_bo_create *in = input;
      assert(input_size == sizeof(*in) && output_size && *output_size == sizeof(struct rn_uc_bo_info));
      *(struct rn_uc_bo_info *)output = (struct rn_uc_bo_info){mock_next_bo++, in->flags, 0x10000000ull, in->size};
      return reply;
   }
   case RN_UC_BO_FREE: {
      assert(input_size == sizeof(struct rn_uc_bo_free) && (!output_size || *output_size == 0));
      return reply;
   }
   case RN_UC_VA_MAP: {
      const struct rn_uc_va_map *in = input;
      assert(input_size == sizeof(*in) && (!output_size || *output_size == 0));
      if (in->handle == 0 && !(in->flags & (RN_VA_MAP_PRT | RN_VA_MAP_CLEAR)))
         return kIOReturnBadArgument;
      mock_last_map_handle = in->handle;
      mock_last_map_flags = in->flags;
      mock_last_map_va = in->va;
      mock_last_map_offset = in->offset;
      mock_last_map_size = in->size;
      mock_va_map_calls++;
      return reply;
   }
   case RN_UC_VA_UNMAP: {
      const struct rn_uc_va_unmap *in = input;
      assert(input_size == sizeof(*in) && (!output_size || *output_size == 0));
      mock_last_unmap_va = in->va;
      mock_last_unmap_size = in->size;
      mock_va_unmap_calls++;
      return reply;
   }
   case RN_UC_BO_EXPORT: {
      const struct rn_uc_bo_export *in = input;
      assert(input_size == sizeof(*in) && output_size && *output_size == sizeof(struct rn_uc_share_token));
      mock_last_bo_export = *in;
      mock_bo_export_calls++;
      *(struct rn_uc_share_token *)output = mock_bo_token;
      return reply;
   }
   case RN_UC_BO_IMPORT: {
      const struct rn_uc_share_token *in = input;
      assert(input_size == sizeof(*in) && output_size && *output_size == sizeof(struct rn_uc_bo_import_result));
      assert(memcmp(in, &mock_bo_token, sizeof(mock_bo_token)) == 0);
      mock_bo_import_calls++;
      struct rn_uc_bo_import_result r;
      memset(&r, 0, sizeof(r));
      r.bo.handle = mock_next_bo++;
      r.bo.flags = 0;
      r.bo.gpu_va = 0x20000000ull;
      r.bo.size = 65536;
      r.meta = mock_last_bo_export.meta;
      *(struct rn_uc_bo_import_result *)output = r;
      return reply;
   }
   case RN_UC_SYNCOBJ_EXPORT: {
      assert(input_size == sizeof(struct rn_uc_syncobj_destroy) && output_size && *output_size == sizeof(struct rn_uc_share_token));
      mock_syncobj_export_calls++;
      *(struct rn_uc_share_token *)output = mock_sync_token;
      return reply;
   }
   case RN_UC_SYNCOBJ_IMPORT: {
      const struct rn_uc_share_token *in = input;
      assert(input_size == sizeof(*in) && output_size && *output_size == sizeof(struct rn_uc_syncobj_create_result));
      assert(memcmp(in, &mock_sync_token, sizeof(mock_sync_token)) == 0);
      mock_syncobj_import_calls++;
      *(struct rn_uc_syncobj_create_result *)output = (struct rn_uc_syncobj_create_result){77u, 0};
      return reply;
   }
   case RN_UC_SYNCOBJ_EXPORT_FENCE: {
      assert(input_size == sizeof(struct rn_uc_syncobj_fence_export) && output_size && *output_size == sizeof(struct rn_uc_fence_ref));
      mock_syncobj_export_fence_calls++;
      *(struct rn_uc_fence_ref *)output = mock_export_fence;
      return reply;
   }
   case RN_UC_SYNCOBJ_IMPORT_FENCE: {
      const struct rn_uc_syncobj_fence_import *in = input;
      assert(input_size == sizeof(*in) && (!output_size || *output_size == 0));
      mock_last_import_fence = *in;
      mock_syncobj_import_fence_calls++;
      return reply;
   }
   case RN_UC_SHARED_SURFACE: {
      assert(input_size == sizeof(struct rn_uc_shared_surface_req_v2));
      assert(output_size && *output_size == sizeof(struct rn_uc_shared_surface_resp_v2));
      mock_last_shared_v2 = *(const struct rn_uc_shared_surface_req_v2 *)input;
      mock_shared_v2_calls++;
      *(struct rn_uc_shared_surface_resp_v2 *)output = mock_shared_v2_resp;
      return reply;
   }
   default:
      abort();
   }
}

static void test_client_info(void)
{
   struct ac_drm_device dev = {.conn = 1};

   assert(read_client_info(&dev) == 0);
   assert(extended_info_calls == 1 && legacy_info_calls == 0);

   extended_info_result = kIOReturnBadArgument;
   assert(read_client_info(&dev) == 0);
   extended_info_result = kIOReturnUnsupported;
   assert(read_client_info(&dev) == 0);
   assert(extended_info_calls == 3 && legacy_info_calls == 2);

   info_version = RN_UAPI_VERSION - 1;
   assert(read_client_info(&dev) == -EPROTO);
   assert(legacy_info_calls == 3);

   extended_info_result = KERN_SUCCESS;
   info_version = RN_UAPI_VERSION + 1;
   assert(read_client_info(&dev) == -EPROTO);
   info_version = RN_UAPI_VERSION;
   info_size = sizeof(info_version);
   assert(read_client_info(&dev) == -EPROTO);
   info_size = sizeof(dev.info) + 1;
   assert(read_client_info(&dev) == -EPROTO);
   assert(legacy_info_calls == 3);

   extended_info_result = kIOReturnNotPrivileged;
   assert(read_client_info(&dev) == -EPERM);
   assert(legacy_info_calls == 3);
}

struct spin_wake_ctx {
   struct ac_drm_device *dev;
   uint32_t handle;
};

static void *spin_wake_thread(void *arg)
{
   struct spin_wake_ctx *c = (struct spin_wake_ctx *)arg;
   struct timespec ts = {0, 2000000L}; /* 2 ms */
   nanosleep(&ts, NULL);
   const uint64_t cur = atomic_load_explicit(&c->dev->sync_shadow[c->handle], memory_order_acquire);
   sync_shadow_set_signaled_if(c->dev, c->handle, cur);
   return NULL;
}

static void test_submitted_points(void)
{
   struct ac_drm_device dev = {.conn = 1, .lock = PTHREAD_MUTEX_INITIALIZER};
   uint32_t handles[3];
   mock_next_sync = RN_SYNC_SUBMITTED_CAP;
   mock_query_point = 5;
   reply = KERN_SUCCESS;
   track_sync_submitted(NULL, 1, 1);
   track_sync_submitted(&dev, 0, 1);
   for (unsigned i = 0; i < ARRAY_SIZE(handles); i++)
      assert(ac_drm_cs_create_syncobj2(&dev, 0, &handles[i]) == 0);

   const uint64_t high_point = (1ull << 32) + 10;
   struct drm_amdgpu_cs_chunk_syncobj outputs[] = {
      {handles[2], 0, 0}, {handles[0], 0, high_point}, {handles[1], 0, 20},
      {handles[0], 0, 9}, {handles[1], 0, 10},
   };
   struct drm_amdgpu_cs_chunk_ib ib = {.ip_type = AMDGPU_HW_IP_VCN_ENC, .va_start = 0x40000, .ib_bytes = 64};
   struct drm_amdgpu_cs_chunk chunks[] = {
      {AMDGPU_CHUNK_ID_IB, sizeof(ib) / 4, (uintptr_t)&ib},
      {AMDGPU_CHUNK_ID_SYNCOBJ_TIMELINE_SIGNAL, sizeof(outputs) / 4, (uintptr_t)outputs},
   };
   const uint32_t last_submitted = DRM_SYNCOBJ_QUERY_FLAGS_LAST_SUBMITTED;
   uint64_t seq, points[ARRAY_SIZE(handles)];
   assert(ac_drm_cs_submit_raw2(&dev, 1, 0, ARRAY_SIZE(chunks), chunks, &seq) == 0);
   assert(dev.nsubmitted_syncs == 1);  // Only the oversized handle with a timeline point needs the fallback list.
   assert(ac_drm_cs_syncobj_query2(&dev, handles, points, ARRAY_SIZE(handles), last_submitted) == 0);
   assert(points[0] == high_point && points[1] == 20 && points[2] == 5);

   uint32_t many_handles[RN_UC_SYNC_MAX + 2];
   uint64_t many_points[ARRAY_SIZE(many_handles)];
   for (unsigned i = 0; i < ARRAY_SIZE(many_handles); i++) {
      many_handles[i] = handles[i % ARRAY_SIZE(handles)];
      many_points[i] = UINT64_MAX;
   }
   query_calls = 0;
   mock_query_fail_call = 2;
   assert(ac_drm_cs_syncobj_query2(&dev, many_handles, many_points, ARRAY_SIZE(many_handles), last_submitted) == -EINVAL);
   assert(query_calls == 2 && mock_last_query_flags == last_submitted);
   for (unsigned i = 0; i < RN_UC_SYNC_MAX; i++)
      assert(many_points[i] == points[i % ARRAY_SIZE(points)]);
   assert(many_points[RN_UC_SYNC_MAX] == UINT64_MAX && many_points[RN_UC_SYNC_MAX + 1] == UINT64_MAX);

   mock_query_fail_call = 0;
   assert(ac_drm_cs_syncobj_query2(&dev, many_handles, many_points, ARRAY_SIZE(many_handles), last_submitted) == 0);
   assert(query_calls == 4);
   for (unsigned i = 0; i < ARRAY_SIZE(many_handles); i++)
      assert(many_points[i] == points[i % ARRAY_SIZE(points)]);

   assert(sp_signal(&dev.sync, handles, ARRAY_SIZE(handles)) == 0);
   outputs[1].point = UINT64_MAX;
   outputs[2].point = UINT64_MAX;
   reply = kIOReturnBadArgument;
   assert(ac_drm_cs_submit_raw2(&dev, 1, 0, ARRAY_SIZE(chunks), chunks, &seq) == -EINVAL);
   reply = KERN_SUCCESS;
   assert(ac_drm_cs_syncobj_query2(&dev, handles, points, ARRAY_SIZE(handles), last_submitted) == 0);
   assert(points[0] == high_point && points[1] == 20 && points[2] == 5);

   assert(sp_reset(&dev.sync, handles, ARRAY_SIZE(handles)) == 0);
   assert(ac_drm_cs_syncobj_query2(&dev, handles, points, ARRAY_SIZE(handles), last_submitted) == 0);
   assert(points[0] == 5 && points[1] == 5 && points[2] == 5);

   assert(ac_drm_cs_submit_raw2(&dev, 1, 0, ARRAY_SIZE(chunks), chunks, &seq) == 0);
   mock_next_sync = handles[0];
   for (unsigned i = 0; i < ARRAY_SIZE(handles); i++) {
      uint32_t reused_handle = 0;
      assert(ac_drm_cs_destroy_syncobj(&dev, handles[i]) == 0);
      assert(ac_drm_cs_create_syncobj2(&dev, 0, &reused_handle) == 0 && reused_handle == handles[i]);
   }
   assert(ac_drm_cs_syncobj_query2(&dev, handles, points, ARRAY_SIZE(handles), last_submitted) == 0);
   assert(points[0] == 5 && points[1] == 5 && points[2] == 5);

   free(dev.submitted_syncs);
   pthread_mutex_destroy(&dev.lock);
}

static void test_submit_batch_tracking(void)
{
   alarm(10);
   uint32_t fence_page[8] = {0};
   struct amdgpu_bo tracked = {.handle = 1}, untouched = {.handle = 2};
   struct amdgpu_bo *bos[] = {NULL, &tracked, &untouched, NULL};
   struct ac_drm_device dev = {.conn = 1, .lock = PTHREAD_MUTEX_INITIALIZER, .fence_page = fence_page,
                               .bos = bos, .nbos = ARRAY_SIZE(bos)};
   const struct {
      struct drm_amdgpu_bo_list_entry entry;
      uint64_t padding;
   } entries[] = {{{1, 0}, 0}, {{3, 0}, 0}, {{7, 0}, 0}};
   struct drm_amdgpu_bo_list_in bo_list = {
      .bo_number = ARRAY_SIZE(entries), .bo_info_size = sizeof(entries[0]),
      .bo_info_ptr = (uintptr_t)entries,
   };
   struct drm_amdgpu_cs_chunk_ib ibs[6];
   struct drm_amdgpu_cs_chunk chunks[9];
   for (unsigned i = 0; i < ARRAY_SIZE(ibs); i++) {
      ibs[i] = (struct drm_amdgpu_cs_chunk_ib){.ip_type = AMDGPU_HW_IP_GFX,
                                             .va_start = 0x10000 + 0x1000 * i, .ib_bytes = 64};
      chunks[i] = (struct drm_amdgpu_cs_chunk){AMDGPU_CHUNK_ID_IB, sizeof(ibs[i]) / 4, (uintptr_t)&ibs[i]};
   }
   struct drm_amdgpu_cs_chunk_syncobj in = {12, 0, 9};
   struct drm_amdgpu_cs_chunk_syncobj out[] = {
      {30, 0, 0}, {31, 0, 27}, {32, 0, 19}, {33, 0, 4},
      {33, 0, 6}, {34, 0, 0}, {34, 0, 16}, {35, 0, (1ull << 32) + 30},
   };
   for (unsigned i = 0; i < ARRAY_SIZE(out); i++)
      sync_shadow_init_new(&dev, out[i].handle, false);
   chunks[6] = (struct drm_amdgpu_cs_chunk){AMDGPU_CHUNK_ID_BO_HANDLES, sizeof(bo_list) / 4, (uintptr_t)&bo_list};
   chunks[7] = (struct drm_amdgpu_cs_chunk){AMDGPU_CHUNK_ID_SYNCOBJ_TIMELINE_WAIT, sizeof(in) / 4, (uintptr_t)&in};
   chunks[8] = (struct drm_amdgpu_cs_chunk){AMDGPU_CHUNK_ID_SYNCOBJ_TIMELINE_SIGNAL, sizeof(out) / 4, (uintptr_t)out};

   struct submit_capture capture = {.dev = &dev, .tracked_bo = &tracked, .recycle_handle = 32};
   mock_capture = &capture;
   mock_relax_gfx_chain_check = true;
   submits = 0;
   reply = KERN_SUCCESS;
   uint64_t seq = 0;
   assert(ac_drm_cs_submit_raw2(&dev, 1, 0, ARRAY_SIZE(chunks), chunks, &seq) == 0);
   assert(capture.count == 2 && seq == 0x80000002u);
   assert(capture.packets[0].ib_count == 4 && capture.packets[0].out_count == 0);
   assert(capture.packets[0].in_count == 1 && capture.packets[0].in[0].handle == in.handle &&
          capture.packets[0].in[0].point == in.point);
   assert(capture.packets[1].ib_count == 2 && capture.packets[1].in_count == 0);
   const struct rn_uc_submit *final = &capture.packets[1];
   assert(final->out_count == ARRAY_SIZE(out));
   for (unsigned i = 0; i < final->out_count; i++)
      assert(final->out[i].handle == out[i].handle && final->out[i].point == out[i].point);
   assert(tracked.last_seq[1] == seq && !untouched.last_seq[1] && !dev.untracked_seq[1]);

   assert((dev.sync_shadow[30] & RN_SHADOW_STATE_MASK) == RN_SHADOW_BOUND_SEQ);
   assert((dev.sync_shadow[32] & RN_SHADOW_STATE_MASK) == RN_SHADOW_SIGNALED);
   assert(!(dev.sync_shadow[33] & RN_SHADOW_STATE_MASK) && !(dev.sync_shadow[34] & RN_SHADOW_STATE_MASK));
   bool done = true;
   assert(sync_shadow_eval_one(&dev, out[1].handle, out[1].point, &done) && !done);
   assert(sync_shadow_eval_one(&dev, out[7].handle, out[7].point, &done) && !done);
   fence_page[2] = (uint32_t)seq;
   assert(sync_shadow_eval_one(&dev, out[1].handle, out[1].point, &done) && done);
   assert(sync_shadow_eval_one(&dev, out[7].handle, out[7].point, &done) && done);

   capture.count = 0;
   capture.recycle_handle = 0;
   capture.fail_final = true;
   seq = UINT64_MAX;
   uint64_t submitted = 0, after_failure = 0;
   const uint32_t last_submitted = DRM_SYNCOBJ_QUERY_FLAGS_LAST_SUBMITTED;
   assert(ac_drm_cs_syncobj_query2(&dev, &out[7].handle, &submitted, 1, last_submitted) == 0);
   assert(submitted == out[7].point);
   out[7].point++;
   assert(ac_drm_cs_submit_raw2(&dev, 1, 0, ARRAY_SIZE(chunks), chunks, &seq) == -EINVAL);
   assert(capture.count == 2 && seq == UINT64_MAX);
   assert(dev.last_submitted_seq[1] == 0x80000003u && tracked.last_seq[1] == 0x80000003u);
   assert(ac_drm_cs_syncobj_query2(&dev, &out[7].handle, &after_failure, 1, last_submitted) == 0);
   assert(after_failure == submitted);
   assert(!sync_shadow_eval_one(&dev, out[7].handle, out[7].point, &done));

   mock_capture = NULL;
   mock_relax_gfx_chain_check = false;
   free(dev.submitted_syncs);
   free(atomic_load_explicit(&dev.tl_shadow, memory_order_relaxed));
   pthread_mutex_destroy(&dev.lock);
   alarm(0);
}

int main(void)
{
   test_client_info();
   struct ac_drm_device dev = {.conn = 1, .info.vmid = 2, .lock = PTHREAD_MUTEX_INITIALIZER,
                               .sync.wait = sp_wait, .sync.timeline_wait = sp_timeline_wait};
   uint32_t handle = 2, first = 99;
   uint64_t point = 41;
   reply = kIOReturnTimeout;
   errno = EBUSY;
   assert(dev.sync.wait(&dev.sync, &handle, 1, 0, RN_UC_SYNCOBJ_WAIT_FOR_SUBMIT, &first) == -1);
   assert(errno == ETIME && first == 99);
   errno = EBUSY;
   assert(dev.sync.timeline_wait(&dev.sync, &handle, &point, 1, 0, RN_UC_SYNCOBJ_WAIT_FOR_SUBMIT, &first) == -1);
   assert(errno == ETIME && first == 99);
   assert(ac_drm_cs_syncobj_timeline_wait(&dev, &handle, &point, 1, 0, RN_UC_SYNCOBJ_WAIT_FOR_SUBMIT, &first) == -ETIME);
   reply = kIOReturnBadArgument;
   assert(dev.sync.wait(&dev.sync, &handle, 1, 0, 0, &first) == -1 && errno == EINVAL);
   reply = KERN_SUCCESS;
   assert(dev.sync.wait(&dev.sync, &handle, 1, 0, 0, &first) == 0 && first == 0);

   uint32_t completed = 99;
   fence = (struct rn_uc_wait_seq_result){1, 0x80000007u, RN_UC_SEQ_LOST, 0};
   assert(ac_drm_cs_query_fence_status(&dev, 0, AMDGPU_HW_IP_GFX, 0, 0, 0x80000007u, 0, 0, &completed) == -EIO);
   assert(completed == 0);
   fence.status = RN_UC_SEQ_DONE;
   assert(ac_drm_cs_query_fence_status(&dev, 0, AMDGPU_HW_IP_GFX, 0, 0, 0x80000007u, 0, 0, &completed) == 0);
   assert(completed == 1);
   fence.reached = 0;
   assert(ac_drm_cs_query_fence_status(&dev, 0, AMDGPU_HW_IP_GFX, 0, 0, 0x80000007u, 0, 0, &completed) == 0);
   assert(completed == 0);

   struct drm_amdgpu_cs_chunk_ib ib[] = {
      {.ip_type = AMDGPU_HW_IP_GFX, .va_start = 0x30000, .ib_bytes = 64},
      {.ip_type = AMDGPU_HW_IP_GFX, .va_start = 0x31000, .ib_bytes = 0},
   };
   struct drm_amdgpu_cs_chunk chunks[] = {
      {AMDGPU_CHUNK_ID_IB, sizeof(ib[0]) / 4, (uintptr_t)&ib[0]},
      {AMDGPU_CHUNK_ID_IB, sizeof(ib[1]) / 4, (uintptr_t)&ib[1]},
   };
   uint64_t seq = 0;
   assert(ac_drm_cs_submit_raw2(&dev, 8, 0, 2, chunks, &seq) == -EINVAL && submits == 0);
   ib[1].ib_bytes = 64;
   // The two IBs are one job and one submit: the job of another client could not come between the preamble and the command stream.
   assert(ac_drm_cs_submit_raw2(&dev, 8, 0, 2, chunks, &seq) == 0 && submits == 1 && seq == 0x80000001u);

   // Exercise the waitable Mach notification port + shared fence page path.
   mach_port_t notify = MACH_PORT_NULL;
   assert(mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE, &notify) == KERN_SUCCESS);
   assert(mach_port_insert_right(mach_task_self(), notify, notify, MACH_MSG_TYPE_MAKE_SEND) == KERN_SUCCESS);
   uint32_t fake_fence[4] = {0, 0, 0x80000007u, 0};
   dev.notify_port = notify;
   dev.fence_page = fake_fence;
   fence = (struct rn_uc_wait_seq_result){1, 0x80000007u, RN_UC_SEQ_DONE, 1};
   completed = 0;
   assert(ac_drm_cs_query_fence_status(&dev, 0, AMDGPU_HW_IP_GFX, 0, 0, 0x80000007u, 100000000ull, 0, &completed) == 0);
   assert(completed == 1);
   // Send a Mach notification before waiting on an unsignaled fence to verify immediate wake.
   fake_fence[2] = 0x80000006u;
   mach_msg_header_t ping = {
      .msgh_bits = MACH_MSGH_BITS_REMOTE(MACH_MSG_TYPE_COPY_SEND),
      .msgh_size = sizeof(ping),
      .msgh_remote_port = notify,
      .msgh_id = 1,
   };
   assert(mach_msg(&ping, MACH_SEND_MSG, sizeof(ping), 0, MACH_PORT_NULL, MACH_MSG_TIMEOUT_NONE, MACH_PORT_NULL) == MACH_MSG_SUCCESS);
   wait_notify_port(&dev, 1000u);
   mach_port_deallocate(mach_task_self(), notify);
   mach_port_destruct(mach_task_self(), notify, 0, 0);
   dev.notify_port = MACH_PORT_NULL;
   dev.fence_page = NULL;

   // Exercise VCN 4.0 video caps query, VCN unified queue submit, and VCN fence wait.
   struct drm_amdgpu_info_video_caps vcaps;
   memset(&vcaps, 0, sizeof(vcaps));
   assert(ac_drm_query_video_caps_info(&dev, AMDGPU_INFO_VIDEO_CAPS_DECODE, sizeof(vcaps), &vcaps) == 0);
   assert(vcaps.codec_info[AMDGPU_INFO_VIDEO_CAPS_CODEC_IDX_MPEG4_AVC].valid == 1);
   assert(vcaps.codec_info[AMDGPU_INFO_VIDEO_CAPS_CODEC_IDX_HEVC].valid == 1);
   assert(vcaps.codec_info[AMDGPU_INFO_VIDEO_CAPS_CODEC_IDX_AV1].valid == 1);
   struct drm_amdgpu_cs_chunk_ib vcn_ib = {.ip_type = AMDGPU_HW_IP_VCN_ENC, .va_start = 0x40000, .ib_bytes = 64};
   struct drm_amdgpu_cs_chunk vcn_chunk = {AMDGPU_CHUNK_ID_IB, sizeof(vcn_ib) / 4, (uintptr_t)&vcn_ib};
   uint64_t vcn_seq = 0;
   assert(ac_drm_cs_submit_raw2(&dev, 9, 0, 1, &vcn_chunk, &vcn_seq) == 0 && vcn_seq == 0xc0000002u);
   fence = (struct rn_uc_wait_seq_result){1, 0xc0000001u, RN_UC_SEQ_DONE, 0};
   completed = 0;
   assert(ac_drm_cs_query_fence_status(&dev, 0, AMDGPU_HW_IP_VCN_ENC, 0, 0, 0xc0000001u, 0, 0, &completed) == 0 && completed == 1);

   // Exercise chunked syncobj waits (>16) and multi-reference VCN submit (>8 waits and >8 signals).
   uint32_t many_h[20];
   uint64_t many_pt[20];
   for (unsigned i = 0; i < 20; i++) { many_h[i] = 10 + i; many_pt[i] = i + 1; }
   wait_calls = 0;
   assert(ac_drm_cs_syncobj_timeline_wait(&dev, many_h, many_pt, 20, 0,
                                          RN_UC_SYNCOBJ_WAIT_ALL | RN_UC_SYNCOBJ_WAIT_FOR_SUBMIT, &first) == 0);
   assert(wait_calls == 2);

   struct drm_amdgpu_cs_chunk_syncobj vcn_in[10], vcn_out[11];
   for (unsigned i = 0; i < 10; i++) vcn_in[i] = (struct drm_amdgpu_cs_chunk_syncobj){20 + i, 0, i + 1};
   for (unsigned i = 0; i < 11; i++) vcn_out[i] = (struct drm_amdgpu_cs_chunk_syncobj){40 + i, 0, i + 2};
   struct drm_amdgpu_cs_chunk vcn_many_chunks[] = {
      {AMDGPU_CHUNK_ID_IB, sizeof(vcn_ib) / 4, (uintptr_t)&vcn_ib},
      {AMDGPU_CHUNK_ID_SYNCOBJ_TIMELINE_WAIT, (uint32_t)(sizeof(vcn_in) / 4), (uintptr_t)vcn_in},
      {AMDGPU_CHUNK_ID_SYNCOBJ_TIMELINE_SIGNAL, (uint32_t)(sizeof(vcn_out) / 4), (uintptr_t)vcn_out},
   };
   wait_calls = 0;
   transfer_calls = 0;
   assert(ac_drm_cs_submit_raw2(&dev, 9, 0, 3, vcn_many_chunks, &vcn_seq) == 0 && vcn_seq == 0xc0000003u);
   assert(wait_calls == 1 && transfer_calls == 3);
   uint32_t extra_out_handle = vcn_out[10].handle;
   uint64_t extra_out_point = 0;
   assert(ac_drm_cs_syncobj_query2(&dev, &extra_out_handle, &extra_out_point, 1, DRM_SYNCOBJ_QUERY_FLAGS_LAST_SUBMITTED) == 0);
   assert(extra_out_point == vcn_out[10].point);

   /* Zero-caps fallbacks and 1-byte prt_wa_bit write check */
   reply = KERN_SUCCESS;
   assert(ac_apple_caps(NULL) == 0 && ac_apple_caps(&dev) == 0);
   uint8_t wa_buf[5] = {0, 0xaa, 0xaa, 0xaa, 0xaa};
   dev.prt_wa_bit = 0xffu;
   assert(ac_drm_query_sw_info(&dev, amdgpu_sw_info_address_prt_wa_control_bit, wa_buf) == 0);
   assert(wa_buf[0] == 0xffu && wa_buf[1] == 0xaa && wa_buf[2] == 0xaa && wa_buf[3] == 0xaa && wa_buf[4] == 0xaa);
   dev.prt_wa_bit = 46u;
   memset(wa_buf, 0xaa, sizeof(wa_buf));
   wa_buf[0] = 0;
   assert(ac_drm_query_sw_info(&dev, amdgpu_sw_info_address_prt_wa_control_bit, wa_buf) == 0);
   assert(wa_buf[0] == 46u && wa_buf[1] == 0xaa && wa_buf[2] == 0xaa && wa_buf[3] == 0xaa && wa_buf[4] == 0xaa);
   assert(mock_va_map_calls == 0);
   assert(ac_drm_bo_va_op_raw(&dev, 0, 0, 4096, 0x10000000ull, AMDGPU_VM_PAGE_PRT, AMDGPU_VA_OP_MAP) == 0);
   assert(mock_va_map_calls == 0);
   int bad_fd = -99;
   uint32_t bad_h = 0;
   assert(ac_drm_cs_syncobj_export_sync_file(&dev, 1, &bad_fd) == -ENOSYS && bad_fd == -99);
   assert(ac_drm_cs_syncobj_import_sync_file(&dev, 1, -1) == -ENOSYS);
   assert(ac_drm_cs_import_syncobj(&dev, 0, &bad_h) == -ENOSYS);
   struct amdgpu_bo zero_bo = {.handle = 1, .size = 4096};
   ac_drm_bo zero_h = {.abo = &zero_bo};
   uint32_t zero_sh = 0;
   struct ac_drm_bo_import_result zero_imp;
   assert(ac_drm_bo_export(&dev, zero_h, amdgpu_bo_handle_type_dma_buf_fd, &zero_sh) == -EOPNOTSUPP);
   assert(ac_drm_bo_import(&dev, amdgpu_bo_handle_type_dma_buf_fd, 0, &zero_imp) == -EOPNOTSUPP);

   /* Properly initialized pair of connections for RN_UC_CAPS, RN_CAP_PRT, and RN_CAP_SHARE */
   struct ac_drm_device dev1 = {0}, dev2 = {0};
   dev1.conn = 1;
   dev2.conn = 2;
   pthread_mutex_init(&dev1.lock, NULL);
   pthread_mutex_init(&dev2.lock, NULL);
   dev1.nbos = 16;
   dev2.nbos = 16;
   dev1.bos = calloc(dev1.nbos, sizeof(*dev1.bos));
   dev2.bos = calloc(dev2.nbos, sizeof(*dev2.bos));
   assert(dev1.bos && dev2.bos);
   dev1.caps = RN_CAP_PRT | RN_CAP_SHARE;
   dev2.caps = RN_CAP_PRT | RN_CAP_SHARE;
   dev1.sync = (struct util_sync_provider){
      .handle_to_fd = sp_handle_to_fd, .fd_to_handle = sp_fd_to_handle,
      .import_sync_file = sp_import_sync_file, .export_sync_file = sp_export_sync_file,
   };
   dev2.sync = dev1.sync;

   mock_caps = RN_CAP_GPU_CLOCK | RN_CAP_PRT | RN_CAP_SHARE;
   assert(read_client_caps(&dev1) == 0 && dev1.caps == mock_caps);
   mock_caps = 0;
   assert(read_client_caps(&dev1) == 0 && dev1.caps == 0);
   mock_caps = RN_CAP_PRT | RN_CAP_SHARE;
   reply = kIOReturnUnsupported;
   assert(read_client_caps(&dev1) == 0 && dev1.caps == 0);
   reply = kIOReturnBadArgument;
   assert(read_client_caps(&dev1) == 0 && dev1.caps == 0);
   reply = kIOReturnNotReady;
   assert(read_client_caps(&dev1) == -EAGAIN && dev1.caps == 0);
   reply = KERN_FAILURE;
   assert(read_client_caps(&dev1) == -EIO && dev1.caps == 0);
   reply = KERN_SUCCESS;
   mock_caps_size--;
   assert(read_client_caps(&dev1) == -EPROTO && dev1.caps == 0);
   mock_caps_size++;
   assert(read_client_caps(&dev1) == 0 && dev1.caps == mock_caps);

   /* RN_CAP_PRT: map, split via PRT|REPLACE, partial CLEAR, and invalid bo+PRT check */
   ac_drm_bo b1 = {0};
   assert(ac_drm_bo_alloc(&dev2, &(struct amdgpu_bo_alloc_request){.alloc_size = 65536, .preferred_heap = AMDGPU_GEM_DOMAIN_GTT}, &b1) == 0);
   assert(ac_drm_bo_va_op_raw(&dev2, b1.abo->handle, 0, 16384, 0x200000ull, AMDGPU_VM_PAGE_READABLE, AMDGPU_VA_OP_MAP) == 0);
   assert(mock_last_map_flags == 0 && dev2.nmaps == 1);
   assert(ac_drm_bo_va_op_raw(&dev2, 0, 0, 4096, 0x201000ull, AMDGPU_VM_PAGE_PRT, AMDGPU_VA_OP_REPLACE) == 0);
   assert(mock_last_map_flags == (RN_VA_MAP_PRT | RN_VA_MAP_REPLACE) && dev2.nmaps == 2);
   assert(dev2.maps[0].va == 0x200000ull && dev2.maps[0].offset == 0 && dev2.maps[0].size == 4096);
   assert(dev2.maps[1].va == 0x202000ull && dev2.maps[1].offset == 8192 && dev2.maps[1].size == 8192);
   assert(ac_drm_bo_va_op_raw(&dev2, 0, 0, 4096, 0x200000ull, 0, AMDGPU_VA_OP_CLEAR) == 0);
   assert(mock_last_map_flags == RN_VA_MAP_CLEAR && dev2.nmaps == 1);
   assert(dev2.maps[0].va == 0x202000ull && dev2.maps[0].size == 8192 && dev2.maps[0].offset == 0x2000);
   assert(ac_drm_bo_va_op_raw(&dev2, b1.abo->handle, 0, 4096, 0x205000ull, AMDGPU_VM_PAGE_PRT, AMDGPU_VA_OP_MAP) == -EINVAL);
   assert(ac_drm_bo_va_op_raw(&dev2, 0, 0, 4096, 0x206000ull, AMDGPU_VM_PAGE_PRT, AMDGPU_VA_OP_MAP) == 0);
   assert(mock_last_map_flags == RN_VA_MAP_PRT);
   assert(ac_drm_bo_va_op_raw(&dev2, 0, 0, 8192, 0x202000ull, 0, AMDGPU_VA_OP_UNMAP) == 0 && dev2.nmaps == 0);

   /* RN_CAP_SHARE: BO metadata push + KMS + dma_buf_fd + MSG_PEEK double import + syncobj + sync-file */
   struct amdgpu_bo_metadata meta = {.flags = 0x55ull, .tiling_info = 0x1234ull, .size_metadata = 8};
   for (uint32_t i = 0; i < 2; i++)
      meta.umd_metadata[i] = 0xa0u + i;
   assert(ac_drm_bo_set_metadata(&dev2, b1.abo->handle, &meta) == 0 && mock_bo_export_calls == 0);
   uint32_t kms_sh = 0, bo_fd = 0;
   assert(ac_drm_bo_export(&dev2, b1, amdgpu_bo_handle_type_kms_noimport, &kms_sh) == 0 && kms_sh == b1.abo->handle);
   struct ac_drm_bo_import_result kms_imp = {0};
   assert(ac_drm_bo_import(&dev2, amdgpu_bo_handle_type_kms_noimport, kms_sh, &kms_imp) == 0 && kms_imp.bo.abo == b1.abo);
   assert(ac_drm_bo_export(&dev2, b1, amdgpu_bo_handle_type_dma_buf_fd, &bo_fd) == 0 && (int)bo_fd >= 0);
   assert(mock_bo_export_calls == 1 && mock_last_bo_export.flags == RN_BO_EXPORT_SET_META && mock_last_bo_export.meta.flags == 0x55ull);
   meta.flags = 0x77ull;
   assert(ac_drm_bo_set_metadata(&dev2, b1.abo->handle, &meta) == 0 && mock_bo_export_calls == 2 && mock_last_bo_export.meta.flags == 0x77ull);

   struct ac_drm_bo_import_result imp1 = {0}, imp2 = {0};
   assert(ac_drm_bo_import(&dev1, amdgpu_bo_handle_type_dma_buf_fd, bo_fd, &imp1) == 0 && imp1.alloc_size == 65536);
   assert(ac_drm_bo_import(&dev1, amdgpu_bo_handle_type_dma_buf_fd, bo_fd, &imp2) == 0 && imp2.bo.abo->handle != imp1.bo.abo->handle);
   assert(mock_bo_import_calls == 2);
   struct amdgpu_bo_info qinfo = {0};
   assert(ac_drm_bo_query_info(&dev1, imp1.bo.abo->handle, &qinfo) == 0);
   assert(qinfo.metadata.flags == 0x77ull && qinfo.metadata.tiling_info == 0x1234ull && qinfo.metadata.size_metadata == 8 &&
          qinfo.metadata.umd_metadata[0] == 0xa0u && qinfo.metadata.umd_metadata[1] == 0xa1u);
   assert(ac_drm_cs_import_syncobj(&dev1, (int)bo_fd, &bad_h) == -EINVAL);

   int sync_fd = -1, sf_fd = -1;
   assert(dev2.sync.handle_to_fd(&dev2.sync, 5, &sync_fd) == 0 && sync_fd >= 0 && mock_syncobj_export_calls == 1);
   assert(ac_drm_bo_import(&dev1, amdgpu_bo_handle_type_dma_buf_fd, (uint32_t)sync_fd, &zero_imp) == -EINVAL);
   uint32_t imp_sync = 0;
   assert(dev1.sync.fd_to_handle(&dev1.sync, sync_fd, &imp_sync) == 0 && imp_sync == 77u && mock_syncobj_import_calls == 1);

   assert(dev2.sync.export_sync_file(&dev2.sync, 5, &sf_fd) == 0 && sf_fd >= 0 && mock_syncobj_export_fence_calls == 1);
   assert(ac_drm_cs_import_syncobj(&dev1, sf_fd, &bad_h) == -EINVAL);
   assert(dev1.sync.import_sync_file(&dev1.sync, 9, sf_fd) == 0 && mock_syncobj_import_fence_calls == 1);
   assert(mock_last_import_fence.handle == 9 && mock_last_import_fence.fence.owner == 0x42u &&
          mock_last_import_fence.fence.seq == 0x1234u && mock_last_import_fence.fence.state == RN_FENCE_PENDING);
   assert(dev1.sync.import_sync_file(&dev1.sync, 9, -1) == 0 && mock_syncobj_import_fence_calls == 2 &&
          mock_last_import_fence.fence.state == RN_FENCE_SIGNALED);

   /* Hardened shared-surface v2 capability gating and wire roundtrip */
   {
      uint32_t out_caps = 0;
      last_dev = NULL;
      assert(rn_bridge_caps(&out_caps) == -ENODEV);
      last_dev = &dev1;
      dev1.caps = RN_CAP_PRT | RN_CAP_SHARE;
      assert(rn_bridge_caps(&out_caps) == 0 && out_caps == (RN_CAP_PRT | RN_CAP_SHARE));
      struct rn_uc_shared_surface_req_v2 sreq = {
         .op = RN_SHARED_SURF_RESERVE,
         .iosurface_id = 42u,
         .plane = 0u,
         .format = 80u,
         .width = 64u,
         .height = 64u,
         .bytes = 16384u,
         .iosurface_seed = 0u,
         .backing_addr = 0x100000000ull,
         .backing_bytes = 16384ull,
      };
      struct rn_uc_shared_surface_resp_v2 sresp = {0};
      assert(rn_bridge_shared_surface_v2(&sreq, &sresp) == -ENOTSUP && mock_shared_v2_calls == 0);

      dev1.caps |= RN_CAP_SHARED_SURFACE;
      assert(rn_bridge_caps(&out_caps) == 0 && (out_caps & RN_CAP_SHARED_SURFACE) != 0);
      mock_shared_v2_resp = (struct rn_uc_shared_surface_resp_v2){
         .status = 1u,
         .bo_bytes = 16384u,
         .generation = 0u,
         .import_token = RN_SHARED_SURFACE_GRANT_TAG | (0x12345ull << 12),
         .flags = RN_SHARED_SURF_FLAG_CONSUMER_ACTIVE,
         .pad = 0u,
      };
      reply = KERN_SUCCESS;
      assert(rn_bridge_shared_surface_v2(&sreq, &sresp) == 0 && mock_shared_v2_calls == 1);
      assert(mock_last_shared_v2.backing_addr == 0x100000000ull && mock_last_shared_v2.backing_bytes == 16384ull);
      assert(sresp.status == 1u && sresp.bo_bytes == 16384u &&
             sresp.import_token == (RN_SHARED_SURFACE_GRANT_TAG | (0x12345ull << 12)) &&
             sresp.flags == RN_SHARED_SURF_FLAG_CONSUMER_ACTIVE);
      reply = kIOReturnNotPermitted;
      assert(rn_bridge_shared_surface_v2(&sreq, &sresp) == -EPERM && mock_shared_v2_calls == 2);
      reply = KERN_SUCCESS;
      last_dev = NULL;
   }

   /* Heap info (AMDGPU_INFO_MEMORY + legacy VRAM_GTT fallback), sensor info, reset state2, multi-ring bo_wait_for_idle,
    * LAST_SUBMITTED syncobj query, batched va_op_raw2, dynamic >4096 map tracker, and >4 IB GFX chain chunking. */
   {
      struct amdgpu_heap_info h = {0};
      mock_memory_info_supported = true;
      assert(ac_drm_query_heap_info(&dev1, AMDGPU_GEM_DOMAIN_VRAM, 0, &h) == 0);
      assert(h.heap_size == (7ull << 30) && h.max_allocation == (2ull << 30) && h.heap_usage == (128ull << 20));
      assert(ac_drm_query_heap_info(&dev1, AMDGPU_GEM_DOMAIN_VRAM, AMDGPU_GEM_CREATE_CPU_ACCESS_REQUIRED, &h) == 0);
      assert(h.heap_size == (256ull << 20) && h.max_allocation == (256ull << 20) && h.heap_usage == (16ull << 20));
      assert(ac_drm_query_heap_info(&dev1, AMDGPU_GEM_DOMAIN_GTT, 0, &h) == 0);
      assert(h.heap_size == (4ull << 30) && h.max_allocation == (2ull << 30) && h.heap_usage == (64ull << 20));

      mock_memory_info_supported = false;
      assert(ac_drm_query_heap_info(&dev1, AMDGPU_GEM_DOMAIN_VRAM, 0, &h) == 0);
      assert(h.heap_size == (8ull << 30) && h.max_allocation == (8ull << 30));
      assert(ac_drm_query_heap_info(&dev1, AMDGPU_GEM_DOMAIN_GTT, 0, &h) == 0);
      assert(h.heap_size == (4ull << 30) && h.max_allocation == (4ull << 30));
      mock_memory_info_supported = true;

      uint32_t sval = 0;
      mock_sensor_status = KERN_SUCCESS;
      assert(ac_drm_query_sensor_info(&dev1, AMDGPU_INFO_SENSOR_GPU_TEMP, sizeof(sval), &sval) == 0 && sval == 55000u);
      assert(ac_drm_query_sensor_info(&dev1, AMDGPU_INFO_SENSOR_GFX_SCLK, sizeof(sval), &sval) == 0 && sval == 2200u);
      mock_sensor_status = kIOReturnUnsupported;
      assert(ac_drm_query_sensor_info(&dev1, AMDGPU_INFO_SENSOR_GPU_TEMP, sizeof(sval), &sval) == -EOPNOTSUPP);
      mock_sensor_status = KERN_SUCCESS;

      uint64_t rflags = 99;
      dev1.vram_lost_known = true;
      dev1.initial_vram_lost = 3u;
      mock_reset_state_supported = true;
      mock_reset_state = (struct rn_uc_reset_state){.flags = 0u, .guilty = 0u, .innocent = 0u, .vram_lost = 3u};
      assert(ac_drm_cs_query_reset_state2(&dev1, 1u, &rflags) == 0 && rflags == 0u);
      mock_reset_state = (struct rn_uc_reset_state){.flags = 1u, .guilty = 1u, .innocent = 0u, .vram_lost = 4u};
      assert(ac_drm_cs_query_reset_state2(&dev1, 1u, &rflags) == 0 &&
             rflags == (AMDGPU_CTX_QUERY2_FLAGS_RESET | AMDGPU_CTX_QUERY2_FLAGS_GUILTY | AMDGPU_CTX_QUERY2_FLAGS_VRAMLOST));
      mock_reset_state = (struct rn_uc_reset_state){.flags = 2u, .guilty = 0u, .innocent = 1u, .vram_lost = 3u};
      assert(ac_drm_cs_query_reset_state2(&dev1, 1u, &rflags) == 0 && rflags == AMDGPU_CTX_QUERY2_FLAGS_RESET);
      mock_reset_state_supported = false;
      mock_vram_lost_counter = 5u;
      assert(ac_drm_cs_query_reset_state2(&dev1, 1u, &rflags) == 0 &&
             rflags == (AMDGPU_CTX_QUERY2_FLAGS_RESET | AMDGPU_CTX_QUERY2_FLAGS_VRAMLOST));
      /* Exact reply-size enforcement on info_query: short, zero, and oversized replies fail closed. */
      mock_reset_state_supported = true;
      struct rn_uc_reset_state rs_probe = {0};
      mock_reset_state_size = sizeof(rs_probe) - 4u;
      assert(info_query(&dev1, RN_INFO_QUERY_RESET_STATE, sizeof(rs_probe), &rs_probe, NULL) < 0);
      mock_reset_state_size = 0u;
      assert(info_query(&dev1, RN_INFO_QUERY_RESET_STATE, sizeof(rs_probe), &rs_probe, NULL) < 0);
      mock_reset_state_size = sizeof(rs_probe) + 4u;
      assert(info_query(&dev1, RN_INFO_QUERY_RESET_STATE, sizeof(rs_probe), &rs_probe, NULL) < 0);
      mock_reset_state_size = sizeof(rs_probe);
      assert(info_query(&dev1, RN_INFO_QUERY_RESET_STATE, sizeof(rs_probe), &rs_probe, NULL) == 0);
      mock_reset_state_supported = true;

      /* Multi-IB GFX chain chunking (> RN_UC_SUBMIT_MAX_IB = 4 -> 2 submits: 4 IBs + 2 IBs) + LAST_SUBMITTED tracking */
      mock_relax_gfx_chain_check = true;
      mock_gfx_submit_calls = 0;
      struct drm_amdgpu_cs_chunk_ib big_ibs[6];
      struct drm_amdgpu_cs_chunk big_chunks[8];
      for (unsigned i = 0; i < 6; i++) {
         big_ibs[i] = (struct drm_amdgpu_cs_chunk_ib){.ip_type = AMDGPU_HW_IP_GFX, .va_start = 0x50000 + i * 0x1000, .ib_bytes = 64};
         big_chunks[i] = (struct drm_amdgpu_cs_chunk){AMDGPU_CHUNK_ID_IB, sizeof(big_ibs[0]) / 4, (uintptr_t)&big_ibs[i]};
      }
      struct drm_amdgpu_cs_chunk_syncobj in_so = {11u, 0u, 3u};
      struct drm_amdgpu_cs_chunk_syncobj out_so = {41u, 0u, 10u};
      big_chunks[6] = (struct drm_amdgpu_cs_chunk){AMDGPU_CHUNK_ID_SYNCOBJ_TIMELINE_WAIT, sizeof(in_so) / 4, (uintptr_t)&in_so};
      big_chunks[7] = (struct drm_amdgpu_cs_chunk){AMDGPU_CHUNK_ID_SYNCOBJ_TIMELINE_SIGNAL, sizeof(out_so) / 4, (uintptr_t)&out_so};
      uint64_t big_seq = 0;
      assert(ac_drm_cs_submit_raw2(&dev1, 10u, 0, 8, big_chunks, &big_seq) == 0);
      assert(mock_gfx_submit_calls == 2);
      assert(mock_gfx_submit_ib_counts[0] == 4 && mock_gfx_submit_in_counts[0] == 1 && mock_gfx_submit_out_counts[0] == 0);
      assert(mock_gfx_submit_ib_counts[1] == 2 && mock_gfx_submit_in_counts[1] == 0 && mock_gfx_submit_out_counts[1] == 1);
      assert(dev1.last_submitted_seq[1] == (uint32_t)big_seq);
      mock_relax_gfx_chain_check = false;

      /* DRM_SYNCOBJ_QUERY_FLAGS_LAST_SUBMITTED returns submitted point (10) while regular query returns kernel point (5) */
      uint32_t qh = 41u;
      uint64_t qpt = 0;
      mock_syncobj_query_point = 5u;
      assert(ac_drm_cs_syncobj_query2(&dev1, &qh, &qpt, 1, 0) == 0 && qpt == 5u);
      assert(ac_drm_cs_syncobj_query2(&dev1, &qh, &qpt, 1, DRM_SYNCOBJ_QUERY_FLAGS_LAST_SUBMITTED) == 0 && qpt == 10u);

      /* ac_drm_bo_va_op_raw2 waits on multiple input syncobjs in a single WAIT_ALL call and tracks output timeline */
      struct drm_amdgpu_cs_chunk_sem va_in[3] = {{101u}, {102u}, {103u}};
      wait_calls = 0;
      assert(ac_drm_bo_va_op_raw2(&dev1, 0, 0, 4096, 0x300000ull, AMDGPU_VM_PAGE_PRT, AMDGPU_VA_OP_MAP,
                                  42u, 99u, (uintptr_t)va_in, 3u) == 0);
      assert(wait_calls == 1);
      uint32_t qh2 = 42u;
      qpt = 0;
      assert(ac_drm_cs_syncobj_query2(&dev1, &qh2, &qpt, 1, DRM_SYNCOBJ_QUERY_FLAGS_LAST_SUBMITTED) == 0 && qpt == 99u);

      /* Multi-ring ac_drm_bo_wait_for_idle waits on compute, GFX, and VCN rings */
      dev1.last_submitted_seq[0] = 0x00000005u;
      dev1.last_submitted_seq[1] = 0x80000009u;
      dev1.last_submitted_seq[2] = 0xc0000004u;
      mock_diag.seq_submitted = 0x00000005u;
      mock_diag.seq_signaled = 0x00000004u;
      mock_relax_wait_seq_check = true;
      mock_wait_seq_calls = 0;
      fence = (struct rn_uc_wait_seq_result){1u, 0u, RN_UC_SEQ_DONE, 0u};
      bool busy = true;
      assert(ac_drm_bo_wait_for_idle(&dev1, imp1.bo, 0, &busy) == 0 && !busy);
      assert(mock_wait_seq_calls == 3);
      assert(mock_wait_seqs[0] == 0x00000005u && mock_wait_seqs[1] == 0x80000009u && mock_wait_seqs[2] == 0xc0000004u);
      fence.reached = 0u;
      assert(ac_drm_bo_wait_for_idle(&dev1, imp1.bo, 0, &busy) == 0 && busy);
      mock_relax_wait_seq_check = false;

      /* Dynamic map tracker grows cleanly past 4096 entries without dropping ranges */
      for (uint32_t m = 0; m < 4200u; m++)
         track_map(&dev1, 1u, 0x10000000ull + (uint64_t)m * 4096ull, 0, 4096ull);
      assert(dev1.nmaps == 4200u && dev1.maps_cap >= 4200u);
      track_clear_range(&dev1, 0x10000000ull, 4200ull * 4096ull);
      assert(dev1.nmaps == 0u);
   }

   /* Zero-syscall binary syncobj fence_page shadow cache: submit -> wait/query, reset, export, destroy */
   {
      const bool saved_trace = trace_sync;
      trace_sync = false;
      uint32_t fp[6] = {0, 0, 0x80000001u, 0, 0, 0};
      dev1.fence_page = fp;
      dev1.sync.wait = sp_wait;
      dev1.sync.reset = sp_reset;
      dev1.sync.query = sp_query;
      dev1.sync.destroy = sp_destroy;
      uint32_t h = 7u, f = 99u;
      struct drm_amdgpu_cs_chunk_ib gib[2] = {
         {.ip_type = AMDGPU_HW_IP_GFX, .va_start = 0x30000, .ib_bytes = 64},
         {.ip_type = AMDGPU_HW_IP_GFX, .va_start = 0x31000, .ib_bytes = 64},
      };
      struct drm_amdgpu_cs_chunk_sem gout = {.handle = h};
      struct drm_amdgpu_cs_chunk gchunks[] = {
         {AMDGPU_CHUNK_ID_IB, sizeof(gib[0]) / 4, (uintptr_t)&gib[0]},
         {AMDGPU_CHUNK_ID_IB, sizeof(gib[1]) / 4, (uintptr_t)&gib[1]},
         {AMDGPU_CHUNK_ID_SYNCOBJ_OUT, sizeof(gout) / 4, (uintptr_t)&gout},
      };
      uint64_t gseq = 0;
      submits = 0;
      assert(ac_drm_cs_submit_raw2(&dev1, 1, 0, 3, gchunks, &gseq) == 0 && gseq == 0x80000001u);
      /* Hardware fence already at 0x80000001: wait and query must succeed with 0 kernel wait/query calls */
      wait_calls = 0;
      query_calls = 0;
      assert(dev1.sync.wait(&dev1.sync, &h, 1, 0, RN_UC_SYNCOBJ_WAIT_ALL, &f) == 0 && f == 0 && wait_calls == 0);
      uint64_t qpt = 99ull;
      assert(dev1.sync.query(&dev1.sync, &h, &qpt, 1, 0) == 0 && qpt == 0ull && query_calls == 0);
      /* WAIT_ANY with an untracked/invalid companion handle must fall through to kernel validation. */
      {
         uint32_t pair[2] = {h, 999u};
         wait_calls = 0;
         reply = kIOReturnBadArgument;
         assert(dev1.sync.wait(&dev1.sync, pair, 2, 0, 0, &f) == -1 && errno == EINVAL && wait_calls == 1);
         reply = KERN_SUCCESS;
      }
      /* Generation CAS prevents stale post-submit shadow bind after an intervening reset. */
      {
         const uint64_t gen_before = sync_shadow_invalidate(&dev1, h);
         (void)sync_shadow_invalidate(&dev1, h); /* simulates concurrent sp_reset */
         sync_shadow_bind_seq_if(&dev1, h, 0x80000001u, gen_before);
         wait_calls = 0;
         assert(dev1.sync.wait(&dev1.sync, &h, 1, 0, RN_UC_SYNCOBJ_WAIT_ALL, &f) == 0 && wait_calls == 1);
         /* Re-bind validly so subsequent checks see tracked state */
         const uint64_t gen_cur = sync_shadow_invalidate(&dev1, h);
         sync_shadow_bind_seq_if(&dev1, h, 0x80000001u, gen_cur);
      }
      /* Spin loop reloads sync_shadow so a concurrent signal wakes a pending waiter without kernel wait. */
      {
         fp[2] = 0x80000000u; /* seq 0x80000001 still pending */
         const uint64_t saved_spin = bridge_user_spin_ns;
         bridge_user_spin_ns = 50000000ull; /* 50 ms budget */
         struct spin_wake_ctx sig_ctx = {&dev1, h};
         pthread_t sig_thr;
         wait_calls = 0;
         reply = kIOReturnTimeout; /* fail if we fell through to kernel wait */
         assert(pthread_create(&sig_thr, NULL, spin_wake_thread, &sig_ctx) == 0);
         assert(dev1.sync.wait(&dev1.sync, &h, 1, (int64_t)now_ns() + 100000000ll, RN_UC_SYNCOBJ_WAIT_ALL, &f) == 0 && wait_calls == 0);
         assert(pthread_join(sig_thr, NULL) == 0);
         reply = KERN_SUCCESS;
         /* Restore pending bound seq for the remaining assertions */
         const uint64_t g2 = sync_shadow_invalidate(&dev1, h);
         sync_shadow_bind_seq_if(&dev1, h, 0x80000001u, g2);
         fp[2] = 0x80000001u;
         bridge_user_spin_ns = saved_spin;
      }
      /* Non-zero query flags (e.g. DRM_SYNCOBJ_QUERY_FLAGS_LAST_SUBMITTED) must bypass shadow cache */
      reply = KERN_SUCCESS;
      mock_query_point = 0x55aaull;
      mock_last_query_flags = 0;
      assert(dev1.sync.query(&dev1.sync, &h, &qpt, 1, 1u) == 0 &&
             qpt == 0x55aaull && query_calls == 1 && mock_last_query_flags == 1u);
      /* Pending fence with zero timeout must return -ETIME with 0 kernel calls */
      fp[2] = 0x80000000u;
      assert(dev1.sync.query(&dev1.sync, &h, &qpt, 1, 0) == 0 && qpt == 0ull && query_calls == 1);
      assert(dev1.sync.wait(&dev1.sync, &h, 1, 0, RN_UC_SYNCOBJ_WAIT_ALL, &f) == -1 && errno == ETIME && wait_calls == 0);
      /* Reset invalidates shadow, forcing kernel wait */
      assert(dev1.sync.reset(&dev1.sync, &h, 1) == 0);
      fp[2] = 0x80000001u;
      reply = KERN_SUCCESS;
      assert(dev1.sync.wait(&dev1.sync, &h, 1, 0, RN_UC_SYNCOBJ_WAIT_ALL, &f) == 0 && wait_calls == 1);
      /* Exporting permanently marks handle foreign until destroyed */
      int exp_fd = -1;
      assert(ac_drm_cs_syncobj_export_sync_file(&dev1, h, &exp_fd) == 0 && exp_fd >= 0);
      close(exp_fd);
      assert(ac_drm_cs_submit_raw2(&dev1, 1, 0, 3, gchunks, &gseq) == 0);
      fp[2] = (uint32_t)gseq;
      wait_calls = 0;
      assert(dev1.sync.wait(&dev1.sync, &h, 1, 0, RN_UC_SYNCOBJ_WAIT_ALL, &f) == 0 && wait_calls == 1);
      /* Destroy clears exported bit so recycled handle regains fast path */
      assert(dev1.sync.destroy(&dev1.sync, h) == 0);
      assert(ac_drm_cs_submit_raw2(&dev1, 1, 0, 3, gchunks, &gseq) == 0);
      fp[2] = (uint32_t)gseq;
      wait_calls = 0;
      assert(dev1.sync.wait(&dev1.sync, &h, 1, 0, RN_UC_SYNCOBJ_WAIT_ALL, &f) == 0 && wait_calls == 0);
      dev1.fence_page = NULL;
      trace_sync = saved_trace;
   }

   /* Zero-syscall timeline syncobj fence_page shadow cache: create -> CPU signal -> multi-frame GPU submits -> query/wait -> export -> recycle */
   {
      const bool saved_trace = trace_sync;
      trace_sync = false;
      uint32_t fp[6] = {0, 0, 0x80000000u, 0, 0, 0};
      dev1.fence_page = fp;
      dev1.sync.create = sp_create;
      dev1.sync.destroy = sp_destroy;
      dev1.sync.wait = sp_wait;
      dev1.sync.timeline_wait = sp_timeline_wait;
      dev1.sync.timeline_signal = sp_timeline_signal;
      dev1.sync.query = sp_query;
      dev1.sync.reset = sp_reset;

      uint32_t th = 0, first = 99u;
      assert(dev1.sync.create(&dev1.sync, 0, &th) == 0 && th > 0 && th < RN_SYNC_SHADOW_CAP);

      /* CPU timeline signal to point 5 -> zero-syscall query(5), wait(5), kernel fallback for unsubmitted wait(6). */
      uint64_t pt = 5ull, qpt = 0ull;
      assert(dev1.sync.timeline_signal(&dev1.sync, &th, &pt, 1) == 0);
      query_calls = 0;
      wait_calls = 0;
      assert(dev1.sync.query(&dev1.sync, &th, &qpt, 1, 0) == 0 && qpt == 5ull && query_calls == 0);
      assert(dev1.sync.timeline_wait(&dev1.sync, &th, &pt, 1, 0, RN_UC_SYNCOBJ_WAIT_ALL, &first) == 0 && first == 0 && wait_calls == 0);
      uint64_t future_pt = 6ull;
      reply = kIOReturnBadArgument;
      assert(dev1.sync.timeline_wait(&dev1.sync, &th, &future_pt, 1, 0, RN_UC_SYNCOBJ_WAIT_ALL, &first) == -1 && errno == EINVAL && wait_calls == 1);
      reply = KERN_SUCCESS;

      /* Submit 3 triple-buffered GFX frames signaling timeline points 6, 7, 8 (seqs 0x80000001..3). */
      struct drm_amdgpu_cs_chunk_ib gib[2] = {
         {.ip_type = AMDGPU_HW_IP_GFX, .va_start = 0x30000, .ib_bytes = 64},
         {.ip_type = AMDGPU_HW_IP_GFX, .va_start = 0x31000, .ib_bytes = 64},
      };
      submits = 0;
      for (uint64_t p = 6ull; p <= 8ull; p++) {
         struct drm_amdgpu_cs_chunk_syncobj tout = {.handle = th, .flags = 0, .point = p};
         struct drm_amdgpu_cs_chunk tchunks[] = {
            {AMDGPU_CHUNK_ID_IB, sizeof(gib[0]) / 4, (uintptr_t)&gib[0]},
            {AMDGPU_CHUNK_ID_IB, sizeof(gib[1]) / 4, (uintptr_t)&gib[1]},
            {AMDGPU_CHUNK_ID_SYNCOBJ_TIMELINE_SIGNAL, sizeof(tout) / 4, (uintptr_t)&tout},
         };
         uint64_t seq = 0;
         assert(ac_drm_cs_submit_raw2(&dev1, 1, 0, 3, tchunks, &seq) == 0 && seq == (0x80000000u | (uint32_t)(p - 5ull)));
      }
      /* While all 3 GPU frames are pending: query returns 5, wait(5) succeeds, wait(6) returns ETIME — all with 0 syscalls! */
      query_calls = 0;
      wait_calls = 0;
      assert(dev1.sync.query(&dev1.sync, &th, &qpt, 1, 0) == 0 && qpt == 5ull && query_calls == 0);
      pt = 5ull;
      assert(dev1.sync.timeline_wait(&dev1.sync, &th, &pt, 1, 0, RN_UC_SYNCOBJ_WAIT_ALL, &first) == 0 && wait_calls == 0);
      pt = 6ull;
      assert(dev1.sync.timeline_wait(&dev1.sync, &th, &pt, 1, 0, RN_UC_SYNCOBJ_WAIT_ALL, &first) == -1 && errno == ETIME && wait_calls == 0);

      /* Frame 1 retires (seq 0x80000001): query returns 6, wait(6) succeeds, wait(7) returns ETIME — 0 syscalls! */
      fp[2] = 0x80000001u;
      assert(dev1.sync.query(&dev1.sync, &th, &qpt, 1, 0) == 0 && qpt == 6ull && query_calls == 0);
      pt = 6ull;
      assert(dev1.sync.timeline_wait(&dev1.sync, &th, &pt, 1, 0, RN_UC_SYNCOBJ_WAIT_ALL, &first) == 0 && wait_calls == 0);
      pt = 7ull;
      assert(dev1.sync.timeline_wait(&dev1.sync, &th, &pt, 1, 0, RN_UC_SYNCOBJ_WAIT_ALL, &first) == -1 && errno == ETIME && wait_calls == 0);

      /* Frames 2 & 3 retire (seq 0x80000003): query returns 8, wait(8) succeeds — 0 syscalls! */
      fp[2] = 0x80000003u;
      assert(dev1.sync.query(&dev1.sync, &th, &qpt, 1, 0) == 0 && qpt == 8ull && query_calls == 0);
      pt = 8ull;
      assert(dev1.sync.timeline_wait(&dev1.sync, &th, &pt, 1, 0, RN_UC_SYNCOBJ_WAIT_ALL, &first) == 0 && wait_calls == 0);

      /* Export permanently disables timeline shadow until destroyed. */
      int tfd = -1;
      assert(ac_drm_cs_syncobj_export_sync_file2(&dev1, th, 8ull, 0, &tfd) == 0 && tfd >= 0);
      close(tfd);
      wait_calls = 0;
      assert(dev1.sync.timeline_wait(&dev1.sync, &th, &pt, 1, 0, RN_UC_SYNCOBJ_WAIT_ALL, &first) == 0 && wait_calls == 1);
      assert(dev1.sync.destroy(&dev1.sync, th) == 0);

      /* Non-monotonic timeline submit safely drops shadow tracking and falls back to kernel. */
      uint32_t th2 = 0;
      assert(dev1.sync.create(&dev1.sync, 0, &th2) == 0);
      pt = 10ull;
      assert(dev1.sync.timeline_signal(&dev1.sync, &th2, &pt, 1) == 0);
      struct drm_amdgpu_cs_chunk_syncobj bad_out = {.handle = th2, .flags = 0, .point = 9ull};
      struct drm_amdgpu_cs_chunk bad_chunks[] = {
         {AMDGPU_CHUNK_ID_IB, sizeof(gib[0]) / 4, (uintptr_t)&gib[0]},
         {AMDGPU_CHUNK_ID_IB, sizeof(gib[1]) / 4, (uintptr_t)&gib[1]},
         {AMDGPU_CHUNK_ID_SYNCOBJ_TIMELINE_SIGNAL, sizeof(bad_out) / 4, (uintptr_t)&bad_out},
      };
      uint64_t seq = 0;
      assert(ac_drm_cs_submit_raw2(&dev1, 1, 0, 3, bad_chunks, &seq) == 0);
      wait_calls = 0;
      assert(dev1.sync.timeline_wait(&dev1.sync, &th2, &pt, 1, 0, RN_UC_SYNCOBJ_WAIT_ALL, &first) == 0 && wait_calls == 1);
      assert(dev1.sync.destroy(&dev1.sync, th2) == 0);

      dev1.fence_page = NULL;
      trace_sync = saved_trace;
   }

   /* SDMA6 submit (ring 3, 0x40000000, fence dword 6) + per-BO ac_drm_bo_wait_for_idle via AMDGPU_CHUNK_ID_BO_HANDLES */
   {
      const bool saved_trace = trace_sync;
      trace_sync = false;
      uint32_t fp[8] = {0, 0, 0, 0, 0, 0, 0, 0};
      dev1.fence_page = fp;
      memset(dev1.last_submitted_seq, 0, sizeof(dev1.last_submitted_seq));
      memset(dev1.untracked_seq, 0, sizeof(dev1.untracked_seq));
      struct amdgpu_bo_alloc_request areq = {.alloc_size = 4096, .preferred_heap = AMDGPU_GEM_DOMAIN_GTT, .flags = 0};
      ac_drm_bo boA = {0}, boB = {0}, boAlways = {0};
      assert(ac_drm_bo_alloc(&dev1, &areq, &boA) == 0);
      assert(ac_drm_bo_alloc(&dev1, &areq, &boB) == 0);
      areq.flags = AMDGPU_GEM_CREATE_VM_ALWAYS_VALID;
      assert(ac_drm_bo_alloc(&dev1, &areq, &boAlways) == 0);
      assert(!boA.abo->vm_always_valid && !boB.abo->vm_always_valid && boAlways.abo->vm_always_valid);

      /* Submit an SDMA IB referencing ONLY boA via AMDGPU_CHUNK_ID_BO_HANDLES -> seq 0x40000001. */
      struct drm_amdgpu_cs_chunk_ib dib = {.ip_type = AMDGPU_HW_IP_DMA, .va_start = 0x60000, .ib_bytes = 64};
      struct drm_amdgpu_bo_list_entry bl_entry = {.bo_handle = boA.abo->handle, .bo_priority = 0};
      struct drm_amdgpu_bo_list_in bl_in = {
         .operation = ~0u, .list_handle = ~0u, .bo_number = 1u,
         .bo_info_size = sizeof(bl_entry), .bo_info_ptr = (uint64_t)(uintptr_t)&bl_entry,
      };
      struct drm_amdgpu_cs_chunk dchunks[] = {
         {AMDGPU_CHUNK_ID_IB, sizeof(dib) / 4, (uintptr_t)&dib},
         {AMDGPU_CHUNK_ID_BO_HANDLES, sizeof(bl_in) / 4, (uintptr_t)&bl_in},
      };
      uint64_t dseq = 0;
      submits = 0;
      assert(ac_drm_cs_submit_raw2(&dev1, 1, 0, 2, dchunks, &dseq) == 0 && dseq == 0x40000001u);
      assert(dev1.last_submitted_seq[3] == 0x40000001u && dev1.untracked_seq[3] == 0u);

      /* While SDMA seq 0x40000001 is still in flight:
       *   - boB (not in BO_HANDLES) is immediately idle with 0 wait syscalls!
       *   - boA IS busy (timeout=0 -> 1 wait_seq call returning not reached).
       *   - boAlways (VM_ALWAYS_VALID) IS busy because every CS implicitly fences it. */
      bool busy = true;
      mock_relax_wait_seq_check = true;
      mock_wait_seq_calls = 0;
      assert(ac_drm_bo_wait_for_idle(&dev1, boB, 0, &busy) == 0 && !busy && mock_wait_seq_calls == 0);
      fence = (struct rn_uc_wait_seq_result){0u, 0x40000000u, RN_UC_SEQ_DONE, 0u};
      assert(ac_drm_bo_wait_for_idle(&dev1, boA, 0, &busy) == 0 && busy && mock_wait_seq_calls == 1 && mock_wait_seqs[0] == 0x40000001u);
      mock_wait_seq_calls = 0;
      assert(ac_drm_bo_wait_for_idle(&dev1, boAlways, 0, &busy) == 0 && busy && mock_wait_seq_calls == 1 && mock_wait_seqs[0] == 0x40000001u);

      /* Once SDMA fence dword 6 reaches 0x40000001: boA and boAlways both become idle with 0 wait syscalls! */
      fp[6] = 0x40000001u;
      mock_wait_seq_calls = 0;
      assert(ac_drm_bo_wait_for_idle(&dev1, boA, 0, &busy) == 0 && !busy && mock_wait_seq_calls == 0);
      assert(ac_drm_bo_wait_for_idle(&dev1, boAlways, 0, &busy) == 0 && !busy && mock_wait_seq_calls == 0);

      /* Untracked submit (no AMDGPU_CHUNK_ID_BO_HANDLES) conservatively fences boB as well. */
      struct drm_amdgpu_cs_chunk untracked[] = {
         {AMDGPU_CHUNK_ID_IB, sizeof(dib) / 4, (uintptr_t)&dib},
      };
      assert(ac_drm_cs_submit_raw2(&dev1, 1, 0, 1, untracked, &dseq) == 0 && dseq == 0x40000002u);
      assert(dev1.untracked_seq[3] == 0x40000002u);
      mock_wait_seq_calls = 0;
      assert(ac_drm_bo_wait_for_idle(&dev1, boB, 0, &busy) == 0 && busy && mock_wait_seq_calls == 1 && mock_wait_seqs[0] == 0x40000002u);
      fp[6] = 0x40000002u;
      mock_wait_seq_calls = 0;
      assert(ac_drm_bo_wait_for_idle(&dev1, boB, 0, &busy) == 0 && !busy && mock_wait_seq_calls == 0);

      mock_relax_wait_seq_check = false;
      assert(ac_drm_bo_free(&dev1, boA) == 0);
      assert(ac_drm_bo_free(&dev1, boB) == 0);
      assert(ac_drm_bo_free(&dev1, boAlways) == 0);
      dev1.fence_page = NULL;
      trace_sync = saved_trace;
   }

   close((int)bo_fd);
   close(sync_fd);
   close(sf_fd);
   assert(ac_drm_bo_free(&dev2, b1) == 0);
   assert(ac_drm_bo_free(&dev1, imp1.bo) == 0);
   assert(ac_drm_bo_free(&dev1, imp2.bo) == 0);
   free(dev1.maps);
   free(dev2.maps);
   free(dev1.submitted_syncs);
   free(dev2.submitted_syncs);
   free(atomic_load_explicit(&dev1.tl_shadow, memory_order_relaxed));
   free(atomic_load_explicit(&dev2.tl_shadow, memory_order_relaxed));
   free(atomic_load_explicit(&dev.tl_shadow, memory_order_relaxed));
   free(dev.maps);
   free(dev.submitted_syncs);
   free(dev1.bos);
   free(dev2.bos);
   pthread_mutex_destroy(&dev.lock);
   pthread_mutex_destroy(&dev1.lock);
   pthread_mutex_destroy(&dev2.lock);

   test_submitted_points();
   test_submit_batch_tracking();
   puts("IOKit ABI negotiation, timeout errno, lost fence status, VCN submit/caps, PRT/VA ops, share tokens, heap/sensor/reset/multi-IB/LAST_SUBMITTED/4200-map, batch shadow and BO tracking: PASS");
   return 0;
}
