// SPDX-License-Identifier: BSD-3-Clause
#include "navi33_p723_mes_kiq_code.h"
#include "navi33_p7_load_test.h"

using namespace rn_navi33::p723_mes_kiq_code;

int main() {
    static_assert(kCommandId == 6u, "Linux LOAD_IP_FW=6");
    static_assert(kFirmwareType == 81u, "mes_kiq_code=81");
    static_assert(kPriorFence == 21u && kExpectedFence == 22u,
                  "P723 must execute at PSP fence 22");
    checkFirmwareLoad<Input, Error>(81, 21, 87072, 270336);
}
