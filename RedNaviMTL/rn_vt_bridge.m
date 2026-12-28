// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026 Helemen7 and RedNavi contributors
//
// In-process VideoToolbox bridge for RedNavi VCN 4.0 hardware video decode.
// Rebinds public <VideoToolbox/VideoToolbox.h> GOT slots inside allowed
// non-WindowServer processes so browsers and media apps get hardware H.264,
// HEVC, and AV1 decode over the shared RADV VkDevice with zero extra VMIDs.

#import "rn_cv_video.h"
#ifdef RN_VT_DECODE_ONLY
#import "rn_vt_standalone.h"
#import "rn_video_client.h"
#import <os/log.h>
#else
#import "rn_vt_bridge.h"
#import "rn_vk_video_encode.h"
#endif

#import <CoreMedia/CoreMedia.h>
#import <CoreVideo/CoreVideo.h>
#import <Foundation/Foundation.h>
#import <VideoToolbox/VideoToolbox.h>

#include <dlfcn.h>
#include <errno.h>
#include <mach-o/dyld.h>
#include <mach-o/loader.h>
#include <mach-o/nlist.h>
#include <mach/mach.h>
#include <mach/mach_vm.h>
#include <os/lock.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>
#include <vulkan/vulkan.h>

#ifdef RN_VT_DECODE_ONLY
#define rn_log(fmt, ...) os_log(OS_LOG_DEFAULT, fmt, ##__VA_ARGS__)
#else
extern void rn_log(const char *fmt, ...);
#endif

// -----------------------------------------------------------------------------
// VideoToolbox decoder plug-in interface
// -----------------------------------------------------------------------------
// VideoToolbox exports the functions a decoder plug-in uses (CMDerivedObjectCreate, VTDecoderSession*) but ships no
// header for them. These declarations follow the layout VideoToolbox reads on macOS x86_64: the class version is 32
// bits and the class tables are packed to 4 bytes, so every function pointer after the version sits at offset 4 + 8n.
// VideoToolbox calls finishDelayedFrames only from version 2 of the decoder class on (seen in
// VTDecompressionSessionFinishDelayedFrames on macOS 26), and forwards a session property to copyProperty only when
// copySupportedPropertyDictionary lists it.
typedef struct OpaqueCMBaseObject *RNCMBaseObjectRef;
typedef struct OpaqueCMBaseClass *RNCMBaseClassID;
typedef struct OpaqueVTVideoDecoder *RNVTVideoDecoderRef;
typedef struct OpaqueVTVideoDecoderSession *RNVTVideoDecoderSession;
typedef struct OpaqueVTVideoDecoderFrame *RNVTVideoDecoderFrame;

#pragma pack(push, 4)
typedef struct {
    uint32_t version;
    size_t derivedStorageSize;
    Boolean (*equal)(RNCMBaseObjectRef, RNCMBaseObjectRef);
    OSStatus (*invalidate)(RNCMBaseObjectRef);
    void (*finalize)(RNCMBaseObjectRef);
    CFStringRef (*copyDebugDescription)(RNCMBaseObjectRef);
    OSStatus (*copyProperty)(RNCMBaseObjectRef, CFStringRef, CFAllocatorRef, void *);
    OSStatus (*setProperty)(RNCMBaseObjectRef, CFStringRef, CFTypeRef);
    OSStatus (*notificationBarrier)(RNCMBaseObjectRef);
    const void *protocolTable;
} RNCMBaseClass;

typedef struct {
    uint32_t version;
    OSStatus (*startSession)(RNVTVideoDecoderRef, RNVTVideoDecoderSession, CMVideoFormatDescriptionRef);
    OSStatus (*decodeFrame)(RNVTVideoDecoderRef, RNVTVideoDecoderFrame, CMSampleBufferRef, VTDecodeFrameFlags,
                            VTDecodeInfoFlags *);
    OSStatus (*copySupportedPropertyDictionary)(RNVTVideoDecoderRef, CFDictionaryRef *);
    OSStatus (*setProperties)(RNVTVideoDecoderRef, CFDictionaryRef);
    OSStatus (*copySerializableProperties)(RNVTVideoDecoderRef, CFAllocatorRef, CFDictionaryRef *);
    Boolean (*canAcceptFormatDescription)(RNVTVideoDecoderRef, CMFormatDescriptionRef);
    OSStatus (*finishDelayedFrames)(RNVTVideoDecoderRef);
    void *tileEntryPoints[3];
} RNVTVideoDecoderClass;
// A class table is defined behind 4 bytes of padding in an 8-byte aligned object, so that its function pointers
// (at offsets 4 + 8n of the table) are 8-byte aligned and dyld can rebase them.
typedef struct {
    uint32_t pad;
    RNCMBaseClass table;
} RNCMBaseClassStorage;

typedef struct {
    uint32_t pad;
    RNVTVideoDecoderClass table;
} RNVTVideoDecoderClassStorage;
#pragma pack(pop)

_Static_assert(offsetof(RNCMBaseClass, derivedStorageSize) == 4 && offsetof(RNCMBaseClass, copyProperty) == 44,
               "CMBaseClass layout of macOS x86_64");
_Static_assert(offsetof(RNVTVideoDecoderClass, canAcceptFormatDescription) == 44 &&
               offsetof(RNVTVideoDecoderClass, finishDelayedFrames) == 52,
               "VTVideoDecoderClass layout of macOS x86_64");

typedef struct {
    const void *reserved;
    const RNCMBaseClass *baseClass;
} RNCMBaseVTable;

typedef struct {
    RNCMBaseVTable base;
    const RNVTVideoDecoderClass *videoDecoderClass;
} RNVTVideoDecoderVTable;

extern RNCMBaseClassID VTVideoDecoderGetClassID(void);
extern OSStatus CMDerivedObjectCreate(CFAllocatorRef, const RNCMBaseVTable *, RNCMBaseClassID, RNCMBaseObjectRef *);
extern void *CMBaseObjectGetDerivedStorage(RNCMBaseObjectRef);
extern OSStatus VTDecoderSessionEmitDecodedFrame(RNVTVideoDecoderSession, RNVTVideoDecoderFrame, OSStatus,
                                                 VTDecodeInfoFlags, CVImageBufferRef);
extern OSStatus VTDecoderSessionSetPixelBufferAttributes(RNVTVideoDecoderSession, CFDictionaryRef);
extern CVPixelBufferPoolRef VTDecoderSessionGetPixelBufferPool(RNVTVideoDecoderSession);
extern CFDictionaryRef VTDecoderSessionGetDestinationPixelBufferAttributes(RNVTVideoDecoderSession);

// -----------------------------------------------------------------------------
// Global bridge state & original VideoToolbox function pointers
// -----------------------------------------------------------------------------

static rn_vk_video_ctx_t *g_vt_vk_ctx = NULL;
static rn_vk_video_caps_t g_vt_caps;
static int g_decode_queue_key = 0;
static int g_xfer_queue_key = 0;

#ifndef RN_VT_DECODE_ONLY
static rn_vk_venc_ctx_t *g_vt_venc_ctx = NULL;
static rn_vk_venc_caps_t g_vt_venc_caps;
static atomic_int g_vt_bridge_on = 0;
static pthread_mutex_t g_vt_init_lock = PTHREAD_MUTEX_INITIALIZER;
static atomic_int g_vt_ctx_ready = 0;
static atomic_int g_vt_ctx_failed = 0;
static atomic_uint g_vt_probed_codec_mask = 0;
static atomic_uint g_vt_probed_enc_codec_mask = 0;
static rn_vt_vk_opener_fn g_vt_vk_opener = NULL;
static const void *g_self_image_hdr = NULL;
static int g_encode_queue_key = 0;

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
typedef OSStatus (*pfn_VTSessionSetProperties)(VTSessionRef, CFDictionaryRef);
typedef OSStatus (*pfn_VTSessionCopySupportedPropertyDictionary)(VTSessionRef, CFDictionaryRef *);
typedef OSStatus (*pfn_VTCompressionSessionCreate)(
    CFAllocatorRef, int32_t, int32_t, CMVideoCodecType, CFDictionaryRef, CFDictionaryRef,
    CFAllocatorRef, VTCompressionOutputCallback, void *, VTCompressionSessionRef *);
typedef CVPixelBufferPoolRef (*pfn_VTCompressionSessionGetPixelBufferPool)(VTCompressionSessionRef);
typedef OSStatus (*pfn_VTCompressionSessionPrepareToEncodeFrames)(VTCompressionSessionRef);
typedef OSStatus (*pfn_VTCompressionSessionEncodeFrame)(
    VTCompressionSessionRef, CVImageBufferRef, CMTime, CMTime, CFDictionaryRef, void *, VTEncodeInfoFlags *);
typedef OSStatus (*pfn_VTCompressionSessionEncodeFrameWithOutputHandler)(
    VTCompressionSessionRef, CVImageBufferRef, CMTime, CMTime, CFDictionaryRef, VTEncodeInfoFlags *,
    VTCompressionOutputHandler);
typedef OSStatus (*pfn_VTCompressionSessionCompleteFrames)(VTCompressionSessionRef, CMTime);
typedef void (*pfn_VTCompressionSessionInvalidate)(VTCompressionSessionRef);
typedef OSStatus (*pfn_VTCopyVideoEncoderList)(CFDictionaryRef, CFArrayRef *);
typedef OSStatus (*pfn_VTCopySupportedPropertyDictionaryForEncoder)(
    int32_t, int32_t, CMVideoCodecType, CFDictionaryRef, CFStringRef *, CFDictionaryRef *);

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
static pfn_VTSessionSetProperties orig_VTSessionSetProperties;
static pfn_VTSessionCopySupportedPropertyDictionary orig_VTSessionCopySupportedPropertyDictionary;
static pfn_VTCompressionSessionCreate orig_VTCompressionSessionCreate;
static pfn_VTCompressionSessionGetPixelBufferPool orig_VTCompressionSessionGetPixelBufferPool;
static pfn_VTCompressionSessionPrepareToEncodeFrames orig_VTCompressionSessionPrepareToEncodeFrames;
static pfn_VTCompressionSessionEncodeFrame orig_VTCompressionSessionEncodeFrame;
static pfn_VTCompressionSessionEncodeFrameWithOutputHandler orig_VTCompressionSessionEncodeFrameWithOutputHandler;
static pfn_VTCompressionSessionCompleteFrames orig_VTCompressionSessionCompleteFrames;
static pfn_VTCompressionSessionInvalidate orig_VTCompressionSessionInvalidate;
static pfn_VTCopyVideoEncoderList orig_VTCopyVideoEncoderList;
static pfn_VTCopySupportedPropertyDictionaryForEncoder orig_VTCopySupportedPropertyDictionaryForEncoder;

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
#endif

// A sample the decoder has seen since the last sync sample. A flush resets the backend's references, and the
// next non-sync sample can only be decoded after these have been decoded again.
@interface RNVTRetainedSample : NSObject {
@public
    NSData  *data;
    int64_t  pts;
    int64_t  dts;
    BOOL     sync;
}
@end

@implementation RNVTRetainedSample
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
    atomic_int             _undelivered;       // frames handed to the backend whose output has not been emitted yet
    void                  *_vtDecoderSession;   // the VTVideoDecoderSession of an instance VideoToolbox created, NULL for a hooked session
    uint32_t               _vtPoolW;
    uint32_t               _vtPoolH;
    uint32_t               _vtPoolBitDepth;
    BOOL                   _vtPoolUnusable;
    NSMutableArray<RNVTRetainedSample *> *_sinceSync;
    size_t                 _sinceSyncBytes;
    BOOL                   _sinceSyncLost;      // more than the limit: a reset backend waits for the next sync sample
    BOOL                   _needsReplay;        // a flush reset the backend; _sinceSync goes in again before a non-sync sample
    uint8_t                _nalLengthSize;
    uint64_t               _drainGeneration;    // accessed only on _decodeQueue
}
@end

#ifndef RN_VT_DECODE_ONLY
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
#endif

static OSType rn_vt_pixel_format(uint32_t depth, BOOL full);

static NSDictionary *rn_vt_output_attributes(uint32_t w, uint32_t h, uint32_t bd, BOOL fullRange) {
    return @{
        (__bridge NSString *)kCVPixelBufferPixelFormatTypeKey: @(rn_vt_pixel_format(bd > 8 ? 10u : 8u, fullRange)),
        (__bridge NSString *)kCVPixelBufferWidthKey: @(w),
        (__bridge NSString *)kCVPixelBufferHeightKey: @(h),
        (__bridge NSString *)kCVPixelBufferIOSurfacePropertiesKey: @{},
        (__bridge NSString *)kCVPixelBufferMetalCompatibilityKey: @YES,
        (__bridge NSString *)kCVPixelBufferExtendedPixelsBottomKey: @(rn_cv_video_padding_rows(w, bd)),
    };
}

@implementation RedNaviVTSession

// An instance that VideoToolbox created takes its buffers from the pool of its decoder session, as the system
// decoders do, so that VideoToolbox (and the client of VTDecoderXPCService) tracks the buffers it hands on. The
// session joins these attributes with the client's; a buffer that does not keep the planes the transfer writes
// sends the session back to its own pool.
- (CVPixelBufferRef)acquireSessionPixelBufferWidth:(uint32_t)w height:(uint32_t)h bitDepth:(uint32_t)bd {
    if (_vtPoolUnusable) return NULL;
    if (_vtPoolW != w || _vtPoolH != h || _vtPoolBitDepth != bd) {
        if (VTDecoderSessionSetPixelBufferAttributes((RNVTVideoDecoderSession)_vtDecoderSession,
                (__bridge CFDictionaryRef)rn_vt_output_attributes(w, h, bd, _fullRange)) != noErr) {
            _vtPoolUnusable = YES;
            return NULL;
        }
        _vtPoolW = w;
        _vtPoolH = h;
        _vtPoolBitDepth = bd;
    }
    CVPixelBufferPoolRef pool = VTDecoderSessionGetPixelBufferPool((RNVTVideoDecoderSession)_vtDecoderSession);
    CVPixelBufferRef pb = NULL;
    if (!pool || CVPixelBufferPoolCreatePixelBuffer(kCFAllocatorDefault, pool, &pb) != kCVReturnSuccess || !pb)
        return NULL;
    if (CVPixelBufferGetPixelFormatType(pb) != rn_vt_pixel_format(bd > 8 ? 10u : 8u, _fullRange) ||
        CVPixelBufferGetWidth(pb) != w || CVPixelBufferGetHeight(pb) != h || !CVPixelBufferGetIOSurface(pb)) {
        CVPixelBufferRelease(pb);
        _vtPoolUnusable = YES;
        rn_log("rn_vt_bridge: decoder session pool does not give %ux%u %u-bit IOSurface buffers, using own pool", w, h, bd);
        return NULL;
    }
    return pb;
}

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
    if (_vtDecoderSession) {
        CVPixelBufferRef pb = [self acquireSessionPixelBufferWidth:w height:h bitDepth:bd];
        if (pb) return pb;
    }
    if (!_pbPool || _poolW != w || _poolH != h || _poolBitDepth != bd) {
        [self destroyPool];
        const OSType fmt = rn_vt_pixel_format(bd > 8 ? 10u : 8u, _fullRange);
        NSDictionary *pbAttrs = rn_vt_output_attributes(w, h, bd, _fullRange);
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
#ifndef RN_VT_DECODE_ONLY
    rn_vt_unregister_ptr((uintptr_t)(__bridge void *)self);
#endif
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

static void rn_vt_meta_emitted(rn_vt_frame_meta_t *meta) {
    if (meta->emitted) return;
    meta->emitted = YES;
    if (meta->session) atomic_fetch_sub_explicit(&meta->session->_undelivered, 1, memory_order_acq_rel);
}

static void rn_vt_meta_release(void *frame_opaque) {
    rn_vt_frame_meta_t *meta = (rn_vt_frame_meta_t *)frame_opaque;
    if (!meta || atomic_fetch_sub(&meta->refs, 1) != 1) return;
    RedNaviVTSession *s = meta->session;
    if (!meta->emitted) {
        if (s && !atomic_load(&s->_invalidated))
            rn_vt_deliver(s, meta, noErr, meta->baseInfoFlags | kVTDecodeInfo_FrameDropped, NULL);
        rn_vt_meta_emitted(meta);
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

    rn_vt_meta_emitted(meta);
    if (meta->doNotDisplay) {
        rn_vt_deliver(s, meta, noErr, meta->baseInfoFlags | kVTDecodeInfo_FrameDropped, NULL);
        return 0;
    }

    // Crop coded-block padding (e.g. VCN4 AV1 1920x1088 -> 1920x1080) to the container display size.
    if (s->_dimensions.width > 0 && (uint32_t)s->_dimensions.width < width)
        width = (uint32_t)s->_dimensions.width;
    if (s->_dimensions.height > 0 && (uint32_t)s->_dimensions.height < height)
        height = (uint32_t)s->_dimensions.height;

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

// Choose a bi-planar 4:2:0 output pixel format matching both the decoded bit depth and
// destinationImageBufferAttributes. Video-range and full-range NV12 ('420v'/'420f') and
// P010 ('x420'/'xf20') share identical plane layouts; preferring the stream's range and
// falling back to the alternate range of the same bit depth lets apps like StarDesk
// (which request '420v' for 8-bit and 'xf20' for 10-bit) stay on hardware VCN decode.
static BOOL rn_vt_select_decode_pixel_format(CFDictionaryRef attrs, uint32_t bitDepth,
                                             BOOL streamFullRange, OSType *fmtOut,
                                             BOOL *fullRangeOut) {
    OSType primary = rn_vt_pixel_format(bitDepth, streamFullRange);
    if (rn_vt_accepts_pixel_format(attrs, primary)) {
        if (fmtOut) *fmtOut = primary;
        if (fullRangeOut) *fullRangeOut = streamFullRange;
        return YES;
    }
    OSType alt = rn_vt_pixel_format(bitDepth, !streamFullRange);
    if (rn_vt_accepts_pixel_format(attrs, alt)) {
        if (fmtOut) *fmtOut = alt;
        if (fullRangeOut) *fullRangeOut = !streamFullRange;
        return YES;
    }
    return NO;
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
        hdr[13] = 0xf0u;
        hdr[15] = 0xfcu;
        hdr[16] = 0xfdu; // 4:2:0
        hdr[17] = 0xf8u; // 8-bit default
        hdr[18] = 0xf8u;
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

#ifndef RN_VT_DECODE_ONLY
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

uint32_t rn_vt_encode_codec_mask_from_vk_ops(uint32_t video_codec_ops) {
    uint32_t mask = 0;
    if (video_codec_ops & VK_VIDEO_CODEC_OPERATION_ENCODE_H264_BIT_KHR) mask |= RN_VENC_MASK_H264;
    if (video_codec_ops & VK_VIDEO_CODEC_OPERATION_ENCODE_H265_BIT_KHR) mask |= RN_VENC_MASK_HEVC;
    if (video_codec_ops & VK_VIDEO_CODEC_OPERATION_ENCODE_AV1_BIT_KHR)  mask |= RN_VENC_MASK_AV1;
    return mask;
}

static BOOL rn_vt_bridge_disabled(void) {
    return !rn_vk_video_client_allowed() || getenv("RN_VT_BRIDGE_DISABLE") != NULL;
}

static BOOL rn_vt_encode_disabled(void) {
    if (rn_vt_bridge_disabled() || getenv("RN_VT_ENCODE_DISABLE") != NULL) return YES;
    const char *en = getenv("RN_VT_ENCODE_ENABLE");
    if (en && strcmp(en, "0") == 0) return YES;
    return NO;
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
    shared.encode_queue_family = vinfo.encode_queue_family;
    shared.video_codec_ops = vinfo.video_codec_ops;
    shared.enabled_dev_extensions = vinfo.enabled_dev_extensions;
    shared.enabled_dev_extension_count = vinfo.enabled_dev_extension_count;
    shared.device_features2 = vinfo.device_features2;
    shared.bridge_caps = vinfo.bridge_caps;
    shared.bridge_shared_surface_v2 = vinfo.bridge_shared_surface_v2;
    shared.bridge_read_only_host_import = vinfo.bridge_read_only_host_import;

    if (vinfo.decode_queue_family >= 0) {
        rn_vk_video_caps_t caps;
        memset(&caps, 0, sizeof(caps));
        rn_vk_video_ctx_t *vctx = rn_vk_video_open_shared(&shared, rn_vk_dir(), &caps);
        if (vctx && caps.has_video_queue && caps.codecs_mask != 0) {
            g_vt_caps = caps;
            g_vt_vk_ctx = vctx;
        } else {
            rn_log("rn_vt_bridge: decode open_shared unavailable (%s)", caps.status_reason);
            if (vctx) rn_vk_video_close(vctx);
        }
    }

    if (vinfo.encode_queue_family >= 0 && !rn_vt_encode_disabled()) {
        rn_vk_venc_caps_t ecaps;
        memset(&ecaps, 0, sizeof(ecaps));
        rn_vk_venc_ctx_t *ectx = rn_vk_venc_open_shared(&shared, &ecaps);
        if (ectx && ecaps.has_encode_queue && ecaps.codecs_mask != 0) {
            g_vt_venc_caps = ecaps;
            g_vt_venc_ctx = ectx;
            rn_log("rn_vt_bridge: hardware encode ready (codecs=0x%x qf_enc=%u)",
                   ecaps.codecs_mask, ecaps.encode_queue_family);
        } else {
            rn_log("rn_vt_bridge: encode open_shared unavailable (%s)", ecaps.status_reason);
            if (ectx) rn_vk_venc_close(ectx);
        }
    }

    if (!g_vt_vk_ctx && !g_vt_venc_ctx) {
        atomic_store_explicit(&g_vt_ctx_failed, 1, memory_order_release);
        pthread_mutex_unlock(&g_vt_init_lock);
        return 0;
    }

    atomic_store_explicit(&g_vt_ctx_ready, 1, memory_order_release);
    rn_log("rn_vt_bridge: active on %s (dec=0x%x qf_dec=%d enc=0x%x qf_enc=%d qf_tx=%d zero extra VMIDs)",
           g_vt_caps.device_name[0] ? g_vt_caps.device_name : rn_vk_device_name(vk),
           g_vt_caps.codecs_mask, vinfo.decode_queue_family,
           g_vt_venc_caps.codecs_mask, vinfo.encode_queue_family, vinfo.tx_queue_family);
    pthread_mutex_unlock(&g_vt_init_lock);
    return 1;
}

static int rn_vt_ensure_attached(void) {
    if (atomic_load_explicit(&g_vt_ctx_ready, memory_order_acquire)) return 1;
    if (atomic_load_explicit(&g_vt_ctx_failed, memory_order_acquire)) return 0;

    pthread_mutex_lock(&g_vt_init_lock);
    rn_vt_vk_opener_fn opener = g_vt_vk_opener;
    pthread_mutex_unlock(&g_vt_init_lock);

    // Call opener() outside g_vt_init_lock: rn_vk_shared() may re-arm lazy hooks
    // under g_vt_init_lock, after which we attach Vulkan video decode/encode once.
    rn_vk *vk = opener ? opener() : NULL;
    if (atomic_load_explicit(&g_vt_ctx_ready, memory_order_acquire)) return 1;
    if (!vk) {
        atomic_store_explicit(&g_vt_ctx_failed, 1, memory_order_release);
        return 0;
    }
    return rn_vt_attach_vk(vk);
}

static rn_vk_video_ctx_t *rn_vt_ensure_ctx(void) {
    return rn_vt_ensure_attached() ? g_vt_vk_ctx : NULL;
}

static rn_vk_venc_ctx_t *rn_vt_ensure_enc_ctx(void) {
    return rn_vt_ensure_attached() ? g_vt_venc_ctx : NULL;
}

static uint32_t rn_vt_current_codec_mask(void) {
    if (atomic_load_explicit(&g_vt_ctx_ready, memory_order_acquire)) return g_vt_caps.codecs_mask;
    if (atomic_load_explicit(&g_vt_ctx_failed, memory_order_acquire)) return 0;
    return atomic_load_explicit(&g_vt_probed_codec_mask, memory_order_acquire);
}

static uint32_t rn_vt_current_enc_codec_mask(void) {
    if (rn_vt_encode_disabled()) return 0;
    if (atomic_load_explicit(&g_vt_ctx_ready, memory_order_acquire)) return g_vt_venc_caps.codecs_mask;
    if (atomic_load_explicit(&g_vt_ctx_failed, memory_order_acquire)) return 0;
    return atomic_load_explicit(&g_vt_probed_enc_codec_mask, memory_order_acquire);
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
#else
// The standalone decoder has its own Vulkan Video device. It never
// creates a Metal device or interposes on any VideoToolbox calls.
static BOOL rn_vt_bridge_disabled(void) {
    const char *prog = getprogname();
    return !rn_video_client_allowed_by_name(prog) || getenv("RN_VIDEO_DISABLE") ||
           getenv("RN_VT_BRIDGE_DISABLE") || access("/Users/Shared/rednavi-off", F_OK) == 0;
}

static rn_vk_video_ctx_t *rn_vt_ensure_ctx(void) { return g_vt_vk_ctx; }
static uint32_t rn_vt_current_codec_mask(void) { return g_vt_caps.codecs_mask; }
#endif

// A hardware VCN session for the format, or nil when VCN cannot decode it and a software decoder has to.
// anyDestination: the decoder session of VideoToolbox converts its decoder's output to what the client asked
// for, so an instance VideoToolbox created does not have to match the destination attributes itself.
static RedNaviVTSession *rn_vt_session_new(CMVideoFormatDescriptionRef videoFormatDescription,
                                           CFDictionaryRef destinationImageBufferAttributes,
                                           BOOL anyDestination) {
    rn_vk_video_codec_t rnCodec;
    CMVideoCodecType codecType = CMFormatDescriptionGetMediaSubType(videoFormatDescription);
    if (!rn_vt_map_codec(codecType, &rnCodec) || !(rn_vt_current_codec_mask() & (1u << rnCodec))) {
        return nil;
    }

    rn_vk_video_ctx_t *vctx = rn_vt_ensure_ctx();
    if (!vctx || !(g_vt_caps.codecs_mask & (1u << rnCodec))) {
        return nil;
    }

    uint32_t bitDepth = 8u;
    BOOL fullRange = NO;
    CMVideoDimensions dims = CMVideoFormatDescriptionGetDimensions(videoFormatDescription);
    if (dims.width <= 0 || dims.height <= 0 ||
        (uint32_t)dims.width > g_vt_caps.max_width[rnCodec] ||
        (uint32_t)dims.height > g_vt_caps.max_height[rnCodec]) {
        return nil;
    }

    NSData *extradata = rn_vt_extract_extradata(videoFormatDescription, codecType);
    uint8_t nalLen = (rnCodec == RN_VDEC_H264 || rnCodec == RN_VDEC_HEVC) ? 4u : 0u;
    BOOL chroma420 = YES;
    if (extradata.length > 0 && (rnCodec == RN_VDEC_H264 || rnCodec == RN_VDEC_HEVC)) {
        rn_vk_video_extradata_info_t info;
        if (rn_vk_video_parse_extradata(rnCodec, extradata.bytes, extradata.length, NULL, 0, &info) == 0 &&
            info.nal_length_size >= 1 && info.nal_length_size <= 4) {
            nalLen = info.nal_length_size;
        }
        if (rnCodec == RN_VDEC_H264 && extradata.length >= 2) {
            const uint8_t profileIdc = ((const uint8_t *)extradata.bytes)[1];
            // VCN 4.0 H.264 decode is 8-bit 4:2:0 only; fall back for High10/4:2:2/4:4:4.
            if (profileIdc == 110u || profileIdc == 122u || profileIdc == 244u || profileIdc == 44u) {
                chroma420 = NO;
            }
        }
        if (rnCodec == RN_VDEC_HEVC && extradata.length >= 19) {
            const uint8_t *hb = (const uint8_t *)extradata.bytes;
            const uint8_t chromaFmt = hb[16] & 0x03u;
            if (chromaFmt == 2u || chromaFmt == 3u) chroma420 = NO; // 4:2:2 / 4:4:4 not supported on VCN4
            const uint8_t bdLuma = 8u + (hb[17] & 0x07u);
            const uint8_t bdChroma = 8u + (hb[18] & 0x07u);
            bitDepth = (bdLuma >= bdChroma) ? bdLuma : bdChroma;
        }
    } else if (rnCodec == RN_VDEC_AV1 && extradata.length >= 3) {
        const uint8_t *ab = (const uint8_t *)extradata.bytes;
        if (ab[2] & 0x40u) bitDepth = (ab[2] & 0x20u) ? 12u : 10u;
        // subsampling_x (bit 3) and subsampling_y (bit 2) are both 1 for 4:2:0.
        if ((ab[2] & 0x0cu) != 0x0cu) chroma420 = NO;
    } else if (rnCodec == RN_VDEC_VP9 && extradata.length >= 12) {
        const uint8_t *vp = extradata.bytes;
        if (vp[0] == 1) {
            bitDepth = vp[6] >> 4;
            fullRange = !!(vp[6] & 1u);
        }
    }

    // If HEVC extradata had default 8-bit header (e.g. synthesized from raw param sets)
    // but the caller explicitly asks for 10-bit P010 output, honor 10-bit.
    if (rnCodec == RN_VDEC_HEVC && bitDepth == 8u && destinationImageBufferAttributes &&
        !rn_vt_accepts_pixel_format(destinationImageBufferAttributes, kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange) &&
        !rn_vt_accepts_pixel_format(destinationImageBufferAttributes, kCVPixelFormatType_420YpCbCr8BiPlanarFullRange) &&
        (rn_vt_accepts_pixel_format(destinationImageBufferAttributes, kCVPixelFormatType_420YpCbCr10BiPlanarVideoRange) ||
         rn_vt_accepts_pixel_format(destinationImageBufferAttributes, kCVPixelFormatType_420YpCbCr10BiPlanarFullRange))) {
        bitDepth = 10u;
    }

    NSDictionary *colors = rn_vt_extract_color_attachments(videoFormatDescription, &fullRange);
    OSType pixelFormat = 0;
    BOOL outFullRange = fullRange;
    BOOL supportsDepth = bitDepth == 8 ? g_vt_caps.nv12_supported[rnCodec] :
                         bitDepth == 10 && g_vt_caps.p010_supported[rnCodec];
    if (!chroma420 || !supportsDepth) return nil;
    if (rn_vt_select_decode_pixel_format(destinationImageBufferAttributes, bitDepth, fullRange,
                                         &pixelFormat, &outFullRange)) {
        fullRange = outFullRange;
    } else if (anyDestination) {
        pixelFormat = rn_vt_pixel_format(bitDepth, fullRange);
    } else {
        return nil;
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
        return nil;
    }

    RedNaviVTSession *s = [[RedNaviVTSession alloc] init];
    rn_vk_video_set_picture_output(vkSess, rn_vt_emit_picture, NULL);
    s->_vkSession = vkSess;
    s->_rnCodec = rnCodec;
    s->_nalLengthSize = nalLen;
    s->_codecType = codecType;
    s->_dimensions = dims;
    s->_formatDescription = (__bridge id)videoFormatDescription;
    s->_extradata = extradata;
    s->_bitDepth = bitDepth;
    s->_fullRange = fullRange;
    s->_realTime = YES;
    s->_colorAttachments = colors;
    s->_pixelFormat = pixelFormat;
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
    atomic_init(&s->_undelivered, 0);
    s->_sinceSync = [NSMutableArray array];
    rn_log("rn_vt_bridge: created hardware VCN session %p codec=0x%08x %dx%d %u-bit",
           s, (unsigned)codecType, dims.width, dims.height, bitDepth);
    return s;
}

#ifndef RN_VT_DECODE_ONLY
static OSStatus hook_VTDecompressionSessionCreate(
    CFAllocatorRef allocator,
    CMVideoFormatDescriptionRef videoFormatDescription,
    CFDictionaryRef videoDecoderSpecification,
    CFDictionaryRef destinationImageBufferAttributes,
    const VTDecompressionOutputCallbackRecord *outputCallback,
    VTDecompressionSessionRef *decompressionSessionOut) {
    if (!atomic_load(&g_vt_bridge_on) || !videoFormatDescription || !decompressionSessionOut) {
        return orig_VTDecompressionSessionCreate
             ? orig_VTDecompressionSessionCreate(allocator, videoFormatDescription, videoDecoderSpecification,
                                                 destinationImageBufferAttributes, outputCallback,
                                                 decompressionSessionOut)
             : kVTCouldNotFindVideoDecoderErr;
    }

    if (videoDecoderSpecification) {
        CFTypeRef enHw = CFDictionaryGetValue(videoDecoderSpecification,
                                              kVTVideoDecoderSpecification_EnableHardwareAcceleratedVideoDecoder);
        if (enHw && CFGetTypeID(enHw) == CFBooleanGetTypeID() && !CFBooleanGetValue((CFBooleanRef)enHw)) {
            return orig_VTDecompressionSessionCreate(allocator, videoFormatDescription, videoDecoderSpecification,
                                                     destinationImageBufferAttributes, outputCallback,
                                                     decompressionSessionOut);
        }
    }

    RedNaviVTSession *s = rn_vt_session_new(videoFormatDescription, destinationImageBufferAttributes, NO);
    if (!s) {
        return orig_VTDecompressionSessionCreate(allocator, videoFormatDescription, videoDecoderSpecification,
                                                 destinationImageBufferAttributes, outputCallback,
                                                 decompressionSessionOut);
    }
    if (outputCallback) {
        s->_cbRecord = *outputCallback;
    } else {
        memset(&s->_cbRecord, 0, sizeof(s->_cbRecord));
    }
    rn_vt_register_session(s);
    *decompressionSessionOut = (__bridge_retained VTDecompressionSessionRef)s;
    return noErr;
}
#endif

// The samples since the last sync sample are kept so that a flush does not cost the references of the frames
// still to come: VideoToolbox finishes the delayed frames of a decoder in every WaitForAsynchronousFrames, and the
// backend can only give those out by draining and resetting. Beyond the limits the decoder waits for the next
// sync sample instead.
#define RN_VT_RETAIN_MAX_SAMPLES 1200u
#define RN_VT_RETAIN_MAX_BYTES ((size_t)128 << 20)

// Runs on the session's serial decode queue.
static void rn_vt_retain_sample(RedNaviVTSession *s, const void *data, size_t len, BOOL sync, int64_t pts, int64_t dts) {
    if (sync) {
        [s->_sinceSync removeAllObjects];
        s->_sinceSyncBytes = 0;
        s->_sinceSyncLost = NO;
    }
    if (s->_sinceSyncLost) return;
    if (s->_sinceSync.count >= RN_VT_RETAIN_MAX_SAMPLES || s->_sinceSyncBytes + len > RN_VT_RETAIN_MAX_BYTES) {
        [s->_sinceSync removeAllObjects];
        s->_sinceSyncBytes = 0;
        s->_sinceSyncLost = YES;
        return;
    }
    RNVTRetainedSample *r = [[RNVTRetainedSample alloc] init];
    r->data = [NSData dataWithBytes:data length:len];
    r->pts = pts;
    r->dts = dts;
    r->sync = sync;
    [s->_sinceSync addObject:r];
    s->_sinceSyncBytes += len;
}

// Runs on the session's serial decode queue before a sample is decoded. Only a non-sync sample after a flush needs
// the references back; a sync sample (a seek, the re-enqueue of a browser) starts over without the replay. The
// replayed pictures carry no frame of the client and are not transferred.
static void rn_vt_replay_if_needed(RedNaviVTSession *s, BOOL sync) {
    if (!s->_needsReplay) return;
    s->_needsReplay = NO;
    if (sync || s->_sinceSyncLost) return;
    for (RNVTRetainedSample *r in s->_sinceSync) {
        rn_vk_video_decode_submit_timed(s->_vkSession, (const uint8_t *)r->data.bytes, r->data.length, r->sync,
                                        r->pts, r->dts, NULL, NULL, NULL, NULL);
    }
}

// Some VT clients pass length-prefixed access units without a NotSync
// attachment. Treat only a real random access picture as a replay boundary.
static BOOL rn_vt_random_access(RedNaviVTSession *s, const uint8_t *p, size_t len) {
    const unsigned n = s->_nalLengthSize;
    if (n < 1 || n > 4) return NO;
    while (len >= n) {
        uint32_t size = 0;
        for (unsigned i = 0; i < n; ++i) size = (size << 8) | p[i];
        p += n;
        len -= n;
        if (!size || size > len) return NO;
        if (s->_rnCodec == RN_VDEC_H264) {
            const unsigned type = p[0] & 31;
            if (type >= 1 && type <= 5) return type == 5;
        } else {
            if (size < 2) return NO;
            const unsigned type = (p[0] >> 1) & 63;
            if (type <= 31) return type >= 16 && type <= 21;
        }
        p += size;
        len -= size;
    }
    return NO;
}

// Called on the decode queue. Callers that explicitly asked VT to wait also
// wait for transfers afterwards. Never block an idle drain on a client callback.
static OSStatus rn_vt_drain_on_queue(RedNaviVTSession *s) {
    ++s->_drainGeneration;
    if (atomic_load(&s->_invalidated) || !s->_vkSession) return kVTInvalidSessionErr;
    if (!atomic_load_explicit(&s->_undelivered, memory_order_acquire)) return noErr;
    s->_pendingOutputs = [NSMutableArray array];
    int rc = rn_vk_video_decode_flush(s->_vkSession, NULL, NULL);
    s->_needsReplay = YES;
    rn_vt_finish_outputs(s);
    return rc < 0 ? kVTVideoDecoderBadDataErr : noErr;
}

// A non-temporal asynchronous client may wait for its output callbacks
// without ever calling FinishDelayedFrames. Drain a reordered tail only
// after a quiet period. Continuous playback keeps all decoder references.
static void rn_vt_arm_idle_drain(RedNaviVTSession *s, VTDecodeFrameFlags flags) {
    const uint64_t generation = ++s->_drainGeneration;
    if (!s->_vtDecoderSession || !s->_nalLengthSize || s->_sinceSyncLost ||
        !(flags & kVTDecodeFrame_EnableAsynchronousDecompression) ||
        (flags & kVTDecodeFrame_EnableTemporalProcessing) ||
        !atomic_load_explicit(&s->_undelivered, memory_order_acquire)) return;
    __weak RedNaviVTSession *weakSession = s;
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 160 * NSEC_PER_MSEC), s->_decodeQueue, ^{
        RedNaviVTSession *session = weakSession;
        if (!session || session->_drainGeneration != generation) return;
        (void)rn_vt_drain_on_queue(session);
    });
}

// outQueued: set when the frame was handed to the decoder, which then emits it exactly once (decoded, dropped or
// with an error). A decoder instance of VideoToolbox must not also return an error for such a frame.
static OSStatus rn_vt_decode_common(RedNaviVTSession *s,
                                    CMSampleBufferRef sampleBuffer,
                                    VTDecodeFrameFlags decodeFlags,
                                    void *sourceFrameRefCon,
                                    VTDecodeInfoFlags *infoFlagsOut,
                                    VTDecompressionOutputHandler outputHandler,
                                    BOOL *outQueued) {
    if (outQueued) *outQueued = NO;
    if (!s || !sampleBuffer) return paramErr;
    if (atomic_load(&s->_invalidated) || !s->_vkSession) return kVTInvalidSessionErr;

    CMBlockBufferRef blockBuf = CMSampleBufferGetDataBuffer(sampleBuffer);
    if (!blockBuf) return kVTVideoDecoderBadDataErr;
    size_t totalLen = CMBlockBufferGetDataLength(blockBuf);
    if (totalLen == 0) return kVTVideoDecoderBadDataErr;

    BOOL isSync = YES;
    BOOL hasSyncFlag = NO;
    CFArrayRef attachments = CMSampleBufferGetSampleAttachmentsArray(sampleBuffer, false);
    if (attachments && CFArrayGetCount(attachments) > 0) {
        CFDictionaryRef d = (CFDictionaryRef)CFArrayGetValueAtIndex(attachments, 0);
        CFBooleanRef notSync = d ? (CFBooleanRef)CFDictionaryGetValue(d, kCMSampleAttachmentKey_NotSync) : NULL;
        if (notSync) {
            hasSyncFlag = YES;
            isSync = !CFBooleanGetValue(notSync);
        }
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
    atomic_fetch_add_explicit(&s->_undelivered, 1, memory_order_acq_rel);
    if (outQueued) *outQueued = YES;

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
            BOOL sync = !hasSyncFlag && s->_vtDecoderSession && s->_nalLengthSize
                ? rn_vt_random_access(s, (const uint8_t *)data, totalLen) : isSync;
            rn_vt_replay_if_needed(s, sync);
            rn_vt_retain_sample(s, data, totalLen, sync, ptsUs, dtsUs);
            atomic_fetch_add(&meta->refs, 1);
            int rc = rn_vk_video_decode_submit_timed(s->_vkSession, (const uint8_t *)data, totalLen,
                                                     sync, ptsUs, dtsUs, meta, rn_vt_meta_release,
                                                     NULL, NULL);
            if (rc < 0) status = kVTVideoDecoderBadDataErr;
        } else status = kVTVideoDecoderBadDataErr;
        if (status && !meta->emitted) {
            rn_vt_meta_emitted(meta);
            rn_vt_deliver(s, meta, status, meta->baseInfoFlags, NULL);
        }
        rn_vt_meta_release(meta);
        rn_vt_finish_outputs(s);
        rn_vt_arm_idle_drain(s, decodeFlags);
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

#ifndef RN_VT_DECODE_ONLY
static OSStatus hook_VTDecompressionSessionDecodeFrame(
    VTDecompressionSessionRef session,
    CMSampleBufferRef sampleBuffer,
    VTDecodeFrameFlags decodeFlags,
    void *sourceFrameRefCon,
    VTDecodeInfoFlags *infoFlagsOut) {
    RedNaviVTSession *s = rn_vt_lookup_session(session);
    if (s) {
        return rn_vt_decode_common(s, sampleBuffer, decodeFlags, sourceFrameRefCon, infoFlagsOut, nil, NULL);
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
        return rn_vt_decode_common(s, sampleBuffer, decodeFlags, NULL, infoFlagsOut, outputHandler, NULL);
    }
    return orig_VTDecompressionSessionDecodeFrameWithOutputHandler
         ? orig_VTDecompressionSessionDecodeFrameWithOutputHandler(session, sampleBuffer, decodeFlags,
                                                                   infoFlagsOut, outputHandler)
         : kVTInvalidSessionErr;
}
#endif

static void rn_vt_session_invalidate(RedNaviVTSession *s) {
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
}

#ifndef RN_VT_DECODE_ONLY
static void hook_VTDecompressionSessionInvalidate(VTDecompressionSessionRef session) {
    RedNaviVTSession *s = rn_vt_lookup_session(session);
    if (s) {
        rn_vt_session_invalidate(s);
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
#endif

static OSStatus rn_vt_session_finish_delayed(RedNaviVTSession *s) {
    if (atomic_load(&s->_invalidated) || !s->_vkSession) return kVTInvalidSessionErr;
    if (dispatch_get_specific(&g_xfer_queue_key) == (__bridge void *)s) return noErr;
    __block OSStatus status = kVTInvalidSessionErr;
    void (^flushWork)(void) = ^{ status = rn_vt_drain_on_queue(s); };
    if (s->_decodeQueue && dispatch_get_specific(&g_decode_queue_key) != (__bridge void *)s) {
        dispatch_sync(s->_decodeQueue, flushWork);
    } else {
        flushWork();
    }
    if (s->_xferGroup) dispatch_group_wait(s->_xferGroup, DISPATCH_TIME_FOREVER);
    return status;
}

#ifndef RN_VT_DECODE_ONLY
static OSStatus hook_VTDecompressionSessionFinishDelayedFrames(VTDecompressionSessionRef session) {
    RedNaviVTSession *s = rn_vt_lookup_session(session);
    if (s) return rn_vt_session_finish_delayed(s);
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
#endif

// -----------------------------------------------------------------------------
// VCN decoder registered with VideoToolbox
// -----------------------------------------------------------------------------
// The GOT rebinding above reaches only the calls that non-system images make. AVFoundation (AVPlayer, AVAssetReader,
// AVSampleBufferDisplayLayer) calls VideoToolbox from system frameworks, so its decoding never meets the hooks. A
// decoder registered with VideoToolbox takes part in VideoToolbox's own choice instead: flagged as hardware and rated
// above the software decoders (AppleH264SW rates 200), it is what a session created in this process gets, and a
// client that turns hardware decoding off still gets the software one. When an instance cannot start (a profile VCN
// lacks, a size above its limits, no device), VideoToolbox drops it and uses the next decoder.
// The choice is made in the client process: VTDecoderXPCService builds the decoder its client picked, so a client
// that cannot load this driver (the GPU process of Safari) keeps the system decoder even though the service
// registers these too.
#define RN_VT_DECODER_RATING 500

typedef struct {
    CFTypeRef session;          // RedNaviVTSession, retained from startSession until finalize
} rn_vt_decoder_storage;

static RedNaviVTSession *rn_vt_decoder_session(RNVTVideoDecoderRef decoder) {
    rn_vt_decoder_storage *st = (rn_vt_decoder_storage *)CMBaseObjectGetDerivedStorage((RNCMBaseObjectRef)decoder);
    return st && st->session ? (__bridge RedNaviVTSession *)st->session : nil;
}

static void rn_vt_decoder_output(void *decoderSession, void *frame, OSStatus status, VTDecodeInfoFlags infoFlags,
                                 CVImageBufferRef imageBuffer, CMTime pts, CMTime duration) {
    (void)pts;
    (void)duration;
    VTDecoderSessionEmitDecodedFrame((RNVTVideoDecoderSession)decoderSession, (RNVTVideoDecoderFrame)frame, status,
                                     infoFlags & (kVTDecodeInfo_FrameDropped | kVTDecodeInfo_ImageBufferModifiable),
                                     imageBuffer);
}

static OSStatus rn_vt_decoder_invalidate(RNCMBaseObjectRef object) {
    RedNaviVTSession *s = rn_vt_decoder_session((RNVTVideoDecoderRef)object);
    if (s) {
        // VT can invalidate the plug-in before waiting for outstanding frames.
        // Finish accepted samples while the backend and its callbacks are live.
        // The later finishDelayedFrames call is too late once invalidated.
        (void)rn_vt_session_finish_delayed(s);
        rn_vt_session_invalidate(s);
    }
    return noErr;
}

static void rn_vt_decoder_finalize(RNCMBaseObjectRef object) {
    rn_vt_decoder_storage *st = (rn_vt_decoder_storage *)CMBaseObjectGetDerivedStorage(object);
    if (!st || !st->session) return;
    rn_vt_session_invalidate((__bridge RedNaviVTSession *)st->session);
    CFRelease(st->session);
    st->session = NULL;
}

static CFStringRef rn_vt_decoder_copy_debug_description(RNCMBaseObjectRef object) {
    return CFStringCreateWithFormat(kCFAllocatorDefault, NULL, CFSTR("<RedNavi VCN 4.0 decoder %p>"), object);
}

static OSStatus rn_vt_decoder_copy_property(RNCMBaseObjectRef object, CFStringRef key, CFAllocatorRef allocator,
                                            void *valueOut) {
    (void)allocator;
    if (!key || !valueOut) return paramErr;
    if (CFEqual(key, kVTDecompressionPropertyKey_UsingHardwareAcceleratedVideoDecoder)) {
        *(CFTypeRef *)valueOut = CFRetain(kCFBooleanTrue);
        return noErr;
    }
    RedNaviVTSession *s = rn_vt_decoder_session((RNVTVideoDecoderRef)object);
    if (s && CFEqual(key, kVTDecompressionPropertyKey_RealTime)) {
        *(CFTypeRef *)valueOut = CFRetain(s->_realTime ? kCFBooleanTrue : kCFBooleanFalse);
        return noErr;
    }
    return kVTPropertyNotSupportedErr;
}

static OSStatus rn_vt_decoder_set_property(RNCMBaseObjectRef object, CFStringRef key, CFTypeRef value) {
    if (!key) return paramErr;
    RedNaviVTSession *s = rn_vt_decoder_session((RNVTVideoDecoderRef)object);
    if (CFEqual(key, kVTDecompressionPropertyKey_RealTime)) {
        if (s && value && CFGetTypeID(value) == CFBooleanGetTypeID()) s->_realTime = CFBooleanGetValue((CFBooleanRef)value);
        return noErr;
    }
    return kVTPropertyNotSupportedErr;
}

static OSStatus rn_vt_decoder_copy_supported_properties(RNVTVideoDecoderRef decoder, CFDictionaryRef *dictionaryOut) {
    (void)decoder;
    if (!dictionaryOut) return paramErr;
    NSDictionary *readOnly = @{
        (__bridge NSString *)kVTPropertyTypeKey: (__bridge NSString *)kVTPropertyType_Boolean,
        (__bridge NSString *)kVTPropertyReadWriteStatusKey: (__bridge NSString *)kVTPropertyReadWriteStatus_ReadOnly,
        (__bridge NSString *)kVTPropertyShouldBeSerializedKey: @NO,
    };
    NSDictionary *readWrite = @{
        (__bridge NSString *)kVTPropertyTypeKey: (__bridge NSString *)kVTPropertyType_Boolean,
        (__bridge NSString *)kVTPropertyReadWriteStatusKey: (__bridge NSString *)kVTPropertyReadWriteStatus_ReadWrite,
        (__bridge NSString *)kVTPropertyShouldBeSerializedKey: @NO,
    };
    *dictionaryOut = (__bridge_retained CFDictionaryRef)@{
        (__bridge NSString *)kVTDecompressionPropertyKey_UsingHardwareAcceleratedVideoDecoder: readOnly,
        (__bridge NSString *)kVTDecompressionPropertyKey_RealTime: readWrite,
    };
    return noErr;
}

static OSStatus rn_vt_decoder_start_session(RNVTVideoDecoderRef decoder, RNVTVideoDecoderSession decoderSession,
                                            CMVideoFormatDescriptionRef formatDescription) {
    rn_vt_decoder_storage *st = (rn_vt_decoder_storage *)CMBaseObjectGetDerivedStorage((RNCMBaseObjectRef)decoder);
    if (!st || !decoderSession || !formatDescription) return paramErr;
    if (st->session) return kVTParameterErr;
    RedNaviVTSession *s = rn_vt_session_new(formatDescription,
                                            VTDecoderSessionGetDestinationPixelBufferAttributes(decoderSession), YES);
    if (!s) return kVTCouldNotFindVideoDecoderErr;
    s->_vtDecoderSession = decoderSession;
    s->_cbRecord.decompressionOutputCallback = rn_vt_decoder_output;
    s->_cbRecord.decompressionOutputRefCon = decoderSession;
    st->session = CFBridgingRetain(s);
    return noErr;
}

static OSStatus rn_vt_decoder_decode_frame(RNVTVideoDecoderRef decoder, RNVTVideoDecoderFrame frame,
                                           CMSampleBufferRef sampleBuffer, VTDecodeFrameFlags flags,
                                           VTDecodeInfoFlags *infoFlagsOut) {
    RedNaviVTSession *s = rn_vt_decoder_session(decoder);
    if (!s) return kVTInvalidSessionErr;
    BOOL queued = NO;
    const OSStatus status = rn_vt_decode_common(s, sampleBuffer, flags, frame, infoFlagsOut, nil, &queued);
    return queued ? noErr : status;
}

static Boolean rn_vt_decoder_can_accept(RNVTVideoDecoderRef decoder, CMFormatDescriptionRef formatDescription) {
    RedNaviVTSession *s = rn_vt_decoder_session(decoder);
    return s && formatDescription &&
           CMFormatDescriptionEqual((__bridge CMFormatDescriptionRef)s->_formatDescription, formatDescription);
}

static OSStatus rn_vt_decoder_finish_delayed(RNVTVideoDecoderRef decoder) {
    RedNaviVTSession *s = rn_vt_decoder_session(decoder);
    return s ? rn_vt_session_finish_delayed(s) : kVTInvalidSessionErr;
}

static const RNCMBaseClassStorage kRNVTDecoderBaseClass __attribute__((aligned(8))) = {
    .table = {
        .version = 1,
        .derivedStorageSize = sizeof(rn_vt_decoder_storage),
        .invalidate = rn_vt_decoder_invalidate,
        .finalize = rn_vt_decoder_finalize,
        .copyDebugDescription = rn_vt_decoder_copy_debug_description,
        .copyProperty = rn_vt_decoder_copy_property,
        .setProperty = rn_vt_decoder_set_property,
    },
};

static const RNVTVideoDecoderClassStorage kRNVTDecoderClass __attribute__((aligned(8))) = {
    .table = {
        .version = 2,
        .startSession = rn_vt_decoder_start_session,
        .decodeFrame = rn_vt_decoder_decode_frame,
        .copySupportedPropertyDictionary = rn_vt_decoder_copy_supported_properties,
        .canAcceptFormatDescription = rn_vt_decoder_can_accept,
        .finishDelayedFrames = rn_vt_decoder_finish_delayed,
    },
};

static const RNVTVideoDecoderVTable kRNVTDecoderVTable = {
    .base = {.reserved = NULL, .baseClass = &kRNVTDecoderBaseClass.table},
    .videoDecoderClass = &kRNVTDecoderClass.table,
};

// The factory opens the shared device (lazily, as the hooked path does); without it the instance is refused and
// VideoToolbox moves on to the software decoder.
static OSStatus rn_vt_decoder_create_instance(FourCharCode codecType, CFAllocatorRef allocator,
                                              RNVTVideoDecoderRef *instanceOut) {
    if (!instanceOut) return paramErr;
    *instanceOut = NULL;
    rn_vk_video_codec_t codec;
    if (!rn_vt_map_codec(codecType, &codec) || !(rn_vt_current_codec_mask() & (1u << codec)) || !rn_vt_ensure_ctx() ||
        !(g_vt_caps.codecs_mask & (1u << codec)))
        return kVTCouldNotFindVideoDecoderErr;
    RNCMBaseObjectRef object = NULL;
    const OSStatus status = CMDerivedObjectCreate(allocator, &kRNVTDecoderVTable.base, VTVideoDecoderGetClassID(), &object);
    if (status != noErr || !object) {
        if (object) CFRelease(object);
        return status != noErr ? status : kVTAllocationFailedErr;
    }
    *instanceOut = (RNVTVideoDecoderRef)object;
    return noErr;
}

static BOOL rn_vt_decoder_registration_disabled(void) {
    const char *flag = getenv("RN_VT_DECODER_REGISTER");
    return rn_vt_bridge_disabled() || (flag && strcmp(flag, "0") == 0) ||
           access("/Users/Shared/rednavi-vt-decoder-off", F_OK) == 0;
}

static uint32_t rn_vt_register_decoders_now(void) {
    typedef OSStatus (*register_fn)(FourCharCode, CFDictionaryRef,
                                    OSStatus (*)(FourCharCode, CFAllocatorRef, RNVTVideoDecoderRef *));
    static const struct {
        CMVideoCodecType type;
        rn_vk_video_codec_t codec;
    } kCodecs[] = {
        {kCMVideoCodecType_H264, RN_VDEC_H264},
        {kCMVideoCodecType_HEVC, RN_VDEC_HEVC},
        {'hev1', RN_VDEC_HEVC},
        {kCMVideoCodecType_VP9, RN_VDEC_VP9},
        {kCMVideoCodecType_AV1, RN_VDEC_AV1},
    };
    static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
    static BOOL registered[sizeof(kCodecs) / sizeof(kCodecs[0])];
    static uint32_t registeredMask;
    if (rn_vt_decoder_registration_disabled()) return 0;
    register_fn reg = (register_fn)dlsym(RTLD_DEFAULT, "VTRegisterVideoDecoderWithInfo");
    if (!reg) return 0;
    // The keys of a CMClassImplementations entry. VideoToolbox reads the rating and the hardware flag of a
    // registered decoder at the top level of this dictionary, not from CMMatchingInfo.
    NSDictionary *info = @{
        @"CMClassImplementationID": @"org.rednavi.videotoolbox.videodecoder.vcn4",
        @"CMClassImplementationName": @"RedNavi VCN 4.0 Video Decoder",
        @"VTIsHardwareAccelerated": @YES,
        @"VTRating": @RN_VT_DECODER_RATING,
    };
    pthread_mutex_lock(&lock);
    const uint32_t mask = rn_vt_current_codec_mask();
    const uint32_t before = registeredMask;
    for (size_t i = 0; i < sizeof(kCodecs) / sizeof(kCodecs[0]); i++) {
        if (registered[i] || !(mask & (1u << kCodecs[i].codec))) continue;
        const OSStatus st = reg(kCodecs[i].type, (__bridge CFDictionaryRef)info, rn_vt_decoder_create_instance);
        if (st == noErr) {
            registered[i] = YES;
            registeredMask |= 1u << kCodecs[i].codec;
        } else {
            rn_log("rn_vt_bridge: VTRegisterVideoDecoderWithInfo('%c%c%c%c') -> %d",
                   (char)(kCodecs[i].type >> 24), (char)(kCodecs[i].type >> 16), (char)(kCodecs[i].type >> 8),
                   (char)kCodecs[i].type, (int)st);
        }
    }
    const uint32_t result = registeredMask;
    pthread_mutex_unlock(&lock);
    if (result != before)
        rn_log("rn_vt_bridge: VCN decoders registered with VideoToolbox in %s (codecs=0x%x)", getprogname(), result);
    return result;
}

#ifdef RN_VT_DECODE_ONLY
uint32_t RedNaviVTRegisterDecoders(void) {
    if (rn_vt_decoder_registration_disabled()) return 0;
    static dispatch_once_t once;
    static uint32_t mask;
    dispatch_once(&once, ^{
        @autoreleasepool {
            if (!dlsym(RTLD_DEFAULT, "VTRegisterVideoDecoderWithInfo")) return;
            rn_vk_video_caps_t caps = {0};
            rn_vk_video_ctx_t *ctx = rn_vk_video_open(NULL, &caps);
            if (!ctx || !caps.device_opened || !caps.has_video_queue || !caps.codecs_mask) {
                os_log_error(OS_LOG_DEFAULT, "RedNavi VCN probe failed: %{public}s", caps.status_reason);
                rn_vk_video_close(ctx);
                return;
            }
            // Publish the complete capability snapshot before registering any
            // factory. VideoToolbox can create a session on another thread.
            g_vt_vk_ctx = ctx;
            g_vt_caps = caps;
            mask = rn_vt_register_decoders_now();
            if (!mask) {
                g_vt_vk_ctx = NULL;
                g_vt_caps = (rn_vk_video_caps_t){0};
                rn_vk_video_close(ctx);
            }
        }
    });
    return mask;
}
#else
// Metal loads this driver while VideoToolbox builds its decoder registry (VTCopyRenderIDArrayForIORegistryKey
// enumerates the Metal devices for the IORegistry dependencies of the plug-ins), and a registration made from inside
// that build would re-enter it. The registration therefore runs on its own queue once the build has returned. A
// session that VideoToolbox already set up before then keeps its decoder; the ones after it get VCN.
static void rn_vt_schedule_decoder_registration(void) {
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        if (rn_vt_decoder_registration_disabled()) return;
        dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
            rn_vt_register_decoders_now();
        });
    });
}

// -----------------------------------------------------------------------------
// Hardware Video Encode (VTCompressionSession -> VCN 4.0.4 Vulkan Video Encode)
// -----------------------------------------------------------------------------

@class RedNaviVTEncodeSession;

@interface RNVTEncWeakBox : NSObject {
@public
    uintptr_t key;
}
@property (weak) RedNaviVTEncodeSession *session;
@end

@implementation RNVTEncWeakBox
@end

#define RN_VT_ENC_INFLIGHT_CAP 4u

typedef struct {
    void               *sourceFrameRefCon;
    const void         *outputHandler;
    CMTimeScale         timeScale;
    CMTime              duration;
    CVImageBufferRef    retainedRgbBuffer; // kept read-only locked while async GPU-CSC reads it
} rn_vt_enc_inflight_t;

typedef struct {
    CMSampleBufferRef   sbuf;
    void               *sourceFrameRefCon;
    const void         *outputHandler;
    OSStatus            status;
} rn_vt_enc_delivery_t;

@interface RedNaviVTEncodeSession : NSObject {
@public
    rn_vk_venc_session_t *_encSession;
    rn_vk_venc_config_t   _cfg;
    CMVideoCodecType      _codecType;
    VTCompressionOutputCallback _outputCallback;
    void                 *_outputRefCon;
    CMVideoFormatDescriptionRef _fmtDesc;
    NSDictionary         *_srcAttrs;
    OSType                _srcPixelFormat;
    CVPixelBufferPoolRef  _srcPool;
    NSString             *_profileLevel;
    dispatch_queue_t      _encodeQueue;
    uint8_t              *_annexbBuf;
    size_t                _annexbCap;
    uint8_t              *_lpBuf;
    size_t                _lpCap;
    uint8_t              *_nv12Scratch;
    size_t                _nv12ScratchCap;
    rn_vt_enc_inflight_t  _inflight[RN_VT_ENC_INFLIGHT_CAP];
    uint32_t              _inflightHead;
    uint32_t              _inflightCount;
    BOOL                  _realTime;
    BOOL                  _hasDataRateLimit;
    BOOL                  _allowReordering;
    CMTimeScale           _lastTimeScale;
    CMTime                _lastDuration;
    atomic_int            _invalidated;
}
@end

static void rn_vt_enc_release_inflight_entry(rn_vt_enc_inflight_t *e) {
    if (e->retainedRgbBuffer) {
        CVPixelBufferUnlockBaseAddress(e->retainedRgbBuffer, kCVPixelBufferLock_ReadOnly);
        CFRelease(e->retainedRgbBuffer);
        e->retainedRgbBuffer = NULL;
    }
    if (e->outputHandler) {
        _Block_release(e->outputHandler);
        e->outputHandler = NULL;
    }
    e->sourceFrameRefCon = NULL;
}

static void rn_vt_enc_discard_inflight_locked(RedNaviVTEncodeSession *s) {
    while (s->_inflightCount > 0u) {
        rn_vt_enc_inflight_t *e = &s->_inflight[s->_inflightHead];
        rn_vt_enc_release_inflight_entry(e);
        s->_inflightHead = (s->_inflightHead + 1u) % RN_VT_ENC_INFLIGHT_CAP;
        s->_inflightCount--;
    }
}

static void rn_vt_enc_pop_inflight_meta(RedNaviVTEncodeSession *s, rn_vt_enc_inflight_t *out) {
    memset(out, 0, sizeof(*out));
    if (s->_inflightCount == 0u) return;
    *out = s->_inflight[s->_inflightHead];
    memset(&s->_inflight[s->_inflightHead], 0, sizeof(s->_inflight[s->_inflightHead]));
    s->_inflightHead = (s->_inflightHead + 1u) % RN_VT_ENC_INFLIGHT_CAP;
    s->_inflightCount--;
}

static void rn_vt_enc_push_inflight_meta(RedNaviVTEncodeSession *s,
                                         void *sourceFrameRefCon,
                                         VTCompressionOutputHandler outputHandler,
                                         CMTimeScale timeScale,
                                         CMTime duration,
                                         CVImageBufferRef rgbBufferToRetain) {
    if (s->_inflightCount >= RN_VT_ENC_INFLIGHT_CAP) return;
    const uint32_t tail = (s->_inflightHead + s->_inflightCount) % RN_VT_ENC_INFLIGHT_CAP;
    rn_vt_enc_inflight_t *e = &s->_inflight[tail];
    e->sourceFrameRefCon = sourceFrameRefCon;
    e->outputHandler = outputHandler ? _Block_copy((__bridge const void *)outputHandler) : NULL;
    e->timeScale = timeScale;
    e->duration = duration;
    if (rgbBufferToRetain) {
        CFRetain(rgbBufferToRetain);
        CVPixelBufferLockBaseAddress(rgbBufferToRetain, kCVPixelBufferLock_ReadOnly);
        e->retainedRgbBuffer = rgbBufferToRetain;
    } else {
        e->retainedRgbBuffer = NULL;
    }
    s->_inflightCount++;
}

static void rn_vt_enc_dispatch_deliveries(const rn_vt_enc_delivery_t *deliveries,
                                          uint32_t count,
                                          VTCompressionOutputCallback outCb,
                                          void *outRef) {
    for (uint32_t i = 0u; i < count; i++) {
        VTCompressionOutputHandler h = (__bridge VTCompressionOutputHandler)deliveries[i].outputHandler;
        if (h) h(deliveries[i].status, 0, deliveries[i].sbuf);
        else if (outCb) outCb(outRef, deliveries[i].sourceFrameRefCon, deliveries[i].status, 0, deliveries[i].sbuf);
        if (deliveries[i].sbuf) CFRelease(deliveries[i].sbuf);
        if (deliveries[i].outputHandler) _Block_release(deliveries[i].outputHandler);
    }
}

static BOOL rn_vt_enc_async_enabled(void) {
    static int cached = -1;
    if (cached < 0) cached = (getenv("RN_VT_ENC_SYNC") != NULL) ? 0 : 1;
    return cached != 0;
}

static void rn_vt_enc_sync(RedNaviVTEncodeSession *s, dispatch_block_t block) {
    if (!s || !s->_encodeQueue || !block) return;
    if (dispatch_get_specific(&g_encode_queue_key) == (__bridge void *)s) {
        block();
    } else {
        dispatch_sync(s->_encodeQueue, block);
    }
}

static os_unfair_lock g_enc_lock = OS_UNFAIR_LOCK_INIT;
static NSMutableArray<RNVTEncWeakBox *> *g_enc_boxes = nil;

static void rn_vt_register_enc_session(RedNaviVTEncodeSession *s) {
    RNVTEncWeakBox *box = [[RNVTEncWeakBox alloc] init];
    box->key = (uintptr_t)(__bridge void *)s;
    box.session = s;
    os_unfair_lock_lock(&g_enc_lock);
    if (!g_enc_boxes) g_enc_boxes = [[NSMutableArray alloc] init];
    [g_enc_boxes addObject:box];
    os_unfair_lock_unlock(&g_enc_lock);
}

static void rn_vt_unregister_enc_ptr(uintptr_t key) {
    os_unfair_lock_lock(&g_enc_lock);
    for (NSUInteger i = g_enc_boxes.count; i > 0; i--) {
        RNVTEncWeakBox *b = g_enc_boxes[i - 1];
        if (b->key == key || b.session == nil) {
            [g_enc_boxes removeObjectAtIndex:i - 1];
        }
    }
    os_unfair_lock_unlock(&g_enc_lock);
}

static RedNaviVTEncodeSession *rn_vt_lookup_enc_session(const void *ref) {
    if (!ref) return nil;
    uintptr_t key = (uintptr_t)ref;
    RedNaviVTEncodeSession *found = nil;
    os_unfair_lock_lock(&g_enc_lock);
    for (RNVTEncWeakBox *b in g_enc_boxes) {
        if (b->key == key) {
            found = b.session;
            break;
        }
    }
    os_unfair_lock_unlock(&g_enc_lock);
    return found;
}

@implementation RedNaviVTEncodeSession
- (void)dealloc {
    rn_vt_unregister_enc_ptr((uintptr_t)(__bridge void *)self);
    atomic_store(&_invalidated, 1);
    if (_encodeQueue && dispatch_get_specific(&g_encode_queue_key) != (__bridge void *)self) {
        dispatch_sync(_encodeQueue, ^{});
    }
    if (_encSession) { rn_vk_venc_session_destroy(_encSession); _encSession = NULL; }
    rn_vt_enc_discard_inflight_locked(self);
    if (_srcPool) { CVPixelBufferPoolRelease(_srcPool); _srcPool = NULL; }
    if (_fmtDesc) { CFRelease(_fmtDesc); _fmtDesc = NULL; }
    free(_annexbBuf); _annexbBuf = NULL;
    free(_lpBuf); _lpBuf = NULL;
    free(_nv12Scratch); _nv12Scratch = NULL;
}
@end

static BOOL rn_vt_enc_codec_from_fourcc(CMVideoCodecType ct, rn_vk_venc_codec_t *out) {
    if (ct == kCMVideoCodecType_H264) { *out = RN_VENC_H264; return YES; }
    if (ct == kCMVideoCodecType_HEVC) { *out = RN_VENC_HEVC; return YES; }
    if (ct == kCMVideoCodecType_AV1 || ct == (CMVideoCodecType)'av01') { *out = RN_VENC_AV1; return YES; }
    return NO;
}

static NSString *rn_vt_enc_id_for_codec(rn_vk_venc_codec_t codec) {
    switch (codec) {
        case RN_VENC_H264: return @"org.rednavi.vcn4.h264";
        case RN_VENC_HEVC: return @"org.rednavi.vcn4.hevc";
        case RN_VENC_AV1:  return @"org.rednavi.vcn4.av1";
        default:           return nil;
    }
}

static NSDictionary *rn_vt_enc_supported_props_dict(void) {
    NSMutableDictionary *d = [@{
        (__bridge NSString *)kVTCompressionPropertyKey_UsingHardwareAcceleratedVideoEncoder: @{},
        (__bridge NSString *)kVTCompressionPropertyKey_AverageBitRate: @{},
        (__bridge NSString *)kVTCompressionPropertyKey_DataRateLimits: @{},
        (__bridge NSString *)kVTCompressionPropertyKey_MaxKeyFrameInterval: @{},
        (__bridge NSString *)kVTCompressionPropertyKey_MaxKeyFrameIntervalDuration: @{},
        (__bridge NSString *)kVTCompressionPropertyKey_ExpectedFrameRate: @{},
        (__bridge NSString *)kVTCompressionPropertyKey_RealTime: @{},
        (__bridge NSString *)kVTCompressionPropertyKey_AllowFrameReordering: @{},
        (__bridge NSString *)kVTCompressionPropertyKey_AllowOpenGOP: @{},
        (__bridge NSString *)kVTCompressionPropertyKey_AllowTemporalCompression: @{},
        (__bridge NSString *)kVTCompressionPropertyKey_MaxFrameDelayCount: @{},
        (__bridge NSString *)kVTCompressionPropertyKey_PrioritizeEncodingSpeedOverQuality: @{},
        (__bridge NSString *)kVTCompressionPropertyKey_ProfileLevel: @{},
    } mutableCopy];
    if (@available(macOS 15.0, *)) {
        d[(__bridge NSString *)kVTCompressionPropertyKey_MaximumRealTimeFrameRate] = @{};
    }
    return d;
}

static BOOL rn_vt_enc_pixel_format_supported(OSType pf, rn_vk_venc_codec_t codec, uint32_t *bitDepthOut) {
    switch (pf) {
        case kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange:
        case kCVPixelFormatType_420YpCbCr8BiPlanarFullRange:
        case kCVPixelFormatType_420YpCbCr8Planar:
        case kCVPixelFormatType_420YpCbCr8PlanarFullRange:
        case kCVPixelFormatType_32BGRA:
        case kCVPixelFormatType_32ARGB:
            if (bitDepthOut) *bitDepthOut = 8u;
            return YES;
        case kCVPixelFormatType_420YpCbCr10BiPlanarVideoRange:
        case kCVPixelFormatType_420YpCbCr10BiPlanarFullRange:
            if (codec == RN_VENC_H264) return NO; // VCN 4.0 H.264 encode is 8-bit
            if (bitDepthOut) *bitDepthOut = 10u;
            return YES;
        default:
            return NO;
    }
}

static BOOL rn_vt_enc_choose_source_pixel_format(CFDictionaryRef srcAttrs, rn_vk_venc_codec_t codec,
                                                 OSType *pfOut, uint32_t *bdOut) {
    if (!srcAttrs) {
        if (pfOut) *pfOut = kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange;
        if (bdOut) *bdOut = 8u;
        return YES;
    }
    id req = ((__bridge NSDictionary *)srcAttrs)[(__bridge NSString *)kCVPixelBufferPixelFormatTypeKey];
    if (!req) {
        if (pfOut) *pfOut = kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange;
        if (bdOut) *bdOut = 8u;
        return YES;
    }
    if ([req isKindOfClass:[NSNumber class]]) {
        OSType pf = (OSType)[req unsignedIntValue];
        uint32_t bd = 8u;
        if (!rn_vt_enc_pixel_format_supported(pf, codec, &bd)) return NO;
        if (pfOut) *pfOut = pf;
        if (bdOut) *bdOut = bd;
        return YES;
    }
    if ([req isKindOfClass:[NSArray class]]) {
        for (id item in (NSArray *)req) {
            if (![item isKindOfClass:[NSNumber class]]) continue;
            OSType pf = (OSType)[item unsignedIntValue];
            uint32_t bd = 8u;
            if (rn_vt_enc_pixel_format_supported(pf, codec, &bd)) {
                if (pfOut) *pfOut = pf;
                if (bdOut) *bdOut = bd;
                return YES;
            }
        }
        return NO;
    }
    return YES;
}

static void rn_vt_rgb32_to_nv12_bt709(const uint8_t *rgb, size_t rgbStride,
                                      uint32_t w, uint32_t h, BOOL isArgb,
                                      uint8_t *yDst, uint8_t *uvDst) {
    const size_t rOff = isArgb ? 1u : 2u;
    const size_t gOff = isArgb ? 2u : 1u;
    const size_t bOff = isArgb ? 3u : 0u;
    // Video-range BT.709 RGB32 -> NV12 (Y in [16..235], Cb/Cr in [16..240]).
    for (uint32_t y = 0; y < h; y++) {
        const uint8_t *row = rgb + (size_t)y * rgbStride;
        uint8_t *yRow = yDst + (size_t)y * w;
        for (uint32_t x = 0; x < w; x++) {
            const int r = row[x * 4u + rOff];
            const int g = row[x * 4u + gOff];
            const int b = row[x * 4u + bOff];
            int yv = ((47 * r + 157 * g + 16 * b + 128) >> 8) + 16;
            if (yv < 16) yv = 16; else if (yv > 235) yv = 235;
            yRow[x] = (uint8_t)yv;
        }
    }
    const uint32_t uvH = h / 2u;
    const uint32_t uvW = w / 2u;
    for (uint32_t y = 0; y < uvH; y++) {
        const uint8_t *r0 = rgb + (size_t)(y * 2u) * rgbStride;
        const uint8_t *r1 = rgb + (size_t)(y * 2u + 1u) * rgbStride;
        uint8_t *uvRow = uvDst + (size_t)y * w;
        for (uint32_t x = 0; x < uvW; x++) {
            const size_t o0 = (size_t)(x * 2u) * 4u;
            const size_t o1 = o0 + 4u;
            const int r = (r0[o0 + rOff] + r0[o1 + rOff] + r1[o0 + rOff] + r1[o1 + rOff] + 2) >> 2;
            const int g = (r0[o0 + gOff] + r0[o1 + gOff] + r1[o0 + gOff] + r1[o1 + gOff] + 2) >> 2;
            const int b = (r0[o0 + bOff] + r0[o1 + bOff] + r1[o0 + bOff] + r1[o1 + bOff] + 2) >> 2;
            int u = ((-26 * r - 87 * g + 112 * b + 128) >> 8) + 128;
            int v = ((112 * r - 102 * g - 10 * b + 128) >> 8) + 128;
            if (u < 16) u = 16; else if (u > 240) u = 240;
            if (v < 16) v = 16; else if (v > 240) v = 240;
            uvRow[x * 2u + 0u] = (uint8_t)u;
            uvRow[x * 2u + 1u] = (uint8_t)v;
        }
    }
}

static void rn_vt_i420_interleave_uv(const uint8_t *uPlane, size_t uStride,
                                     const uint8_t *vPlane, size_t vStride,
                                     uint32_t w, uint32_t h, uint8_t *uvDst) {
    const uint32_t uvH = h / 2u;
    const uint32_t uvW = w / 2u;
    for (uint32_t y = 0; y < uvH; y++) {
        const uint8_t *ur = uPlane + (size_t)y * uStride;
        const uint8_t *vr = vPlane + (size_t)y * vStride;
        uint8_t *dst = uvDst + (size_t)y * w;
        for (uint32_t x = 0; x < uvW; x++) {
            dst[x * 2u + 0u] = ur[x];
            dst[x * 2u + 1u] = vr[x];
        }
    }
}

static CVPixelBufferPoolRef rn_vt_enc_ensure_src_pool_locked(RedNaviVTEncodeSession *s) {
    if (s->_srcPool) return s->_srcPool;
    NSMutableDictionary *pbAttrs = [NSMutableDictionary dictionary];
    if (s->_srcAttrs) [pbAttrs addEntriesFromDictionary:s->_srcAttrs];
    OSType pf = s->_srcPixelFormat ? s->_srcPixelFormat : kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange;
    pbAttrs[(__bridge NSString *)kCVPixelBufferPixelFormatTypeKey] = @(pf);
    pbAttrs[(__bridge NSString *)kCVPixelBufferWidthKey] = @(s->_cfg.width);
    pbAttrs[(__bridge NSString *)kCVPixelBufferHeightKey] = @(s->_cfg.height);
    if (!pbAttrs[(__bridge NSString *)kCVPixelBufferIOSurfacePropertiesKey]) {
        pbAttrs[(__bridge NSString *)kCVPixelBufferIOSurfacePropertiesKey] = @{};
    }
    pbAttrs[(__bridge NSString *)kCVPixelBufferMetalCompatibilityKey] = @YES;
    NSDictionary *poolAttrs = @{
        (__bridge NSString *)kCVPixelBufferPoolMinimumBufferCountKey: @6,
    };
    CVPixelBufferPoolRef pool = NULL;
    if (CVPixelBufferPoolCreate(kCFAllocatorDefault, (__bridge CFDictionaryRef)poolAttrs,
                                (__bridge CFDictionaryRef)pbAttrs, &pool) == kCVReturnSuccess && pool) {
        s->_srcPool = pool;
    }
    return s->_srcPool;
}

static OSStatus rn_vt_enc_ensure_session(RedNaviVTEncodeSession *s) {
    if (s->_encSession) return noErr;
    if (!g_vt_venc_ctx) return kVTCouldNotFindVideoEncoderErr;
    if (rn_vk_venc_session_create(g_vt_venc_ctx, &s->_cfg, &s->_encSession) != 0 || !s->_encSession)
        return kVTVideoEncoderMalfunctionErr;
    uint8_t hdr[4096];
    size_t hdrLen = 0;
    if (rn_vk_venc_get_headers(s->_encSession, hdr, sizeof(hdr), &hdrLen) == 0 && hdrLen > 2) {
        if (s->_cfg.codec == RN_VENC_H264) {
            const uint8_t *psPtrs[8] = {0};
            size_t psLens[8] = {0};
            int psCnt = rn_vk_venc_extract_param_sets(RN_VENC_H264, hdr, hdrLen, psPtrs, psLens, 8u);
            if (psCnt >= 2) {
                CMVideoFormatDescriptionCreateFromH264ParameterSets(
                    kCFAllocatorDefault, (size_t)psCnt, psPtrs, psLens, 4, &s->_fmtDesc);
            }
        } else if (s->_cfg.codec == RN_VENC_HEVC) {
            if (__builtin_available(macOS 10.13, *)) {
                const uint8_t *psPtrs[12] = {0};
                size_t psLens[12] = {0};
                int psCnt = rn_vk_venc_extract_param_sets(RN_VENC_HEVC, hdr, hdrLen, psPtrs, psLens, 12u);
                if (psCnt >= 3) {
                    CMVideoFormatDescriptionCreateFromHEVCParameterSets(
                        kCFAllocatorDefault, (size_t)psCnt, psPtrs, psLens, 4, NULL, &s->_fmtDesc);
                }
            }
        }
        if (!s->_fmtDesc) {
            uint8_t box[4096];
            int boxLen = 0;
            NSString *atomKey = nil;
            if (s->_cfg.codec == RN_VENC_AV1) {
                boxLen = rn_vk_venc_build_av1c(hdr, hdrLen, s->_cfg.bit_depth,
                                               rn_vk_venc_session_av1_level(s->_encSession),
                                               box, sizeof(box));
                atomKey = @"av1C";
            } else {
                boxLen = (s->_cfg.codec == RN_VENC_HEVC)
                    ? rn_vk_venc_build_hvcc_from_annexb(hdr, hdrLen, box, sizeof(box))
                    : rn_vk_venc_build_avcc_from_annexb(hdr, hdrLen, box, sizeof(box));
                atomKey = (s->_cfg.codec == RN_VENC_HEVC) ? @"hvcC" : @"avcC";
            }
            if (boxLen > 0 && atomKey) {
                NSDictionary *ext = @{
                    (__bridge NSString *)kCMFormatDescriptionExtension_SampleDescriptionExtensionAtoms: @{
                        atomKey: [NSData dataWithBytes:box length:(NSUInteger)boxLen]
                    }
                };
                CMVideoFormatDescriptionCreate(kCFAllocatorDefault, s->_codecType,
                                               (int32_t)s->_cfg.width, (int32_t)s->_cfg.height,
                                               (__bridge CFDictionaryRef)ext, &s->_fmtDesc);
            }
        }
    }
    return noErr;
}

static OSStatus hook_VTCompressionSessionCreate(
    CFAllocatorRef allocator, int32_t width, int32_t height, CMVideoCodecType codecType,
    CFDictionaryRef encoderSpecification, CFDictionaryRef sourceImageBufferAttributes,
    CFAllocatorRef compressedDataAllocator, VTCompressionOutputCallback outputCallback,
    void *outputCallbackRefCon, VTCompressionSessionRef *compressionSessionOut) {
    rn_vk_venc_codec_t encCodec = RN_VENC_H264;
    BOOL encoderIdCompatible = YES;
    BOOL lowLatency = NO;
    if (encoderSpecification) {
        CFTypeRef enHw = CFDictionaryGetValue(encoderSpecification,
                                              kVTVideoEncoderSpecification_EnableHardwareAcceleratedVideoEncoder);
        if (enHw && CFGetTypeID(enHw) == CFBooleanGetTypeID() && !CFBooleanGetValue((CFBooleanRef)enHw)) {
            encoderIdCompatible = NO;
        }
        CFTypeRef reqId = CFDictionaryGetValue(encoderSpecification, kVTVideoEncoderSpecification_EncoderID);
        if (reqId && CFGetTypeID(reqId) == CFStringGetTypeID()) {
            NSString *idStr = (__bridge NSString *)reqId;
            if (![idStr hasPrefix:@"org.rednavi."]) encoderIdCompatible = NO;
        }
        if (__builtin_available(macOS 11.3, *)) {
            CFTypeRef ll = CFDictionaryGetValue(encoderSpecification,
                                                kVTVideoEncoderSpecification_EnableLowLatencyRateControl);
            if (ll && CFGetTypeID(ll) == CFBooleanGetTypeID() && CFBooleanGetValue((CFBooleanRef)ll)) {
                lowLatency = YES;
            }
        }
    }
    OSType srcPixFmt = kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange;
    uint32_t srcBitDepth = 8u;
    if (atomic_load(&g_vt_bridge_on) && !rn_vt_encode_disabled() && encoderIdCompatible &&
        compressionSessionOut && width >= 64 && height >= 64 && !(width & 1) && !(height & 1) &&
        rn_vt_enc_codec_from_fourcc(codecType, &encCodec) &&
        (rn_vt_current_enc_codec_mask() & (1u << encCodec)) &&
        rn_vt_enc_choose_source_pixel_format(sourceImageBufferAttributes, encCodec, &srcPixFmt, &srcBitDepth)) {
        rn_vk_venc_ctx_t *ectx = rn_vt_ensure_enc_ctx();
        if (ectx && (g_vt_venc_caps.codecs_mask & (1u << encCodec)) &&
            (uint32_t)width <= g_vt_venc_caps.max_width[encCodec] &&
            (uint32_t)height <= g_vt_venc_caps.max_height[encCodec]) {
            RedNaviVTEncodeSession *s = [[RedNaviVTEncodeSession alloc] init];
            memset(&s->_cfg, 0, sizeof(s->_cfg));
            s->_cfg.codec = encCodec;
            s->_cfg.width = (uint32_t)width;
            s->_cfg.height = (uint32_t)height;
            s->_cfg.bit_depth = srcBitDepth;
            s->_cfg.fps_num = 60u;
            s->_cfg.fps_den = 1u;
            s->_cfg.gop_length = 60u;
            s->_cfg.rc_mode = RN_VENC_RC_VBR;
            s->_cfg.target_bitrate_bps = 8000000ull;
            s->_cfg.max_bitrate_bps = 12000000ull;
            s->_cfg.constant_qp = 26;
            s->_cfg.low_latency = lowLatency ? true : false;
            s->_realTime = lowLatency;
            s->_codecType = codecType;
            s->_outputCallback = outputCallback;
            s->_outputRefCon = outputCallbackRefCon;
            s->_srcAttrs = sourceImageBufferAttributes ? [(__bridge NSDictionary *)sourceImageBufferAttributes copy] : nil;
            s->_srcPixelFormat = srcPixFmt;
            s->_encodeQueue = dispatch_queue_create("org.rednavi.vt.encode", DISPATCH_QUEUE_SERIAL);
            dispatch_queue_set_specific(s->_encodeQueue, &g_encode_queue_key, (__bridge void *)s, NULL);
            s->_annexbCap = (size_t)width * (size_t)height * 2u + 65536u;
            s->_annexbBuf = (uint8_t *)malloc(s->_annexbCap);
            s->_lpCap = s->_annexbCap;
            s->_lpBuf = (uint8_t *)malloc(s->_lpCap);
            if (s->_annexbBuf && s->_lpBuf) {
                rn_vt_register_enc_session(s);
                *compressionSessionOut = (VTCompressionSessionRef)CFBridgingRetain(s);
                rn_log("rn_vt_bridge: created hardware VCN encode session %p codec=0x%08x %dx%d %u-bit",
                       s, (unsigned)codecType, width, height, srcBitDepth);
                return noErr;
            }
        }
    }
    return orig_VTCompressionSessionCreate
         ? orig_VTCompressionSessionCreate(allocator, width, height, codecType, encoderSpecification,
                                           sourceImageBufferAttributes, compressedDataAllocator,
                                           outputCallback, outputCallbackRefCon, compressionSessionOut)
         : kVTCouldNotFindVideoEncoderErr;
}

static CVPixelBufferPoolRef hook_VTCompressionSessionGetPixelBufferPool(VTCompressionSessionRef session) {
    RedNaviVTEncodeSession *s = rn_vt_lookup_enc_session(session);
    if (s) {
        if (atomic_load(&s->_invalidated)) return NULL;
        __block CVPixelBufferPoolRef pool = NULL;
        rn_vt_enc_sync(s, ^{
            if (!atomic_load(&s->_invalidated)) pool = rn_vt_enc_ensure_src_pool_locked(s);
        });
        return pool;
    }
    return orig_VTCompressionSessionGetPixelBufferPool
         ? orig_VTCompressionSessionGetPixelBufferPool(session)
         : NULL;
}

static OSStatus hook_VTCompressionSessionPrepareToEncodeFrames(VTCompressionSessionRef session) {
    RedNaviVTEncodeSession *s = rn_vt_lookup_enc_session(session);
    if (s) {
        if (atomic_load(&s->_invalidated)) return kVTInvalidSessionErr;
        __block OSStatus st = noErr;
        rn_vt_enc_sync(s, ^{
            (void)rn_vt_enc_ensure_src_pool_locked(s);
            st = rn_vt_enc_ensure_session(s);
        });
        return st;
    }
    return orig_VTCompressionSessionPrepareToEncodeFrames
         ? orig_VTCompressionSessionPrepareToEncodeFrames(session)
         : kVTInvalidSessionErr;
}

static CMSampleBufferRef rn_vt_enc_build_sample_buffer(
    RedNaviVTEncodeSession *s, const rn_vk_venc_frame_out_t *fout,
    CMTimeScale timeScale, CMTime duration, OSStatus *outErr) {
    if (outErr) *outErr = noErr;
    const uint8_t *samplePtr = NULL;
    size_t sampleSize = 0;
    if (s->_cfg.codec == RN_VENC_AV1) {
        samplePtr = fout->bitstream;
        sampleSize = fout->bitstream_size;
    } else {
        uint32_t naluCount = 0;
        // Match Apple VideoToolbox CMSampleBuffer format: parameter sets (SPS/PPS/VPS)
        // live in CMVideoFormatDescription, while CMBlockBuffer holds VCL/slice NALUs.
        int lpLen = rn_vk_venc_annexb_to_length_prefixed_vcl(fout->bitstream, fout->bitstream_size,
                                                             s->_cfg.codec, s->_lpBuf, s->_lpCap, &naluCount);
        if (lpLen <= 0) {
            lpLen = rn_vk_venc_annexb_to_length_prefixed(fout->bitstream, fout->bitstream_size,
                                                         s->_lpBuf, s->_lpCap, &naluCount);
        }
        if (lpLen <= 0) {
            if (outErr) *outErr = kVTVideoEncoderMalfunctionErr;
            return NULL;
        }
        samplePtr = s->_lpBuf;
        sampleSize = (size_t)lpLen;
    }
    CMBlockBufferRef blockBuf = NULL;
    OSStatus berr = CMBlockBufferCreateWithMemoryBlock(kCFAllocatorDefault, NULL, sampleSize,
                                                       kCFAllocatorDefault, NULL, 0, sampleSize,
                                                       kCMBlockBufferAssureMemoryNowFlag, &blockBuf);
    if (berr != noErr || !blockBuf) {
        if (outErr) *outErr = berr ? berr : kVTVideoEncoderMalfunctionErr;
        return NULL;
    }
    CMBlockBufferReplaceDataBytes(samplePtr, blockBuf, 0, sampleSize);
    CMTimeScale effScale = timeScale > 0 ? timeScale : 1000000;
    CMSampleTimingInfo timing = {
        .duration = duration,
        .presentationTimeStamp = CMTimeMake(fout->pts, effScale),
        .decodeTimeStamp = CMTimeMake(fout->dts, effScale),
    };
    CMSampleBufferRef sbuf = NULL;
    OSStatus serr = CMSampleBufferCreateReady(kCFAllocatorDefault, blockBuf, s->_fmtDesc, 1,
                                              1, &timing, 1, &sampleSize, &sbuf);
    CFRelease(blockBuf);
    if (serr != noErr || !sbuf) {
        if (outErr) *outErr = serr ? serr : kVTVideoEncoderMalfunctionErr;
        return NULL;
    }
    // Always populate the sample attachments dictionary (even on keyframes) so
    // callers such as WebRTC/StarDesk that test
    //   atts = CMSampleBufferGetSampleAttachmentsArray(sbuf, false);
    //   isKey = (atts && count > 0) && !CFDictionaryContainsKey(atts[0], kCMSampleAttachmentKey_NotSync);
    // recognize keyframes reliably.
    CFArrayRef atts = CMSampleBufferGetSampleAttachmentsArray(sbuf, true);
    if (atts && CFArrayGetCount(atts) > 0) {
        CFMutableDictionaryRef d = (CFMutableDictionaryRef)CFArrayGetValueAtIndex(atts, 0);
        CFDictionarySetValue(d, kCMSampleAttachmentKey_DependsOnOthers,
                             fout->is_keyframe ? kCFBooleanFalse : kCFBooleanTrue);
        if (!fout->is_keyframe) {
            CFDictionarySetValue(d, kCMSampleAttachmentKey_NotSync, kCFBooleanTrue);
        }
    }
    return sbuf;
}

static OSStatus rn_vt_encode_common(
    RedNaviVTEncodeSession *s, CVImageBufferRef imageBuffer,
    CMTime presentationTimeStamp, CMTime duration,
    CFDictionaryRef frameProperties, void *sourceFrameRefCon,
    VTEncodeInfoFlags *infoFlagsOut, VTCompressionOutputHandler outputHandler) {
    if (atomic_load(&s->_invalidated) || !imageBuffer) return kVTInvalidSessionErr;
    const OSType pf = CVPixelBufferGetPixelFormatType(imageBuffer);
    uint32_t bd = 0;
    BOOL isBgra = NO, isArgb = NO, isI420 = NO;
    if (pf == kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange ||
        pf == kCVPixelFormatType_420YpCbCr8BiPlanarFullRange) {
        bd = 8u;
    } else if (pf == kCVPixelFormatType_420YpCbCr10BiPlanarVideoRange ||
               pf == kCVPixelFormatType_420YpCbCr10BiPlanarFullRange) {
        if (s->_cfg.codec == RN_VENC_H264) return kVTPixelTransferNotSupportedErr;
        bd = 10u;
    } else if (pf == kCVPixelFormatType_420YpCbCr8Planar ||
               pf == kCVPixelFormatType_420YpCbCr8PlanarFullRange) {
        bd = 8u;
        isI420 = YES;
    } else if (pf == kCVPixelFormatType_32BGRA) {
        bd = 8u;
        isBgra = YES;
    } else if (pf == kCVPixelFormatType_32ARGB) {
        bd = 8u;
        isArgb = YES;
    } else {
        return kVTPixelTransferNotSupportedErr;
    }
    const BOOL isRgb = isBgra || isArgb;
    if (isI420 && CVPixelBufferGetPlaneCount(imageBuffer) != 3) return kVTPixelTransferNotSupportedErr;
    if (!isRgb && !isI420 && CVPixelBufferGetPlaneCount(imageBuffer) != 2) return kVTPixelTransferNotSupportedErr;
    BOOL forceKey = NO;
    if (frameProperties) {
        CFTypeRef fk = CFDictionaryGetValue(frameProperties, kVTEncodeFrameOptionKey_ForceKeyFrame);
        if (fk) {
            if (CFGetTypeID(fk) == CFBooleanGetTypeID()) {
                forceKey = CFBooleanGetValue((CFBooleanRef)fk);
            } else if (CFGetTypeID(fk) == CFNumberGetTypeID()) {
                int v = 0;
                if (CFNumberGetValue((CFNumberRef)fk, kCFNumberIntType, &v)) forceKey = (v != 0);
            }
        }
    }
    CVPixelBufferLockBaseAddress(imageBuffer, kCVPixelBufferLock_ReadOnly);
    __block OSStatus st = noErr;
    __block BOOL queuedAsync = NO;
    rn_vt_enc_delivery_t deliveries[8];
    memset(deliveries, 0, sizeof(deliveries));
    rn_vt_enc_delivery_t *deliveriesPtr = deliveries;
    __block uint32_t deliveryCount = 0u;
    __block VTCompressionOutputCallback outCb = NULL;
    __block void *outRef = NULL;
    rn_vt_enc_sync(s, ^{
        if (atomic_load(&s->_invalidated)) { st = kVTInvalidSessionErr; return; }
        if (s->_encSession && s->_cfg.bit_depth != bd) {
            while (s->_inflightCount > 0u) {
                rn_vk_venc_frame_out_t dfout;
                memset(&dfout, 0, sizeof(dfout));
                dfout.bitstream = s->_annexbBuf;
                dfout.bitstream_cap = s->_annexbCap;
                int got = rn_vk_venc_flush_next(s->_encSession, true, &dfout);
                rn_vt_enc_inflight_t meta;
                rn_vt_enc_pop_inflight_meta(s, &meta);
                if (got > 0 && dfout.bitstream_size > 0 && deliveryCount < 8u) {
                    OSStatus bSt = noErr;
                    CMSampleBufferRef sb = rn_vt_enc_build_sample_buffer(s, &dfout, meta.timeScale, meta.duration, &bSt);
                    deliveriesPtr[deliveryCount].sbuf = sb;
                    deliveriesPtr[deliveryCount].sourceFrameRefCon = meta.sourceFrameRefCon;
                    deliveriesPtr[deliveryCount].outputHandler = meta.outputHandler;
                    deliveriesPtr[deliveryCount].status = sb ? noErr : bSt;
                    meta.outputHandler = NULL;
                    deliveryCount++;
                }
                rn_vt_enc_release_inflight_entry(&meta);
                if (got <= 0) break;
            }
            rn_vk_venc_session_destroy(s->_encSession);
            s->_encSession = NULL;
            rn_vt_enc_discard_inflight_locked(s);
            if (s->_fmtDesc) { CFRelease(s->_fmtDesc); s->_fmtDesc = NULL; }
        }
        if (!s->_encSession) {
            s->_cfg.bit_depth = bd;
            st = rn_vt_enc_ensure_session(s);
            if (st != noErr) return;
        }
        if (!s->_fmtDesc) { st = kVTVideoEncoderMalfunctionErr; return; }
        const uint32_t fw = (uint32_t)CVPixelBufferGetWidth(imageBuffer);
        const uint32_t fh = (uint32_t)CVPixelBufferGetHeight(imageBuffer);
        if (fw != s->_cfg.width || fh != s->_cfg.height) {
            st = kVTPixelTransferNotSupportedErr;
            return;
        }
        s->_lastTimeScale = presentationTimeStamp.timescale;
        s->_lastDuration = duration;
        outCb = s->_outputCallback;
        outRef = s->_outputRefCon;

        rn_vk_venc_frame_out_t fout;
        memset(&fout, 0, sizeof(fout));
        fout.bitstream = s->_annexbBuf;
        fout.bitstream_cap = s->_annexbCap;

        const BOOL useAsync = (s->_cfg.max_b_frames == 0u) && rn_vt_enc_async_enabled();
        int encRc = 0;
        if (isRgb) {
            // Fast path: route packed BGRA8/ARGB8 directly through VCN4 GPU compute CSC
            // (zero-copy VK_EXT_external_memory_host import for IOSurface-backed CVPixelBuffers).
            const uint8_t *rgb = (const uint8_t *)CVPixelBufferGetBaseAddress(imageBuffer);
            const size_t rStride = CVPixelBufferGetBytesPerRow(imageBuffer);
            IOSurfaceRef ioSurf = CVPixelBufferGetIOSurface(imageBuffer);
            const size_t allocSize = ioSurf ? IOSurfaceGetAllocSize(ioSurf) : CVPixelBufferGetDataSize(imageBuffer);
            rn_vk_venc_rgb_frame_in_t rgbin;
            memset(&rgbin, 0, sizeof(rgbin));
            rgbin.width = fw;
            rgbin.height = fh;
            rgbin.format = isArgb ? RN_VENC_RGB_ARGB8 : RN_VENC_RGB_BGRA8;
            rgbin.bt601 = false;
            rgbin.rgb_plane = rgb;
            rgbin.rgb_stride = rStride;
            rgbin.rgb_alloc_size = allocSize;
            rgbin.pts = presentationTimeStamp.value;
            rgbin.force_keyframe = forceKey ? true : false;
            if (useAsync) {
                encRc = rn_vk_venc_submit_frame_rgb_async(s->_encSession, &rgbin, &fout);
                if (encRc > 0 || (encRc < 0 && fout.bitstream_size > 0)) {
                    rn_vt_enc_inflight_t meta;
                    rn_vt_enc_pop_inflight_meta(s, &meta);
                    if (fout.bitstream_size > 0 && deliveryCount < 8u) {
                        OSStatus bSt = noErr;
                        CMSampleBufferRef sb = rn_vt_enc_build_sample_buffer(s, &fout, meta.timeScale, meta.duration, &bSt);
                        deliveriesPtr[deliveryCount].sbuf = sb;
                        deliveriesPtr[deliveryCount].sourceFrameRefCon = meta.sourceFrameRefCon;
                        deliveriesPtr[deliveryCount].outputHandler = meta.outputHandler;
                        deliveriesPtr[deliveryCount].status = sb ? noErr : bSt;
                        meta.outputHandler = NULL;
                        deliveryCount++;
                    }
                    rn_vt_enc_release_inflight_entry(&meta);
                }
                if (encRc < 0) {
                    st = kVTVideoEncoderMalfunctionErr;
                    return;
                }
                const BOOL keepRgb = rn_vk_venc_session_uses_gpu_csc(s->_encSession) &&
                                     ((((uintptr_t)rgb) & 4095u) == 0u);
                rn_vt_enc_push_inflight_meta(s, sourceFrameRefCon, outputHandler,
                                             presentationTimeStamp.timescale, duration,
                                             keepRgb ? imageBuffer : NULL);
                queuedAsync = YES;
                return;
            }
            if (rn_vk_venc_session_uses_gpu_csc(s->_encSession)) {
                encRc = rn_vk_venc_encode_frame_rgb(s->_encSession, &rgbin, &fout);
            } else {
                const size_t yBytes = (size_t)fw * (size_t)fh;
                const size_t need = yBytes + (size_t)fw * (size_t)(fh / 2u);
                if (s->_nv12ScratchCap < need) {
                    uint8_t *nb = (uint8_t *)realloc(s->_nv12Scratch, need);
                    if (!nb) { st = memFullErr; return; }
                    s->_nv12Scratch = nb;
                    s->_nv12ScratchCap = need;
                }
                rn_vt_rgb32_to_nv12_bt709(rgb, rStride, fw, fh, isArgb, s->_nv12Scratch, s->_nv12Scratch + yBytes);
                rn_vk_venc_frame_in_t fin;
                memset(&fin, 0, sizeof(fin));
                fin.width = fw; fin.height = fh; fin.bit_depth = bd;
                fin.y_plane = s->_nv12Scratch; fin.y_stride = fw;
                fin.uv_plane = s->_nv12Scratch + yBytes; fin.uv_stride = fw;
                fin.pts = presentationTimeStamp.value;
                fin.force_keyframe = forceKey ? true : false;
                encRc = rn_vk_venc_encode_frame(s->_encSession, &fin, &fout);
            }
        } else {
            rn_vk_venc_frame_in_t fin;
            memset(&fin, 0, sizeof(fin));
            fin.width = fw;
            fin.height = fh;
            fin.bit_depth = bd;
            if (isI420) {
                const size_t uvBytes = (size_t)fw * (size_t)(fh / 2u);
                if (s->_nv12ScratchCap < uvBytes) {
                    uint8_t *nb = (uint8_t *)realloc(s->_nv12Scratch, uvBytes);
                    if (!nb) { st = memFullErr; return; }
                    s->_nv12Scratch = nb;
                    s->_nv12ScratchCap = uvBytes;
                }
                const uint8_t *uPtr = (const uint8_t *)CVPixelBufferGetBaseAddressOfPlane(imageBuffer, 1);
                const size_t uStride = CVPixelBufferGetBytesPerRowOfPlane(imageBuffer, 1);
                const uint8_t *vPtr = (const uint8_t *)CVPixelBufferGetBaseAddressOfPlane(imageBuffer, 2);
                const size_t vStride = CVPixelBufferGetBytesPerRowOfPlane(imageBuffer, 2);
                rn_vt_i420_interleave_uv(uPtr, uStride, vPtr, vStride, fw, fh, s->_nv12Scratch);
                fin.y_plane = (const uint8_t *)CVPixelBufferGetBaseAddressOfPlane(imageBuffer, 0);
                fin.y_stride = CVPixelBufferGetBytesPerRowOfPlane(imageBuffer, 0);
                fin.uv_plane = s->_nv12Scratch;
                fin.uv_stride = fw;
            } else {
                fin.y_plane = (const uint8_t *)CVPixelBufferGetBaseAddressOfPlane(imageBuffer, 0);
                fin.y_stride = CVPixelBufferGetBytesPerRowOfPlane(imageBuffer, 0);
                fin.uv_plane = (const uint8_t *)CVPixelBufferGetBaseAddressOfPlane(imageBuffer, 1);
                fin.uv_stride = CVPixelBufferGetBytesPerRowOfPlane(imageBuffer, 1);
            }
            fin.pts = presentationTimeStamp.value;
            fin.force_keyframe = forceKey ? true : false;
            if (useAsync) {
                encRc = rn_vk_venc_submit_frame_async(s->_encSession, &fin, &fout);
                if (encRc > 0 || (encRc < 0 && fout.bitstream_size > 0)) {
                    rn_vt_enc_inflight_t meta;
                    rn_vt_enc_pop_inflight_meta(s, &meta);
                    if (fout.bitstream_size > 0 && deliveryCount < 8u) {
                        OSStatus bSt = noErr;
                        CMSampleBufferRef sb = rn_vt_enc_build_sample_buffer(s, &fout, meta.timeScale, meta.duration, &bSt);
                        deliveriesPtr[deliveryCount].sbuf = sb;
                        deliveriesPtr[deliveryCount].sourceFrameRefCon = meta.sourceFrameRefCon;
                        deliveriesPtr[deliveryCount].outputHandler = meta.outputHandler;
                        deliveriesPtr[deliveryCount].status = sb ? noErr : bSt;
                        meta.outputHandler = NULL;
                        deliveryCount++;
                    }
                    rn_vt_enc_release_inflight_entry(&meta);
                }
                if (encRc < 0) {
                    st = kVTVideoEncoderMalfunctionErr;
                    return;
                }
                rn_vt_enc_push_inflight_meta(s, sourceFrameRefCon, outputHandler,
                                             presentationTimeStamp.timescale, duration, NULL);
                queuedAsync = YES;
                return;
            }
            encRc = rn_vk_venc_encode_frame(s->_encSession, &fin, &fout);
        }
        if (encRc != 0 || (fout.bitstream_size == 0 && s->_cfg.max_b_frames == 0u)) {
            st = kVTVideoEncoderMalfunctionErr;
            return;
        }
        if (fout.bitstream_size > 0 && deliveryCount < 8u) {
            OSStatus bSt = noErr;
            CMSampleBufferRef sb = rn_vt_enc_build_sample_buffer(s, &fout, presentationTimeStamp.timescale, duration, &bSt);
            if (!sb) { st = bSt; return; }
            deliveriesPtr[deliveryCount].sbuf = sb;
            deliveriesPtr[deliveryCount].sourceFrameRefCon = sourceFrameRefCon;
            deliveriesPtr[deliveryCount].outputHandler = outputHandler ? _Block_copy((__bridge const void *)outputHandler) : NULL;
            deliveriesPtr[deliveryCount].status = noErr;
            deliveryCount++;
        }
        while (s->_cfg.max_b_frames > 0u && deliveryCount < 8u) {
            memset(&fout, 0, sizeof(fout));
            fout.bitstream = s->_annexbBuf;
            fout.bitstream_cap = s->_annexbCap;
            int got = rn_vk_venc_flush_next(s->_encSession, false, &fout);
            if (got < 0) { st = kVTVideoEncoderMalfunctionErr; return; }
            if (got == 0 || fout.bitstream_size == 0) break;
            OSStatus bSt = noErr;
            CMSampleBufferRef sb = rn_vt_enc_build_sample_buffer(s, &fout, presentationTimeStamp.timescale, duration, &bSt);
            if (!sb) { st = bSt; return; }
            deliveriesPtr[deliveryCount].sbuf = sb;
            deliveriesPtr[deliveryCount].sourceFrameRefCon = sourceFrameRefCon;
            deliveriesPtr[deliveryCount].outputHandler = outputHandler ? _Block_copy((__bridge const void *)outputHandler) : NULL;
            deliveriesPtr[deliveryCount].status = noErr;
            deliveryCount++;
        }
    });
    CVPixelBufferUnlockBaseAddress(imageBuffer, kCVPixelBufferLock_ReadOnly);
    if (deliveryCount > 0u) {
        rn_vt_enc_dispatch_deliveries(deliveries, deliveryCount, outCb, outRef);
    }
    if (st == noErr && infoFlagsOut) {
        *infoFlagsOut = queuedAsync ? kVTEncodeInfo_Asynchronous : 0;
    }
    return st;
}

static OSStatus hook_VTCompressionSessionEncodeFrame(
    VTCompressionSessionRef session, CVImageBufferRef imageBuffer,
    CMTime presentationTimeStamp, CMTime duration,
    CFDictionaryRef frameProperties, void *sourceFrameRefCon,
    VTEncodeInfoFlags *infoFlagsOut) {
    RedNaviVTEncodeSession *s = rn_vt_lookup_enc_session(session);
    if (!s) {
        return orig_VTCompressionSessionEncodeFrame
             ? orig_VTCompressionSessionEncodeFrame(session, imageBuffer, presentationTimeStamp,
                                                    duration, frameProperties, sourceFrameRefCon, infoFlagsOut)
             : kVTInvalidSessionErr;
    }
    return rn_vt_encode_common(s, imageBuffer, presentationTimeStamp, duration,
                               frameProperties, sourceFrameRefCon, infoFlagsOut, nil);
}

static OSStatus hook_VTCompressionSessionEncodeFrameWithOutputHandler(
    VTCompressionSessionRef session, CVImageBufferRef imageBuffer,
    CMTime presentationTimeStamp, CMTime duration,
    CFDictionaryRef frameProperties, VTEncodeInfoFlags *infoFlagsOut,
    VTCompressionOutputHandler outputHandler) {
    RedNaviVTEncodeSession *s = rn_vt_lookup_enc_session(session);
    if (!s) {
        return orig_VTCompressionSessionEncodeFrameWithOutputHandler
             ? orig_VTCompressionSessionEncodeFrameWithOutputHandler(session, imageBuffer, presentationTimeStamp,
                                                                     duration, frameProperties, infoFlagsOut, outputHandler)
             : kVTInvalidSessionErr;
    }
    return rn_vt_encode_common(s, imageBuffer, presentationTimeStamp, duration,
                               frameProperties, NULL, infoFlagsOut, outputHandler);
}

static OSStatus hook_VTCopyVideoEncoderList(CFDictionaryRef options, CFArrayRef *listOfVideoEncodersOut) {
    OSStatus st = orig_VTCopyVideoEncoderList
                ? orig_VTCopyVideoEncoderList(options, listOfVideoEncodersOut)
                : noErr;
    if (st != noErr || !listOfVideoEncodersOut || !atomic_load(&g_vt_bridge_on)) return st;
    const uint32_t encMask = rn_vt_current_enc_codec_mask();
    if (!encMask) return st;

    NSMutableArray *list = *listOfVideoEncodersOut
                         ? [((__bridge NSArray *)*listOfVideoEncodersOut) mutableCopy]
                         : [NSMutableArray array];
    if (*listOfVideoEncodersOut) CFRelease(*listOfVideoEncodersOut);

    struct {
        rn_vk_venc_codec_t codec;
        CMVideoCodecType fourcc;
        NSString *codecName;
        NSString *encoderName;
    } entries[] = {
        { RN_VENC_AV1,  kCMVideoCodecType_AV1,  @"AV1",  @"RedNavi VCN 4.0 AV1 (Hardware)" },
        { RN_VENC_HEVC, kCMVideoCodecType_HEVC, @"HEVC", @"RedNavi VCN 4.0 HEVC (Hardware)" },
        { RN_VENC_H264, kCMVideoCodecType_H264, @"H.264", @"RedNavi VCN 4.0 H.264 (Hardware)" },
    };
    for (size_t i = 0; i < sizeof(entries) / sizeof(entries[0]); i++) {
        if (!(encMask & (1u << entries[i].codec))) continue;
        NSString *encId = rn_vt_enc_id_for_codec(entries[i].codec);
        NSDictionary *info = @{
            (__bridge NSString *)kVTVideoEncoderList_CodecType: @((uint32_t)entries[i].fourcc),
            (__bridge NSString *)kVTVideoEncoderList_EncoderID: encId,
            (__bridge NSString *)kVTVideoEncoderList_CodecName: entries[i].codecName,
            (__bridge NSString *)kVTVideoEncoderList_EncoderName: entries[i].encoderName,
            (__bridge NSString *)kVTVideoEncoderList_DisplayName: entries[i].encoderName,
            (__bridge NSString *)kVTVideoEncoderList_IsHardwareAccelerated: @YES,
            (__bridge NSString *)kVTVideoEncoderList_SupportsFrameReordering: @YES,
        };
        [list addObject:info];
    }
    *listOfVideoEncodersOut = (__bridge_retained CFArrayRef)list;
    return noErr;
}

static OSStatus hook_VTCopySupportedPropertyDictionaryForEncoder(
    int32_t width, int32_t height, CMVideoCodecType codecType,
    CFDictionaryRef encoderSpecification, CFStringRef *encoderIDOut,
    CFDictionaryRef *supportedPropertiesOut) {
    rn_vk_venc_codec_t encCodec = RN_VENC_H264;
    if (atomic_load(&g_vt_bridge_on) && !rn_vt_encode_disabled() &&
        width >= 64 && height >= 64 &&
        rn_vt_enc_codec_from_fourcc(codecType, &encCodec) &&
        (rn_vt_current_enc_codec_mask() & (1u << encCodec))) {
        const uint32_t maxW = (encCodec == RN_VENC_H264) ? 4096u : 8192u;
        const uint32_t maxH = (encCodec == RN_VENC_H264) ? 4096u : 4352u;
        BOOL match = ((uint32_t)width <= maxW && (uint32_t)height <= maxH);
        if (match && encoderSpecification) {
            CFTypeRef enHw = CFDictionaryGetValue(encoderSpecification,
                                                  kVTVideoEncoderSpecification_EnableHardwareAcceleratedVideoEncoder);
            if (enHw && CFGetTypeID(enHw) == CFBooleanGetTypeID() && !CFBooleanGetValue((CFBooleanRef)enHw)) {
                match = NO;
            }
            CFTypeRef reqId = CFDictionaryGetValue(encoderSpecification, kVTVideoEncoderSpecification_EncoderID);
            if (reqId && CFGetTypeID(reqId) == CFStringGetTypeID() &&
                ![((__bridge NSString *)reqId) hasPrefix:@"org.rednavi."]) {
                match = NO;
            }
        }
        if (match) {
            if (encoderIDOut) *encoderIDOut = (__bridge_retained CFStringRef)rn_vt_enc_id_for_codec(encCodec);
            if (supportedPropertiesOut) *supportedPropertiesOut = (__bridge_retained CFDictionaryRef)rn_vt_enc_supported_props_dict();
            return noErr;
        }
    }
    return orig_VTCopySupportedPropertyDictionaryForEncoder
         ? orig_VTCopySupportedPropertyDictionaryForEncoder(width, height, codecType, encoderSpecification,
                                                            encoderIDOut, supportedPropertiesOut)
         : kVTCouldNotFindVideoEncoderErr;
}

static OSStatus hook_VTCompressionSessionCompleteFrames(VTCompressionSessionRef session, CMTime completeUntilPTS) {
    (void)completeUntilPTS;
    RedNaviVTEncodeSession *s = rn_vt_lookup_enc_session(session);
    if (s) {
        if (atomic_load(&s->_invalidated)) return kVTInvalidSessionErr;
        rn_vt_enc_delivery_t flushed[8];
        memset(flushed, 0, sizeof(flushed));
        rn_vt_enc_delivery_t *flushedPtr = flushed;
        __block uint32_t flushedCount = 0u;
        __block VTCompressionOutputCallback outCb = NULL;
        __block void *outRef = NULL;
        rn_vt_enc_sync(s, ^{
            if (!s->_encSession || !s->_fmtDesc) return;
            while (flushedCount < 8u) {
                rn_vk_venc_frame_out_t fout;
                memset(&fout, 0, sizeof(fout));
                fout.bitstream = s->_annexbBuf;
                fout.bitstream_cap = s->_annexbCap;
                int got = rn_vk_venc_flush_next(s->_encSession, true, &fout);
                rn_vt_enc_inflight_t meta;
                memset(&meta, 0, sizeof(meta));
                const BOOL hadMeta = (s->_inflightCount > 0u);
                if (hadMeta) rn_vt_enc_pop_inflight_meta(s, &meta);
                if (got <= 0) {
                    if (hadMeta) {
                        if (got < 0 && flushedCount < 8u) {
                            flushedPtr[flushedCount].sbuf = NULL;
                            flushedPtr[flushedCount].sourceFrameRefCon = meta.sourceFrameRefCon;
                            flushedPtr[flushedCount].outputHandler = meta.outputHandler;
                            flushedPtr[flushedCount].status = kVTVideoEncoderMalfunctionErr;
                            meta.outputHandler = NULL;
                            flushedCount++;
                        }
                        rn_vt_enc_release_inflight_entry(&meta);
                    }
                    break;
                }
                if (fout.bitstream_size > 0) {
                    CMTimeScale ts = hadMeta ? meta.timeScale : s->_lastTimeScale;
                    CMTime dur = hadMeta ? meta.duration : s->_lastDuration;
                    OSStatus bSt = noErr;
                    CMSampleBufferRef sb = rn_vt_enc_build_sample_buffer(s, &fout, ts, dur, &bSt);
                    flushedPtr[flushedCount].sbuf = sb;
                    flushedPtr[flushedCount].sourceFrameRefCon = hadMeta ? meta.sourceFrameRefCon : NULL;
                    flushedPtr[flushedCount].outputHandler = hadMeta ? meta.outputHandler : NULL;
                    flushedPtr[flushedCount].status = sb ? noErr : bSt;
                    meta.outputHandler = NULL;
                    flushedCount++;
                }
                if (hadMeta) rn_vt_enc_release_inflight_entry(&meta);
            }
            outCb = s->_outputCallback;
            outRef = s->_outputRefCon;
        });
        rn_vt_enc_dispatch_deliveries(flushed, flushedCount, outCb, outRef);
        return noErr;
    }
    return orig_VTCompressionSessionCompleteFrames
         ? orig_VTCompressionSessionCompleteFrames(session, completeUntilPTS)
         : kVTInvalidSessionErr;
}

static void hook_VTCompressionSessionInvalidate(VTCompressionSessionRef session) {
    RedNaviVTEncodeSession *s = rn_vt_lookup_enc_session(session);
    if (s) {
        if (atomic_exchange(&s->_invalidated, 1) == 0 && s->_encodeQueue) {
            void (^cleanup)(void) = ^{
                if (s->_encSession) { rn_vk_venc_session_destroy(s->_encSession); s->_encSession = NULL; }
                rn_vt_enc_discard_inflight_locked(s);
                if (s->_srcPool) { CVPixelBufferPoolRelease(s->_srcPool); s->_srcPool = NULL; }
            };
            if (dispatch_get_specific(&g_encode_queue_key) == (__bridge void *)s) {
                cleanup();
            } else {
                dispatch_sync(s->_encodeQueue, cleanup);
            }
        }
        return;
    }
    if (orig_VTCompressionSessionInvalidate) orig_VTCompressionSessionInvalidate(session);
}

static OSStatus hook_VTSessionCopyProperty(VTSessionRef session, CFStringRef propertyKey,
                                           CFAllocatorRef allocator, void *propertyValueOut) {
    RedNaviVTEncodeSession *enc = rn_vt_lookup_enc_session(session);
    if (enc) {
        if (!propertyKey) return paramErr;
        if (atomic_load(&enc->_invalidated)) return kVTInvalidSessionErr;
        if (CFEqual(propertyKey, kVTCompressionPropertyKey_UsingHardwareAcceleratedVideoEncoder)) {
            if (propertyValueOut) *(CFTypeRef *)propertyValueOut = CFRetain(kCFBooleanTrue);
            return noErr;
        }
        if (CFEqual(propertyKey, kVTCompressionPropertyKey_AverageBitRate)) {
            if (propertyValueOut) {
                __block int64_t bps = 0;
                rn_vt_enc_sync(enc, ^{ bps = (int64_t)enc->_cfg.target_bitrate_bps; });
                *(CFTypeRef *)propertyValueOut = CFNumberCreate(allocator, kCFNumberSInt64Type, &bps);
            }
            return noErr;
        }
        if (CFEqual(propertyKey, kVTCompressionPropertyKey_MaxKeyFrameInterval)) {
            if (propertyValueOut) {
                __block int32_t gop = 0;
                rn_vt_enc_sync(enc, ^{ gop = (int32_t)enc->_cfg.gop_length; });
                *(CFTypeRef *)propertyValueOut = CFNumberCreate(allocator, kCFNumberSInt32Type, &gop);
            }
            return noErr;
        }
        if (CFEqual(propertyKey, kVTCompressionPropertyKey_ExpectedFrameRate)) {
            if (propertyValueOut) {
                __block double fps = 60.0;
                rn_vt_enc_sync(enc, ^{
                    fps = enc->_cfg.fps_den ? ((double)enc->_cfg.fps_num / (double)enc->_cfg.fps_den) : 60.0;
                });
                *(CFTypeRef *)propertyValueOut = CFNumberCreate(allocator, kCFNumberDoubleType, &fps);
            }
            return noErr;
        }
        if (CFEqual(propertyKey, kVTCompressionPropertyKey_AllowFrameReordering)) {
            if (propertyValueOut) {
                __block BOOL reord = NO;
                rn_vt_enc_sync(enc, ^{ reord = enc->_allowReordering; });
                *(CFTypeRef *)propertyValueOut = CFRetain(reord ? kCFBooleanTrue : kCFBooleanFalse);
            }
            return noErr;
        }
        if (CFEqual(propertyKey, kVTCompressionPropertyKey_RealTime)) {
            if (propertyValueOut) {
                __block BOOL rt = NO;
                rn_vt_enc_sync(enc, ^{ rt = enc->_realTime; });
                *(CFTypeRef *)propertyValueOut = CFRetain(rt ? kCFBooleanTrue : kCFBooleanFalse);
            }
            return noErr;
        }
        if (CFEqual(propertyKey, kVTCompressionPropertyKey_ProfileLevel)) {
            __block NSString *pl = nil;
            rn_vt_enc_sync(enc, ^{ pl = enc->_profileLevel; });
            if (pl) {
                if (propertyValueOut) *(CFTypeRef *)propertyValueOut = (__bridge_retained CFStringRef)pl;
                return noErr;
            }
        }
        return kVTPropertyNotSupportedErr;
    }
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
    RedNaviVTEncodeSession *enc = rn_vt_lookup_enc_session(session);
    if (enc) {
        if (!propertyKey) return paramErr;
        if (atomic_load(&enc->_invalidated)) return kVTInvalidSessionErr;
        if (CFEqual(propertyKey, kVTCompressionPropertyKey_AverageBitRate) && propertyValue &&
            CFGetTypeID(propertyValue) == CFNumberGetTypeID()) {
            int64_t bps = 0;
            if (CFNumberGetValue((CFNumberRef)propertyValue, kCFNumberSInt64Type, &bps) && bps > 0) {
                rn_vt_enc_sync(enc, ^{
                    enc->_cfg.target_bitrate_bps = (uint64_t)bps;
                    if (!enc->_hasDataRateLimit || enc->_cfg.max_bitrate_bps < enc->_cfg.target_bitrate_bps)
                        enc->_cfg.max_bitrate_bps = (enc->_cfg.target_bitrate_bps * 3ull) / 2ull;
                    if (enc->_encSession) {
                        rn_vk_venc_update_rate_control(enc->_encSession, (uint64_t)bps,
                                                       enc->_cfg.max_bitrate_bps, 0u, 0u, 0u);
                    }
                });
            }
            return noErr;
        }
        if (CFEqual(propertyKey, kVTCompressionPropertyKey_DataRateLimits) && propertyValue &&
            CFGetTypeID(propertyValue) == CFArrayGetTypeID()) {
            CFArrayRef arr = (CFArrayRef)propertyValue;
            if (CFArrayGetCount(arr) >= 2) {
                CFTypeRef bRef = CFArrayGetValueAtIndex(arr, 0);
                CFTypeRef sRef = CFArrayGetValueAtIndex(arr, 1);
                double bytes = 0.0, secs = 0.0;
                if (bRef && sRef && CFGetTypeID(bRef) == CFNumberGetTypeID() &&
                    CFGetTypeID(sRef) == CFNumberGetTypeID() &&
                    CFNumberGetValue((CFNumberRef)bRef, kCFNumberDoubleType, &bytes) &&
                    CFNumberGetValue((CFNumberRef)sRef, kCFNumberDoubleType, &secs) &&
                    bytes > 0.0 && secs > 0.0) {
                    const uint64_t maxBps = (uint64_t)((bytes * 8.0) / secs);
                    if (maxBps > 0ull) {
                        rn_vt_enc_sync(enc, ^{
                            enc->_hasDataRateLimit = YES;
                            enc->_cfg.max_bitrate_bps = maxBps < enc->_cfg.target_bitrate_bps
                                                      ? enc->_cfg.target_bitrate_bps : maxBps;
                            if (enc->_encSession) {
                                rn_vk_venc_update_rate_control(enc->_encSession, 0ull, enc->_cfg.max_bitrate_bps, 0u, 0u, 0u);
                            }
                        });
                    }
                }
            }
            return noErr;
        }
        if (CFEqual(propertyKey, kVTCompressionPropertyKey_MaxKeyFrameInterval) && propertyValue &&
            CFGetTypeID(propertyValue) == CFNumberGetTypeID()) {
            int32_t gop = 0;
            if (CFNumberGetValue((CFNumberRef)propertyValue, kCFNumberSInt32Type, &gop) && gop >= 0) {
                const uint32_t effGop = (gop == 0) ? 36000u : (uint32_t)gop;
                rn_vt_enc_sync(enc, ^{
                    enc->_cfg.gop_length = effGop;
                    if (enc->_encSession) {
                        rn_vk_venc_update_rate_control(enc->_encSession, 0ull, 0ull, 0u, 0u, effGop);
                    }
                });
            }
            return noErr;
        }
        if (CFEqual(propertyKey, kVTCompressionPropertyKey_MaxKeyFrameIntervalDuration) && propertyValue &&
            CFGetTypeID(propertyValue) == CFNumberGetTypeID()) {
            double secs = 0.0;
            if (CFNumberGetValue((CFNumberRef)propertyValue, kCFNumberDoubleType, &secs) && secs > 0.0) {
                rn_vt_enc_sync(enc, ^{
                    const double fps = enc->_cfg.fps_den ? ((double)enc->_cfg.fps_num / (double)enc->_cfg.fps_den) : 60.0;
                    uint32_t effGop = (uint32_t)(secs * fps + 0.5);
                    if (effGop < 1u) effGop = 1u;
                    enc->_cfg.gop_length = effGop;
                    if (enc->_encSession) {
                        rn_vk_venc_update_rate_control(enc->_encSession, 0ull, 0ull, 0u, 0u, effGop);
                    }
                });
            }
            return noErr;
        }
        BOOL isFpsProp = CFEqual(propertyKey, kVTCompressionPropertyKey_ExpectedFrameRate);
        if (!isFpsProp) {
            if (@available(macOS 15.0, *)) {
                isFpsProp = CFEqual(propertyKey, kVTCompressionPropertyKey_MaximumRealTimeFrameRate);
            }
        }
        if (isFpsProp && propertyValue &&
            CFGetTypeID(propertyValue) == CFNumberGetTypeID()) {
            double fps = 0.0;
            if (CFNumberGetValue((CFNumberRef)propertyValue, kCFNumberDoubleType, &fps) && fps >= 1.0) {
                const uint32_t fpsNum = (uint32_t)(fps + 0.5);
                rn_vt_enc_sync(enc, ^{
                    enc->_cfg.fps_num = fpsNum;
                    enc->_cfg.fps_den = 1u;
                    if (enc->_encSession) {
                        rn_vk_venc_update_rate_control(enc->_encSession, 0ull, 0ull, fpsNum, 1u, 0u);
                    }
                });
            }
            return noErr;
        }
        if (CFEqual(propertyKey, kVTCompressionPropertyKey_AllowFrameReordering) && propertyValue &&
            CFGetTypeID(propertyValue) == CFBooleanGetTypeID()) {
            BOOL allow = CFBooleanGetValue((CFBooleanRef)propertyValue);
            rn_vt_enc_sync(enc, ^{
                enc->_allowReordering = (allow && !enc->_realTime) ? YES : NO;
                if (!enc->_encSession) {
                    enc->_cfg.allow_frame_reordering = enc->_allowReordering ? true : false;
                    enc->_cfg.max_b_frames = enc->_allowReordering ? 2u : 0u;
                }
            });
            return noErr;
        }
        if (CFEqual(propertyKey, kVTCompressionPropertyKey_RealTime) && propertyValue &&
            CFGetTypeID(propertyValue) == CFBooleanGetTypeID()) {
            BOOL rt = CFBooleanGetValue((CFBooleanRef)propertyValue);
            rn_vt_enc_sync(enc, ^{
                enc->_realTime = rt;
                enc->_cfg.low_latency = rt ? true : false;
                if (rt) {
                    enc->_allowReordering = NO;
                    if (!enc->_encSession) {
                        enc->_cfg.allow_frame_reordering = false;
                        enc->_cfg.max_b_frames = 0u;
                    }
                }
            });
            return noErr;
        }
        if (CFEqual(propertyKey, kVTCompressionPropertyKey_ProfileLevel) && propertyValue &&
            CFGetTypeID(propertyValue) == CFStringGetTypeID()) {
            NSString *pl = (__bridge NSString *)propertyValue;
            if ([pl containsString:@"444"] || [pl containsString:@"422"]) {
                return kVTPropertyNotSupportedErr;
            }
            __block OSStatus pst = noErr;
            rn_vt_enc_sync(enc, ^{
                if ([pl containsString:@"Main10"] || [pl containsString:@"10Bit"]) {
                    if (enc->_cfg.codec == RN_VENC_H264) {
                        pst = kVTPropertyNotSupportedErr;
                        return;
                    }
                    if (!enc->_encSession) enc->_cfg.bit_depth = 10u;
                }
                enc->_profileLevel = [pl copy];
            });
            return pst;
        }
        return noErr;
    }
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

static OSStatus hook_VTSessionSetProperties(VTSessionRef session, CFDictionaryRef propertyDictionary) {
    if (rn_vt_lookup_enc_session(session) || rn_vt_lookup_session(session)) {
        if (!propertyDictionary) return noErr;
        NSDictionary *dict = (__bridge NSDictionary *)propertyDictionary;
        OSStatus firstErr = noErr;
        for (id key in dict) {
            if (![key isKindOfClass:[NSString class]]) continue;
            OSStatus st = hook_VTSessionSetProperty(session, (__bridge CFStringRef)key,
                                                    (__bridge CFTypeRef)dict[key]);
            if (st != noErr && firstErr == noErr) firstErr = st;
        }
        return firstErr;
    }
    return orig_VTSessionSetProperties
         ? orig_VTSessionSetProperties(session, propertyDictionary)
         : kVTInvalidSessionErr;
}

static OSStatus hook_VTSessionCopySupportedPropertyDictionary(
    VTSessionRef session, CFDictionaryRef *supportedPropertyDictionaryOut) {
    RedNaviVTEncodeSession *enc = rn_vt_lookup_enc_session(session);
    if (enc) {
        if (!supportedPropertyDictionaryOut) return paramErr;
        *supportedPropertyDictionaryOut = (__bridge_retained CFDictionaryRef)rn_vt_enc_supported_props_dict();
        return noErr;
    }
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
    const char *sym_name; // leading underscore, e.g. "_VTCompressionSessionCreate"
    void *orig_ptr;
    void *hook_ptr;
} rn_got_hook_t;

static rn_got_hook_t g_got_hooks[32];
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

    // Locate LINKEDIT, SYMTAB, and DYSYMTAB so unbound __la_symbol_ptr stubs
    // (e.g. LC_DYLD_INFO_ONLY dylibs) are matched by indirect symbol name too.
    const struct segment_command_64 *linkeditSeg = NULL;
    const struct symtab_command *symtabCmd = NULL;
    const struct dysymtab_command *dysymtabCmd = NULL;
    const uint8_t *scan = cmd;
    for (uint32_t c = 0; c < hdr->ncmds; c++) {
        const struct load_command *lc = (const struct load_command *)scan;
        if (lc->cmd == LC_SEGMENT_64) {
            const struct segment_command_64 *seg = (const struct segment_command_64 *)lc;
            if (strcmp(seg->segname, SEG_LINKEDIT) == 0) linkeditSeg = seg;
        } else if (lc->cmd == LC_SYMTAB) {
            symtabCmd = (const struct symtab_command *)lc;
        } else if (lc->cmd == LC_DYSYMTAB) {
            dysymtabCmd = (const struct dysymtab_command *)lc;
        }
        scan += lc->cmdsize;
    }

    const struct nlist_64 *symtab = NULL;
    const char *strtab = NULL;
    const uint32_t *indirectSymtab = NULL;
    if (linkeditSeg && symtabCmd && dysymtabCmd && dysymtabCmd->nindirectsyms > 0 &&
        symtabCmd->nsyms > 0 && symtabCmd->strsize > 0 &&
        linkeditSeg->filesize > 0 &&
        symtabCmd->symoff >= linkeditSeg->fileoff &&
        symtabCmd->stroff >= linkeditSeg->fileoff &&
        dysymtabCmd->indirectsymoff >= linkeditSeg->fileoff &&
        (uint64_t)symtabCmd->symoff + (uint64_t)symtabCmd->nsyms * sizeof(struct nlist_64) <=
            linkeditSeg->fileoff + linkeditSeg->filesize &&
        (uint64_t)symtabCmd->stroff + (uint64_t)symtabCmd->strsize <=
            linkeditSeg->fileoff + linkeditSeg->filesize &&
        (uint64_t)dysymtabCmd->indirectsymoff + (uint64_t)dysymtabCmd->nindirectsyms * sizeof(uint32_t) <=
            linkeditSeg->fileoff + linkeditSeg->filesize) {
        const uintptr_t linkeditBase = (uintptr_t)slide + (uintptr_t)linkeditSeg->vmaddr - (uintptr_t)linkeditSeg->fileoff;
        symtab = (const struct nlist_64 *)(linkeditBase + symtabCmd->symoff);
        strtab = (const char *)(linkeditBase + symtabCmd->stroff);
        indirectSymtab = (const uint32_t *)(linkeditBase + dysymtabCmd->indirectsymoff);
    }

    for (uint32_t c = 0; c < hdr->ncmds; c++) {
        const struct load_command *lc = (const struct load_command *)cmd;
        if (lc->cmd == LC_SEGMENT_64) {
            const struct segment_command_64 *seg = (const struct segment_command_64 *)lc;
            if (strcmp(seg->segname, "__DATA_CONST") == 0 || strcmp(seg->segname, "__DATA") == 0) {
                const struct section_64 *secs = (const struct section_64 *)(seg + 1);
                for (uint32_t s = 0; s < seg->nsects; s++) {
                    const uint32_t stype = secs[s].flags & SECTION_TYPE;
                    const BOOL isIndirectSec = (stype == S_LAZY_SYMBOL_POINTERS || stype == S_NON_LAZY_SYMBOL_POINTERS);
                    if (!isIndirectSec &&
                        strcmp(secs[s].sectname, "__got") != 0 &&
                        strcmp(secs[s].sectname, "__la_symbol_ptr") != 0 &&
                        strcmp(secs[s].sectname, "__nl_symbol_ptr") != 0) {
                        continue;
                    }
                    void **slots = (void **)(secs[s].addr + slide);
                    size_t count = secs[s].size / sizeof(void *);
                    for (size_t j = 0; j < count; j++) {
                        void *cur = slots[j];
                        void *replacement = NULL;
                        for (size_t k = 0; k < g_got_hook_count; k++) {
                            if (cur == g_got_hooks[k].orig_ptr) {
                                replacement = g_got_hooks[k].hook_ptr;
                                break;
                            }
                        }
                        if (!replacement && isIndirectSec && indirectSymtab && symtab && strtab) {
                            const uint64_t indIdx = (uint64_t)secs[s].reserved1 + (uint64_t)j;
                            if (indIdx < (uint64_t)dysymtabCmd->nindirectsyms) {
                                const uint32_t symIdx = indirectSymtab[indIdx];
                                if (symIdx != INDIRECT_SYMBOL_ABS && symIdx != INDIRECT_SYMBOL_LOCAL &&
                                    (symIdx & (INDIRECT_SYMBOL_LOCAL | INDIRECT_SYMBOL_ABS)) == 0 &&
                                    symIdx < symtabCmd->nsyms) {
                                    const uint32_t strx = symtab[symIdx].n_un.n_strx;
                                    if (strx < symtabCmd->strsize) {
                                        const char *name = strtab + strx;
                                        for (size_t k = 0; k < g_got_hook_count; k++) {
                                            if (g_got_hooks[k].sym_name && strcmp(name, g_got_hooks[k].sym_name) == 0) {
                                                replacement = g_got_hooks[k].hook_ptr;
                                                break;
                                            }
                                        }
                                    }
                                }
                            }
                        }
                        if (replacement && cur != replacement) {
                            mach_vm_address_t page = ((mach_vm_address_t)&slots[j]) & ~((mach_vm_address_t)pageSize - 1);
                            kern_return_t kr = mach_vm_protect(mach_task_self(), page, pageSize, FALSE,
                                                               VM_PROT_READ | VM_PROT_WRITE | VM_PROT_COPY);
                            if (kr != KERN_SUCCESS) {
                                kr = mach_vm_protect(mach_task_self(), page, pageSize, FALSE,
                                                     VM_PROT_READ | VM_PROT_WRITE);
                            }
                            if (kr == KERN_SUCCESS) {
                                slots[j] = replacement;
                                if (strcmp(seg->segname, "__DATA_CONST") == 0) {
                                    mach_vm_protect(mach_task_self(), page, pageSize, FALSE, VM_PROT_READ);
                                }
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
            g_got_hooks[g_got_hook_count++] = (rn_got_hook_t){"_" #sym, orig, (void *)hook_##sym}; \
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
    RN_ADD_VT_HOOK(VTSessionSetProperties);
    RN_ADD_VT_HOOK(VTSessionCopySupportedPropertyDictionary);
    RN_ADD_VT_HOOK(VTCompressionSessionCreate);
    RN_ADD_VT_HOOK(VTCompressionSessionGetPixelBufferPool);
    RN_ADD_VT_HOOK(VTCompressionSessionPrepareToEncodeFrames);
    RN_ADD_VT_HOOK(VTCompressionSessionEncodeFrame);
    RN_ADD_VT_HOOK(VTCompressionSessionEncodeFrameWithOutputHandler);
    RN_ADD_VT_HOOK(VTCompressionSessionCompleteFrames);
    RN_ADD_VT_HOOK(VTCompressionSessionInvalidate);
    RN_ADD_VT_HOOK(VTCopyVideoEncoderList);
    RN_ADD_VT_HOOK(VTCopySupportedPropertyDictionaryForEncoder);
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

static int rn_vt_bridge_arm(uint32_t video_codec_ops, rn_vt_vk_opener_fn opener) {
    if (rn_vt_bridge_disabled() || !opener) return 0;
    const uint32_t decMask = rn_vt_codec_mask_from_vk_ops(video_codec_ops);
    const uint32_t encMask = rn_vt_encode_disabled() ? 0u : rn_vt_encode_codec_mask_from_vk_ops(video_codec_ops);
    if ((decMask | encMask) == 0) return 0;

    pthread_mutex_lock(&g_vt_init_lock);
    if (!g_vt_vk_opener) g_vt_vk_opener = opener;
    atomic_store_explicit(&g_vt_probed_codec_mask, decMask, memory_order_release);
    atomic_store_explicit(&g_vt_probed_enc_codec_mask, encMask, memory_order_release);
    pthread_mutex_unlock(&g_vt_init_lock);
    return 1;
}

int rn_vt_bridge_install_lazy(uint32_t video_codec_ops, const char *device_name, rn_vt_vk_opener_fn opener) {
    if (!rn_vt_bridge_arm(video_codec_ops, opener)) return 0;
    const uint32_t decMask = rn_vt_codec_mask_from_vk_ops(video_codec_ops);
    const uint32_t encMask = rn_vt_encode_disabled() ? 0u : rn_vt_encode_codec_mask_from_vk_ops(video_codec_ops);

    rn_vt_install_hooks_once();
    if (decMask) rn_vt_schedule_decoder_registration();

    static dispatch_once_t log_once;
    dispatch_once(&log_once, ^{
        rn_log("rn_vt_bridge: armed lazily on %s (dec=0x%x enc=0x%x, 0 VMIDs until video use)",
               device_name ? device_name : "RedNavi", decMask, encMask);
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

uint32_t rn_vt_register_decoders(uint32_t video_codec_ops, rn_vt_vk_opener_fn opener) {
    if (!rn_vt_bridge_arm(video_codec_ops, opener)) return 0;
    return rn_vt_register_decoders_now();
}
#endif // RN_VT_DECODE_ONLY
