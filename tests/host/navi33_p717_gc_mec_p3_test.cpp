// SPDX-License-Identifier: BSD-3-Clause
#include "navi33_p717_gc_mec_p3.h"
#include "navi33_p7_load_test.h"

using namespace rn_navi33::p717_gc_mec_p3;

int main() {
    static_assert(kCommandId == 6u, "Linux LOAD_IP_FW=6");
    static_assert(kFirmwareType == 97u, "RS64 MEC P3_STACK=97");
    static_assert(kPriorFence == 15u && kExpectedFence == 16u,
                  "P717 must execute as sixteenth ring command");
    checkFirmwareLoad<Input, Error>(97, 15, 139264, 270336);
}
