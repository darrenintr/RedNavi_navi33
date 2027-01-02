// SPDX-License-Identifier: BSD-3-Clause
// Exercise the exact production request/response ABI without opening IOKit.
#include <IOKit/IOKitLib.h>
#include "rn_uapi.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>

static uint32_t capabilities, closes, acquires, finishes;
static uint32_t epoch = 9, slot = RN_DCN_TARGET_FIRST, expected_flags;
static uint64_t token = 77;
static int truncate_response, deny_bridge, deny_direct, extra_output;
static unsigned bridge_opens, direct_opens, releases, fail_op;
static const uint64_t va[] = {111,222,333};
static int expect_wide, compare;
static unsigned expected_damage;
static const uint64_t six[] = {111,222,333,444,555,666};
static void (*on_finish)(void);

static io_service_t match_service(const char *name) {
    if (!strcmp(name, "RedNaviAccel2")) return 7;
    assert(!strcmp(name, "RedNaviProbe"));
    return 9;
}

static kern_return_t open_control(io_service_t service, task_t task, uint32_t type, io_connect_t *control) {
    assert(task == mach_task_self());
    if (type == RN_UC_TYPE_ACCEL_CONTROL) {
        assert(service == 7);
        ++bridge_opens;
        if (deny_bridge) return kIOReturnUnsupported;
    } else {
        assert(service == 9 && type == RN_UC_TYPE_CONTROL);
        ++direct_opens;
        if (deny_direct) return kIOReturnUnsupported;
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
        ++acquires;
        if (expect_wide) {
            const struct rn_uc_dcn_wide_targets *q = input;
            assert(len == sizeof(*q) && !memcmp(q->extra_va,six+3,sizeof(q->extra_va)));
        }
        assert(len == (expect_wide ? 72 : 48) && *size == (compare ? 24 : 16));
        if (compare) ((struct rn_uc_dcn_comparison *)output)->reference = RN_DCN_TARGET_FIRST;
        const struct rn_uc_dcn_targets *req = input;
        assert(req->iosurface_id == 17 && req->format == RN_DCN_TARGET_BGRA8);
        // The caller chooses exclusive or coherent, independently of whether
        // the kernel advertises support for the latter.
        assert(req->reserved == expected_flags);
        assert(req->width == 1920 && req->height == 1080 && req->pitch == 7680);
        assert(!memcmp(req->gpu_va, va, sizeof(va)));
        *(struct rn_uc_dcn_lease *)output = (struct rn_uc_dcn_lease){token, slot, epoch};
    } else {
        assert(op == RN_UC_DCN_FINISH && len == sizeof(struct rn_uc_dcn_finish) && !*size && !output);
        const struct rn_uc_dcn_finish *f = input;
        assert(f->token == token && f->surface == slot && f->reserved == expected_damage);
        assert((f->ready == RN_DCN_FINISH_READY && f->seed == 15) ||
               (f->ready == RN_DCN_FINISH_ABORT && !f->seed));
        ++finishes;
        if (on_finish) on_finish();
    }
    if (truncate_response && *size) --*size;
    if (extra_output) ++*size;
    return op == fail_op ? kIOReturnUnsupported : 0;
}
#define IOServiceMatching(name) (name)
#define IOServiceGetMatchingService(port, match) match_service(match)
#define IOServiceOpen open_control
#define IOServiceClose(control) do { assert((control) == 8); closes++; } while (0)
#define IOObjectRelease(service) do { assert((service) == 7 || (service) == 9); releases++; } while (0)
#define IOConnectCallStructMethod dispatch
#include "../../RedNaviDisplay/rn_target_transport.c"

static struct rn_target_link *other_queue;
static struct rn_target_ticket next;
static void reissue(void) {
    on_finish = NULL;
    ++token;
    ++epoch;
    assert(rn_target_begin_native(other_queue,17,va,&next));
}

static void invalid_lease(struct rn_target_link *link) {
    struct rn_target_ticket ticket = {1,1,1};
    assert(!rn_target_begin(link,17,va,&ticket));
    assert(!ticket.token && !ticket.epoch && !ticket.slot);
}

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
    fail_op = RN_UC_CAPS;
    assert(!rn_target_open() && closes == 5);
    fail_op = 0;
    struct rn_target_link *link = rn_target_open();
    assert(link);
    struct rn_target_ticket ticket = {0};
    assert(!rn_target_begin(link,0,va,&ticket));
    assert(!rn_target_begin(NULL,17,va,&ticket));
    assert(!rn_target_begin(link,17,NULL,&ticket));
    assert(!rn_target_begin(link,17,va,NULL));
    assert(!rn_target_begin_native(link,17,va,&ticket) && !acquires);
    epoch = 0;
    invalid_lease(link);
    epoch = 42;
    token = 0;
    invalid_lease(link);
    token = 77;
    truncate_response = 1;
    invalid_lease(link);
    truncate_response = 0;
    extra_output = 1;
    invalid_lease(link);
    extra_output = 0;
    fail_op = RN_UC_DCN_ACQUIRE;
    invalid_lease(link);
    fail_op = 0;
    for (slot = 0; slot <= 7; ++slot) {
        if (slot < 4 || slot > 6) {
            invalid_lease(link);
            continue;
        }
        ++token;
        assert(rn_target_begin(link,17,va,&ticket));
        assert(ticket.token == token && ticket.epoch == 42 && ticket.slot == slot-4);
        const unsigned before = finishes;
        struct rn_target_ticket bad = ticket;
        bad.token = 0;
        assert(!rn_target_finish(link,bad,15,1));
        bad.token = ticket.token + 1;
        assert(!rn_target_finish(link,bad,15,1));
        bad = ticket;
        bad.epoch = 0;
        assert(!rn_target_finish(link,bad,15,1));
        bad.epoch = ticket.epoch + 1;
        assert(!rn_target_finish(link,bad,15,1));
        bad = ticket;
        bad.slot = 3;
        assert(!rn_target_finish(link,bad,15,1));
        assert(!rn_target_finish(link,ticket,0,1) && finishes == before);
        assert(rn_target_finish(link,ticket,15,1));
        assert(!rn_target_finish(link,ticket,15,1) && finishes == before + 1);
        struct rn_target_ticket stale = ticket;
        ++token;
        assert(rn_target_begin(link,17,va,&ticket));
        assert(!rn_target_finish(link,stale,0,0));
        assert(rn_target_finish(link,ticket,0,0) && finishes == before + 2);
    }
    slot = RN_DCN_TARGET_FIRST;
    assert(!rn_target_begin_native(link,17,va,&ticket));
    rn_target_close(link);
    assert(bridge_opens == 6 && !direct_opens && closes == 6 && finishes == 6);

    deny_bridge = deny_direct = 1;
    assert(!rn_target_open() && closes == 6);
    deny_direct = 0;
    capabilities |= RN_CAP_DCN_HOST_TARGETS;
    link = rn_target_open();
    assert(link && rn_target_begin(link,17,va,&ticket));
    assert(rn_target_finish(link,ticket,0,0)); // exclusive on the new kernel
    expected_flags = RN_DCN_TARGET_HOST_VALID;
    const unsigned before = acquires;
    fail_op = RN_UC_DCN_ACQUIRE;
    assert(!rn_target_begin_native(link,17,va,&ticket) && !ticket.token);
    assert(acquires == before + 1); // never downgrade to hostless on refusal
    fail_op = 0;
    ++token;
    assert(rn_target_begin_native(link,17,va,&ticket));
    fail_op = RN_UC_DCN_FINISH;
    assert(!rn_target_finish(link,ticket,15,1));
    fail_op = 0;
    assert(rn_target_finish(link,ticket,0,0)); // rejected delivery can still cancel
    ++token;
    assert(rn_target_begin_native(link,17,va,&ticket));
    extra_output = 1;
    assert(!rn_target_finish(link,ticket,15,1));
    extra_output = 0;
    ++token;
    assert(rn_target_begin_native(link,17,va,&ticket));
    other_queue = link;
    on_finish = reissue;
    assert(rn_target_finish(link,ticket,15,1));
    assert(!rn_target_finish(link,ticket,0,0));
    assert(next.token == token && next.epoch == epoch && rn_target_finish(link,next,0,0));
    rn_target_close(link);
    rn_target_close(NULL);
    assert(closes == 7 && finishes == 12 && bridge_opens == 8 && direct_opens == 2);
    assert(releases == bridge_opens + direct_opens);
    link = rn_target_open();
    assert(rn_target_native_count(link) == 3);
    assert(!rn_target_begin_wide(link,17,va,&ticket));
    rn_target_close(link);
    capabilities |= RN_CAP_DCN_WIDE_TARGETS;
    link = rn_target_open();
    assert(rn_target_native_count(link) == 6);
    slot = RN_DCN_TARGET_FIRST + 5;
    assert(!rn_target_begin_native(link,17,va,&ticket));
    expect_wide = 1;
    assert(rn_target_begin_wide(link,17,six,&ticket) && ticket.slot == 5);
    assert(rn_target_finish(link,ticket,15,1));
    ++slot;
    assert(!rn_target_begin_wide(link,17,six,&ticket));
    rn_target_close(link);
    --slot;
    unsigned reference=0;
    link=rn_target_open();
    assert(rn_target_begin_compare(link,17,six,&ticket,&reference));
    assert(reference==RN_TARGET_MAX_SLOTS);
    assert(!rn_target_finish_compared(link,ticket,15,0));
    assert(rn_target_finish(link,ticket,15,1));
    rn_target_close(link);
    capabilities |= RN_CAP_DCN_DAMAGE;
    link=rn_target_open();
    compare=1;
    assert(rn_target_begin_compare(link,17,six,&ticket,&reference) && reference==0);
    assert(!rn_target_finish_compared(link,ticket,15,1025));
    expected_damage=1;
    assert(rn_target_finish_compared(link,ticket,15,0));
    assert(!rn_target_finish_compared(link,ticket,15,0));
    ++token;
    assert(rn_target_begin_compare(link,17,six,&ticket,&reference));
    expected_damage=1025;
    assert(rn_target_finish_compared(link,ticket,15,1024));
    compare=expected_damage=0;
    assert(rn_target_begin_wide(link,17,six,&ticket));
    assert(rn_target_finish(link,ticket,15,1));
    rn_target_close(link);
    puts("DCN target transport role, request layout, lease epoch and finish validation passed");
    return 0;
}
