// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026 Helemen7 and RedNavi contributors
#pragma once
#import "RNTemporalScaler.h"

NS_ASSUME_NONNULL_BEGIN
API_AVAILABLE(macos(26.0))
@interface RNFrameInterpolator : NSObject <MTL4FXFrameInterpolator>
- (instancetype)init NS_UNAVAILABLE;
- (nullable instancetype)initWithDevice:(id<MTLDevice>)device
                            descriptor:(MTLFXFrameInterpolatorDescriptor *)descriptor
                              recorder:(RNFXRecorder)recorder NS_DESIGNATED_INITIALIZER;
@end
NS_ASSUME_NONNULL_END
