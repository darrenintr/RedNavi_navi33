// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026 Helemen7 and RedNavi contributors
#pragma once
#import "RNTemporalScaler.h"
#import "RNFrameInterpolator.h"

// Optional extension on in-tree devices built with RN_MTL_FSR314. Check
// respondsToSelector: and the result. Never assume MetalFX support globally.
API_AVAILABLE(macos(26.0))
@protocol RNFSR314Device <MTLDevice>
- (nullable RNTemporalScaler *)rn_fsr314TemporalScalerWithDescriptor:(nonnull MTLFXTemporalScalerDescriptor *)descriptor;
- (nullable RNFrameInterpolator *)rn_fsr314FrameInterpolatorWithDescriptor:(nonnull MTLFXFrameInterpolatorDescriptor *)descriptor;
@end
