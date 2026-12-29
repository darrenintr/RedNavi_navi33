// SPDX-License-Identifier: BSD-3-Clause
#include "navi33_p722_mes_sched_data.h"
#include "navi33_p7_load_test.h"

using namespace rn_navi33::p722_mes_sched_data;

int main() {
    static_assert(kCommandId == 6u, "Linux LOAD_IP_FW=6");
    static_assert(kFirmwareType == 34u, "mes_sched_data=34");
    static_assert(kPriorFence == 20u && kExpectedFence == 21u,
                  "P722 must execute at PSP fence 21");
    checkFirmwareLoad<Input, Error>(34, 20, 131072, 270336);
}
