// SPDX-License-Identifier: BSD-3-Clause
#include "navi33_p714_gc_mec_p0.h"
#include "navi33_p7_load_test.h"

using namespace rn_navi33::p714_gc_mec_p0;

int main() {
    static_assert(kCommandId == 6u, "Linux LOAD_IP_FW=6");
    static_assert(kFirmwareType == 94u, "RS64 MEC P0_STACK=94");
    static_assert(kPriorFence == 12u && kExpectedFence == 13u,
                  "P714 must execute as thirteenth ring command");
    checkFirmwareLoad<Input, Error>(94, 12, 139264, 270336);
}
