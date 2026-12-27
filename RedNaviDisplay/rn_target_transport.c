// SPDX-License-Identifier: BSD-3-Clause
#include "rn_target_transport.h"
#include "rn_uapi.h"
#include <IOKit/IOKitLib.h>
#include <stdlib.h>
#include <string.h>

struct rn_target_link { io_connect_t control; };
_Static_assert(sizeof(struct rn_uc_dcn_targets) == 48, "DCN target request ABI");
_Static_assert(sizeof(struct rn_target_ticket) == 16, "DCN ticket ABI");

struct rn_target_link *rn_target_open(void) {
    io_service_t service = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("RedNaviProbe"));
    if (!service) return NULL;
    io_connect_t conn = MACH_PORT_NULL;
    kern_return_t rc = IOServiceOpen(service, mach_task_self(), RN_UC_TYPE_CONTROL, &conn);
    IOObjectRelease(service);
    if (rc || !conn) return NULL;
    struct rn_uc_caps caps = {0};
    const uint32_t required = RN_CAP_DISPLAY_ROLE_ENFORCED | RN_CAP_DISPLAY_ROLE | RN_CAP_DCN_TARGETS;
    size_t len = sizeof(caps);
    struct rn_target_link *link = NULL;
    if (!IOConnectCallStructMethod(conn, RN_UC_CAPS, NULL, 0, &caps, &len) &&
        len == sizeof(caps) && (caps.caps & required) == required)
        link = calloc(1, sizeof(*link));
    if (link) link->control = conn;
    else IOServiceClose(conn);
    return link;
}

int rn_target_begin(struct rn_target_link *link, uint32_t id, const uint64_t *addresses,
                    struct rn_target_ticket *ticket) {
    if (!ticket) return 0;
    *ticket = (struct rn_target_ticket){0};
    if (!link || !id || !addresses) return 0;
    struct rn_uc_dcn_targets request = {id, 1920, 1080, 7680, RN_DCN_TARGET_BGRA8, 0, {0}};
    memcpy(request.gpu_va, addresses, sizeof(request.gpu_va));
    struct rn_uc_dcn_lease lease = {0};
    size_t size = sizeof(lease);
    if (IOConnectCallStructMethod(link->control, RN_UC_DCN_ACQUIRE, &request, sizeof(request), &lease, &size) ||
        size != sizeof(lease) || !lease.token || !lease.reserved ||
        lease.surface < RN_DCN_TARGET_FIRST || lease.surface >= RN_DCN_TARGET_FIRST + 3) return 0;
    *ticket = (struct rn_target_ticket){lease.token, lease.surface - RN_DCN_TARGET_FIRST, lease.reserved};
    return 1;
}

int rn_target_finish(struct rn_target_link *link, struct rn_target_ticket ticket,
                     uint32_t seed, int publish) {
    if (!link || !ticket.token || !ticket.epoch || ticket.slot >= 3 || (publish && !seed)) return 0;
    const struct rn_uc_dcn_finish finish = {ticket.token, ticket.slot + RN_DCN_TARGET_FIRST,
        seed, publish ? RN_DCN_FINISH_READY : RN_DCN_FINISH_ABORT, 0};
    size_t size = 0;
    return !IOConnectCallStructMethod(link->control, RN_UC_DCN_FINISH, &finish, sizeof(finish), NULL, &size);
}

void rn_target_close(struct rn_target_link *link) {
    if (!link) return;
    IOServiceClose(link->control);
    free(link);
}
