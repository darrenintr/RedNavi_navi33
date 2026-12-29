// SPDX-License-Identifier: BSD-3-Clause
// Real RX 7600 test with generated frames only. No screen access.
#import <AVFoundation/AVFoundation.h>
#import "rn_record_writer.h"

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #x); return NO; } } while (0)

static int tick(int index) { return index + (index >= 29 ? 12 : 0); }

// Simulate removal of the display with both async slots populated. No
// SCStream is constructed. The delegate must retain each image until packed.
static BOOL deliver(RNRecorder *recorder, CVPixelBufferRef image, CMTime time) {
    CMVideoFormatDescriptionRef format = NULL;
    CHECK(!CMVideoFormatDescriptionCreateForImageBuffer(NULL, image, &format));
    CMSampleTimingInfo timing = {kCMTimeInvalid, time, kCMTimeInvalid};
    CMSampleBufferRef sample = NULL;
    CHECK(!CMSampleBufferCreateReadyWithImageBuffer(NULL, image, format, &timing, &sample));
    CFRelease(format);
    NSArray *atts = (__bridge NSArray *)CMSampleBufferGetSampleAttachmentsArray(sample, true);
    NSMutableDictionary *info = atts.firstObject;
    SCStream *unused = nil;
    info[SCStreamFrameInfoStatus] = @(SCFrameStatusIdle);
    [recorder stream:unused didOutputSampleBuffer:sample ofType:SCStreamOutputTypeScreen];
    info[SCStreamFrameInfoStatus] = @(SCFrameStatusComplete);
    [recorder stream:unused didOutputSampleBuffer:sample ofType:SCStreamOutputTypeScreen];
    CFRelease(sample);
    return YES;
}

static BOOL movie(NSURL *url, int count) {
    RNRecorder *recorder = [RNRecorder new];
    RNRecordWriter *writer = recorder.movie;
    CHECK([writer open:url width:1920 height:1080 fps:60]);
    for (int i = 0; i < count; i++) {
        CVPixelBufferRef pb = NULL;
        CHECK(!CVPixelBufferCreate(NULL, 1920, 1080, kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange, NULL, &pb));
        CHECK(!CVPixelBufferLockBaseAddress(pb, 0));
        size_t pitch = CVPixelBufferGetBytesPerRowOfPlane(pb, 0);
        uint8_t *y = CVPixelBufferGetBaseAddressOfPlane(pb, 0);
        memset(y, 50, 1080 * pitch);
        for (int r = 0; r < 1080; r++) memset(y + r * pitch + i * 16, 200, 128);
        memset(CVPixelBufferGetBaseAddressOfPlane(pb, 1), 128, 540 * CVPixelBufferGetBytesPerRowOfPlane(pb, 1));
        CHECK(!CVPixelBufferUnlockBaseAddress(pb, 0));
        CMTime pts = CMTimeMake(123456 + tick(i), 60);
        if (count == 2) {
            CHECK(deliver(recorder, pb, pts));
        } else {
            CHECK([writer submit:pb at:pts]);
        }
        CVPixelBufferRelease(pb);
    }
    if (count == 2) {
        SCStream *unused = nil;
        [recorder stream:unused didStopWithError:[NSError errorWithDomain:@"test" code:1 userInfo:nil]];
        CHECK(recorder.sourceError && !recorder.encoderFailed);
    }
    int end = tick(count) + 30;
    CHECK([recorder finishAt:CMTimeMake(123456 + end, 60)]);
    CHECK(writer.encoded == (NSUInteger)count && recorder.dropped == 0);
    printf("VCN %d frames, mean submit %.3f ms, peak %.3f ms\n",
           count, writer.totalSubmitMs / count, writer.peakSubmitMs);

    AVURLAsset *asset = [AVURLAsset URLAssetWithURL:url options:nil];
    AVAssetTrack *track = [asset tracksWithMediaType:AVMediaTypeVideo].firstObject;
    CHECK(track && CMTimeCompare(track.timeRange.duration, CMTimeMake(end, 60)) == 0);
    CHECK(CMFormatDescriptionGetMediaSubType((__bridge CMFormatDescriptionRef)track.formatDescriptions.firstObject) == kCMVideoCodecType_H264);
    NSError *error = nil;
    AVAssetReader *reader = [AVAssetReader assetReaderWithAsset:asset error:&error];
    NSDictionary *settings = @{(__bridge NSString *)kCVPixelBufferPixelFormatTypeKey: @(kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange)};
    AVAssetReaderTrackOutput *out = [AVAssetReaderTrackOutput assetReaderTrackOutputWithTrack:track outputSettings:settings];
    [reader addOutput:out];
    CHECK([reader startReading]);
    int index = 0;
    CMSampleBufferRef sample;
    while ((sample = [out copyNextSampleBuffer])) {
        CHECK(index < count);
        CHECK(CMTimeCompare(CMSampleBufferGetPresentationTimeStamp(sample), CMTimeMake(tick(index), 60)) == 0);
        CVPixelBufferRef image = CMSampleBufferGetImageBuffer(sample);
        CHECK(image && CVPixelBufferGetWidth(image) == 1920 && CVPixelBufferGetHeight(image) == 1080);
        CHECK(!CVPixelBufferLockBaseAddress(image, kCVPixelBufferLock_ReadOnly));
        uint8_t *row = (uint8_t *)CVPixelBufferGetBaseAddressOfPlane(image, 0) + 540 * CVPixelBufferGetBytesPerRowOfPlane(image, 0);
        int center = index * 16 + 64;
        CHECK(abs(row[center] - 200) < 12 && abs(row[1800] - 50) < 12);
        if (index > 0) CHECK(abs(row[index * 16 - 8] - 50) < 12);
        CVPixelBufferUnlockBaseAddress(image, kCVPixelBufferLock_ReadOnly);
        CFRelease(sample);
        ++index;
    }
    if (reader.error) NSLog(@"%@", reader.error);
    CHECK(index == count && reader.status == AVAssetReaderStatusCompleted);
    return YES;
}

int main(void) {
    @autoreleasepool {
        for (NSNumber *frames in @[@1, @2, @73]) {
            NSString *name = [NSUUID.UUID.UUIDString stringByAppendingPathExtension:@"mov"];
            NSURL *url = [NSURL fileURLWithPath:[NSTemporaryDirectory() stringByAppendingPathComponent:name]];
            BOOL ok = movie(url, frames.intValue);
            [NSFileManager.defaultManager removeItemAtURL:url error:nil];
            if (!ok) return 1;
        }
        puts("rn_record_test: PASS");
        return 0;
    }
}
