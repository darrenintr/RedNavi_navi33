// SPDX-License-Identifier: BSD-3-Clause
#include "navi33_p75_sdma.h"
#include "navi33_p7_load_test.h"

using namespace rn_navi33::p75_sdma;

int main() {
    static_assert(kCommandId == 6u, "LOAD_IP_FW = 0x06");
    static_assert(kFirmwareType == 71u, "Navi33 SDMA Context Thread = 71");
    static_assert(kPriorFence == 3u && kExpectedFence == 4u, "fence progression");
    checkFirmwareLoad<Input, Error>(71, 3, 16384, 262144);
}
