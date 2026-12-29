// SPDX-License-Identifier: BSD-3-Clause
#include "navi33_p718_rlc_g.h"
#include "navi33_p7_load_test.h"

using namespace rn_navi33::p718_rlc_g;

int main() {
    static_assert(kCommandId == 6u, "Linux LOAD_IP_FW=6");
    static_assert(kFirmwareType == 8u, "RLC_G=8");
    static_assert(kPriorFence == 16u && kExpectedFence == 17u,
                  "P718 must execute as seventeenth ring command");
    checkFirmwareLoad<Input, Error>(8, 16, 139264, 270336);
}
