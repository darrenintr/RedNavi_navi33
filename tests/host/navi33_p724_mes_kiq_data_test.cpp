// SPDX-License-Identifier: BSD-3-Clause
#include "navi33_p724_mes_kiq_data.h"
#include "navi33_p7_load_test.h"

using namespace rn_navi33::p724_mes_kiq_data;

int main() {
    static_assert(kCommandId == 6u, "Linux LOAD_IP_FW=6");
    static_assert(kFirmwareType == 82u, "mes_kiq_data=82");
    static_assert(kPriorFence == 22u && kExpectedFence == 23u,
                  "P724 must execute at PSP fence 23");
    checkFirmwareLoad<Input, Error>(82, 22, 131072, 270336);
}
