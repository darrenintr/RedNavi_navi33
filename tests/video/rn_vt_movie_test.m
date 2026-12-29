// SPDX-License-Identifier: BSD-3-Clause
// A fresh AVFoundation client. No Metal enumeration, VideoToolbox registration
// or driver loading. Requiring hardware makes a software fallback a failure.
#import <AVFoundation/AVFoundation.h>
#import <VideoToolbox/VideoToolbox.h>
#include <unistd.h>

enum { width = 1280, height = 720, frames = 45, fps = 30 };

static BOOL writeMovie(NSURL *url, AVVideoCodecType codec) {
    NSError *error = nil;
    AVAssetWriter *writer = [[AVAssetWriter alloc] initWithURL:url fileType:AVFileTypeQuickTimeMovie error:&error];
    if (!writer) { NSLog(@"Writer creation failed %@", error); return NO; }
    NSDictionary *settings = @{
        AVVideoCodecKey: codec, AVVideoWidthKey: @(width), AVVideoHeightKey: @(height),
        AVVideoEncoderSpecificationKey: @{
            (__bridge NSString *)kVTVideoEncoderSpecification_RequireHardwareAcceleratedVideoEncoder: @YES
        },
        AVVideoCompressionPropertiesKey: @{
            AVVideoAllowFrameReorderingKey: @NO, AVVideoAverageBitRateKey: @4000000
        }
    };
    AVAssetWriterInput *input = [AVAssetWriterInput assetWriterInputWithMediaType:AVMediaTypeVideo
                                                                  outputSettings:settings];
    NSDictionary *attrs = @{
        (__bridge NSString *)kCVPixelBufferPixelFormatTypeKey: @(kCVPixelFormatType_32BGRA),
        (__bridge NSString *)kCVPixelBufferWidthKey: @(width),
        (__bridge NSString *)kCVPixelBufferHeightKey: @(height),
        (__bridge NSString *)kCVPixelBufferIOSurfacePropertiesKey: @{}
    };
    AVAssetWriterInputPixelBufferAdaptor *source =
        [AVAssetWriterInputPixelBufferAdaptor assetWriterInputPixelBufferAdaptorWithAssetWriterInput:input
                                                                        sourcePixelBufferAttributes:attrs];
    if (![writer canAddInput:input]) return NO;
    [writer addInput:input];
    if (![writer startWriting]) { NSLog(@"Start failed %@", writer.error); return NO; }
    [writer startSessionAtSourceTime:kCMTimeZero];
    for (int i = 0; i < frames; ++i) @autoreleasepool {
        for (int j = 0; j < 2000 && writer.status == AVAssetWriterStatusWriting && !input.readyForMoreMediaData; ++j)
            usleep(2000);
        if (!input.readyForMoreMediaData) { NSLog(@"Writer stalled %@", writer.error); return NO; }
        CVPixelBufferRef image = NULL;
        if (CVPixelBufferCreate(NULL, width, height, kCVPixelFormatType_32BGRA,
                                (__bridge CFDictionaryRef)attrs, &image)) return NO;
        if (CVPixelBufferLockBaseAddress(image, 0)) { CVPixelBufferRelease(image); return NO; }
        size_t pitch = CVPixelBufferGetBytesPerRow(image);
        uint8_t *base = CVPixelBufferGetBaseAddress(image);
        for (int y = 0; y < height; ++y) {
            uint32_t *row = (uint32_t *)(base + y * pitch);
            for (int x = 0; x < width; ++x)
                row[x] = abs(x - 100 - i * 20) < 40 ? 0xffdac480 : 0xff10243b;
        }
        CVPixelBufferUnlockBaseAddress(image, 0);
        BOOL ok = [source appendPixelBuffer:image withPresentationTime:CMTimeMake(i, fps)];
        CVPixelBufferRelease(image);
        if (!ok) { NSLog(@"Append failed at %d %@", i, writer.error); return NO; }
    }
    [input markAsFinished];
    dispatch_semaphore_t ready = dispatch_semaphore_create(0);
    [writer finishWritingWithCompletionHandler:^{ dispatch_semaphore_signal(ready); }];
    if (dispatch_semaphore_wait(ready, dispatch_time(DISPATCH_TIME_NOW, 15 * NSEC_PER_SEC))) return NO;
    if (writer.status != AVAssetWriterStatusCompleted) { NSLog(@"Finish failed %@", writer.error); return NO; }
    return YES;
}

static BOOL readMovie(NSURL *url, CMVideoCodecType codec) {
    AVURLAsset *asset = [AVURLAsset URLAssetWithURL:url options:nil];
    AVAssetTrack *track = [asset tracksWithMediaType:AVMediaTypeVideo].firstObject;
    CMFormatDescriptionRef format = (__bridge CMFormatDescriptionRef)track.formatDescriptions.firstObject;
    if (!format || CMFormatDescriptionGetMediaSubType(format) != codec) return NO;
    AVAssetReader *reader = [[AVAssetReader alloc] initWithAsset:asset error:NULL];
    NSDictionary *attrs = @{(__bridge NSString *)kCVPixelBufferPixelFormatTypeKey: @(kCVPixelFormatType_32BGRA)};
    AVAssetReaderTrackOutput *output = [AVAssetReaderTrackOutput assetReaderTrackOutputWithTrack:track
                                                                                  outputSettings:attrs];
    if (![reader canAddOutput:output]) return NO;
    [reader addOutput:output];
    if (![reader startReading]) return NO;
    int count = 0;
    CMSampleBufferRef sample;
    while ((sample = [output copyNextSampleBuffer])) {
        CVImageBufferRef image = CMSampleBufferGetImageBuffer(sample);
        BOOL valid = count < frames && image && CVPixelBufferGetWidth(image) == width &&
            CVPixelBufferGetHeight(image) == height && CVPixelBufferGetPixelFormatType(image) == kCVPixelFormatType_32BGRA &&
            !CMTimeCompare(CMSampleBufferGetPresentationTimeStamp(sample), CMTimeMake(count, fps));
        if (valid && !CVPixelBufferLockBaseAddress(image, kCVPixelBufferLock_ReadOnly)) {
            uint8_t *row = (uint8_t *)CVPixelBufferGetBaseAddress(image) + 300 * CVPixelBufferGetBytesPerRow(image);
            valid = row[(100 + count * 20) * 4 + 1] > 145 && row[5] < 100;
            CVPixelBufferUnlockBaseAddress(image, kCVPixelBufferLock_ReadOnly);
        } else valid = NO;
        CFRelease(sample);
        if (!valid) { fprintf(stderr, "Invalid frame %d\n", count); return NO; }
        ++count;
    }
    return count == frames && reader.status == AVAssetReaderStatusCompleted;
}

int main(int argc, char **argv) {
    @autoreleasepool {
        if (argc != 4 || (strcmp(argv[1], "write") && strcmp(argv[1], "verify")) ||
            (strcmp(argv[2], "h264") && strcmp(argv[2], "hevc"))) return 2;
        alarm(45);
        NSURL *url = [NSURL fileURLWithPath:@(argv[3])];
        BOOL hevc = !strcmp(argv[2], "hevc");
        if (!strcmp(argv[1], "write") && !writeMovie(url, hevc ? AVVideoCodecTypeHEVC : AVVideoCodecTypeH264))
            return 1;
        if (!readMovie(url, hevc ? kCMVideoCodecType_HEVC : kCMVideoCodecType_H264)) return 1;
        printf("PASS AVFoundation %s %s, %d frames with matching pixels and timestamps\n", argv[1], argv[2], frames);
        return 0;
    }
}
