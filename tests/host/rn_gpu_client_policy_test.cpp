// SPDX-License-Identifier: BSD-3-Clause
// Host test for rn_gpu_client_policy.h safe non-admin admission and privilege gates.
#include "rn_gpu_client_policy.h"

#include <cassert>
#include <cstdio>

int main() {
    using namespace rn_gpu_client;

    // Legacy mayOpen: requires admin or rednavi_uc_anyone=1.
    assert(mayOpen(true, 0u));
    assert(!mayOpen(false, 0u));
    assert(mayOpen(false, 1u));
    assert(!mayOpen(false, 2u));

    // Safe non-admin admission: the legacy override cannot bypass device-local VRAM zeroing.
    assert(mayOpenSafe(true, 0u, false));
    assert(!mayOpenSafe(false, 0u, false));
    assert(!mayOpenSafe(false, 1u, false));
    assert(!mayOpenSafe(false, 2u, false));
    assert(mayOpenSafe(false, 0u, true));
    assert(mayOpenSafe(false, 1u, true));

    // Global compute-out diagnostic mapping restricted to admin unless explicitly opted in.
    assert(mayMapComputeOut(true, false));
    assert(!mayMapComputeOut(false, false));
    assert(mayMapComputeOut(false, true));

    // Scanout / display lease / admin diagnostics remain strictly gated.
    assert(!mayAccessScanout(false, true, false));
    assert(mayAccessScanout(false, true, true));
    assert(mayAccessScanout(true, true, false));
    assert(mayAcquireDisplayLease(true, false, true, true));
    assert(!mayAcquireDisplayLease(false, true, true, true));
    assert(!mayUseAdminDiagnostic(false));
    assert(mayUseAdminDiagnostic(true));

    std::puts("rn_gpu_client_policy_test: ok");
    return 0;
}
