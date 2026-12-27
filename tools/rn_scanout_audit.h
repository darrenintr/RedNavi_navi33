// SPDX-License-Identifier: BSD-3-Clause
#pragma once
#include <stdint.h>

struct ScanoutCommands {
    uint64_t draws, dispatches, transfers;
};

extern "C" ScanoutCommands rn_scanout_commands();
