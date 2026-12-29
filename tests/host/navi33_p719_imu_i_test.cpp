// SPDX-License-Identifier: BSD-3-Clause
#include "navi33_p719_imu_i.h"
#include "navi33_p7_load_test.h"

using namespace rn_navi33::p719_imu_i;

int main() {
    static_assert(kCommandId == 6u, "Linux LOAD_IP_FW=6");
    static_assert(kFirmwareType == 68u, "IMU_I=68");
    static_assert(kPriorFence == 17u && kExpectedFence == 18u,
                  "P719 must execute as eighteenth ring command");
    checkFirmwareLoad<Input, Error>(68, 17, 139264, 270336);
}
