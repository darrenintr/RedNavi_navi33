// SPDX-License-Identifier: BSD-3-Clause
#include "navi33_p76_sdma_th1.h"
#include "navi33_p7_load_test.h"

using namespace rn_navi33::p76_sdma;

int main() {
    static_assert(kCommandId == 6u, "Linux LOAD_IP_FW");
    static_assert(kFirmwareType == 72u, "Linux SDMA Control Thread");
    static_assert(kPriorFence == 4u && kExpectedFence == 5u,
                  "Fifth PSP command must follow completed TH0 fence");
    checkFirmwareLoad<Input, Error>(72, 4, 16896, 262144);
}
