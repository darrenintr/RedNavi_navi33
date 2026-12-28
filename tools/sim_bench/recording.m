// SPDX-License-Identifier: BSD-3-Clause
// xcrun --sdk macosx clang -O2 -fobjc-arc tools/sim_bench/recording.m -framework Foundation -framework AVFoundation -framework CoreMedia -framework CoreVideo -o /tmp/rn-sim-recording
// /tmp/rn-sim-recording capture.mov [start_seconds [end_seconds]]
// Select [start,end) relative to the first sample of a separate simctl io recordVideo capture.
// These are observations of a compressed recording. Neither rate measures physical presentation.
// A stationary scene, slow motion, compression or capture overhead can all affect the counts.
#import <AVFoundation/AVFoundation.h>
#include "../rn_frame_stats.h"

// Compare adjacent frames in the central 60% of each dimension. Averaging 2x2
// blocks before a 12-level luma threshold suppresses small quantization changes.
static double compareLuma(const uint8_t *base, size_t w, size_t h, size_t stride, uint16_t *previous) {
    size_t changed = 0, index = 0;
    for (size_t y = h / 5; y + 1 < h - h / 5; y += 2) {
        const uint8_t *a = base + y * stride, *b = a + stride;
        for (size_t x = w / 5; x + 1 < w - w / 5; x += 2) {
            int sum = a[x] + a[x + 1] + b[x] + b[x + 1];
            changed += abs(sum - previous[index]) >= 4 * 12;
            previous[index++] = sum;
        }
    }
    return (double)changed / index;
}

static NSDictionary *intervals(NSMutableData *samples) {
    size_t n = samples.length / sizeof(double);
    if (!n) return @{};
    double *ms = samples.mutableBytes;
    qsort(ms, n, sizeof(double), compareDouble);
    return @{@"n": @(n), @"p50": @(percentile(ms, n, 50)), @"p95": @(percentile(ms, n, 95)),
             @"p99": @(percentile(ms, n, 99)), @"max": @(ms[n - 1])};
}

static double seconds(const char *s) {
    char *end;
    double t = strtod(s, &end);
    return *end || s == end || !isfinite(t) || t < 0 ? NAN : t;
}

static int fail(NSString *message) {
    fprintf(stderr, "%s\n", message.UTF8String);
    return 1;
}

int main(int argc, char **argv) {
    @autoreleasepool {
        double start = argc >= 3 ? seconds(argv[2]) : 0, end = argc >= 4 ? seconds(argv[3]) : INFINITY;
        if (argc < 2 || argc > 4 || !(start < end))
            return fail(@"usage: rn-sim-recording movie.mov [start_seconds [end_seconds]]");

        AVURLAsset *asset = [AVURLAsset URLAssetWithURL:[NSURL fileURLWithPath:@(argv[1])] options:nil];
        __block AVAssetTrack *track;
        __block NSError *error;
        dispatch_semaphore_t loaded = dispatch_semaphore_create(0);
        [asset loadTracksWithMediaType:AVMediaTypeVideo completionHandler:^(NSArray<AVAssetTrack *> *tracks, NSError *err) {
            track = tracks.firstObject;
            error = err;
            dispatch_semaphore_signal(loaded);
        }];
        dispatch_semaphore_wait(loaded, DISPATCH_TIME_FOREVER);
        if (!track) return fail(error.localizedDescription ?: @"No video track");
        AVAssetReader *reader = [[AVAssetReader alloc] initWithAsset:asset error:&error];
        if (!reader) return fail(error.localizedDescription ?: @"Cannot create reader");
        NSDictionary *settings = @{(NSString *)kCVPixelBufferPixelFormatTypeKey: @(kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange)};
        AVAssetReaderTrackOutput *output = [[AVAssetReaderTrackOutput alloc] initWithTrack:track outputSettings:settings];
        output.alwaysCopiesSampleData = NO;
        if (![reader canAddOutput:output]) return fail(@"Cannot decode video as 8-bit bi-planar YUV");
        [reader addOutput:output];
        if (![reader startReading]) return fail(reader.error.localizedDescription ?: @"Cannot start reader");

        NSMutableData *prior = nil, *ptsMS = [NSMutableData data], *changesMS = [NSMutableData data];
        size_t width = 0, height = 0, samples = 0, changes = 0, loose = 0, strict = 0;
        double first = 0, last = 0, lastChange = 0;
        CMTime origin = kCMTimeInvalid;
        for (;;) @autoreleasepool {
            CMSampleBufferRef sample = [output copyNextSampleBuffer];
            if (!sample) {
                if (reader.status != AVAssetReaderStatusCompleted)
                    return fail(reader.error.localizedDescription ?: @"Video read did not complete");
                break;
            }
            CMTime pts = CMSampleBufferGetPresentationTimeStamp(sample);
            if (!CMTIME_IS_VALID(origin)) origin = pts;
            double t = CMTimeGetSeconds(CMTimeSubtract(pts, origin));
            if (!isfinite(t) || (samples && t <= last)) {
                CFRelease(sample);
                return fail(@"Invalid or non-increasing presentation timestamps");
            }
            if (t >= end) { CFRelease(sample); [reader cancelReading]; break; }
            if (t < start) { CFRelease(sample); continue; }
            CVPixelBufferRef image = CMSampleBufferGetImageBuffer(sample);
            if (!image || CVPixelBufferGetPixelFormatType(image) != kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange) {
                CFRelease(sample);
                return fail(@"Expected an 8-bit bi-planar video frame");
            }
            size_t w = CVPixelBufferGetWidthOfPlane(image, 0), h = CVPixelBufferGetHeightOfPlane(image, 0);
            if (!samples) {
                first = t;
                width = w;
                height = h;
                prior = [NSMutableData dataWithLength:((w - 2 * (w / 5)) / 2) * ((h - 2 * (h / 5)) / 2) * sizeof(uint16_t)];
            }
            if (w != width || h != height || w < 4 || h < 4 || CVPixelBufferLockBaseAddress(image, kCVPixelBufferLock_ReadOnly)) {
                CFRelease(sample);
                return fail(@"Cannot read frame or dimensions changed");
            }
            double fraction = compareLuma(CVPixelBufferGetBaseAddressOfPlane(image, 0), w, h,
                                          CVPixelBufferGetBytesPerRowOfPlane(image, 0), prior.mutableBytes);
            CVPixelBufferUnlockBaseAddress(image, kCVPixelBufferLock_ReadOnly);
            CFRelease(sample);
            if (samples++) {
                double dt = 1000 * (t - last);
                [ptsMS appendBytes:&dt length:sizeof(dt)];
                loose += fraction >= 0.001;
                strict += fraction >= 0.005;
                if (fraction >= 0.0025) {
                    double gap = 1000 * (t - lastChange);
                    if (changes++) [changesMS appendBytes:&gap length:sizeof(gap)];
                    lastChange = t;
                }
            }
            last = t;
        }
        if (samples < 2) return fail(@"Need at least two video samples in the selected interval");
        NSDictionary *report = @{
            @"capture_px": @[@(width), @(height)], @"first_s": @(first), @"last_s": @(last),
            @"samples": @(samples), @"pts_hz": @((samples - 1) / (last - first)), @"pts_interval_ms": intervals(ptsMS),
            @"changed_pairs": @(changes), @"visual_changes_hz": @(changes / (last - first)),
            @"visual_change_interval_ms": intervals(changesMS),
            @"pairs_at_0.1pct": @(loose), @"pairs_at_0.25pct": @(changes), @"pairs_at_0.5pct": @(strict)
        };
        NSData *json = [NSJSONSerialization dataWithJSONObject:report options:NSJSONWritingPrettyPrinted | NSJSONWritingSortedKeys error:&error];
        if (!json) return fail(error.localizedDescription);
        puts([[NSString alloc] initWithData:json encoding:NSUTF8StringEncoding].UTF8String);
        return 0;
    }
}
