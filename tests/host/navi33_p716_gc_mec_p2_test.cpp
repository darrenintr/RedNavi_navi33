// SPDX-License-Identifier: BSD-3-Clause
#include "navi33_p716_gc_mec_p2.h"
#include "navi33_p7_load_test.h"

using namespace rn_navi33::p716_gc_mec_p2;

int main() {
    static_assert(kCommandId == 6u, "Linux LOAD_IP_FW=6");
    static_assert(kFirmwareType == 96u, "RS64 MEC P2_STACK=96");
    static_assert(kPriorFence == 14u && kExpectedFence == 15u,
                  "P716 must execute as fifteenth ring command");
    checkFirmwareLoad<Input, Error>(96, 14, 139264, 270336);
}
