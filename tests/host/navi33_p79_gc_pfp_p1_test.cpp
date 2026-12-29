// SPDX-License-Identifier: BSD-3-Clause
#include "navi33_p79_gc_pfp_p1.h"
#include "navi33_p7_load_test.h"

using namespace rn_navi33::p79_gc_pfp_p1;

int main() {
    static_assert(kCommandId == 6u, "Linux LOAD_IP_FW=6");
    static_assert(kFirmwareType == 91u, "PFP P1_STACK=91");
    static_assert(kPriorFence == 7u && kExpectedFence == 8u,
                  "P79 must execute as eighth ring command");
    checkFirmwareLoad<Input, Error>(91, 7, 139264, 262144);
}
