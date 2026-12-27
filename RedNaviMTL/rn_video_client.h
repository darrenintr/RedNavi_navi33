// SPDX-License-Identifier: BSD-3-Clause
#pragma once

#include <string.h>

// Both the standalone VideoToolbox module and the Metal driver must leave
// the compositor without any video queues. Session admission is separate.
static inline int rn_video_client_allowed_by_name(const char *prog) {
    const int isWS = prog && strcmp(prog, "WindowServer") == 0;
    return prog && *prog && !isWS;
}
