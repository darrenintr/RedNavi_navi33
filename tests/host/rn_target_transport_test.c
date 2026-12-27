// SPDX-License-Identifier: BSD-3-Clause
// Exercise the exact production request/response ABI without opening IOKit.
#include <IOKit/IOKitLib.h>
#include "rn_uapi.h"
#include <assert.h>
#include <stdio.h>

static uint32_t capabilities, closes, finishes, epoch = 9, slot = RN_DCN_TARGET_FIRST;
static int truncate_response, deny_bridge;
static unsigned bridge_opens, direct_opens;
static kern_return_t open_control(io_service_t service, task_t task, uint32_t type, io_connect_t *control) {
    assert(service == 7 && task == mach_task_self());
    if (type == RN_UC_TYPE_ACCEL_CONTROL) {
        ++bridge_opens;
        if (deny_bridge) return kIOReturnUnsupported;
    } else {
        assert(type == RN_UC_TYPE_CONTROL);
        ++direct_opens;
    }
    *control = 8;
    return 0;
}
static kern_return_t dispatch(io_connect_t control, uint32_t op, const void *input, size_t len,
                              void *output, size_t *size) {
    assert(control == 8 && size);
    if (op == RN_UC_CAPS) {
        assert(!len && !input && *size == sizeof(struct rn_uc_caps));
        ((struct rn_uc_caps *)output)->caps = capabilities;
    } else if (op == RN_UC_DCN_ACQUIRE) {
        assert(len == sizeof(struct rn_uc_dcn_targets) && *size == sizeof(struct rn_uc_dcn_lease));
        const struct rn_uc_dcn_targets *req = input;
        assert(req->iosurface_id == 17 && req->format == RN_DCN_TARGET_BGRA8);
        assert(req->reserved == ((capabilities & RN_CAP_DCN_HOST_TARGETS) ? RN_DCN_TARGET_HOST_VALID : 0));
        assert(req->width == 1920 && req->height == 1080 && req->pitch == 7680);
        assert(req->gpu_va[0] == 111 && req->gpu_va[1] == 222 && req->gpu_va[2] == 333);
        *(struct rn_uc_dcn_lease *)output = (struct rn_uc_dcn_lease){77, slot, epoch};
    } else {
        assert(op == RN_UC_DCN_FINISH && len == sizeof(struct rn_uc_dcn_finish) && !*size && !output);
        const struct rn_uc_dcn_finish *f = input;
        assert(f->token == 77 && f->surface == slot && f->reserved == 0);
        assert((f->ready == RN_DCN_FINISH_READY && f->seed == 15) ||
               (f->ready == RN_DCN_FINISH_ABORT && !f->seed));
        finishes++;
    }
    if (truncate_response && *size) --*size;
    return 0;
}
#define IOServiceGetMatchingService(port, match) ((io_service_t)7)
#define IOServiceOpen open_control
#define IOServiceClose(control) do { assert((control) == 8); closes++; } while (0)
#define IOObjectRelease(service) assert((service) == 7)
#define IOConnectCallStructMethod dispatch
#include "../../RedNaviDisplay/rn_target_transport.c"

int main(void) {
    capabilities = RN_CAP_DISPLAY_ROLE | RN_CAP_DISPLAY_ROLE_ENFORCED;
    assert(!rn_target_open() && closes == 1);
    capabilities = RN_CAP_DCN_TARGETS | RN_CAP_DISPLAY_ROLE_ENFORCED;
    assert(!rn_target_open() && closes == 2);
    capabilities = RN_CAP_DCN_TARGETS | RN_CAP_DISPLAY_ROLE;
    assert(!rn_target_open() && closes == 3);
    capabilities |= RN_CAP_DISPLAY_ROLE_ENFORCED;
    truncate_response = 1;
    assert(!rn_target_open() && closes == 4);
    truncate_response = 0;
    struct rn_target_link *link = rn_target_open();
    assert(link);
    const uint64_t va[] = {111,222,333};
    struct rn_target_ticket ticket = {0};
    assert(!rn_target_begin(link,0,va,&ticket));
    epoch = 0;
    assert(!rn_target_begin(link,17,va,&ticket));
    epoch = 42;
    truncate_response = 1;
    assert(!rn_target_begin(link,17,va,&ticket));
    truncate_response = 0;
    for (slot = 0; slot <= 7; ++slot) {
        const int ok = rn_target_begin(link,17,va,&ticket);
        if (slot < 4 || slot > 6) {
            assert(!ok && !ticket.token);
            continue;
        }
        assert(ok && ticket.token == 77 && ticket.epoch == 42 && ticket.slot == slot-4);
        assert(!rn_target_finish(link,ticket,0,1));
        assert(rn_target_finish(link,ticket,15,1));
        assert(rn_target_finish(link,ticket,0,0));
    }
    slot = RN_DCN_TARGET_FIRST;
    assert(!rn_target_begin_native(link,17,va,&ticket));
    rn_target_close(link);
    assert(bridge_opens == 5 && !direct_opens);
    deny_bridge = 1;
    capabilities |= RN_CAP_DCN_HOST_TARGETS;
    link = rn_target_open();
    assert(link && rn_target_begin_native(link,17,va,&ticket));
    assert(rn_target_finish(link,ticket,15,1));
    rn_target_close(link);
    assert(closes == 6 && finishes == 7 && bridge_opens == 6 && direct_opens == 1);
    puts("DCN target transport role, request layout, lease epoch and finish validation passed");
    return 0;
}
