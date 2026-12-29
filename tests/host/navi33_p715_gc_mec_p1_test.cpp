// SPDX-License-Identifier: BSD-3-Clause
#include "navi33_p715_gc_mec_p1.h"
#include "navi33_p7_load_test.h"

using namespace rn_navi33::p715_gc_mec_p1;

int main() {
    static_assert(kCommandId == 6u, "Linux LOAD_IP_FW=6");
    static_assert(kFirmwareType == 95u, "RS64 MEC P1_STACK=95");
    static_assert(kPriorFence == 13u && kExpectedFence == 14u,
                  "P715 must execute as fourteenth ring command");
    checkFirmwareLoad<Input, Error>(95, 13, 139264, 270336);
}
