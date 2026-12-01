// SPDX-License-Identifier: BSD-3-Clause
#pragma once
#include <stdint.h>

namespace rn_gpu_client {

enum class Kind { Invalid, Work, Control };

// Native and accelerator routes carry different public type numbers but open
// the same two kernel client kinds.
constexpr Kind kind(uint32_t type, uint32_t workType, uint32_t controlType) {
    if (type == controlType) return Kind::Control;
    if (type == workType) return Kind::Work;
    return Kind::Invalid;
}

constexpr bool mayOpen(bool administrator, uint32_t allowAnyone) {
    return administrator || allowAnyone == 1u;
}

} // namespace rn_gpu_client
