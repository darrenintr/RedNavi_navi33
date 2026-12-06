// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026 Helemen7 and RedNavi contributors

// Metal 4 shares the macOS 15.0+ Metal 3.2 RedNaviMTLResidencySet implementation.
typedef RedNaviMTLResidencySet RNMetal4ResidencySet;
static RNMetal4ResidencySet * _Nonnull rn_mtl4_check_residency_set(id<MTLDevice> _Nonnull device, id<MTLResidencySet> _Nonnull set) {
    return rn_mtl3_check_residency_set(device, set);
}
