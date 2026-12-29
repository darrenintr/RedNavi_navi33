// SPDX-License-Identifier: BSD-3-Clause
#include "navi33_p78_gc_pfp_p0.h"
#include "navi33_p7_load_test.h"

using namespace rn_navi33::p78_gc_pfp_p0;

int main() {
    static_assert(kCommandId == 6u, "Linux LOAD_IP_FW=6");
    static_assert(kFirmwareType == 90u, "PFP P0_STACK=90");
    static_assert(kPriorFence == 6u && kExpectedFence == 7u,
                  "P78 must execute as seventh ring command");
    checkFirmwareLoad<Input, Error>(90, 6, 139264, 262144);
}
