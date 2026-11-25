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

static kern_return_t mock_call(mach_port_t connection, uint32_t selector, const void *input,
                               size_t input_size, void *output, size_t *output_size)
{
   assert(connection == 1 && input && output && output_size);
   switch (selector) {
   case RN_UC_SYNCOBJ_WAIT: {
      const struct rn_uc_syncobj_wait *wait = input;
      assert(input_size == sizeof(*wait) && *output_size == sizeof(struct rn_uc_syncobj_wait_result));
      assert(wait->timeout_nsec == 0 && wait->count == 1 && wait->handles[0] == 2);
      if (reply == KERN_SUCCESS) *(struct rn_uc_syncobj_wait_result *)output = (struct rn_uc_syncobj_wait_result){0};
      return reply;
   }
   case RN_UC_WAIT_SEQ: {
      const struct rn_uc_wait_seq *wait = input;
      assert(input_size == sizeof(*wait) && *output_size == sizeof(fence));
      assert(wait->seq == 0x80000007u && !wait->timeout_ms);
      *(struct rn_uc_wait_seq_result *)output = fence;
      return reply;
   }
   case RN_UC_SUBMIT: {
      const struct rn_uc_submit *submit = input;
      assert(input_size == sizeof(*submit) && *output_size == sizeof(struct rn_uc_submit_result));
      assert(submit->flags == RN_SUBMIT_GFX && submit->ib_dwords == 16);
      // The chain of a job: the preamble and the command stream are one submit, so that no job of another client can come between them.
      assert(submit->ib_count == 2 && submit->chain_va[0] == 0x31000 && submit->chain_dwords[0] == 16);
      *(struct rn_uc_submit_result *)output = (struct rn_uc_submit_result){0x80000000u | ++submits, 0};
      return reply;
   }
   default:
      abort();
   }
}

int main(void)
{
   struct ac_drm_device dev = {.conn = 1, .info.vmid = 2, .sync.wait = sp_wait, .sync.timeline_wait = sp_timeline_wait};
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

   puts("IOKit provider timeout errno, lost fence status, and the chain of a job in one submit: PASS");
   return 0;
}
