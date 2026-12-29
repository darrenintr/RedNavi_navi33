// SPDX-License-Identifier: BSD-3-Clause
#pragma once

#import <Foundation/Foundation.h>
#import <CoreMedia/CoreMedia.h>
#import <ScreenCaptureKit/ScreenCaptureKit.h>

// Single-producer H.264 recorder. Submit only 420v frames, in display order.
// A nil destination exercises capture and VCN without storing screen content.
@interface RNRecordWriter : NSObject
@property(readonly) NSUInteger submitted;
@property(readonly) NSUInteger encoded;
@property(readonly) double totalSubmitMs;
@property(readonly) double peakSubmitMs;
- (BOOL)open:(NSURL *)destination width:(uint32_t)width height:(uint32_t)height fps:(uint32_t)fps;
- (BOOL)submit:(CVPixelBufferRef)image at:(CMTime)time;
- (BOOL)finishAt:(CMTime)end;
@end

// ScreenCaptureKit may stop independently of VCN. Only an encoder failure
// prevents finishing a recording that has already accepted valid frames.
@interface RNRecorder : NSObject <SCStreamOutput, SCStreamDelegate>
@property(atomic, readonly) BOOL encoderFailed;
@property(atomic, readonly) NSError *sourceError;
@property(readonly) NSUInteger dropped;
@property(readonly) RNRecordWriter *movie;
- (BOOL)finishAt:(CMTime)end;
@end
