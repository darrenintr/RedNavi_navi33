// SPDX-License-Identifier: BSD-3-Clause
#include "navi33_p720_imu_d.h"
#include "navi33_p7_load_test.h"

using namespace rn_navi33::p720_imu_d;

int main() {
    static_assert(kCommandId == 6u, "Linux LOAD_IP_FW=6");
    static_assert(kFirmwareType == 69u, "IMU_D=69");
    static_assert(kPriorFence == 18u && kExpectedFence == 19u,
                  "P720 must execute as nineteenth ring command");
    checkFirmwareLoad<Input, Error>(69, 18, 139264, 270336);
}
