// SPDX-License-Identifier: BSD-3-Clause
#include "navi33_p711_gc_me_p0.h"
#include "navi33_p7_load_test.h"

using namespace rn_navi33::p711_gc_me_p0;

int main() {
    static_assert(kCommandId == 6u, "Linux LOAD_IP_FW=6");
    static_assert(kFirmwareType == 92u, "RS64 ME P0_STACK=92");
    static_assert(kPriorFence == 9u && kExpectedFence == 10u,
                  "P711 must execute as tenth ring command");
    checkFirmwareLoad<Input, Error>(92, 9, 139264, 262144);
}
