// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026 Helemen7 and RedNavi contributors
//
// In-process VideoToolbox bridge for RedNavi VCN 4.0 hardware video decode.
// Rebinds public <VideoToolbox/VideoToolbox.h> GOT slots inside allowed
// non-WindowServer processes so browsers and media apps get hardware H.264,
// HEVC, and AV1 decode over the shared RADV VkDevice with zero extra VMIDs.

#import "rn_vt_bridge.h"
#import "rn_vk_video.h"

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
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>

extern void rn_log(const char *fmt, ...);

// -----------------------------------------------------------------------------
// Global bridge state & original VideoToolbox function pointers
// -----------------------------------------------------------------------------

static rn_vk_video_ctx_t *g_vt_vk_ctx = NULL;
static rn_vk_video_caps_t g_vt_caps;
static atomic_int g_vt_bridge_on = 0;
static const void *g_self_image_hdr = NULL;
static int g_decode_queue_key = 0;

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
        };
        NSDictionary *poolAttrs = @{
            (__bridge NSString *)kCVPixelBufferPoolMinimumBufferCountKey: @4,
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
    if (_decodeQueue && dispatch_get_specific(&g_decode_queue_key) != (__bridge void *)self) {
        dispatch_sync(_decodeQueue, ^{
            if (_vkSession) {
                rn_vk_video_session_destroy(_vkSession);
                _vkSession = NULL;
            }
        });
    } else if (_vkSession) {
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
    const void *outputHandler;
} rn_vt_frame_meta_t;

static void rn_vt_deliver(RedNaviVTSession *s,
                          rn_vt_frame_meta_t *meta,
                          OSStatus status,
                          VTDecodeInfoFlags infoFlags,
                          CVImageBufferRef imageBuffer) {
    if (meta->outputHandler) {
        VTDecompressionOutputHandler h = (__bridge VTDecompressionOutputHandler)meta->outputHandler;
        h(status, infoFlags, imageBuffer, meta->pts, meta->duration);
    } else if (s->_cbRecord.decompressionOutputCallback) {
        s->_cbRecord.decompressionOutputCallback(
            s->_cbRecord.decompressionOutputRefCon,
            meta->sourceFrameRefCon,
            status,
            infoFlags,
            imageBuffer,
            meta->pts,
            meta->duration);
    }
}

static void rn_vt_meta_release(void *frame_opaque) {
    rn_vt_frame_meta_t *meta = (rn_vt_frame_meta_t *)frame_opaque;
    if (!meta) return;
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

static void rn_copy_plane_rows(uint8_t *dst, size_t dst_stride,
                               const uint8_t *src, size_t src_stride,
                               size_t row_bytes, uint32_t rows) {
    if (dst_stride == src_stride && dst_stride == row_bytes) {
        memcpy(dst, src, row_bytes * (size_t)rows);
        return;
    }
    for (uint32_t r = 0; r < rows; r++) {
        memcpy(dst + (size_t)r * dst_stride, src + (size_t)r * src_stride, row_bytes);
    }
}

static void rn_vt_emit_frame(void *user_ctx,
                             void *frame_opaque,
                             uint32_t width,
                             uint32_t height,
                             uint32_t bit_depth,
                             const uint8_t *y_plane, size_t y_stride,
                             const uint8_t *uv_plane, size_t uv_stride) {
    (void)user_ctx;
    rn_vt_frame_meta_t *meta = (rn_vt_frame_meta_t *)frame_opaque;
    if (!meta) return;
    RedNaviVTSession *s = meta->session;
    if (!s || atomic_load(&s->_invalidated)) return;

    meta->emitted = YES;
    if (meta->doNotDisplay) {
        rn_vt_deliver(s, meta, noErr, meta->baseInfoFlags | kVTDecodeInfo_FrameDropped, NULL);
        return;
    }

    CVPixelBufferRef pb = [s acquirePixelBufferWidth:width height:height bitDepth:bit_depth];
    if (!pb) {
        rn_vt_deliver(s, meta, kVTAllocationFailedErr, meta->baseInfoFlags, NULL);
        return;
    }

    if (CVPixelBufferLockBaseAddress(pb, 0) != kCVReturnSuccess) {
        CVPixelBufferRelease(pb);
        rn_vt_deliver(s, meta, kVTVideoDecoderBadDataErr, meta->baseInfoFlags, NULL);
        return;
    }

    uint8_t *dst_y = (uint8_t *)CVPixelBufferGetBaseAddressOfPlane(pb, 0);
    size_t dst_y_stride = CVPixelBufferGetBytesPerRowOfPlane(pb, 0);
    uint8_t *dst_uv = (uint8_t *)CVPixelBufferGetBaseAddressOfPlane(pb, 1);
    size_t dst_uv_stride = CVPixelBufferGetBytesPerRowOfPlane(pb, 1);

    size_t bpp = (bit_depth > 8) ? 2u : 1u;
    size_t row_bytes = (size_t)width * bpp;

    if (dst_y && y_plane && dst_y_stride >= row_bytes) {
        rn_copy_plane_rows(dst_y, dst_y_stride, y_plane, y_stride, row_bytes, height);
    }
    if (dst_uv && uv_plane && dst_uv_stride >= row_bytes) {
        rn_copy_plane_rows(dst_uv, dst_uv_stride, uv_plane, uv_stride, row_bytes, (height + 1u) / 2u);
    }
    CVPixelBufferUnlockBaseAddress(pb, 0);

    if (s->_colorAttachments.count > 0) {
        for (NSString *k in s->_colorAttachments) {
            id v = s->_colorAttachments[k];
            if (v) {
                CVBufferSetAttachment(pb, (__bridge CFStringRef)k, (__bridge CFTypeRef)v,
                                      kCVAttachmentMode_ShouldPropagate);
            }
        }
    }

    rn_vt_deliver(s, meta, noErr, meta->baseInfoFlags | kVTDecodeInfo_ImageBufferModifiable, pb);
    CVPixelBufferRelease(pb);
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
        case kCMVideoCodecType_AV1:
            if (out) *out = RN_VDEC_AV1;
            return YES;
        default:
            return NO;
    }
}

static BOOL rn_vt_is_supported_biplanar_fmt(OSType fmt) {
    return fmt == kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange ||
           fmt == kCVPixelFormatType_420YpCbCr8BiPlanarFullRange ||
           fmt == kCVPixelFormatType_420YpCbCr10BiPlanarVideoRange ||
           fmt == kCVPixelFormatType_420YpCbCr10BiPlanarFullRange;
}

static BOOL rn_vt_is_10bit_fmt(OSType fmt) {
    return fmt == kCVPixelFormatType_420YpCbCr10BiPlanarVideoRange ||
           fmt == kCVPixelFormatType_420YpCbCr10BiPlanarFullRange;
}

static BOOL rn_vt_check_dest_attrs(CFDictionaryRef attrs, uint32_t *bitDepthHint, BOOL *fullRangeHint) {
    if (!attrs) return YES;
    NSDictionary *dict = (__bridge NSDictionary *)attrs;
    id pfObj = dict[(__bridge NSString *)kCVPixelBufferPixelFormatTypeKey];
    if (!pfObj) return YES;

    BOOL anySupported = NO;
    BOOL any8Bit = NO;
    BOOL any10Bit = NO;
    BOOL anyFull = NO;

    NSArray *list = [pfObj isKindOfClass:[NSArray class]] ? (NSArray *)pfObj : @[pfObj];
    for (id item in list) {
        if (![item isKindOfClass:[NSNumber class]]) continue;
        OSType fmt = (OSType)[(NSNumber *)item unsignedIntValue];
        if (rn_vt_is_supported_biplanar_fmt(fmt)) {
            anySupported = YES;
            if (rn_vt_is_10bit_fmt(fmt)) any10Bit = YES;
            else any8Bit = YES;
            if (fmt == kCVPixelFormatType_420YpCbCr8BiPlanarFullRange ||
                fmt == kCVPixelFormatType_420YpCbCr10BiPlanarFullRange) {
                anyFull = YES;
            }
        }
    }
    if (!anySupported) return NO;
    if (bitDepthHint && any10Bit && !any8Bit) *bitDepthHint = 10u;
    if (fullRangeHint && anyFull) *fullRangeHint = YES;
    return YES;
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
        if ([fr isKindOfClass:[NSNumber class]] && fr.boolValue) *fullRangeOut = YES;
    }
    return out;
}

// -----------------------------------------------------------------------------
// Hooked public VideoToolbox entry points
// -----------------------------------------------------------------------------

static Boolean hook_VTIsHardwareDecodeSupported(CMVideoCodecType codecType) {
    rn_vk_video_codec_t c;
    if (atomic_load(&g_vt_bridge_on) && rn_vt_map_codec(codecType, &c) &&
        (g_vt_caps.codecs_mask & (1u << c))) {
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
    if (!atomic_load(&g_vt_bridge_on) || !g_vt_vk_ctx || !videoFormatDescription || !decompressionSessionOut) {
        return orig_VTDecompressionSessionCreate
             ? orig_VTDecompressionSessionCreate(allocator, videoFormatDescription, videoDecoderSpecification,
                                                 destinationImageBufferAttributes, outputCallback,
                                                 decompressionSessionOut)
             : kVTCouldNotFindVideoDecoderErr;
    }

    CMVideoCodecType codecType = CMFormatDescriptionGetMediaSubType(videoFormatDescription);
    if (!rn_vt_map_codec(codecType, &rnCodec) || !(g_vt_caps.codecs_mask & (1u << rnCodec))) {
        return orig_VTDecompressionSessionCreate(allocator, videoFormatDescription, videoDecoderSpecification,
                                                 destinationImageBufferAttributes, outputCallback,
                                                 decompressionSessionOut);
    }

    uint32_t bitDepth = 8u;
    BOOL fullRange = NO;
    if (!rn_vt_check_dest_attrs(destinationImageBufferAttributes, &bitDepth, &fullRange)) {
        return orig_VTDecompressionSessionCreate(allocator, videoFormatDescription, videoDecoderSpecification,
                                                 destinationImageBufferAttributes, outputCallback,
                                                 decompressionSessionOut);
    }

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
            if ((hb[17] & 0x07u) > 0) bitDepth = 10u;
        }
    } else if (rnCodec == RN_VDEC_AV1 && extradata.length >= 3) {
        const uint8_t *ab = (const uint8_t *)extradata.bytes;
        if (ab[2] & 0x40u) bitDepth = 10u;
    }

    if (bitDepth > 8u && !g_vt_caps.p010_supported[rnCodec]) {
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
    cfg.extradata = extradata.bytes;
    cfg.extradata_size = extradata.length;

    rn_vk_video_session_t *vkSess = NULL;
    int rc = rn_vk_video_session_create(g_vt_vk_ctx, &cfg, &vkSess);
    if (rc != 0 || !vkSess) {
        rn_log("rn_vt_bridge: session create failed (%d) for 0x%08x %dx%d, falling back",
               rc, (unsigned)codecType, dims.width, dims.height);
        return orig_VTDecompressionSessionCreate(allocator, videoFormatDescription, videoDecoderSpecification,
                                                 destinationImageBufferAttributes, outputCallback,
                                                 decompressionSessionOut);
    }

    RedNaviVTSession *s = [[RedNaviVTSession alloc] init];
    s->_vkSession = vkSess;
    s->_rnCodec = rnCodec;
    s->_codecType = codecType;
    s->_dimensions = dims;
    s->_extradata = extradata;
    s->_bitDepth = bitDepth;
    s->_fullRange = fullRange;
    s->_realTime = YES;
    s->_colorAttachments = rn_vt_extract_color_attachments(videoFormatDescription, &s->_fullRange);
    if (bitDepth > 8u) {
        s->_pixelFormat = s->_fullRange ? kCVPixelFormatType_420YpCbCr10BiPlanarFullRange
                                        : kCVPixelFormatType_420YpCbCr10BiPlanarVideoRange;
    } else {
        s->_pixelFormat = s->_fullRange ? kCVPixelFormatType_420YpCbCr8BiPlanarFullRange
                                        : kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange;
    }
    if (outputCallback) {
        s->_cbRecord = *outputCallback;
    } else {
        memset(&s->_cbRecord, 0, sizeof(s->_cbRecord));
    }
    dispatch_queue_attr_t qattr = dispatch_queue_attr_make_with_qos_class(
        DISPATCH_QUEUE_SERIAL, QOS_CLASS_USER_INTERACTIVE, 0);
    s->_decodeQueue = dispatch_queue_create("org.rednavi.vt.decode", qattr);
    dispatch_queue_set_specific(s->_decodeQueue, &g_decode_queue_key, (__bridge void *)s, NULL);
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
    int64_t ptsUs = CMTIME_IS_NUMERIC(pts) ? (int64_t)(CMTimeGetSeconds(pts) * 1e6) : 0;

    BOOL async = (decodeFlags & kVTDecodeFrame_EnableAsynchronousDecompression) != 0;
    BOOL doNotOutput = (decodeFlags & kVTDecodeFrame_DoNotOutputFrame) != 0;
    VTDecodeInfoFlags baseFlags = async ? kVTDecodeInfo_Asynchronous : 0;
    if (infoFlagsOut) *infoFlagsOut = baseFlags;

    rn_vt_frame_meta_t *meta = (rn_vt_frame_meta_t *)calloc(1, sizeof(*meta));
    if (!meta) return memFullErr;
    meta->session = s;
    meta->pts = pts;
    meta->duration = dur;
    meta->sourceFrameRefCon = sourceFrameRefCon;
    meta->baseInfoFlags = baseFlags;
    meta->doNotDisplay = doNotOutput;
    meta->emitted = NO;
    meta->outputHandler = outputHandler ? _Block_copy((__bridge const void *)outputHandler) : NULL;

    void (^work)(void) = ^{
        if (atomic_load(&s->_invalidated) || !s->_vkSession) {
            rn_vt_meta_release(meta);
            return;
        }
        NSMutableData *pktData = [NSMutableData dataWithLength:totalLen];
        if (!pktData || CMBlockBufferCopyDataBytes(blockBuf, 0, totalLen, pktData.mutableBytes) != kCMBlockBufferNoErr) {
            meta->emitted = YES;
            rn_vt_deliver(s, meta, kVTVideoDecoderBadDataErr, meta->baseInfoFlags, NULL);
            rn_vt_meta_release(meta);
            return;
        }
        int rc = rn_vk_video_decode_submit(s->_vkSession,
                                           pktData.bytes, pktData.length,
                                           isSync, ptsUs,
                                           meta, rn_vt_meta_release,
                                           rn_vt_emit_frame, NULL);
        if (rc < 0 && !meta->emitted && !atomic_load(&s->_invalidated)) {
            // If decode_submit already invoked rn_vt_meta_release on immediate failure, meta is freed;
            // only errors after packet submission without release happen inside avcodec_send_packet.
            // Note: rn_vk_video_decode_submit passes ownership of meta to pkt->opaque_ref and unrefs
            // pkt before returning, so meta->emitted has already been checked or meta freed.
        }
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
    return noErr;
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
            if (dispatch_get_specific(&g_decode_queue_key) == (__bridge void *)s) {
                if (s->_vkSession) {
                    rn_vk_video_session_destroy(s->_vkSession);
                    s->_vkSession = NULL;
                }
            } else {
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
        if (s->_decodeQueue && dispatch_get_specific(&g_decode_queue_key) != (__bridge void *)s) {
            dispatch_sync(s->_decodeQueue, ^{});
        }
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
        void (^flushWork)(void) = ^{
            if (!atomic_load(&s->_invalidated) && s->_vkSession) {
                rn_vk_video_decode_flush(s->_vkSession, rn_vt_emit_frame, NULL);
            }
        };
        if (s->_decodeQueue && dispatch_get_specific(&g_decode_queue_key) != (__bridge void *)s) {
            dispatch_sync(s->_decodeQueue, flushWork);
        } else {
            flushWork();
        }
        return noErr;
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
        if (!newFormatDesc) return false;
        if (CMFormatDescriptionGetMediaSubType(newFormatDesc) != s->_codecType) return false;
        CMVideoDimensions d = CMVideoFormatDescriptionGetDimensions(newFormatDesc);
        return d.width == s->_dimensions.width && d.height == s->_dimensions.height;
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
// Public bridge entrypoint
// -----------------------------------------------------------------------------

int rn_vt_bridge_install(rn_vk *vk) {
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        const char *prog = getprogname();
        if (prog && strcmp(prog, "WindowServer") == 0) return;
        if (getenv("RN_VIDEO_DISABLE") || getenv("RN_VT_BRIDGE_DISABLE")) return;
        if (!vk) return;

        rn_vk_video_device_info vinfo;
        if (!rn_vk_get_video_device_info(vk, &vinfo)) {
            rn_log("rn_vt_bridge: shared rn_vk has no Vulkan Video queue");
            return;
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
            return;
        }

        g_vt_vk_ctx = vctx;
        g_vt_caps = caps;
        rn_install_got_hooks();
        rn_log("rn_vt_bridge: active on %s (codecs=0x%x qf_tx=%u qf_dec=%u zero extra VMIDs)",
               caps.device_name, caps.codecs_mask, caps.transfer_queue_family, caps.video_queue_family);
    });
    return atomic_load(&g_vt_bridge_on);
}

int rn_vt_bridge_active(void) {
    return atomic_load(&g_vt_bridge_on);
}
