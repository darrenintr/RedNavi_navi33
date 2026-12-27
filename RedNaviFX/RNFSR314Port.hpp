// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026 Helemen7 and RedNavi contributors
#pragma once

// Force-include only when compiling the external AMD component with Apple Clang.
#include <cwchar>
#include <iterator>
#include <FidelityFX/host/ffx_interface.h>

// SDK 1.1.4 sizes its opaque storage for Windows (two-byte wchar_t).
// Retain AMD's compile-time check with sufficient room for four-byte wchar_t.
#undef FFX_SDK_DEFAULT_CONTEXT_SIZE
#define FFX_SDK_DEFAULT_CONTEXT_SIZE (256 * 1024)
#define _countof(a) std::size(a)

template<size_t N>
inline int wcscpy_s(wchar_t (&dest)[N], const wchar_t *source) {
    size_t n = std::wcslen(source);
    if (n >= N) { dest[0] = 0; return 1; }
    std::wmemcpy(dest, source, n + 1);
    return 0;
}
