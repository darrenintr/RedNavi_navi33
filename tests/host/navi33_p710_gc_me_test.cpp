// SPDX-License-Identifier: BSD-3-Clause
#include "navi33_p710_gc_me.h"
#include "navi33_p7_load_test.h"

using namespace rn_navi33::p710_gc_me;

int main() {
    static_assert(kCommandId == 6u, "Linux LOAD_IP_FW=6");
    static_assert(kFirmwareType == 88u, "RS64 ME=88");
    static_assert(kPriorFence == 8u && kExpectedFence == 9u,
                  "P710 must execute as ninth ring command");
    checkFirmwareLoad<Input, Error>(88, 8, 174992, 262144);
}
