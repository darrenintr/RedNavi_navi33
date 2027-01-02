// SPDX-License-Identifier: BSD-3-Clause
#include "rn_target_transport.h"
#include "rn_uapi.h"
#include <IOKit/IOKitLib.h>
#include <stdlib.h>
#include <string.h>

struct rn_target_link {
    io_connect_t control;
    uint32_t caps;
    // A slot cannot be reissued until the kernel consumes its FINISH.
    // Completions on different queues may run concurrently.
    uint64_t tokens[RN_TARGET_MAX_SLOTS];
    uint32_t epochs[RN_TARGET_MAX_SLOTS];
};
_Static_assert(RN_TARGET_MAX_SLOTS == RN_DCN_TARGET_COUNT, "DCN target slots");
_Static_assert(sizeof(struct rn_uc_dcn_wide_targets) == 72, "DCN wide request ABI");
_Static_assert(sizeof(struct rn_uc_dcn_targets) == 48, "DCN target request ABI");
_Static_assert(sizeof(struct rn_uc_dcn_lease) == 16, "DCN lease ABI");
_Static_assert(sizeof(struct rn_uc_dcn_finish) == 24, "DCN finish ABI");
_Static_assert(sizeof(struct rn_uc_dcn_comparison) == 24, "comparison lease ABI");
_Static_assert(RN_TARGET_DAMAGE_LIMIT == RN_DCN_DAMAGE_LIMIT, "damage limit");
_Static_assert(sizeof(struct rn_target_ticket) == 16, "DCN ticket ABI");

struct rn_target_link *rn_target_open(void) {
    // Use the accelerator service visible to the compositor. Both opens
    // produce the same P4 control client and require the same display task.
    io_connect_t conn = MACH_PORT_NULL;
    io_service_t service = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("RedNaviAccel2"));
    if (service) {
        if (IOServiceOpen(service, mach_task_self(), RN_UC_TYPE_ACCEL_CONTROL, &conn))
            conn = MACH_PORT_NULL;
        IOObjectRelease(service);
    }
    if (!conn) {
        service = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("RedNaviProbe"));
        if (!service) return NULL;
        kern_return_t rc = IOServiceOpen(service, mach_task_self(), RN_UC_TYPE_CONTROL, &conn);
        IOObjectRelease(service);
        if (rc || !conn) return NULL;
    }
    struct rn_uc_caps caps = {0};
    const uint32_t required = RN_CAP_DISPLAY_ROLE_ENFORCED | RN_CAP_DISPLAY_ROLE | RN_CAP_DCN_TARGETS;
    size_t len = sizeof(caps);
    struct rn_target_link *link = NULL;
    if (!IOConnectCallStructMethod(conn, RN_UC_CAPS, NULL, 0, &caps, &len) &&
        len == sizeof(caps) && (caps.caps & required) == required)
        link = calloc(1, sizeof(*link));
    if (link) { link->control = conn; link->caps = caps.caps; }
    else IOServiceClose(conn);
    return link;
}

unsigned rn_target_native_count(const struct rn_target_link *link) {
    const unsigned both = RN_CAP_DCN_HOST_TARGETS | RN_CAP_DCN_WIDE_TARGETS;
    return link && (link->caps & both) == both ? RN_TARGET_MAX_SLOTS : 3;
}

static int begin_target(unsigned count, uint32_t flags, struct rn_target_link *link, uint32_t id, const uint64_t *addresses,
                    struct rn_target_ticket *ticket, unsigned *reference) {
    if (reference) *reference = RN_TARGET_MAX_SLOTS;
    if (!ticket) return 0;
    *ticket = (struct rn_target_ticket){0};
    if (!link || !id || !addresses) return 0;
    if (flags && !(link->caps & RN_CAP_DCN_HOST_TARGETS)) return 0;
    if (count > rn_target_native_count(link)) return 0;
    struct rn_uc_dcn_wide_targets request = {{id, 1920, 1080, 7680, RN_DCN_TARGET_BGRA8, flags, {0}}, {0}};
    memcpy(request.base.gpu_va, addresses, sizeof(request.base.gpu_va));
    if (count > 3) memcpy(request.extra_va, addresses + 3, sizeof(request.extra_va));
    const size_t bytes = count > 3 ? sizeof(request) : sizeof(request.base);
    struct rn_uc_dcn_comparison out = {0};
    const int compare = reference && count == RN_TARGET_MAX_SLOTS && (link->caps & RN_CAP_DCN_DAMAGE);
    const size_t expected = compare ? sizeof(out) : sizeof(out.lease);
    size_t size = expected;
    if (IOConnectCallStructMethod(link->control, RN_UC_DCN_ACQUIRE, &request, bytes, &out, &size)) return 0;
    const struct rn_uc_dcn_lease lease = out.lease;
    if (size != expected || !lease.token || !lease.reserved ||
        lease.surface < RN_DCN_TARGET_FIRST || lease.surface >= RN_DCN_TARGET_FIRST + count) return 0;
    const uint32_t slot = lease.surface - RN_DCN_TARGET_FIRST;
    if (compare && !out.pad && out.reference != lease.surface &&
        out.reference >= RN_DCN_TARGET_FIRST && out.reference < RN_DCN_TARGET_FIRST + count)
        *reference = out.reference - RN_DCN_TARGET_FIRST;
    __atomic_store_n(&link->epochs[slot], lease.reserved, __ATOMIC_RELAXED);
    __atomic_store_n(&link->tokens[slot], lease.token, __ATOMIC_RELEASE);
    *ticket = (struct rn_target_ticket){lease.token, slot, lease.reserved};
    return 1;
}

int rn_target_begin(struct rn_target_link *link, uint32_t id, const uint64_t *addresses,
                    struct rn_target_ticket *ticket) {
    return begin_target(3, 0, link, id, addresses, ticket, NULL);
}

int rn_target_begin_native(struct rn_target_link *link, uint32_t id, const uint64_t *addresses,
                           struct rn_target_ticket *ticket) {
    return begin_target(3, RN_DCN_TARGET_HOST_VALID, link, id, addresses, ticket, NULL);
}

int rn_target_begin_wide(struct rn_target_link *link, uint32_t id, const uint64_t *addresses,
                         struct rn_target_ticket *ticket) {
    return begin_target(RN_TARGET_MAX_SLOTS, RN_DCN_TARGET_HOST_VALID, link, id, addresses, ticket, NULL);
}

int rn_target_begin_compare(struct rn_target_link *link, uint32_t id, const uint64_t *addresses,
                            struct rn_target_ticket *ticket, unsigned *reference) {
    return begin_target(RN_TARGET_MAX_SLOTS, RN_DCN_TARGET_HOST_VALID, link, id, addresses, ticket, reference);
}

static int finish_target(struct rn_target_link *link, struct rn_target_ticket ticket,
                         uint32_t seed, int publish, uint32_t damage) {
    if (!link || !ticket.token || !ticket.epoch || ticket.slot >= rn_target_native_count(link) || (publish && !seed)) return 0;
    // Check the returned pair locally. Only
    // P4 can validate the current mode and retire an old generation.
    uint64_t *active = &link->tokens[ticket.slot];
    if (__atomic_load_n(active, __ATOMIC_ACQUIRE) != ticket.token ||
        __atomic_load_n(&link->epochs[ticket.slot], __ATOMIC_RELAXED) != ticket.epoch)
        return 0;
    const struct rn_uc_dcn_finish finish = {ticket.token, ticket.slot + RN_DCN_TARGET_FIRST,
        seed, publish ? RN_DCN_FINISH_READY : RN_DCN_FINISH_ABORT, damage};
    size_t size = 0;
    if (IOConnectCallStructMethod(link->control, RN_UC_DCN_FINISH, &finish, sizeof(finish), NULL, &size))
        return 0;
    // Permit cancellation on error. On success forget only this token:
    // another queue may already hold a new lease for the same slot.
    uint64_t expected = ticket.token;
    __atomic_compare_exchange_n(active, &expected, 0, 0, __ATOMIC_RELEASE, __ATOMIC_RELAXED);
    return size == 0;
}

int rn_target_finish(struct rn_target_link *link, struct rn_target_ticket ticket,
                     uint32_t seed, int publish) {
    return finish_target(link, ticket, seed, publish, 0);
}

int rn_target_finish_compared(struct rn_target_link *link, struct rn_target_ticket ticket, uint32_t seed,
                              unsigned changed) {
    if (!link || !(link->caps & RN_CAP_DCN_DAMAGE) || changed > RN_DCN_DAMAGE_LIMIT) return 0;
    return finish_target(link, ticket, seed, 1, changed + 1u);
}

void rn_target_close(struct rn_target_link *link) {
    if (!link) return;
    IOServiceClose(link->control);
    free(link);
}
