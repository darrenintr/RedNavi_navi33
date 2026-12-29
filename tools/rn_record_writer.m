// SPDX-License-Identifier: BSD-3-Clause
#import "rn_record_writer.h"
#import <AVFoundation/AVFoundation.h>
#include "rn_vk.h"
#include "rn_vk_video_encode.h"

static const CMTimeScale timescale = 60000;

@implementation RNRecordWriter {
    rn_vk *_vk;
    rn_vk_venc_ctx_t *_ctx;
    rn_vk_venc_session_t *_session;
    rn_vk_venc_config_t _config;
    rn_vk_venc_frame_out_t _out;
    uint8_t *_packet;
    CMVideoFormatDescriptionRef _format;
    AVAssetWriter *_writer;
    AVAssetWriterInput *_track;
    CMTime _origin;
    int64_t _lastPTS;
    CMBlockBufferRef _pending;
    int64_t _pendingPTS;
    BOOL _key;
}

- (void)dealloc {
    if (_writer.status == AVAssetWriterStatusWriting) [_writer cancelWriting];
    if (_pending) CFRelease(_pending);
    if (_format) CFRelease(_format);
    free(_out.bitstream);
    free(_packet);
    rn_vk_venc_session_destroy(_session);
    rn_vk_venc_close(_ctx);
    rn_vk_close(_vk);
}

- (BOOL)fail:(const char *)reason {
    fprintf(stderr, "rn_record: %s%s%s\n", reason, _writer.error ? " - " : "",
            _writer.error.localizedDescription.UTF8String ?: "");
    return NO;
}

- (BOOL)open:(NSURL *)destination width:(uint32_t)width height:(uint32_t)height fps:(uint32_t)fps {
    if (!fps || fps > 120 || _vk) return [self fail:"invalid recording configuration"];
    char error[512] = {0};
    _vk = rn_vk_open("/Library/GPUBundles/RedNaviMTLDriver.bundle/Contents/Resources/vk", error, sizeof(error));
    if (!_vk) return [self fail:error];
    rn_vk_video_device_info v;
    if (!rn_vk_get_video_device_info(_vk, &v) || v.encode_queue_family < 0)
        return [self fail:"RADV video encode queue unavailable"];
    rn_vk_video_shared_device_t shared = {
        .instance = v.instance, .physical_device = v.physical_device, .device = v.device, .gipa = v.gipa,
        .tx_queue_family = v.tx_queue_family, .encode_queue_family = v.encode_queue_family,
        .decode_queue_family = v.decode_queue_family, .video_codec_ops = v.video_codec_ops,
        .enabled_dev_extensions = v.enabled_dev_extensions, .enabled_dev_extension_count = v.enabled_dev_extension_count,
        .device_features2 = v.device_features2,
    };
    rn_vk_venc_caps_t caps;
    _ctx = rn_vk_venc_open_shared(&shared, &caps);
    if (!_ctx || !(caps.codecs_mask & RN_VENC_MASK_H264) || !caps.nv12_supported[RN_VENC_H264])
        return [self fail:"H.264 NV12 hardware encoding unavailable"];
    if (width > caps.max_width[RN_VENC_H264] || height > caps.max_height[RN_VENC_H264])
        return [self fail:"display exceeds H.264 encoder limits"];
    uint64_t bps = MIN(60000000ull, MAX(4000000ull, (uint64_t)width * height * fps / 8));
    _config = (rn_vk_venc_config_t){
        .codec = RN_VENC_H264, .width = width, .height = height, .bit_depth = 8,
        .fps_num = fps, .fps_den = 1, .gop_length = fps, .low_latency = true,
        .rc_mode = RN_VENC_RC_VBR, .target_bitrate_bps = bps, .max_bitrate_bps = bps * 3 / 2,
    };
    if (rn_vk_venc_session_create(_ctx, &_config, &_session))
        return [self fail:"VCN session creation failed"];
    _out.bitstream_cap = 8u << 20;
    _out.bitstream = malloc(_out.bitstream_cap);
    if (!_out.bitstream) return [self fail:"cannot allocate bitstream buffer"];
    printf("%s, VCN H.264 queue %u, %ux%u NV12, up to %u fps\n",
           rn_vk_device_name(_vk), caps.encode_queue_family, width, height, fps);
    if (!destination) return YES;

    _packet = malloc(_out.bitstream_cap);
    uint8_t headers[4096];
    size_t length, sizes[8];
    const uint8_t *sets[8];
    if (!_packet || rn_vk_venc_get_headers(_session, headers, sizeof(headers), &length))
        return [self fail:"missing VCN headers"];
    int count = rn_vk_venc_extract_param_sets(RN_VENC_H264, headers, length, sets, sizes, 8);
    if (count < 2 || CMVideoFormatDescriptionCreateFromH264ParameterSets(NULL, count, sets, sizes, 4, &_format))
        return [self fail:"invalid H.264 parameter sets"];
    NSError *err = nil;
    _writer = [[AVAssetWriter alloc] initWithURL:destination fileType:AVFileTypeQuickTimeMovie error:&err];
    if (!_writer) return [self fail:err.localizedDescription.UTF8String ?: "cannot create movie"];
    // Compressed passthrough. Asking AVFoundation to encode again would use
    // the system software encoder on a decode-only desktop installation.
    _track = [AVAssetWriterInput assetWriterInputWithMediaType:AVMediaTypeVideo outputSettings:nil sourceFormatHint:_format];
    _track.expectsMediaDataInRealTime = YES;
    _track.mediaTimeScale = timescale;
    if (![_writer canAddInput:_track]) return [self fail:"cannot add H.264 track"];
    [_writer addInput:_track];
    if (![_writer startWriting]) return [self fail:"cannot start movie"];
    [_writer startSessionAtSourceTime:kCMTimeZero];
    return YES;
}

// A changing desktop can go idle for seconds. Give each picture the actual
// interval to its successor and hold the final picture until the user stops.
- (BOOL)appendPendingUntil:(int64_t)next {
    if (!_pending) return YES;
    if (next <= _pendingPTS) return [self fail:"non-increasing encoded timestamps"];
    CMTime pts = CMTimeMake(_pendingPTS, timescale);
    CMSampleTimingInfo timing = {CMTimeMake(next - _pendingPTS, timescale), pts, pts};
    size_t length = CMBlockBufferGetDataLength(_pending);
    CMSampleBufferRef sb = NULL;
    if (CMSampleBufferCreateReady(NULL, _pending, _format, 1, 1, &timing, 1, &length, &sb))
        return [self fail:"cannot construct compressed sample"];
    CFRelease(_pending);
    _pending = NULL;
    if (!_key) {
        CFArrayRef atts = CMSampleBufferGetSampleAttachmentsArray(sb, true);
        CFMutableDictionaryRef dict = (CFMutableDictionaryRef)CFArrayGetValueAtIndex(atts, 0);
        CFDictionarySetValue(dict, kCMSampleAttachmentKey_NotSync, kCFBooleanTrue);
    }
    // Only the bounded encoder worker can wait on disk. Dropping an already
    // coded reference picture would leave the rest of this GOP undecodable.
    for (unsigned i = 0; i < 500 && !_track.readyForMoreMediaData && _writer.status == AVAssetWriterStatusWriting; i++)
        usleep(1000);
    BOOL ok = _track.readyForMoreMediaData && [_track appendSampleBuffer:sb];
    CFRelease(sb);
    return ok || [self fail:"movie writer stalled"];
}

- (BOOL)consumePacket {
    if (!_out.bitstream_size || (!_encoded && !_out.is_keyframe)) return [self fail:"invalid VCN output"];
    _encoded++;
    if (!_writer) return YES;
    if (![self appendPendingUntil:_out.pts]) return NO;
    int size = rn_vk_venc_annexb_to_length_prefixed_vcl(_out.bitstream, _out.bitstream_size, RN_VENC_H264,
                                                       _packet, _out.bitstream_cap, NULL);
    if (size <= 0 || CMBlockBufferCreateWithMemoryBlock(NULL, NULL, size, NULL, NULL, 0, size,
                                                       kCMBlockBufferAssureMemoryNowFlag, &_pending) ||
        CMBlockBufferReplaceDataBytes(_packet, _pending, 0, size))
        return [self fail:"cannot package H.264 sample"];
    _pendingPTS = _out.pts;
    _key = _out.is_keyframe;
    return YES;
}

- (BOOL)submit:(CVPixelBufferRef)image at:(CMTime)time {
    if (!_session || !image || !CMTIME_IS_NUMERIC(time) ||
        CVPixelBufferGetPixelFormatType(image) != kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange ||
        CVPixelBufferGetWidth(image) != _config.width || CVPixelBufferGetHeight(image) != _config.height ||
        CVPixelBufferGetPlaneCount(image) != 2 || CVPixelBufferGetBytesPerRowOfPlane(image, 0) < _config.width ||
        CVPixelBufferGetBytesPerRowOfPlane(image, 1) < _config.width)
        return [self fail:"unexpected frame size, pixel format or timestamp"];
    if (!_submitted) _origin = time;
    int64_t pts = CMTimeConvertScale(CMTimeSubtract(time, _origin), timescale, kCMTimeRoundingMethod_Default).value;
    if (_submitted && pts <= _lastPTS) return [self fail:"non-increasing capture timestamps"];
    uint64_t start = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    if (CVPixelBufferLockBaseAddress(image, kCVPixelBufferLock_ReadOnly))
        return [self fail:"cannot read capture surface"];
    rn_vk_venc_frame_in_t frame = {
        .width = _config.width, .height = _config.height, .bit_depth = 8, .pts = pts,
        .y_plane = CVPixelBufferGetBaseAddressOfPlane(image, 0), .y_stride = CVPixelBufferGetBytesPerRowOfPlane(image, 0),
        .uv_plane = CVPixelBufferGetBaseAddressOfPlane(image, 1), .uv_stride = CVPixelBufferGetBytesPerRowOfPlane(image, 1),
    };
    // The backend copies NV12 into its two upload slots before returning.
    int rc = rn_vk_venc_submit_frame_async(_session, &frame, &_out);
    CVPixelBufferUnlockBaseAddress(image, kCVPixelBufferLock_ReadOnly);
    if (rc < 0) return [self fail:"VCN submission failed"];
    double elapsed = (clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - start) / 1e6;
    _totalSubmitMs += elapsed;
    _peakSubmitMs = MAX(_peakSubmitMs, elapsed);
    _submitted++;
    _lastPTS = pts;
    return !rc || [self consumePacket];
}

- (BOOL)finishAt:(CMTime)end {
    if (!_submitted) return [self fail:"no complete frames received"];
    int rc;
    while ((rc = rn_vk_venc_flush_next(_session, true, &_out)) > 0)
        if (![self consumePacket]) return NO;
    if (rc < 0 || _submitted != _encoded) return [self fail:"VCN drain lost frames"];
    if (!_writer) return YES;
    int64_t stop = CMTimeConvertScale(CMTimeSubtract(end, _origin), timescale, kCMTimeRoundingMethod_Default).value;
    if (stop <= _lastPTS) stop = _lastPTS + timescale / _config.fps_num;
    if (![self appendPendingUntil:stop]) return NO;
    [_writer endSessionAtSourceTime:CMTimeMake(stop, timescale)];
    [_track markAsFinished];
    dispatch_semaphore_t done = dispatch_semaphore_create(0);
    [_writer finishWritingWithCompletionHandler:^{ dispatch_semaphore_signal(done); }];
    dispatch_semaphore_wait(done, DISPATCH_TIME_FOREVER);
    return _writer.status == AVAssetWriterStatusCompleted || [self fail:"finalizing movie failed"];
}
@end

@interface RNRecorder ()
@property(atomic, readwrite) BOOL encoderFailed;
@property(atomic, readwrite, strong) NSError *sourceError;
@end

@implementation RNRecorder {
    dispatch_queue_t _worker;
    dispatch_semaphore_t _slots;
    BOOL _closed;
}

- (instancetype)init {
    if ((self = [super init])) {
        _movie = [RNRecordWriter new];
        _worker = dispatch_queue_create("org.rednavi.record.encode", DISPATCH_QUEUE_SERIAL);
        _slots = dispatch_semaphore_create(2);
    }
    return self;
}

- (void)stream:(SCStream *)stream didStopWithError:(NSError *)error {
    self.sourceError = error;
}

- (void)stream:(SCStream *)stream didOutputSampleBuffer:(CMSampleBufferRef)sample ofType:(SCStreamOutputType)type {
    if (_closed || self.sourceError || self.encoderFailed || type != SCStreamOutputTypeScreen || !CMSampleBufferDataIsReady(sample)) return;
    NSArray *attachments = (__bridge NSArray *)CMSampleBufferGetSampleAttachmentsArray(sample, false);
    NSNumber *status = attachments.firstObject[SCStreamFrameInfoStatus];
    if (!status || status.integerValue != SCFrameStatusComplete) return;
    CVPixelBufferRef image = CMSampleBufferGetImageBuffer(sample);
    if (!image) return;
    // Never let a slow device or disk hold the entire stream queue. Skip
    // before encoding so a later P-frame can never depend on a lost packet.
    if (dispatch_semaphore_wait(_slots, DISPATCH_TIME_NOW)) {
        _dropped++;
        return;
    }
    CMTime pts = CMSampleBufferGetPresentationTimeStamp(sample);
    CVPixelBufferRetain(image);
    dispatch_async(_worker, ^{
        @autoreleasepool {
            if (!self.encoderFailed && ![self->_movie submit:image at:pts]) self.encoderFailed = YES;
            CVPixelBufferRelease(image);
            dispatch_semaphore_signal(self->_slots);
        }
    });
}

// Called on the serial stream output queue after removal of the output.
- (BOOL)finishAt:(CMTime)end {
    _closed = YES;
    // Source loss still requires draining both the worker and VCN slots.
    dispatch_sync(_worker, ^{});
    return !self.encoderFailed && [_movie finishAt:end];
}
@end
