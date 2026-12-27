// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026 Helemen7 and RedNavi contributors
#pragma once
#import "RNFSR314.h"

// Registration is process-local, explicit and restricted to this exact device
// class. Every other receiver/device continues through the previous factory.
typedef BOOL (^RNFXAcceptDevice)(id<MTLDevice> device);
typedef NS_OPTIONS(unsigned, RNFXRoutes) {
    RNFXStandard = 1, RNFXMetal4 = 2, RNFXInterpolation = 4
};
#ifdef __cplusplus
extern "C" {
#endif
BOOL RNFXInstallRoutes(Class cls, RNFXRoutes routes, RNFXAcceptDevice accepts);
RNFXRoutes RNFXRequestedRoutes(void);
#ifdef __cplusplus
}
#endif
