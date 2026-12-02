// SPDX-License-Identifier: BSD-3-Clause
// Pure host tests: no PCI, MMIO, IOKit, or GPU access.
#include "navi33_probe_admission.h"
#include "rn_gpu_client_policy.h"
#include <cassert>
using rn_navi33::ProbeAdmission;
using rn_navi33::admitEarlyHardwareProbe;

int main() {
    // A normal CI/debug release can never touch RX7600 BARs, even when
    // someone accidentally leaves a rednavi boot argument enabled.
    assert(admitEarlyHardwareProbe(0x1002,0x7480,false,0) ==
           ProbeAdmission::DisabledInBuild);
    assert(admitEarlyHardwareProbe(0x1002,0x7480,false,1) ==
           ProbeAdmission::DisabledInBuild);
    assert(admitEarlyHardwareProbe(0x1002,0x7480,false,0xffffffffu) ==
           ProbeAdmission::DisabledInBuild);
    // A custom experimental build still requires the exact opt-in value.
    assert(admitEarlyHardwareProbe(0x1002,0x7480,true,0) ==
           ProbeAdmission::MissingExplicitConsent);
    assert(admitEarlyHardwareProbe(0x1002,0x7480,true,2) ==
           ProbeAdmission::MissingExplicitConsent);
    assert(admitEarlyHardwareProbe(0x1002,0x7480,true,1) ==
           ProbeAdmission::ExperimentalOnly);
    // No change to the legacy Navi32 probe admission.
    assert(admitEarlyHardwareProbe(0x1002,0x747e,false,0) ==
           ProbeAdmission::OtherAsic);
    assert(admitEarlyHardwareProbe(0x1234,0x7480,false,1) ==
           ProbeAdmission::OtherAsic);
    using rn_gpu_client::Kind;
    assert(rn_gpu_client::kind(0, 0, 1) == Kind::Work);
    assert(rn_gpu_client::kind(1, 0, 1) == Kind::Control);
    assert(rn_gpu_client::kind(10, 10, 11) == Kind::Work);
    assert(rn_gpu_client::kind(11, 10, 11) == Kind::Control);
    assert(rn_gpu_client::kind(10, 0, 1) == Kind::Invalid);
    assert(rn_gpu_client::kind(1, 10, 11) == Kind::Invalid);
    assert(rn_gpu_client::mayOpen(true, 0));
    assert(!rn_gpu_client::mayOpen(false, 0));
    assert(!rn_gpu_client::mayOpen(false, 2));
    assert(rn_gpu_client::mayOpen(false, 1));
    // ADA-057: display-scanout lease acquisition requires a control client and
    // kernel-verified display authority (display-pipe task when registered, else admin).
    assert(!rn_gpu_client::mayAcquireDisplayLease(false, true, true, true));
    assert(!rn_gpu_client::mayAcquireDisplayLease(false, true, false, false));
    assert(rn_gpu_client::mayAcquireDisplayLease(true, false, true, true));
    assert(rn_gpu_client::mayAcquireDisplayLease(true, true, true, true));
    assert(!rn_gpu_client::mayAcquireDisplayLease(true, true, true, false));
    assert(!rn_gpu_client::mayAcquireDisplayLease(true, false, true, false));
    assert(rn_gpu_client::mayAcquireDisplayLease(true, true, false, false));
    assert(!rn_gpu_client::mayAcquireDisplayLease(true, false, false, false));
    // ADA-005/ADA-023: scanout BO mapping and legacy presentation require admin
    // or display-pipe ownership; admin-only diagnostics require admin unconditionally.
    assert(rn_gpu_client::mayAccessScanout(true, false, false));
    assert(rn_gpu_client::mayAccessScanout(true, true, false));
    assert(rn_gpu_client::mayAccessScanout(true, true, true));
    assert(rn_gpu_client::mayAccessScanout(false, true, true));
    assert(!rn_gpu_client::mayAccessScanout(false, true, false));
    assert(!rn_gpu_client::mayAccessScanout(false, false, false));
    assert(!rn_gpu_client::mayAccessScanout(false, false, true));
    assert(rn_gpu_client::mayUseAdminDiagnostic(true));
    assert(!rn_gpu_client::mayUseAdminDiagnostic(false));
    return 0;
}
