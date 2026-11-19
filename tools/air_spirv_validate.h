// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026 RedNavi contributors
#pragma once
#include <stddef.h>

// Independently validate translator output using spirv-val from a normal process.
// Returns 0 only for exit status 0. On failure writes a diagnostic into err.
int rn_air_validate_spirv(const char *dir, const void *spv, size_t bytes,
                          char *err, size_t errlen);
