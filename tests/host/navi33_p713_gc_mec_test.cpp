// SPDX-License-Identifier: BSD-3-Clause
#include "navi33_p713_gc_mec.h"
#include "navi33_p7_load_test.h"

using namespace rn_navi33::p713_gc_mec;

int main() {
    static_assert(kCommandId == 6u, "Linux LOAD_IP_FW=6");
    static_assert(kFirmwareType == 89u, "RS64 MEC=89");
    static_assert(kPriorFence == 11u && kExpectedFence == 12u,
                  "P713 must execute as twelfth ring command");
    checkFirmwareLoad<Input, Error>(89, 11, 267008, 270336);
}
