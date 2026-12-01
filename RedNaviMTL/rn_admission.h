// SPDX-License-Identifier: BSD-3-Clause
#pragma once
#include <stdbool.h>

typedef enum {
    RN_SHARED_ON_MISSING = 0,
    RN_SHARED_ON_DENIED,
    RN_SHARED_ON_EMPTY,
    RN_SHARED_ON_LISTED,
    RN_SHARED_ON_UNLISTED,
    RN_SHARED_ON_INVALID,
} rn_shared_on_state;

rn_shared_on_state rn_read_shared_on_state(const char *path, const char *name);
int rn_parse_boot_arg_gate(const char *bootargs);
bool rn_gate_eval(bool offFilePresent, bool envCompute, int bootGate, bool inAllowlist, rn_shared_on_state sharedOn);
