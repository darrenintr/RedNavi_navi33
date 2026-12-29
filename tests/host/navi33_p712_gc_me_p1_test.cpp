// SPDX-License-Identifier: BSD-3-Clause
#include "navi33_p712_gc_me_p1.h"
#include "navi33_p7_load_test.h"

using namespace rn_navi33::p712_gc_me_p1;

int main() {
    static_assert(kCommandId == 6u, "Linux LOAD_IP_FW=6");
    static_assert(kFirmwareType == 93u, "RS64 ME P1_STACK=93");
    static_assert(kPriorFence == 10u && kExpectedFence == 11u,
                  "P712 must execute as eleventh ring command");
    checkFirmwareLoad<Input, Error>(93, 10, 139264, 262144);
}
