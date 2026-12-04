// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026 Helemen7 and RedNavi contributors
//
// In-process VideoToolbox bridge for RedNavi VCN 4.0 hardware video decode.
// Rebinds public <VideoToolbox/VideoToolbox.h> GOT slots inside allowed
// non-WindowServer processes so browsers and media apps get hardware H.264,
// HEVC, and AV1 decode over the shared RADV VkDevice with zero extra VMIDs.

#import "rn_vt_bridge.h"
#import "rn_cv_video.h"

#import <CoreMedia/CoreMedia.h>
#import <CoreVideo/CoreVideo.h>
#import <Foundation/Foundation.h>
#import <VideoToolbox/VideoToolbox.h>

#include <dlfcn.h>
#include <errno.h>
#include <mach-o/dyld.h>
#include <mach-o/loader.h>
#include <mach/mach.h>
#include <mach/mach_vm.h>
#include <os/lock.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include <vulkan/vulkan.h>

extern void rn_log(const char *fmt, ...);

// -----------------------------------------------------------------------------
// Global bridge state & original VideoToolbox function pointers
// -----------------------------------------------------------------------------

static rn_vk_video_ctx_t *g_vt_vk_ctx = NULL;
static rn_vk_video_caps_t g_vt_caps;
static atomic_int g_vt_bridge_on = 0;
static pthread_mutex_t g_vt_init_lock = PTHREAD_MUTEX_INITIALIZER;
static atomic_int g_vt_ctx_ready = 0;
static atomic_int g_vt_ctx_failed = 0;
static atomic_uint g_vt_probed_codec_mask = 0;
static rn_vt_vk_opener_fn g_vt_vk_opener = NULL;
static const void *g_self_image_hdr = NULL;
static int g_decode_queue_key = 0;
static int g_xfer_queue_key = 0;

typedef Boolean (*pfn_VTIsHardwareDecodeSupported)(CMVideoCodecType);
typedef OSStatus (*pfn_VTDecompressionSessionCreate)(
    CFAllocatorRef, CMVideoFormatDescriptionRef, CFDictionaryRef, CFDictionaryRef,
    const VTDecompressionOutputCallbackRecord *, VTDecompressionSessionRef *);
typedef OSStatus (*pfn_VTDecompressionSessionDecodeFrame)(
    VTDecompressionSessionRef, CMSampleBufferRef, VTDecodeFrameFlags, void *, VTDecodeInfoFlags *);
typedef OSStatus (*pfn_VTDecompressionSessionDecodeFrameWithOutputHandler)(
    VTDecompressionSessionRef, CMSampleBufferRef, VTDecodeFrameFlags, VTDecodeInfoFlags *,
    VTDecompressionOutputHandler);
typedef void (*pfn_VTDecompressionSessionInvalidate)(VTDecompressionSessionRef);
typedef OSStatus (*pfn_VTDecompressionSessionWaitForAsynchronousFrames)(VTDecompressionSessionRef);
typedef OSStatus (*pfn_VTDecompressionSessionFinishDelayedFrames)(VTDecompressionSessionRef);
typedef Boolean (*pfn_VTDecompressionSessionCanAcceptFormatDescription)(
    VTDecompressionSessionRef, CMFormatDescriptionRef);
typedef OSStatus (*pfn_VTSessionCopyProperty)(VTSessionRef, CFStringRef, CFAllocatorRef, void *);
typedef OSStatus (*pfn_VTSessionSetProperty)(VTSessionRef, CFStringRef, CFTypeRef);
typedef OSStatus (*pfn_VTSessionCopySupportedPropertyDictionary)(VTSessionRef, CFDictionaryRef *);

static pfn_VTIsHardwareDecodeSupported orig_VTIsHardwareDecodeSupported;
static pfn_VTDecompressionSessionCreate orig_VTDecompressionSessionCreate;
static pfn_VTDecompressionSessionDecodeFrame orig_VTDecompressionSessionDecodeFrame;
static pfn_VTDecompressionSessionDecodeFrameWithOutputHandler orig_VTDecompressionSessionDecodeFrameWithOutputHandler;
static pfn_VTDecompressionSessionInvalidate orig_VTDecompressionSessionInvalidate;
static pfn_VTDecompressionSessionWaitForAsynchronousFrames orig_VTDecompressionSessionWaitForAsynchronousFrames;
static pfn_VTDecompressionSessionFinishDelayedFrames orig_VTDecompressionSessionFinishDelayedFrames;
static pfn_VTDecompressionSessionCanAcceptFormatDescription orig_VTDecompressionSessionCanAcceptFormatDescription;
static pfn_VTSessionCopyProperty orig_VTSessionCopyProperty;
static pfn_VTSessionSetProperty orig_VTSessionSetProperty;
static pfn_VTSessionCopySupportedPropertyDictionary orig_VTSessionCopySupportedPropertyDictionary;

// -----------------------------------------------------------------------------
// Toll-free bridged session class + weak-box registry
// -----------------------------------------------------------------------------

@class RedNaviVTSession;

@interface RNVTWeakBox : NSObject {
@public
    uintptr_t key;
}
@property (weak) RedNaviVTSession *session;
@end

@implementation RNVTWeakBox
@end

@interface RedNaviVTSession : NSObject {
@public
    rn_vk_video_session_t *_vkSession;
    rn_vk_video_codec_t    _rnCodec;
    CMVideoCodecType       _codecType;
    CMVideoDimensions      _dimensions;
    id                     _formatDescription;
    NSData                *_extradata;
    uint32_t               _bitDepth;
    OSType                 _pixelFormat;
    BOOL                   _fullRange;
    BOOL                   _realTime;
    CVPixelBufferPoolRef   _pbPool;
    uint32_t               _poolW;
    uint32_t               _poolH;
    uint32_t               _poolBitDepth;
    NSDictionary          *_colorAttachments;
    VTDecompressionOutputCallbackRecord _cbRecord;
    dispatch_queue_t       _decodeQueue;
    dispatch_queue_t       _xferQueue;
    dispatch_group_t       _xferGroup;
    dispatch_semaphore_t   _xferInFlight;
    atomic_uint            _xferQueued;
    NSMutableArray        *_pendingOutputs;
    atomic_int             _invalidated;
}
@end

static os_unfair_lock g_sess_lock = OS_UNFAIR_LOCK_INIT;
static NSMutableArray<RNVTWeakBox *> *g_sess_boxes = nil;

static void rn_vt_register_session(RedNaviVTSession *s) {
    RNVTWeakBox *box = [[RNVTWeakBox alloc] init];
    box->key = (uintptr_t)(__bridge void *)s;
    box.session = s;
    os_unfair_lock_lock(&g_sess_lock);
    if (!g_sess_boxes) g_sess_boxes = [[NSMutableArray alloc] init];
    [g_sess_boxes addObject:box];
    os_unfair_lock_unlock(&g_sess_lock);
}

static void rn_vt_unregister_ptr(uintptr_t key) {
    os_unfair_lock_lock(&g_sess_lock);
    for (NSUInteger i = g_sess_boxes.count; i > 0; i--) {
        RNVTWeakBox *b = g_sess_boxes[i - 1];
        if (b->key == key || b.session == nil) {
            [g_sess_boxes removeObjectAtIndex:i - 1];
        }
    }
    os_unfair_lock_unlock(&g_sess_lock);
}

static RedNaviVTSession *rn_vt_lookup_session(CFTypeRef ref) {
    if (!ref) return nil;
    uintptr_t key = (uintptr_t)ref;
    RedNaviVTSession *found = nil;
    os_unfair_lock_lock(&g_sess_lock);
    for (NSUInteger i = g_sess_boxes.count; i > 0; i--) {
        RNVTWeakBox *b = g_sess_boxes[i - 1];
        RedNaviVTSession *s = b.session;
        if (!s) {
            [g_sess_boxes removeObjectAtIndex:i - 1];
            continue;
        }
        if (b->key == key) {
            found = s;
            break;
        }
    }
    os_unfair_lock_unlock(&g_sess_lock);
    return found;
}

@implementation RedNaviVTSession

- (void)destroyPool {
    if (_pbPool) {
        CVPixelBufferPoolRelease(_pbPool);
        _pbPool = NULL;
    }
    _poolW = 0;
    _poolH = 0;
    _poolBitDepth = 0;
}

- (CVPixelBufferRef)acquirePixelBufferWidth:(uint32_t)w height:(uint32_t)h bitDepth:(uint32_t)bd {
    if (!_pbPool || _poolW != w || _poolH != h || _poolBitDepth != bd) {
        [self destroyPool];
        OSType fmt;
        if (bd > 8) {
            fmt = _fullRange ? kCVPixelFormatType_420YpCbCr10BiPlanarFullRange
                             : kCVPixelFormatType_420YpCbCr10BiPlanarVideoRange;
        } else {
            fmt = _fullRange ? kCVPixelFormatType_420YpCbCr8BiPlanarFullRange
                             : kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange;
        }
        NSDictionary *pbAttrs = @{
            (__bridge NSString *)kCVPixelBufferPixelFormatTypeKey: @(fmt),
            (__bridge NSString *)kCVPixelBufferWidthKey: @(w),
            (__bridge NSString *)kCVPixelBufferHeightKey: @(h),
            (__bridge NSString *)kCVPixelBufferIOSurfacePropertiesKey: @{},
            (__bridge NSString *)kCVPixelBufferMetalCompatibilityKey: @YES,
            (__bridge NSString *)kCVPixelBufferExtendedPixelsBottomKey: @(rn_cv_video_padding_rows(w, bd)),
        };
        // Hold enough buffers for B-frame reordering, browser video compositor queues,
        // and WindowServer CoreAnimation presentation so IOSurfaces recycle smoothly
        // without reallocating and busting host-import mappings.
        NSDictionary *poolAttrs = @{
            (__bridge NSString *)kCVPixelBufferPoolMinimumBufferCountKey: @10,
        };
        CVPixelBufferPoolRef pool = NULL;
        CVReturn cv = CVPixelBufferPoolCreate(kCFAllocatorDefault,
                                              (__bridge CFDictionaryRef)poolAttrs,
                                              (__bridge CFDictionaryRef)pbAttrs,
                                              &pool);
        if (cv == kCVReturnSuccess && pool) {
            _pbPool = pool;
            _poolW = w;
            _poolH = h;
            _poolBitDepth = bd;
            _pixelFormat = fmt;
        } else {
            CVPixelBufferRef pb = NULL;
            CVPixelBufferCreate(kCFAllocatorDefault, w, h, fmt,
                                (__bridge CFDictionaryRef)pbAttrs, &pb);
            return pb;
        }
    }

    CVPixelBufferRef pb = NULL;
    if (CVPixelBufferPoolCreatePixelBuffer(kCFAllocatorDefault, _pbPool, &pb) != kCVReturnSuccess) {
        return NULL;
    }
    return pb;
}

- (void)dealloc {
    rn_vt_unregister_ptr((uintptr_t)(__bridge void *)self);
    atomic_store(&_invalidated, 1);
    if (_decodeQueue && dispatch_get_specific(&g_decode_queue_key) != (__bridge void *)self &&
        dispatch_get_specific(&g_xfer_queue_key) != (__bridge void *)self) {
        dispatch_sync(_decodeQueue, ^{});
    }
    if (_xferGroup && dispatch_get_specific(&g_xfer_queue_key) != (__bridge void *)self) {
        dispatch_group_wait(_xferGroup, DISPATCH_TIME_FOREVER);
    }
    if (_vkSession) {
        rn_vk_video_session_destroy(_vkSession);
        _vkSession = NULL;
    }
    [self destroyPool];
}

@end

// -----------------------------------------------------------------------------
// Frame metadata for B-frame reordering & dropped-frame accounting
// -----------------------------------------------------------------------------

typedef struct {
    __unsafe_unretained RedNaviVTSession *session;
    CMTime pts;
    CMTime duration;
    void *sourceFrameRefCon;
    VTDecodeInfoFlags baseInfoFlags;
    BOOL doNotDisplay;
    BOOL emitted;
    atomic_uint refs;
    const void *outputHandler;
} rn_vt_frame_meta_t;

static void rn_vt_deliver(RedNaviVTSession *s,
                          rn_vt_frame_meta_t *meta,
                          OSStatus status,
                          VTDecodeInfoFlags infoFlags,
                          CVImageBufferRef imageBuffer) {
    // Client callbacks may invalidate the session or submit another packet.
    // Keep the image and callback alive until the backend releases its mutex.
    VTDecompressionOutputHandler handler = (__bridge VTDecompressionOutputHandler)meta->outputHandler;
    VTDecompressionOutputCallbackRecord record = s->_cbRecord;
    CMTime pts = meta->pts, duration = meta->duration;
    void *ref = meta->sourceFrameRefCon;
    id image = (__bridge id)imageBuffer;
    void (^deliver)(void) = ^{
        if (handler) handler(status, infoFlags, (__bridge CVImageBufferRef)image, pts, duration);
        else if (record.decompressionOutputCallback)
            record.decompressionOutputCallback(record.decompressionOutputRefCon, ref, status,
                                               infoFlags, (__bridge CVImageBufferRef)image, pts, duration);
    };
    if (s->_pendingOutputs) [s->_pendingOutputs addObject:deliver];
    else deliver();
}

// Runs on the session's serial decode queue.
static void rn_vt_finish_outputs(RedNaviVTSession *s) {
    NSArray *outputs = s->_pendingOutputs;
    s->_pendingOutputs = nil;
    if (!outputs.count) return;
    if (s->_xferQueue && atomic_load_explicit(&s->_xferQueued, memory_order_acquire) > 0) {
        for (void (^deliver)(void) in outputs) {
            dispatch_group_enter(s->_xferGroup);
            atomic_fetch_add_explicit(&s->_xferQueued, 1, memory_order_acq_rel);
            dispatch_async(s->_xferQueue, ^{
                if (!atomic_load(&s->_invalidated)) deliver();
                atomic_fetch_sub_explicit(&s->_xferQueued, 1, memory_order_acq_rel);
                dispatch_group_leave(s->_xferGroup);
            });
        }
        return;
    }
    for (void (^deliver)(void) in outputs) deliver();
}

static void rn_vt_attach_colors(CVPixelBufferRef pb, NSDictionary *colors) {
    if (!colors.count) return;
    for (NSString *k in colors) {
        id v = colors[k];
        if (v) {
            CVBufferSetAttachment(pb, (__bridge CFStringRef)k, (__bridge CFTypeRef)v,
                                  kCVAttachmentMode_ShouldPropagate);
        }
    }
}

static void rn_vt_meta_release(void *frame_opaque) {
    rn_vt_frame_meta_t *meta = (rn_vt_frame_meta_t *)frame_opaque;
    if (!meta || atomic_fetch_sub(&meta->refs, 1) != 1) return;
    RedNaviVTSession *s = meta->session;
    if (!meta->emitted && s && !atomic_load(&s->_invalidated)) {
        rn_vt_deliver(s, meta, noErr, meta->baseInfoFlags | kVTDecodeInfo_FrameDropped, NULL);
    }
    if (meta->outputHandler) {
        _Block_release(meta->outputHandler);
        meta->outputHandler = NULL;
    }
    free(meta);
}

static int rn_vt_emit_picture(void *user_ctx, void *frame_opaque, rn_vk_video_picture_t *picture,
                              uint32_t width, uint32_t height, uint32_t bit_depth) {
    (void)user_ctx;
    rn_vt_frame_meta_t *meta = (rn_vt_frame_meta_t *)frame_opaque;
    if (!meta) return 0;
    RedNaviVTSession *s = meta->session;
    if (!s || meta->emitted || atomic_load(&s->_invalidated)) return 0;

    meta->emitted = YES;
    if (meta->doNotDisplay) {
        rn_vt_deliver(s, meta, noErr, meta->baseInfoFlags | kVTDecodeInfo_FrameDropped, NULL);
        return 0;
    }

    CVPixelBufferRef pb = [s acquirePixelBufferWidth:width height:height bitDepth:bit_depth];
    if (!pb) {
        rn_vt_deliver(s, meta, kVTAllocationFailedErr, meta->baseInfoFlags, NULL);
        return 0;
    }

    // Overlap VCN hardware decode of frame N+1 with GPU->IOSurface DMA transfer
    // of frame N on the dedicated serial transfer queue for async decodes.
    static int sync_xfer = -1;
    if (sync_xfer < 0) sync_xfer = getenv("RN_VT_SYNC_TRANSFER") != NULL ? 1 : 0;
    const BOOL asyncDecode = (meta->baseInfoFlags & kVTDecodeInfo_Asynchronous) != 0;
    if (asyncDecode && !sync_xfer && s->_xferQueue && s->_xferGroup && s->_xferInFlight) {
        // Flush any earlier dropped/error outputs onto _xferQueue first to preserve display order.
        if (s->_pendingOutputs.count) {
            NSArray *earlier = s->_pendingOutputs;
            s->_pendingOutputs = [NSMutableArray array];
            for (void (^deliver)(void) in earlier) {
                dispatch_group_enter(s->_xferGroup);
                atomic_fetch_add_explicit(&s->_xferQueued, 1, memory_order_acq_rel);
                dispatch_async(s->_xferQueue, ^{
                    if (!atomic_load(&s->_invalidated)) deliver();
                    atomic_fetch_sub_explicit(&s->_xferQueued, 1, memory_order_acq_rel);
                    dispatch_group_leave(s->_xferGroup);
                });
            }
        }
        rn_vk_video_picture_t *detached = rn_vk_video_picture_detach(picture);
        if (detached) {
            dispatch_semaphore_wait(s->_xferInFlight, DISPATCH_TIME_FOREVER);
            if (atomic_load(&s->_invalidated)) {
                rn_vk_video_picture_release(detached);
                dispatch_semaphore_signal(s->_xferInFlight);
                CVPixelBufferRelease(pb);
                return 0;
            }
            VTDecompressionOutputHandler handler = (__bridge VTDecompressionOutputHandler)meta->outputHandler;
            VTDecompressionOutputCallbackRecord record = s->_cbRecord;
            CMTime pts = meta->pts, duration = meta->duration;
            void *ref = meta->sourceFrameRefCon;
            VTDecodeInfoFlags baseFlags = meta->baseInfoFlags;
            NSDictionary *colors = s->_colorAttachments;
            dispatch_group_enter(s->_xferGroup);
            atomic_fetch_add_explicit(&s->_xferQueued, 1, memory_order_acq_rel);
            dispatch_async(s->_xferQueue, ^{
                if (atomic_load(&s->_invalidated)) {
                    rn_vk_video_picture_release(detached);
                    dispatch_semaphore_signal(s->_xferInFlight);
                    CVPixelBufferRelease(pb);
                    atomic_fetch_sub_explicit(&s->_xferQueued, 1, memory_order_acq_rel);
                    dispatch_group_leave(s->_xferGroup);
                    return;
                }
                int rc = rn_cv_transfer_picture(detached, pb, width, height, bit_depth);
                // Release the decoded HW frame and backpressure slot before invoking
                // the client callback so VCN decode never stalls on callback latency.
                rn_vk_video_picture_release(detached);
                dispatch_semaphore_signal(s->_xferInFlight);
                if (rc < 0) {
                    CVPixelBufferRelease(pb);
                    if (!atomic_load(&s->_invalidated)) {
                        if (handler) handler(kVTVideoDecoderBadDataErr, baseFlags, NULL, pts, duration);
                        else if (record.decompressionOutputCallback)
                            record.decompressionOutputCallback(record.decompressionOutputRefCon, ref,
                                                               kVTVideoDecoderBadDataErr, baseFlags,
                                                               NULL, pts, duration);
                    }
                } else {
                    rn_vt_attach_colors(pb, colors);
                    if (!atomic_load(&s->_invalidated)) {
                        VTDecodeInfoFlags outFlags = baseFlags | kVTDecodeInfo_ImageBufferModifiable;
                        if (handler) handler(noErr, outFlags, pb, pts, duration);
                        else if (record.decompressionOutputCallback)
                            record.decompressionOutputCallback(record.decompressionOutputRefCon, ref,
                                                               noErr, outFlags, pb, pts, duration);
                    }
                    CVPixelBufferRelease(pb);
                }
                atomic_fetch_sub_explicit(&s->_xferQueued, 1, memory_order_acq_rel);
                dispatch_group_leave(s->_xferGroup);
            });
            return 0;
        }
    }

    // Synchronous decode or non-detachable backend: wait for any prior async
    // transfers before delivering so frames stay strictly in display order.
    if (s->_xferGroup && atomic_load_explicit(&s->_xferQueued, memory_order_acquire) > 0 &&
        dispatch_get_specific(&g_xfer_queue_key) != (__bridge void *)s) {
        dispatch_group_wait(s->_xferGroup, DISPATCH_TIME_FOREVER);
    }

    int rc = rn_cv_transfer_picture(picture, pb, width, height, bit_depth);
    if (rc < 0) {
        CVPixelBufferRelease(pb);
        rn_vt_deliver(s, meta, kVTVideoDecoderBadDataErr, meta->baseInfoFlags, NULL);
        return rc;
    }

    rn_vt_attach_colors(pb, s->_colorAttachments);

    rn_vt_deliver(s, meta, noErr, meta->baseInfoFlags | kVTDecodeInfo_ImageBufferModifiable, pb);
    CVPixelBufferRelease(pb);
    return 0;
}

// -----------------------------------------------------------------------------
// Codec / format description helpers
// -----------------------------------------------------------------------------

static BOOL rn_vt_map_codec(CMVideoCodecType codec, rn_vk_video_codec_t *out) {
    switch (codec) {
        case kCMVideoCodecType_H264:
            if (out) *out = RN_VDEC_H264;
            return YES;
        case kCMVideoCodecType_HEVC:
        case 'hev1':
            if (out) *out = RN_VDEC_HEVC;
            return YES;
        case kCMVideoCodecType_VP9:
            if (out) *out = RN_VDEC_VP9;
            return YES;
        case kCMVideoCodecType_AV1:
            if (out) *out = RN_VDEC_AV1;
            return YES;
        default:
            return NO;
    }
}

static OSType rn_vt_pixel_format(uint32_t depth, BOOL full) {
    if (depth == 10) return full ? kCVPixelFormatType_420YpCbCr10BiPlanarFullRange
                                : kCVPixelFormatType_420YpCbCr10BiPlanarVideoRange;
    return full ? kCVPixelFormatType_420YpCbCr8BiPlanarFullRange
                : kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange;
}

static BOOL rn_vt_accepts_pixel_format(CFDictionaryRef attrs, OSType format) {
    id requested = ((__bridge NSDictionary *)attrs)[(__bridge NSString *)kCVPixelBufferPixelFormatTypeKey];
    if (!requested) return YES;
    if ([requested isKindOfClass:[NSArray class]]) return [requested containsObject:@(format)];
    return [requested isEqual:@(format)];
}

static NSData *rn_vt_build_avcc_from_fmt(CMVideoFormatDescriptionRef fmt) {
    size_t paramCount = 0;
    int nalLen = 4;
    if (CMVideoFormatDescriptionGetH264ParameterSetAtIndex(fmt, 0, NULL, NULL, &paramCount, &nalLen) != noErr ||
        paramCount < 2) {
        return nil;
    }
    NSMutableArray<NSData *> *spsList = [NSMutableArray array];
    NSMutableArray<NSData *> *ppsList = [NSMutableArray array];
    for (size_t i = 0; i < paramCount; i++) {
        const uint8_t *ptr = NULL;
        size_t sz = 0;
        if (CMVideoFormatDescriptionGetH264ParameterSetAtIndex(fmt, i, &ptr, &sz, NULL, NULL) == noErr &&
            ptr && sz > 0) {
            uint8_t ntype = (uint8_t)(ptr[0] & 0x1fu);
            NSData *d = [NSData dataWithBytes:ptr length:sz];
            if (ntype == 7) [spsList addObject:d];
            else if (ntype == 8) [ppsList addObject:d];
        }
    }
    if (spsList.count == 0 || ppsList.count == 0) return nil;
    NSData *sps0 = spsList[0];
    const uint8_t *s0 = (const uint8_t *)sps0.bytes;
    uint8_t hdr[6] = {
        0x01,
        sps0.length > 1 ? s0[1] : 0x64,
        sps0.length > 2 ? s0[2] : 0x00,
        sps0.length > 3 ? s0[3] : 0x28,
        (uint8_t)(0xfcu | (uint8_t)((nalLen >= 1 && nalLen <= 4 ? nalLen - 1 : 3) & 3u)),
        (uint8_t)(0xe0u | (uint8_t)(MIN(spsList.count, 31u) & 0x1fu)),
    };
    NSMutableData *out = [NSMutableData dataWithBytes:hdr length:sizeof(hdr)];
    for (NSUInteger i = 0; i < MIN(spsList.count, 31u); i++) {
        NSData *s = spsList[i];
        uint16_t be = CFSwapInt16HostToBig((uint16_t)s.length);
        [out appendBytes:&be length:2];
        [out appendData:s];
    }
    uint8_t ppsCnt = (uint8_t)MIN(ppsList.count, 255u);
    [out appendBytes:&ppsCnt length:1];
    for (NSUInteger i = 0; i < ppsCnt; i++) {
        NSData *p = ppsList[i];
        uint16_t be = CFSwapInt16HostToBig((uint16_t)p.length);
        [out appendBytes:&be length:2];
        [out appendData:p];
    }
    return out;
}

static NSData *rn_vt_build_hvcc_from_fmt(CMVideoFormatDescriptionRef fmt) {
    if (__builtin_available(macOS 10.13, *)) {
        size_t paramCount = 0;
        int nalLen = 4;
        if (CMVideoFormatDescriptionGetHEVCParameterSetAtIndex(fmt, 0, NULL, NULL, &paramCount, &nalLen) != noErr ||
            paramCount < 3) {
            return nil;
        }
        NSMutableArray<NSData *> *vps = [NSMutableArray array];
        NSMutableArray<NSData *> *sps = [NSMutableArray array];
        NSMutableArray<NSData *> *pps = [NSMutableArray array];
        for (size_t i = 0; i < paramCount; i++) {
            const uint8_t *ptr = NULL;
            size_t sz = 0;
            if (CMVideoFormatDescriptionGetHEVCParameterSetAtIndex(fmt, i, &ptr, &sz, NULL, NULL) == noErr &&
                ptr && sz > 0) {
                uint8_t ntype = (uint8_t)((ptr[0] >> 1) & 0x3fu);
                NSData *d = [NSData dataWithBytes:ptr length:sz];
                if (ntype == 32) [vps addObject:d];
                else if (ntype == 33) [sps addObject:d];
                else if (ntype == 34) [pps addObject:d];
            }
        }
        uint8_t hdr[23];
        memset(hdr, 0, sizeof(hdr));
        hdr[0] = 1;
        hdr[1] = 1;
        hdr[12] = 93;
        hdr[21] = (uint8_t)(0xfcu | (uint8_t)((nalLen >= 1 && nalLen <= 4 ? nalLen - 1 : 3) & 3u));
        uint8_t nArr = (vps.count > 0 ? 1 : 0) + (sps.count > 0 ? 1 : 0) + (pps.count > 0 ? 1 : 0);
        hdr[22] = nArr;
        NSMutableData *out = [NSMutableData dataWithBytes:hdr length:sizeof(hdr)];
        struct { uint8_t type; __unsafe_unretained NSArray<NSData *> *list; } arrays[3] = {
            {32, vps}, {33, sps}, {34, pps},
        };
        for (int a = 0; a < 3; a++) {
            if (arrays[a].list.count == 0) continue;
            uint8_t t = (uint8_t)(0x80u | (arrays[a].type & 0x3fu));
            uint16_t cnt = CFSwapInt16HostToBig((uint16_t)arrays[a].list.count);
            [out appendBytes:&t length:1];
            [out appendBytes:&cnt length:2];
            for (NSData *d in arrays[a].list) {
                uint16_t be = CFSwapInt16HostToBig((uint16_t)d.length);
                [out appendBytes:&be length:2];
                [out appendData:d];
            }
        }
        return out;
    }
    return nil;
}

static NSData *rn_vt_extract_extradata(CMVideoFormatDescriptionRef fmt, CMVideoCodecType codecType) {
    if (!fmt) return nil;
    NSDictionary *exts = (__bridge NSDictionary *)CMFormatDescriptionGetExtensions(fmt);
    NSDictionary *atoms = exts[(__bridge NSString *)kCMFormatDescriptionExtension_SampleDescriptionExtensionAtoms];
    if ([atoms isKindOfClass:[NSDictionary class]]) {
        if (codecType == kCMVideoCodecType_H264 && [atoms[@"avcC"] isKindOfClass:[NSData class]]) {
            return [atoms[@"avcC"] copy];
        }
        if ((codecType == kCMVideoCodecType_HEVC || codecType == 'hev1') &&
            [atoms[@"hvcC"] isKindOfClass:[NSData class]]) {
            return [atoms[@"hvcC"] copy];
        }
        if (codecType == kCMVideoCodecType_VP9 && [atoms[@"vpcC"] isKindOfClass:[NSData class]])
            return [atoms[@"vpcC"] copy];
        if ((codecType == kCMVideoCodecType_AV1 || codecType == 'av01') &&
            [atoms[@"av1C"] isKindOfClass:[NSData class]]) {
            return [atoms[@"av1C"] copy];
        }
    }
    if (codecType == kCMVideoCodecType_H264) return rn_vt_build_avcc_from_fmt(fmt);
    if (codecType == kCMVideoCodecType_HEVC || codecType == 'hev1') return rn_vt_build_hvcc_from_fmt(fmt);
    return nil;
}

static NSDictionary *rn_vt_extract_color_attachments(CMVideoFormatDescriptionRef fmt, BOOL *fullRangeOut) {
    if (!fmt) return @{};
    NSDictionary *exts = (__bridge NSDictionary *)CMFormatDescriptionGetExtensions(fmt);
    if (!exts) return @{};
    NSMutableDictionary *out = [NSMutableDictionary dictionary];
    struct {
        CFStringRef cmKey;
        CFStringRef cvKey;
    } map[] = {
        {kCMFormatDescriptionExtension_MasteringDisplayColorVolume, kCVImageBufferMasteringDisplayColorVolumeKey},
        {kCMFormatDescriptionExtension_ContentLightLevelInfo, kCVImageBufferContentLightLevelInfoKey},
        {kCMFormatDescriptionExtension_CleanAperture, kCVImageBufferCleanApertureKey},
        {kCMFormatDescriptionExtension_PixelAspectRatio, kCVImageBufferPixelAspectRatioKey},
        {kCMFormatDescriptionExtension_ColorPrimaries, kCVImageBufferColorPrimariesKey},
        {kCMFormatDescriptionExtension_TransferFunction, kCVImageBufferTransferFunctionKey},
        {kCMFormatDescriptionExtension_YCbCrMatrix, kCVImageBufferYCbCrMatrixKey},
        {kCMFormatDescriptionExtension_ChromaLocationTopField, kCVImageBufferChromaLocationTopFieldKey},
        {kCMFormatDescriptionExtension_ChromaLocationBottomField, kCVImageBufferChromaLocationBottomFieldKey},
    };
    for (size_t i = 0; i < sizeof(map) / sizeof(map[0]); i++) {
        id v = exts[(__bridge NSString *)map[i].cmKey];
        if (v) out[(__bridge NSString *)map[i].cvKey] = v;
    }
    if (fullRangeOut) {
        NSNumber *fr = exts[(__bridge NSString *)kCMFormatDescriptionExtension_FullRangeVideo];
        if ([fr isKindOfClass:[NSNumber class]]) *fullRangeOut = fr.boolValue;
    }
    return out;
}

// -----------------------------------------------------------------------------
// Lazy VkDevice context initialization helpers
// -----------------------------------------------------------------------------

uint32_t rn_vt_codec_mask_from_vk_ops(uint32_t video_codec_ops) {
    uint32_t mask = 0;
    if (video_codec_ops & VK_VIDEO_CODEC_OPERATION_DECODE_H264_BIT_KHR) mask |= RN_VDEC_MASK_H264;
    if (video_codec_ops & VK_VIDEO_CODEC_OPERATION_DECODE_H265_BIT_KHR) mask |= RN_VDEC_MASK_HEVC;
    if (video_codec_ops & VK_VIDEO_CODEC_OPERATION_DECODE_VP9_BIT_KHR)  mask |= RN_VDEC_MASK_VP9;
    if (video_codec_ops & VK_VIDEO_CODEC_OPERATION_DECODE_AV1_BIT_KHR)  mask |= RN_VDEC_MASK_AV1;
    return mask;
}

static BOOL rn_vt_bridge_disabled(void) {
    return !rn_vk_video_client_allowed() || getenv("RN_VT_BRIDGE_DISABLE") != NULL;
}

static int rn_vt_attach_vk(rn_vk *vk) {
    if (atomic_load_explicit(&g_vt_ctx_ready, memory_order_acquire)) return 1;
    if (!vk || atomic_load_explicit(&g_vt_ctx_failed, memory_order_acquire)) return 0;

    pthread_mutex_lock(&g_vt_init_lock);
    if (atomic_load_explicit(&g_vt_ctx_ready, memory_order_relaxed)) {
        pthread_mutex_unlock(&g_vt_init_lock);
        return 1;
    }
    if (atomic_load_explicit(&g_vt_ctx_failed, memory_order_relaxed)) {
        pthread_mutex_unlock(&g_vt_init_lock);
        return 0;
    }

    rn_vk_video_device_info vinfo;
    if (!rn_vk_get_video_device_info(vk, &vinfo)) {
        rn_log("rn_vt_bridge: shared rn_vk has no Vulkan Video queue");
        atomic_store_explicit(&g_vt_ctx_failed, 1, memory_order_release);
        pthread_mutex_unlock(&g_vt_init_lock);
        return 0;
    }

    rn_vk_video_shared_device_t shared;
    memset(&shared, 0, sizeof(shared));
    shared.instance = vinfo.instance;
    shared.physical_device = vinfo.physical_device;
    shared.device = vinfo.device;
    shared.gipa = vinfo.gipa;
    shared.tx_queue_family = vinfo.tx_queue_family;
    shared.decode_queue_family = vinfo.decode_queue_family;
    shared.video_codec_ops = vinfo.video_codec_ops;
    shared.enabled_dev_extensions = vinfo.enabled_dev_extensions;
    shared.enabled_dev_extension_count = vinfo.enabled_dev_extension_count;
    shared.device_features2 = vinfo.device_features2;

    rn_vk_video_caps_t caps;
    memset(&caps, 0, sizeof(caps));
    rn_vk_video_ctx_t *vctx = rn_vk_video_open_shared(&shared, rn_vk_dir(), &caps);
    if (!vctx || !caps.has_video_queue || caps.codecs_mask == 0) {
        rn_log("rn_vt_bridge: open_shared failed (%s)", caps.status_reason);
        if (vctx) rn_vk_video_close(vctx);
        atomic_store_explicit(&g_vt_ctx_failed, 1, memory_order_release);
        pthread_mutex_unlock(&g_vt_init_lock);
        return 0;
    }

    g_vt_caps = caps;
    g_vt_vk_ctx = vctx;
    atomic_store_explicit(&g_vt_ctx_ready, 1, memory_order_release);
    rn_log("rn_vt_bridge: active on %s (codecs=0x%x qf_tx=%u qf_dec=%u zero extra VMIDs)",
           caps.device_name, caps.codecs_mask, caps.transfer_queue_family, caps.video_queue_family);
    pthread_mutex_unlock(&g_vt_init_lock);
    return 1;
}

static rn_vk_video_ctx_t *rn_vt_ensure_ctx(void) {
    if (atomic_load_explicit(&g_vt_ctx_ready, memory_order_acquire)) return g_vt_vk_ctx;
    if (atomic_load_explicit(&g_vt_ctx_failed, memory_order_acquire)) return NULL;

    pthread_mutex_lock(&g_vt_init_lock);
    rn_vt_vk_opener_fn opener = g_vt_vk_opener;
    pthread_mutex_unlock(&g_vt_init_lock);

    // Call opener() outside g_vt_init_lock: rn_vk_shared() may re-arm lazy hooks
    // under g_vt_init_lock, after which we attach FFmpeg's Vulkan video context once.
    rn_vk *vk = opener ? opener() : NULL;
    if (atomic_load_explicit(&g_vt_ctx_ready, memory_order_acquire)) return g_vt_vk_ctx;
    if (!vk) {
        atomic_store_explicit(&g_vt_ctx_failed, 1, memory_order_release);
        return NULL;
    }
    return rn_vt_attach_vk(vk) ? g_vt_vk_ctx : NULL;
}

static uint32_t rn_vt_current_codec_mask(void) {
    if (atomic_load_explicit(&g_vt_ctx_ready, memory_order_acquire)) return g_vt_caps.codecs_mask;
    if (atomic_load_explicit(&g_vt_ctx_failed, memory_order_acquire)) return 0;
    return atomic_load_explicit(&g_vt_probed_codec_mask, memory_order_acquire);
}

// -----------------------------------------------------------------------------
// Hooked public VideoToolbox entry points
// -----------------------------------------------------------------------------

static Boolean hook_VTIsHardwareDecodeSupported(CMVideoCodecType codecType) {
    rn_vk_video_codec_t c;
    if (atomic_load(&g_vt_bridge_on) && rn_vt_map_codec(codecType, &c) &&
        (rn_vt_current_codec_mask() & (1u << c))) {
        return true;
    }
    return orig_VTIsHardwareDecodeSupported ? orig_VTIsHardwareDecodeSupported(codecType) : false;
}

static OSStatus hook_VTDecompressionSessionCreate(
    CFAllocatorRef allocator,
    CMVideoFormatDescriptionRef videoFormatDescription,
    CFDictionaryRef videoDecoderSpecification,
    CFDictionaryRef destinationImageBufferAttributes,
    const VTDecompressionOutputCallbackRecord *outputCallback,
    VTDecompressionSessionRef *decompressionSessionOut) {
    rn_vk_video_codec_t rnCodec;
    if (!atomic_load(&g_vt_bridge_on) || !videoFormatDescription || !decompressionSessionOut) {
        return orig_VTDecompressionSessionCreate
             ? orig_VTDecompressionSessionCreate(allocator, videoFormatDescription, videoDecoderSpecification,
                                                 destinationImageBufferAttributes, outputCallback,
                                                 decompressionSessionOut)
             : kVTCouldNotFindVideoDecoderErr;
    }

    CMVideoCodecType codecType = CMFormatDescriptionGetMediaSubType(videoFormatDescription);
    if (!rn_vt_map_codec(codecType, &rnCodec) || !(rn_vt_current_codec_mask() & (1u << rnCodec))) {
        return orig_VTDecompressionSessionCreate(allocator, videoFormatDescription, videoDecoderSpecification,
                                                 destinationImageBufferAttributes, outputCallback,
                                                 decompressionSessionOut);
    }

    rn_vk_video_ctx_t *vctx = rn_vt_ensure_ctx();
    if (!vctx || !(g_vt_caps.codecs_mask & (1u << rnCodec))) {
        return orig_VTDecompressionSessionCreate(allocator, videoFormatDescription, videoDecoderSpecification,
                                                 destinationImageBufferAttributes, outputCallback,
                                                 decompressionSessionOut);
    }

    uint32_t bitDepth = 8u;
    BOOL fullRange = NO;
    CMVideoDimensions dims = CMVideoFormatDescriptionGetDimensions(videoFormatDescription);
    if (dims.width <= 0 || dims.height <= 0 ||
        (uint32_t)dims.width > g_vt_caps.max_width[rnCodec] ||
        (uint32_t)dims.height > g_vt_caps.max_height[rnCodec]) {
        return orig_VTDecompressionSessionCreate(allocator, videoFormatDescription, videoDecoderSpecification,
                                                 destinationImageBufferAttributes, outputCallback,
                                                 decompressionSessionOut);
    }

    NSData *extradata = rn_vt_extract_extradata(videoFormatDescription, codecType);
    uint8_t nalLen = (rnCodec == RN_VDEC_H264 || rnCodec == RN_VDEC_HEVC) ? 4u : 0u;
    if (extradata.length > 0 && (rnCodec == RN_VDEC_H264 || rnCodec == RN_VDEC_HEVC)) {
        rn_vk_video_extradata_info_t info;
        if (rn_vk_video_parse_extradata(rnCodec, extradata.bytes, extradata.length, NULL, 0, &info) == 0 &&
            info.nal_length_size >= 1 && info.nal_length_size <= 4) {
            nalLen = info.nal_length_size;
        }
        if (rnCodec == RN_VDEC_HEVC && extradata.length >= 18) {
            const uint8_t *hb = (const uint8_t *)extradata.bytes;
            bitDepth = 8u + (hb[17] & 0x07u);
        }
    } else if (rnCodec == RN_VDEC_AV1 && extradata.length >= 3) {
        const uint8_t *ab = (const uint8_t *)extradata.bytes;
        if (ab[2] & 0x40u) bitDepth = (ab[2] & 0x20u) ? 12u : 10u;
    } else if (rnCodec == RN_VDEC_VP9 && extradata.length >= 12) {
        const uint8_t *vp = extradata.bytes;
        if (vp[0] == 1) {
            bitDepth = vp[6] >> 4;
            fullRange = !!(vp[6] & 1u);
        }
    }

    NSDictionary *colors = rn_vt_extract_color_attachments(videoFormatDescription, &fullRange);
    OSType pixelFormat = rn_vt_pixel_format(bitDepth, fullRange);
    BOOL supportsDepth = bitDepth == 8 ? g_vt_caps.nv12_supported[rnCodec] :
                         bitDepth == 10 && g_vt_caps.p010_supported[rnCodec];
    if (!supportsDepth || !rn_vt_accepts_pixel_format(destinationImageBufferAttributes, pixelFormat)) {
        return orig_VTDecompressionSessionCreate(allocator, videoFormatDescription, videoDecoderSpecification,
                                                 destinationImageBufferAttributes, outputCallback,
                                                 decompressionSessionOut);
    }

    rn_vk_video_config_t cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.codec = rnCodec;
    cfg.width = (uint32_t)dims.width;
    cfg.height = (uint32_t)dims.height;
    cfg.bit_depth = bitDepth;
    cfg.max_dpb_slots = g_vt_caps.max_dpb_slots[rnCodec];
    cfg.nal_length_size = nalLen;
    // VP9 carries its uncompressed header in each packet. vpcC describes
    // the container format and is used above for destination negotiation.
    if (rnCodec != RN_VDEC_VP9) {
        cfg.extradata = extradata.bytes;
        cfg.extradata_size = extradata.length;
    }

    rn_vk_video_session_t *vkSess = NULL;
    int rc = rn_vk_video_session_create(vctx, &cfg, &vkSess);
    if (rc != 0 || !vkSess) {
        rn_log("rn_vt_bridge: session create failed (%d) for 0x%08x %dx%d, falling back",
               rc, (unsigned)codecType, dims.width, dims.height);
        return orig_VTDecompressionSessionCreate(allocator, videoFormatDescription, videoDecoderSpecification,
                                                 destinationImageBufferAttributes, outputCallback,
                                                 decompressionSessionOut);
    }

    RedNaviVTSession *s = [[RedNaviVTSession alloc] init];
    rn_vk_video_set_picture_output(vkSess, rn_vt_emit_picture, NULL);
    s->_vkSession = vkSess;
    s->_rnCodec = rnCodec;
    s->_codecType = codecType;
    s->_dimensions = dims;
    s->_formatDescription = (__bridge id)videoFormatDescription;
    s->_extradata = extradata;
    s->_bitDepth = bitDepth;
    s->_fullRange = fullRange;
    s->_realTime = YES;
    s->_colorAttachments = colors;
    s->_pixelFormat = pixelFormat;
    if (outputCallback) {
        s->_cbRecord = *outputCallback;
    } else {
        memset(&s->_cbRecord, 0, sizeof(s->_cbRecord));
    }
    dispatch_queue_attr_t qattr = dispatch_queue_attr_make_with_qos_class(
        DISPATCH_QUEUE_SERIAL, QOS_CLASS_USER_INTERACTIVE, 0);
    s->_decodeQueue = dispatch_queue_create("org.rednavi.vt.decode", qattr);
    dispatch_queue_set_specific(s->_decodeQueue, &g_decode_queue_key, (__bridge void *)s, NULL);
    s->_xferQueue = dispatch_queue_create("org.rednavi.vt.xfer", qattr);
    dispatch_queue_set_specific(s->_xferQueue, &g_xfer_queue_key, (__bridge void *)s, NULL);
    s->_xferGroup = dispatch_group_create();
    // Bound in-flight detached pictures to 2 (FFmpeg allocates extra_hw_frames = 4)
    // so VCN decode overlaps GPU->IOSurface DMA without starving DPB surfaces.
    s->_xferInFlight = dispatch_semaphore_create(2);
    atomic_init(&s->_xferQueued, 0);
    atomic_init(&s->_invalidated, 0);

    rn_vt_register_session(s);
    *decompressionSessionOut = (__bridge_retained VTDecompressionSessionRef)s;
    rn_log("rn_vt_bridge: created hardware VCN session %p codec=0x%08x %dx%d %u-bit",
           s, (unsigned)codecType, dims.width, dims.height, bitDepth);
    return noErr;
}

static OSStatus rn_vt_decode_common(RedNaviVTSession *s,
                                    CMSampleBufferRef sampleBuffer,
                                    VTDecodeFrameFlags decodeFlags,
                                    void *sourceFrameRefCon,
                                    VTDecodeInfoFlags *infoFlagsOut,
                                    VTDecompressionOutputHandler outputHandler) {
    if (!s || !sampleBuffer) return paramErr;
    if (atomic_load(&s->_invalidated) || !s->_vkSession) return kVTInvalidSessionErr;

    CMBlockBufferRef blockBuf = CMSampleBufferGetDataBuffer(sampleBuffer);
    if (!blockBuf) return kVTVideoDecoderBadDataErr;
    size_t totalLen = CMBlockBufferGetDataLength(blockBuf);
    if (totalLen == 0) return kVTVideoDecoderBadDataErr;

    BOOL isSync = YES;
    CFArrayRef attachments = CMSampleBufferGetSampleAttachmentsArray(sampleBuffer, false);
    if (attachments && CFArrayGetCount(attachments) > 0) {
        CFDictionaryRef d = (CFDictionaryRef)CFArrayGetValueAtIndex(attachments, 0);
        CFBooleanRef notSync = d ? (CFBooleanRef)CFDictionaryGetValue(d, kCMSampleAttachmentKey_NotSync) : NULL;
        if (notSync && CFBooleanGetValue(notSync)) isSync = NO;
    }

    CMTime pts = CMSampleBufferGetPresentationTimeStamp(sampleBuffer);
    CMTime dur = CMSampleBufferGetDuration(sampleBuffer);
    CMTime dts = CMSampleBufferGetDecodeTimeStamp(sampleBuffer);
    int64_t ptsUs = CMTIME_IS_NUMERIC(pts) ? CMTimeConvertScale(pts, 1000000, kCMTimeRoundingMethod_Default).value : INT64_MIN;
    int64_t dtsUs = CMTIME_IS_NUMERIC(dts) ? CMTimeConvertScale(dts, 1000000, kCMTimeRoundingMethod_Default).value : INT64_MIN;

    BOOL async = (decodeFlags & kVTDecodeFrame_EnableAsynchronousDecompression) != 0;
    BOOL doNotOutput = (decodeFlags & kVTDecodeFrame_DoNotOutputFrame) != 0;
    VTDecodeInfoFlags baseFlags = async ? kVTDecodeInfo_Asynchronous : 0;
    if (infoFlagsOut) *infoFlagsOut = baseFlags;

    rn_vt_frame_meta_t *meta = (rn_vt_frame_meta_t *)calloc(1, sizeof(*meta));
    if (!meta) return memFullErr;
    atomic_init(&meta->refs, 1);
    meta->session = s;
    meta->pts = pts;
    meta->duration = dur;
    meta->sourceFrameRefCon = sourceFrameRefCon;
    meta->baseInfoFlags = baseFlags;
    meta->doNotDisplay = doNotOutput;
    meta->emitted = NO;
    meta->outputHandler = outputHandler ? _Block_copy((__bridge const void *)outputHandler) : NULL;

    __block OSStatus status = noErr;
    void (^work)(void) = ^{
        if (atomic_load(&s->_invalidated) || !s->_vkSession) {
            status = kVTInvalidSessionErr;
            rn_vt_meta_release(meta);
            return;
        }
        char *data = NULL;
        size_t contiguous = 0;
        __attribute__((objc_precise_lifetime)) NSMutableData *copy = nil;
        if (CMBlockBufferGetDataPointer(blockBuf, 0, &contiguous, NULL, &data) || contiguous != totalLen) {
            copy = [NSMutableData dataWithLength:totalLen];
            if (copy && CMBlockBufferCopyDataBytes(blockBuf, 0, totalLen, copy.mutableBytes) == noErr)
                data = copy.mutableBytes;
            else data = NULL;
        }
        s->_pendingOutputs = [NSMutableArray array];
        if (data) {
            atomic_fetch_add(&meta->refs, 1);
            int rc = rn_vk_video_decode_submit_timed(s->_vkSession, (const uint8_t *)data, totalLen,
                                                     isSync, ptsUs, dtsUs, meta, rn_vt_meta_release,
                                                     NULL, NULL);
            if (rc < 0) status = kVTVideoDecoderBadDataErr;
        } else status = kVTVideoDecoderBadDataErr;
        if (status && !meta->emitted) {
            meta->emitted = YES;
            rn_vt_deliver(s, meta, status, meta->baseInfoFlags, NULL);
        }
        rn_vt_meta_release(meta);
        rn_vt_finish_outputs(s);
    };

    if (async) {
        CFRetain(sampleBuffer);
        dispatch_async(s->_decodeQueue, ^{
            work();
            CFRelease(sampleBuffer);
        });
        return noErr;
    }

    if (dispatch_get_specific(&g_decode_queue_key) == (__bridge void *)s) {
        work();
    } else {
        dispatch_sync(s->_decodeQueue, work);
    }
    if (s->_xferGroup && atomic_load_explicit(&s->_xferQueued, memory_order_acquire) > 0 &&
        dispatch_get_specific(&g_xfer_queue_key) != (__bridge void *)s) {
        dispatch_group_wait(s->_xferGroup, DISPATCH_TIME_FOREVER);
    }
    return status;
}

static OSStatus hook_VTDecompressionSessionDecodeFrame(
    VTDecompressionSessionRef session,
    CMSampleBufferRef sampleBuffer,
    VTDecodeFrameFlags decodeFlags,
    void *sourceFrameRefCon,
    VTDecodeInfoFlags *infoFlagsOut) {
    RedNaviVTSession *s = rn_vt_lookup_session(session);
    if (s) {
        return rn_vt_decode_common(s, sampleBuffer, decodeFlags, sourceFrameRefCon, infoFlagsOut, nil);
    }
    return orig_VTDecompressionSessionDecodeFrame
         ? orig_VTDecompressionSessionDecodeFrame(session, sampleBuffer, decodeFlags,
                                                  sourceFrameRefCon, infoFlagsOut)
         : kVTInvalidSessionErr;
}

static OSStatus hook_VTDecompressionSessionDecodeFrameWithOutputHandler(
    VTDecompressionSessionRef session,
    CMSampleBufferRef sampleBuffer,
    VTDecodeFrameFlags decodeFlags,
    VTDecodeInfoFlags *infoFlagsOut,
    VTDecompressionOutputHandler outputHandler) {
    RedNaviVTSession *s = rn_vt_lookup_session(session);
    if (s) {
        return rn_vt_decode_common(s, sampleBuffer, decodeFlags, NULL, infoFlagsOut, outputHandler);
    }
    return orig_VTDecompressionSessionDecodeFrameWithOutputHandler
         ? orig_VTDecompressionSessionDecodeFrameWithOutputHandler(session, sampleBuffer, decodeFlags,
                                                                   infoFlagsOut, outputHandler)
         : kVTInvalidSessionErr;
}

static void hook_VTDecompressionSessionInvalidate(VTDecompressionSessionRef session) {
    RedNaviVTSession *s = rn_vt_lookup_session(session);
    if (s) {
        if (atomic_exchange(&s->_invalidated, 1) == 0 && s->_decodeQueue) {
            if (dispatch_get_specific(&g_xfer_queue_key) == (__bridge void *)s) {
                // Invoked from inside an async output callback on _xferQueue: defer
                // session destruction onto _decodeQueue after all in-flight transfers finish.
                dispatch_group_notify(s->_xferGroup, s->_decodeQueue, ^{
                    if (s->_xferGroup) dispatch_group_wait(s->_xferGroup, DISPATCH_TIME_FOREVER);
                    if (s->_vkSession) {
                        rn_vk_video_session_destroy(s->_vkSession);
                        s->_vkSession = NULL;
                    }
                });
            } else if (dispatch_get_specific(&g_decode_queue_key) == (__bridge void *)s) {
                if (s->_xferGroup) dispatch_group_wait(s->_xferGroup, DISPATCH_TIME_FOREVER);
                if (s->_vkSession) {
                    rn_vk_video_session_destroy(s->_vkSession);
                    s->_vkSession = NULL;
                }
            } else {
                dispatch_sync(s->_decodeQueue, ^{});
                if (s->_xferGroup) dispatch_group_wait(s->_xferGroup, DISPATCH_TIME_FOREVER);
                dispatch_sync(s->_decodeQueue, ^{
                    if (s->_vkSession) {
                        rn_vk_video_session_destroy(s->_vkSession);
                        s->_vkSession = NULL;
                    }
                });
            }
        }
        return;
    }
    if (orig_VTDecompressionSessionInvalidate) orig_VTDecompressionSessionInvalidate(session);
}

static OSStatus hook_VTDecompressionSessionWaitForAsynchronousFrames(VTDecompressionSessionRef session) {
    RedNaviVTSession *s = rn_vt_lookup_session(session);
    if (s) {
        if (dispatch_get_specific(&g_xfer_queue_key) == (__bridge void *)s) return noErr;
        if (s->_decodeQueue && dispatch_get_specific(&g_decode_queue_key) != (__bridge void *)s) {
            dispatch_sync(s->_decodeQueue, ^{});
        }
        if (s->_xferGroup) dispatch_group_wait(s->_xferGroup, DISPATCH_TIME_FOREVER);
        return noErr;
    }
    return orig_VTDecompressionSessionWaitForAsynchronousFrames
         ? orig_VTDecompressionSessionWaitForAsynchronousFrames(session)
         : kVTInvalidSessionErr;
}

static OSStatus hook_VTDecompressionSessionFinishDelayedFrames(VTDecompressionSessionRef session) {
    RedNaviVTSession *s = rn_vt_lookup_session(session);
    if (s) {
        if (atomic_load(&s->_invalidated) || !s->_vkSession) return kVTInvalidSessionErr;
        if (dispatch_get_specific(&g_xfer_queue_key) == (__bridge void *)s) return noErr;
        __block OSStatus status = kVTInvalidSessionErr;
        void (^flushWork)(void) = ^{
            if (!atomic_load(&s->_invalidated) && s->_vkSession) {
                s->_pendingOutputs = [NSMutableArray array];
                status = rn_vk_video_decode_flush(s->_vkSession, NULL, NULL) < 0 ? kVTVideoDecoderBadDataErr : noErr;
                rn_vt_finish_outputs(s);
            }
        };
        if (s->_decodeQueue && dispatch_get_specific(&g_decode_queue_key) != (__bridge void *)s) {
            dispatch_sync(s->_decodeQueue, flushWork);
        } else {
            flushWork();
        }
        if (s->_xferGroup) dispatch_group_wait(s->_xferGroup, DISPATCH_TIME_FOREVER);
        return status;
    }
    return orig_VTDecompressionSessionFinishDelayedFrames
         ? orig_VTDecompressionSessionFinishDelayedFrames(session)
         : kVTInvalidSessionErr;
}

static Boolean hook_VTDecompressionSessionCanAcceptFormatDescription(
    VTDecompressionSessionRef session,
    CMFormatDescriptionRef newFormatDesc) {
    RedNaviVTSession *s = rn_vt_lookup_session(session);
    if (s) {
        return newFormatDesc && CMFormatDescriptionEqual((__bridge CMFormatDescriptionRef)s->_formatDescription,
                                                          newFormatDesc);
    }
    return orig_VTDecompressionSessionCanAcceptFormatDescription
         ? orig_VTDecompressionSessionCanAcceptFormatDescription(session, newFormatDesc)
         : false;
}

static OSStatus hook_VTSessionCopyProperty(VTSessionRef session, CFStringRef propertyKey,
                                           CFAllocatorRef allocator, void *propertyValueOut) {
    RedNaviVTSession *s = rn_vt_lookup_session(session);
    if (s) {
        if (!propertyKey) return paramErr;
        if (CFEqual(propertyKey, kVTDecompressionPropertyKey_UsingHardwareAcceleratedVideoDecoder)) {
            if (propertyValueOut) *(CFTypeRef *)propertyValueOut = CFRetain(kCFBooleanTrue);
            return noErr;
        }
        if (CFEqual(propertyKey, kVTDecompressionPropertyKey_RealTime)) {
            if (propertyValueOut) {
                *(CFTypeRef *)propertyValueOut = CFRetain(s->_realTime ? kCFBooleanTrue : kCFBooleanFalse);
            }
            return noErr;
        }
        if (CFEqual(propertyKey, kVTDecompressionPropertyKey_ThreadCount)) {
            if (propertyValueOut) {
                int one = 1;
                *(CFTypeRef *)propertyValueOut = CFNumberCreate(allocator, kCFNumberIntType, &one);
            }
            return noErr;
        }
        return kVTPropertyNotSupportedErr;
    }
    return orig_VTSessionCopyProperty
         ? orig_VTSessionCopyProperty(session, propertyKey, allocator, propertyValueOut)
         : kVTInvalidSessionErr;
}

static OSStatus hook_VTSessionSetProperty(VTSessionRef session, CFStringRef propertyKey, CFTypeRef propertyValue) {
    RedNaviVTSession *s = rn_vt_lookup_session(session);
    if (s) {
        if (!propertyKey) return paramErr;
        if (CFEqual(propertyKey, kVTDecompressionPropertyKey_RealTime)) {
            if (propertyValue && CFGetTypeID(propertyValue) == CFBooleanGetTypeID()) {
                s->_realTime = CFBooleanGetValue((CFBooleanRef)propertyValue);
            }
            return noErr;
        }
        if (CFEqual(propertyKey, kVTDecompressionPropertyKey_ThreadCount)) {
            return noErr;
        }
        return noErr;
    }
    return orig_VTSessionSetProperty
         ? orig_VTSessionSetProperty(session, propertyKey, propertyValue)
         : kVTInvalidSessionErr;
}

static OSStatus hook_VTSessionCopySupportedPropertyDictionary(
    VTSessionRef session, CFDictionaryRef *supportedPropertyDictionaryOut) {
    RedNaviVTSession *s = rn_vt_lookup_session(session);
    if (s) {
        if (!supportedPropertyDictionaryOut) return paramErr;
        NSDictionary *props = @{
            (__bridge NSString *)kVTDecompressionPropertyKey_UsingHardwareAcceleratedVideoDecoder: @{},
            (__bridge NSString *)kVTDecompressionPropertyKey_RealTime: @{},
            (__bridge NSString *)kVTDecompressionPropertyKey_ThreadCount: @{},
        };
        *supportedPropertyDictionaryOut = (__bridge_retained CFDictionaryRef)props;
        return noErr;
    }
    return orig_VTSessionCopySupportedPropertyDictionary
         ? orig_VTSessionCopySupportedPropertyDictionary(session, supportedPropertyDictionaryOut)
         : kVTInvalidSessionErr;
}

// -----------------------------------------------------------------------------
// Mach-O GOT rebinding across loaded & future non-system images
// -----------------------------------------------------------------------------

typedef struct {
    void *orig_ptr;
    void *hook_ptr;
} rn_got_hook_t;

static rn_got_hook_t g_got_hooks[12];
static size_t g_got_hook_count = 0;
static os_unfair_lock g_got_lock = OS_UNFAIR_LOCK_INIT;

static BOOL rn_should_skip_image(const char *path, const struct mach_header *mh) {
    if (!path || (const void *)mh == g_self_image_hdr) return YES;
    if (strncmp(path, "/System/Library/", 16) == 0) return YES;
    if (strncmp(path, "/usr/lib/", 9) == 0) return YES;
    if (strstr(path, "RedNaviMTLDriver.bundle") != NULL) return YES;
    return NO;
}

static void rn_rebind_image(const struct mach_header *mh, intptr_t slide) {
    if (!mh || mh->magic != MH_MAGIC_64) return;
    const struct mach_header_64 *hdr = (const struct mach_header_64 *)mh;
    const uint8_t *cmd = (const uint8_t *)(hdr + 1);
    const vm_size_t pageSize = (vm_size_t)getpagesize();

    for (uint32_t c = 0; c < hdr->ncmds; c++) {
        const struct load_command *lc = (const struct load_command *)cmd;
        if (lc->cmd == LC_SEGMENT_64) {
            const struct segment_command_64 *seg = (const struct segment_command_64 *)lc;
            if (strcmp(seg->segname, "__DATA_CONST") == 0 || strcmp(seg->segname, "__DATA") == 0) {
                const struct section_64 *secs = (const struct section_64 *)(seg + 1);
                for (uint32_t s = 0; s < seg->nsects; s++) {
                    if (strcmp(secs[s].sectname, "__got") != 0 &&
                        strcmp(secs[s].sectname, "__la_symbol_ptr") != 0 &&
                        strcmp(secs[s].sectname, "__nl_symbol_ptr") != 0) {
                        continue;
                    }
                    void **slots = (void **)(secs[s].addr + slide);
                    size_t count = secs[s].size / sizeof(void *);
                    for (size_t j = 0; j < count; j++) {
                        void *cur = slots[j];
                        for (size_t k = 0; k < g_got_hook_count; k++) {
                            if (cur == g_got_hooks[k].orig_ptr) {
                                mach_vm_address_t page = ((mach_vm_address_t)&slots[j]) & ~((mach_vm_address_t)pageSize - 1);
                                kern_return_t kr = mach_vm_protect(mach_task_self(), page, pageSize, FALSE,
                                                                   VM_PROT_READ | VM_PROT_WRITE | VM_PROT_COPY);
                                if (kr != KERN_SUCCESS) {
                                    kr = mach_vm_protect(mach_task_self(), page, pageSize, FALSE,
                                                         VM_PROT_READ | VM_PROT_WRITE);
                                }
                                if (kr == KERN_SUCCESS) {
                                    slots[j] = g_got_hooks[k].hook_ptr;
                                    if (strcmp(seg->segname, "__DATA_CONST") == 0) {
                                        mach_vm_protect(mach_task_self(), page, pageSize, FALSE, VM_PROT_READ);
                                    }
                                }
                                break;
                            }
                        }
                    }
                }
            }
        }
        cmd += lc->cmdsize;
    }
}

static void rn_dyld_image_added(const struct mach_header *mh, intptr_t slide) {
    if (!atomic_load(&g_vt_bridge_on)) return;
    uint32_t n = _dyld_image_count();
    const char *path = NULL;
    for (uint32_t i = 0; i < n; i++) {
        if (_dyld_get_image_header(i) == mh) {
            path = _dyld_get_image_name(i);
            break;
        }
    }
    if (rn_should_skip_image(path, mh)) return;
    os_unfair_lock_lock(&g_got_lock);
    rn_rebind_image(mh, slide);
    os_unfair_lock_unlock(&g_got_lock);
}

static void rn_install_got_hooks(void) {
    Dl_info selfInfo;
    if (dladdr((const void *)rn_install_got_hooks, &selfInfo)) {
        g_self_image_hdr = selfInfo.dli_fbase;
    }

#define RN_ADD_VT_HOOK(sym)                                                          \
    do {                                                                             \
        void *orig = dlsym(RTLD_DEFAULT, #sym);                                      \
        if (orig && g_got_hook_count < sizeof(g_got_hooks) / sizeof(g_got_hooks[0])) { \
            *(void **)(&orig_##sym) = orig;                                          \
            g_got_hooks[g_got_hook_count++] = (rn_got_hook_t){orig, (void *)hook_##sym}; \
        }                                                                            \
    } while (0)

    RN_ADD_VT_HOOK(VTIsHardwareDecodeSupported);
    RN_ADD_VT_HOOK(VTDecompressionSessionCreate);
    RN_ADD_VT_HOOK(VTDecompressionSessionDecodeFrame);
    RN_ADD_VT_HOOK(VTDecompressionSessionDecodeFrameWithOutputHandler);
    RN_ADD_VT_HOOK(VTDecompressionSessionInvalidate);
    RN_ADD_VT_HOOK(VTDecompressionSessionWaitForAsynchronousFrames);
    RN_ADD_VT_HOOK(VTDecompressionSessionFinishDelayedFrames);
    RN_ADD_VT_HOOK(VTDecompressionSessionCanAcceptFormatDescription);
    RN_ADD_VT_HOOK(VTSessionCopyProperty);
    RN_ADD_VT_HOOK(VTSessionSetProperty);
    RN_ADD_VT_HOOK(VTSessionCopySupportedPropertyDictionary);
#undef RN_ADD_VT_HOOK

    atomic_store(&g_vt_bridge_on, 1);

    os_unfair_lock_lock(&g_got_lock);
    uint32_t count = _dyld_image_count();
    for (uint32_t i = 0; i < count; i++) {
        const struct mach_header *mh = _dyld_get_image_header(i);
        const char *path = _dyld_get_image_name(i);
        if (!rn_should_skip_image(path, mh)) {
            rn_rebind_image(mh, _dyld_get_image_vmaddr_slide(i));
        }
    }
    os_unfair_lock_unlock(&g_got_lock);

    _dyld_register_func_for_add_image(rn_dyld_image_added);
}

// -----------------------------------------------------------------------------
// Public bridge entrypoints
// -----------------------------------------------------------------------------

static void rn_vt_install_hooks_once(void) {
    static dispatch_once_t hooks_once;
    dispatch_once(&hooks_once, ^{
        rn_install_got_hooks();
    });
}

int rn_vt_bridge_install_lazy(uint32_t video_codec_ops, const char *device_name, rn_vt_vk_opener_fn opener) {
    if (rn_vt_bridge_disabled() || !opener) return 0;
    uint32_t mask = rn_vt_codec_mask_from_vk_ops(video_codec_ops);
    if (mask == 0) return 0;

    pthread_mutex_lock(&g_vt_init_lock);
    if (!g_vt_vk_opener) g_vt_vk_opener = opener;
    atomic_store_explicit(&g_vt_probed_codec_mask, mask, memory_order_release);
    pthread_mutex_unlock(&g_vt_init_lock);

    rn_vt_install_hooks_once();

    static dispatch_once_t log_once;
    dispatch_once(&log_once, ^{
        rn_log("rn_vt_bridge: armed lazily on %s (probed_codecs=0x%x, 0 VMIDs until decode)",
               device_name ? device_name : "RedNavi", mask);
    });
    return rn_vt_bridge_active();
}

int rn_vt_bridge_install(rn_vk *vk) {
    if (rn_vt_bridge_disabled() || !vk) return 0;
    if (rn_vt_attach_vk(vk)) {
        rn_vt_install_hooks_once();
    }
    return rn_vt_bridge_active();
}

int rn_vt_bridge_active(void) {
    return atomic_load(&g_vt_bridge_on) && !atomic_load_explicit(&g_vt_ctx_failed, memory_order_acquire);
}
