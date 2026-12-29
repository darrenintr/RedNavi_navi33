// SPDX-License-Identifier: BSD-3-Clause
#include "navi33_p77_gc_pfp.h"
#include "navi33_p7_load_test.h"

using namespace rn_navi33::p77_gc_pfp;

int main() {
    static_assert(kCommandId == 6u, "Linux LOAD_IP_FW=6");
    static_assert(kFirmwareType == 87u, "RS64 PFP=87");
    static_assert(kPriorFence == 5u && kExpectedFence == 6u,
                  "P77 must execute as sixth ring command");
    checkFirmwareLoad<Input, Error>(87, 5, 90976, 262144);
}
