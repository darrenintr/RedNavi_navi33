// SPDX-License-Identifier: BSD-3-Clause
#include "navi33_p721_mes_sched_code.h"
#include "navi33_p7_load_test.h"

using namespace rn_navi33::p721_mes_sched_code;

int main() {
    static_assert(kCommandId == 6u, "Linux LOAD_IP_FW=6");
    static_assert(kFirmwareType == 33u, "mes_sched_code=33");
    static_assert(kPriorFence == 19u && kExpectedFence == 20u,
                  "P721 must execute at PSP fence 20");
    checkFirmwareLoad<Input, Error>(33, 19, 124960, 270336);
}
