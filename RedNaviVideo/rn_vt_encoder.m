// SPDX-License-Identifier: BSD-3-Clause
// Native VideoToolbox H.264 and HEVC encoder factory. No capture, interposition or
// application-side session emulation. Explicit registration is local to the
// caller. Loading the bundle alone never changes the client's encoder list.
#import <Foundation/Foundation.h>
#include "rn_vt_accelerator.h"
#import <VideoToolbox/VideoToolbox.h>
#import <os/log.h>
#include <errno.h>
#include <math.h>
#include <stdatomic.h>
#include <sys/stat.h>
#include <vulkan/vulkan_core.h>
#include "rn_vk.h"
#include "rn_vk_video_encode.h"
#include "rn_vt_cbr.h"
#ifdef RN_VT_LOCAL_CONTROL
#include "rn_vt_local.h"
#define RNVCNVideoEncoder RNLocalVCNVideoEncoder
#define RedNaviVCNEncoderCreate RNLocalVCNEncoderCreate
#endif

#if !defined(__x86_64__)
#error The encoder class interface has only been qualified on Intel macOS.
#endif

// Private CoreMedia/VideoToolbox interface, same base layout as rn_vt_bridge.
// Four-byte packing puts the pointers at 4 + 8*n. Pad the storage before
// each table to align the actual pointers without changing these offsets.
typedef struct RNEncoderObject *Instance;
typedef struct RNEncoderSession *Session;
typedef struct RNEncoderSourceFrame *Frame;
#pragma pack(push, 4)
typedef struct {
    uint32_t version;
    size_t size;
    void *equal;
    OSStatus (*invalidate)(Instance);
    void (*finalize)(Instance);
    void *description;
    OSStatus (*copy)(Instance, CFStringRef, CFAllocatorRef, CFTypeRef *);
    OSStatus (*set)(Instance, CFStringRef, CFTypeRef);
    void *barrier, *protocols;
} BaseClass;
typedef struct {
    uint32_t version;
    OSStatus (*start)(Instance, Session, CMVideoDimensions);
    OSStatus (*encode)(Instance, Frame, CVPixelBufferRef, CMTime, CMTime, CFDictionaryRef, VTEncodeInfoFlags *);
    OSStatus (*complete)(Instance, CMTime);
    OSStatus (*properties)(Instance, CFDictionaryRef *);
    void *optional[12];
} EncoderClass;
typedef struct { uint32_t pad; BaseClass table; } BaseStorage;
typedef struct { uint32_t pad; EncoderClass table; } EncoderStorage;
#pragma pack(pop)
_Static_assert(offsetof(BaseClass, copy) == 44 && offsetof(EncoderClass, properties) == 28,
               "macOS x86_64 encoder ABI");
typedef struct { const void *reserved; const BaseClass *base; const EncoderClass *encoder; } VTable;
extern void *VTVideoEncoderGetClassID(void);
extern OSStatus CMDerivedObjectCreate(CFAllocatorRef, const VTable *, void *, Instance *);
extern void *CMBaseObjectGetDerivedStorage(Instance);
extern OSStatus VTEncoderSessionSetPixelBufferAttributes(Session, CFDictionaryRef);
extern void VTEncoderSessionEmitEncodedFrame(Session, Frame, OSStatus, VTEncodeInfoFlags, CMSampleBufferRef);
extern OSStatus VTRegisterVideoEncoderWithInfo(FourCharCode, CFDictionaryRef,
                                               OSStatus (*)(FourCharCode, CFAllocatorRef, Instance *));
#define KEY(k) ((__bridge NSString *)kVTCompressionPropertyKey_##k)

typedef struct {
    CMVideoCodecType type;
    rn_vk_venc_codec_t backend;
    VkVideoCodecOperationFlagBitsKHR operation;
    const char *sampleEntry, *identifier, *name;
} RNEncoderFormat;

static const RNEncoderFormat formats[] = {
    {kCMVideoCodecType_H264, RN_VENC_H264, VK_VIDEO_CODEC_OPERATION_ENCODE_H264_BIT_KHR,
     "avc1", "org.rednavi.vcn.h264", "H.264"},
    {kCMVideoCodecType_HEVC, RN_VENC_HEVC, VK_VIDEO_CODEC_OPERATION_ENCODE_H265_BIT_KHR,
     "hvc1", "org.rednavi.vcn.hevc", "HEVC"},
};

static const RNEncoderFormat *formatForType(CMVideoCodecType type) {
    for (size_t i = 0; i < sizeof(formats) / sizeof(formats[0]); ++i) {
        if (formats[i].type == type) return &formats[i];
    }
    return NULL;
}

static CFStringRef profileLevel(const RNEncoderFormat *encoding) {
    return encoding->backend == RN_VENC_HEVC ? kVTProfileLevel_HEVC_Main_AutoLevel
                                            : kVTProfileLevel_H264_Main_AutoLevel;
}

static NSDictionary<NSString *, NSNumber *> *highLevels(void) {
    return @{
        (__bridge NSString *)kVTProfileLevel_H264_High_3_1: @31,
        (__bridge NSString *)kVTProfileLevel_H264_High_3_2: @32,
        (__bridge NSString *)kVTProfileLevel_H264_High_4_0: @40,
        (__bridge NSString *)kVTProfileLevel_H264_High_4_1: @41,
        (__bridge NSString *)kVTProfileLevel_H264_High_4_2: @42,
        (__bridge NSString *)kVTProfileLevel_H264_High_5_0: @50,
        (__bridge NSString *)kVTProfileLevel_H264_High_5_1: @51,
        (__bridge NSString *)kVTProfileLevel_H264_High_5_2: @52,
    };
}

// Only use hints that VT delivers to a selected encoder. The driver never
// changes the caller's encoder specification or installs an API replacement.
typedef struct {
    BOOL realTime, speed, zeroLookAhead, lowLatency, explicitInterval;
    int32_t maxDelay;
    uint32_t interval;
    double seconds;
} RNVCNTiming;

static uint32_t frameInterval(RNVCNTiming timing) {
    // A positive application limit always wins. Zero delegates placement
    // to the encoder. Share the local controller's no-periodic-IDR policy
    // with interactive sessions, keeping ordinary sessions at 60 pictures.
    if (timing.interval) return timing.interval;
    BOOL immediate = timing.realTime && !timing.maxDelay && (timing.speed || timing.zeroLookAhead);
    return timing.lowLatency || immediate ? UINT32_MAX : 60u;
}

@interface RNVCNVideoEncoder : NSObject {
@public
    Session session;
    rn_vk *vk;
    rn_vk_venc_ctx_t *ctx;
    rn_vk_venc_session_t *encoder;
    rn_vk_venc_config_t cfg;
    rn_vk_venc_frame_out_t packet;
    CMVideoFormatDescriptionRef format;
    const RNEncoderFormat *encoding;
    uint64_t gpuID;
    RNVCNTiming timing;
    CMTime lastKeyPTS;
    BOOL closed, failed, logged, externalQP, specifiedFPS;
    BOOL specifiedAverage;
    BOOL twoLayers, nextEnhancement;
    uint64_t pictures;
    int64_t cbrCredit;
    NSString *selectedProfile;
    uint8_t highLevel;
}
- (OSStatus)open:(Session)vt dimensions:(CMVideoDimensions)d;
- (OSStatus)selectProfile:(NSString *)profile config:(rn_vk_venc_config_t)requested;
- (OSStatus)compress:(CVPixelBufferRef)image pts:(CMTime)pts duration:(CMTime)duration
               force:(BOOL)force qp:(uint32_t)qp nonref:(BOOL)requested sample:(CMSampleBufferRef *)out;
@end

static NSString *driverDirectory(void) {
#ifdef RN_VT_LOCAL_CONTROL
    if (rn_vt_check_installation()) return nil;
    return @"/Library/GPUBundles/RedNaviMTLDriver.bundle/Contents/Resources/vk";
#else
    NSBundle *bundle = [NSBundle bundleForClass:[RNVCNVideoEncoder class]];
    if (!bundle.resourcePath || bundle == NSBundle.mainBundle) return nil;
    NSString *local = [bundle.resourcePath stringByAppendingPathComponent:@"vk"];
    struct stat st;
    if (!lstat(local.fileSystemRepresentation, &st)) return S_ISDIR(st.st_mode) ? local : nil;
    if (errno != ENOENT) return nil;

    // The Metal bundle can carry this provider in Contents/Resources
    // alongside its single copy of the Vulkan resources.
    NSString *nested = bundle.bundlePath;
    NSString *resources = nested.stringByDeletingLastPathComponent;
    NSString *contents = resources.stringByDeletingLastPathComponent;
    NSString *parent = contents.stringByDeletingLastPathComponent;
    if (![nested.lastPathComponent isEqualToString:@"RedNaviVCNEncoder.bundle"] ||
        ![resources.lastPathComponent isEqualToString:@"Resources"] ||
        ![contents.lastPathComponent isEqualToString:@"Contents"] ||
        ![parent.lastPathComponent isEqualToString:@"RedNaviMTLDriver.bundle"]) return nil;
    NSString *shared = [resources stringByAppendingPathComponent:@"vk"];
    return !lstat(shared.fileSystemRepresentation, &st) && S_ISDIR(st.st_mode) ? shared : nil;
#endif
}

static OSStatus createFormatDescription(rn_vk_venc_session_t *encoder, rn_vk_venc_codec_t type,
                                        CMVideoFormatDescriptionRef *out) {
    uint8_t headers[4096];
    size_t length, sizes[8];
    const uint8_t *sets[8];
    if (rn_vk_venc_get_headers(encoder, headers, sizeof(headers), &length)) return kVTVideoEncoderMalfunctionErr;
    int count = rn_vk_venc_extract_param_sets(type, headers, length, sets, sizes, 8);
    if (type == RN_VENC_HEVC) {
        if (count < 3) return kVTVideoEncoderMalfunctionErr;
        return CMVideoFormatDescriptionCreateFromHEVCParameterSets(NULL, count, sets, sizes, 4, NULL, out);
    }
    if (count < 2) return kVTVideoEncoderMalfunctionErr;
    return CMVideoFormatDescriptionCreateFromH264ParameterSets(NULL, count, sets, sizes, 4, out);
}

@implementation RNVCNVideoEncoder
- (void)dealloc {
    if (format) CFRelease(format);
    free(packet.bitstream);
    rn_vk_venc_session_destroy(encoder);
    rn_vk_venc_close(ctx);
    rn_vk_close(vk);
}

- (OSStatus)open:(Session)vt dimensions:(CMVideoDimensions)d {
    if (!vt || closed || vk || d.width < 64 || d.height < 64 ||
        (d.width & 1) || (d.height & 1) || d.width > 4096 || d.height > 4096 ||
        !rn_vk_video_client_allowed()) return kVTCouldNotFindVideoEncoderErr;

    // Use the packaged ICD directory explicitly.
    NSString *directory = driverDirectory();
    if (!directory) return kVTCouldNotFindVideoEncoderErr;
    uint64_t current = rn_vt_paired_accelerator(false);
    if (!current || (gpuID && gpuID != current)) return kVTCouldNotFindVideoEncoderErr;
    gpuID = current;
    char error[256] = {0};
    vk = rn_vk_open(directory.fileSystemRepresentation, error, sizeof(error));
    if (!vk) {
        os_log_error(OS_LOG_DEFAULT, "RedNavi VCN %{public}s device unavailable: %{public}s", encoding->name, error);
        return kVTCouldNotFindVideoEncoderErr;
    }
    rn_vk_video_device_info v;
    if (!rn_vk_get_video_device_info(vk, &v) || v.encode_queue_family < 0)
        return kVTCouldNotFindVideoEncoderErr;
    rn_vk_video_shared_device_t handles = {
        .instance = v.instance, .physical_device = v.physical_device, .device = v.device, .gipa = v.gipa,
        .decode_queue_family = v.decode_queue_family, .encode_queue_family = v.encode_queue_family,
        .tx_queue_family = v.tx_queue_family, .video_codec_ops = v.video_codec_ops,
        .enabled_dev_extensions = v.enabled_dev_extensions, .enabled_dev_extension_count = v.enabled_dev_extension_count,
        .device_features2 = v.device_features2,
    };
    rn_vk_venc_caps_t caps;
    ctx = rn_vk_venc_open_shared(&handles, &caps);
    rn_vk_venc_codec_t type = encoding->backend;
    if (!ctx || !(caps.codecs_mask & (1u << type)) || !caps.nv12_supported[type] ||
        (uint32_t)d.width > caps.max_width[type] || (uint32_t)d.height > caps.max_height[type])
        return kVTCouldNotFindVideoEncoderErr;
    uint64_t bps = MIN(60000000ull, MAX(4000000ull, (uint64_t)d.width * d.height * 60 / 8));
    timing.realTime = YES;
#ifdef RN_VT_LOCAL_CONTROL
    timing.lowLatency = YES;
#endif
    cfg = (rn_vk_venc_config_t){
        .codec = type, .width = d.width, .height = d.height, .bit_depth = 8,
        .fps_num = 60, .fps_den = 1, .gop_length = frameInterval(timing), .low_latency = true,
        .rc_mode = RN_VENC_RC_VBR, .target_bitrate_bps = bps, .max_bitrate_bps = bps * 3 / 2,
    };
    if (rn_vk_venc_session_create(ctx, &cfg, &encoder)) return kVTCouldNotFindVideoEncoderErr;
    if (createFormatDescription(encoder, type, &format) || !format)
        return kVTVideoEncoderMalfunctionErr;
    packet.bitstream_cap = 8u << 20;
    packet.bitstream = malloc(packet.bitstream_cap);
    if (!packet.bitstream) return kVTAllocationFailedErr;
    // Ask VT to negotiate video-range NV12. BGRA is usable only when GPU
    // colour conversion is available on this queue.
    NSMutableArray *pixels = [NSMutableArray arrayWithObject:@(kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange)];
    if (rn_vk_venc_session_uses_gpu_csc(encoder)) [pixels addObject:@(kCVPixelFormatType_32BGRA)];
    NSDictionary *attrs = @{(__bridge NSString *)kCVPixelBufferPixelFormatTypeKey: pixels,
                            (__bridge NSString *)kCVPixelBufferWidthKey: @(d.width),
                            (__bridge NSString *)kCVPixelBufferHeightKey: @(d.height)};
    OSStatus rc = VTEncoderSessionSetPixelBufferAttributes(vt, (__bridge CFDictionaryRef)attrs);
    if (rc) return rc;
    session = vt;
    return noErr;
}

- (OSStatus)selectProfile:(NSString *)profile config:(rn_vk_venc_config_t)requested {
    if (encoding->backend != RN_VENC_H264 || logged || failed || externalQP)
        return kVTPropertyNotSupportedErr;
    NSDictionary *levels = highLevels();
    uint8_t level = [levels[profile] unsignedCharValue];
    if ([profile isEqual:(__bridge NSString *)kVTProfileLevel_H264_High_AutoLevel]) {
        for (NSNumber *candidate in [levels.allValues sortedArrayUsingSelector:@selector(compare:)]) {
            if (rn_vk_venc_h264_high_fits(&requested, candidate.unsignedCharValue)) {
                level = candidate.unsignedCharValue;
                break;
            }
        }
        if (!level) return kVTParameterErr;
    } else if (level) {
        // A controller may communicate the level before sending a frame rate
        // (e.g. 4K30 at 5.1). Only the driver's initial 60 Hz hint may change.
        if (!specifiedFPS && !rn_vk_venc_h264_high_fits(&requested, level))
            requested.fps_num = 30;
    } else if (![profile isEqual:(__bridge NSString *)profileLevel(encoding)]) {
        return kVTPropertyNotSupportedErr;
    }
    // The profile is part of the Vulkan session and its images. Replace the
    // session only once the hardware returned the requested SPS and format.
    rn_vk_venc_session_t *next = NULL;
    int rc = level ? rn_vk_venc_session_create_h264_high(ctx, &requested, level, &next)
                   : rn_vk_venc_session_create(ctx, &requested, &next);
    if (rc) return rc == -EINVAL ? kVTParameterErr : kVTPropertyNotSupportedErr;
    if (requested.rc_mode == RN_VENC_RC_CBR &&
        rn_vk_venc_begin_cbr(next, requested.target_bitrate_bps)) {
        rn_vk_venc_session_destroy(next);
        return kVTPropertyNotSupportedErr;
    }
    CMVideoFormatDescriptionRef desc = NULL;
    const uint8_t *sps = NULL;
    size_t length = 0;
    if (createFormatDescription(next, RN_VENC_H264, &desc) || !desc ||
        CMVideoFormatDescriptionGetH264ParameterSetAtIndex(desc, 0, &sps, &length, NULL, NULL) ||
        !sps || length < 4 || (sps[0] & 31) != 7 || sps[1] != (level ? 100 : 77) ||
        (level && sps[3] != level) ||
        (rn_vk_venc_session_uses_gpu_csc(encoder) && !rn_vk_venc_session_uses_gpu_csc(next))) {
        if (desc) CFRelease(desc);
        rn_vk_venc_session_destroy(next);
        return kVTPropertyNotSupportedErr;
    }
    CFRelease(format);
    rn_vk_venc_session_destroy(encoder);
    encoder = next;
    format = desc;
    cfg = requested;
    highLevel = level;
    selectedProfile = [profile copy];
    return noErr;
}

- (OSStatus)compress:(CVPixelBufferRef)image pts:(CMTime)pts duration:(CMTime)duration
               force:(BOOL)force qp:(uint32_t)qp nonref:(BOOL)requested sample:(CMSampleBufferRef *)out {
    if (!session || closed) return kVTInvalidSessionErr;
    if (failed) return kVTVideoEncoderMalfunctionErr;
    if (!image || !CMTIME_IS_NUMERIC(pts) || CVPixelBufferGetWidth(image) != cfg.width ||
        CVPixelBufferGetHeight(image) != cfg.height) return kVTParameterErr;
    OSType pixel = CVPixelBufferGetPixelFormatType(image);
    BOOL bgra = pixel == kCVPixelFormatType_32BGRA;
    if (bgra) {
        if (!rn_vk_venc_session_uses_gpu_csc(encoder) || CVPixelBufferGetBytesPerRow(image) < 4u * cfg.width)
            return kVTParameterErr;
    } else if (pixel != kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange ||
               CVPixelBufferGetPlaneCount(image) != 2 || CVPixelBufferGetBytesPerRowOfPlane(image, 0) < cfg.width ||
               CVPixelBufferGetBytesPerRowOfPlane(image, 1) < cfg.width) return kVTParameterErr;
    // The controller supplies BaseFrameQP on each input. A missing QP must
    // never reuse the previous picture's value, or switch a running VBR GOP.
    if ((externalQP && !qp) || (logged && !externalQP && qp) ||
        (qp && cfg.rc_mode == RN_VENC_RC_CBR)) return kVTParameterErr;
    // Enforce the time ceiling on the source timeline, including variable
    // frame rates. A forced or periodic IDR starts the next time window.
    if (pictures && timing.seconds > 0) {
        double elapsed = pts.epoch == lastKeyPTS.epoch ? CMTimeGetSeconds(CMTimeSubtract(pts, lastKeyPTS)) : NAN;
        if (!isfinite(elapsed) || elapsed < 0 || elapsed >= timing.seconds) force = YES;
    }
    // The system controller owns the layer schedule when it supplies QPs.
    // Direct sessions can instead request a 1:2 base-to-total frame rate.
    BOOL idr = !pictures || force || (cfg.gop_length && !(pictures % cfg.gop_length));
    if (requested && (idr || encoding->backend != RN_VENC_H264)) return kVTParameterErr;
    BOOL disposable = requested || (!qp && twoLayers && nextEnhancement && !idr);
    if (CVPixelBufferLockBaseAddress(image, kCVPixelBufferLock_ReadOnly)) return kVTParameterErr;
    if (qp) {
        uint32_t interval = timing.interval;
        int result = externalQP ? rn_vk_venc_set_constant_qp(encoder, qp)
                                : rn_vk_venc_begin_external_qp(encoder, qp, interval);
        if (result) {
            CVPixelBufferUnlockBaseAddress(image, kCVPixelBufferLock_ReadOnly);
            return kVTParameterErr;
        }
        externalQP = YES;
        cfg.gop_length = interval;
        cfg.rc_mode = RN_VENC_RC_DISABLED;
    }
    int rc;
    if (bgra) {
        rn_vk_venc_rgb_frame_in_t frame = {
            .width = cfg.width, .height = cfg.height, .format = RN_VENC_RGB_BGRA8,
            .rgb_plane = CVPixelBufferGetBaseAddress(image), .rgb_stride = CVPixelBufferGetBytesPerRow(image),
            .pts = pts.value, .force_keyframe = force,
        };
        rc = disposable ? rn_vk_venc_encode_nonref_avc(encoder, NULL, &frame, &packet)
                        : rn_vk_venc_encode_frame_rgb(encoder, &frame, &packet);
    } else {
        rn_vk_venc_frame_in_t frame = {
            .width = cfg.width, .height = cfg.height, .bit_depth = 8, .pts = pts.value, .force_keyframe = force,
            .y_plane = CVPixelBufferGetBaseAddressOfPlane(image, 0), .y_stride = CVPixelBufferGetBytesPerRowOfPlane(image, 0),
            .uv_plane = CVPixelBufferGetBaseAddressOfPlane(image, 1), .uv_stride = CVPixelBufferGetBytesPerRowOfPlane(image, 1),
        };
        rc = disposable ? rn_vk_venc_encode_nonref_avc(encoder, &frame, NULL, &packet)
                        : rn_vk_venc_encode_frame(encoder, &frame, &packet);
    }
    CVPixelBufferUnlockBaseAddress(image, kCVPixelBufferLock_ReadOnly);
    if (rc || !packet.bitstream_size || packet.pts != pts.value) return kVTVideoEncoderMalfunctionErr;
    // Preserve the client's timeline. With low latency IP-only output every
    // accepted input yields exactly one coded picture in presentation order.
    size_t cap = packet.bitstream_size * 2 + 4;
    uint8_t *bytes = malloc(cap);
    if (!bytes) return kVTAllocationFailedErr;
    int n = rn_vk_venc_annexb_to_length_prefixed_vcl(packet.bitstream, packet.bitstream_size, cfg.codec,
                                                     bytes, cap, NULL);
    if (disposable && (n < 5 || (bytes[4] & 0x7f) != 1)) {
        free(bytes);
        return kVTVideoEncoderMalfunctionErr;
    }
    if (n > 0 && cfg.rc_mode == RN_VENC_RC_CBR) {
        bool hevc = cfg.codec == RN_VENC_HEVC;
        size_t pad = rn_vt_cbr_padding(&cbrCredit, cfg.target_bitrate_bps, cfg.fps_num, (size_t)n, hevc);
        if (pad) {
            if (pad > INT_MAX - (size_t)n) { free(bytes); return kVTAllocationFailedErr; }
            if ((size_t)n + pad > cap) {
                cap = (size_t)n + pad;
                uint8_t *grown = realloc(bytes, cap);
                if (!grown) { free(bytes); return kVTAllocationFailedErr; }
                bytes = grown;
            }
            if (!rn_vt_write_filler(bytes + n, cap - n, pad, hevc)) {
                free(bytes);
                return kVTVideoEncoderMalfunctionErr;
            }
            n += (int)pad;
        }
    }
    CMBlockBufferRef block = NULL;
    if (n <= 0 || CMBlockBufferCreateWithMemoryBlock(NULL, bytes, cap, kCFAllocatorMalloc, NULL, 0, n, 0, &block)) {
        free(bytes);
        return kVTVideoEncoderMalfunctionErr;
    }
    CMSampleTimingInfo sampleTiming = {duration, pts, pts};
    size_t size = n;
    OSStatus status = CMSampleBufferCreateReady(NULL, block, format, 1, 1, &sampleTiming, 1, &size, out);
    CFRelease(block);
    if (status) return status;
    // The rate controller inspects the sample attachments before forwarding
    // even an IDR. A buffer-level attachment does not create this dictionary.
    CFArrayRef a = CMSampleBufferGetSampleAttachmentsArray(*out, true);
    if (!a || CFArrayGetCount(a) != 1) {
        CFRelease(*out);
        *out = NULL;
        return kVTAllocationFailedErr;
    }
    CFMutableDictionaryRef dict = (CFMutableDictionaryRef)CFArrayGetValueAtIndex(a, 0);
    if (packet.is_keyframe)
        CFDictionarySetValue(dict, kCMSampleAttachmentKey_DependsOnOthers, kCFBooleanFalse);
    else
        CFDictionarySetValue(dict, kCMSampleAttachmentKey_NotSync, kCFBooleanTrue);
    if (disposable)
        CFDictionarySetValue(dict, kCMSampleAttachmentKey_IsDependedOnByOthers, kCFBooleanFalse);
    if (packet.is_keyframe) lastKeyPTS = pts;
    nextEnhancement = !disposable;
    ++pictures;
    return noErr;
}
@end

static RNVCNVideoEncoder *state(Instance instance) {
    CFTypeRef *slot = CMBaseObjectGetDerivedStorage(instance);
    return slot ? (__bridge RNVCNVideoEncoder *)*slot : nil;
}

static OSStatus invalidate(Instance instance) {
    RNVCNVideoEncoder *s = state(instance);
    if (s) @synchronized (s) { s->closed = YES; }
    return noErr;
}

static void finalize(Instance instance) {
    CFTypeRef *slot = CMBaseObjectGetDerivedStorage(instance);
    if (slot && *slot) {
        CFTypeRef encoder = *slot;
        *slot = NULL;
        CFRelease(encoder);
    }
}

static NSDictionary *property(CFStringRef type, BOOL writable) {
    return @{(__bridge NSString *)kVTPropertyTypeKey: (__bridge NSString *)type,
             (__bridge NSString *)kVTPropertyReadWriteStatusKey: (__bridge NSString *)(writable ?
                 kVTPropertyReadWriteStatus_ReadWrite : kVTPropertyReadWriteStatus_ReadOnly),
             (__bridge NSString *)kVTPropertyShouldBeSerializedKey: @NO};
}

static OSStatus properties(Instance instance, CFDictionaryRef *out) {
    if (!out) return kVTParameterErr;
    RNVCNVideoEncoder *s = state(instance);
    if (!s) return kVTInvalidSessionErr;
    NSDictionary *number = property(kVTPropertyType_Number, YES);
    NSMutableDictionary *profile = [property(kVTPropertyType_Enumeration, YES) mutableCopy];
    NSArray *levels = @[(__bridge NSString *)profileLevel(s->encoding)];
    if (s->encoding->backend == RN_VENC_H264) {
        levels = [levels arrayByAddingObject:(__bridge NSString *)kVTProfileLevel_H264_High_AutoLevel];
        levels = [levels arrayByAddingObjectsFromArray:highLevels().allKeys];
    }
    profile[(__bridge NSString *)kVTPropertySupportedValueListKey] = levels;
    NSMutableDictionary *lookAhead = [number mutableCopy];
    lookAhead[(__bridge NSString *)kVTPropertySupportedValueListKey] = @[@0];
    NSMutableDictionary *props = [@{
        KEY(UsingHardwareAcceleratedVideoEncoder): property(kVTPropertyType_Boolean, NO),
        KEY(SupportsBaseFrameQP): property(kVTPropertyType_Boolean, NO),
        KEY(UsingGPURegistryID): property(kVTPropertyType_Number, NO),
        @"MetalRegistryID": number,
        @"LowLatencyMode": property(kVTPropertyType_Boolean, YES),
        KEY(RealTime): property(kVTPropertyType_Boolean, YES),
        KEY(PrioritizeEncodingSpeedOverQuality): property(kVTPropertyType_Boolean, YES),
        KEY(AllowFrameReordering): property(kVTPropertyType_Boolean, YES),
        KEY(AllowOpenGOP): property(kVTPropertyType_Boolean, YES),
        KEY(SuggestedLookAheadFrameCount): lookAhead,
        KEY(MaxFrameDelayCount): number,
        KEY(MaxKeyFrameIntervalDuration): number,
        KEY(ProfileLevel): profile,
        KEY(AverageBitRate): number, KEY(ExpectedFrameRate): number, KEY(MaxKeyFrameInterval): number,
    } mutableCopy];
    @synchronized (s) {
        if (rn_vk_venc_cbr_limit(s->encoder)) props[KEY(ConstantBitRate)] = number;
    }
    if (s->encoding->backend == RN_VENC_H264) {
        NSMutableDictionary *entropy = [property(kVTPropertyType_Enumeration, YES) mutableCopy];
        entropy[(__bridge NSString *)kVTPropertySupportedValueListKey] = @[(__bridge NSString *)kVTH264EntropyMode_CABAC];
        props[KEY(H264EntropyMode)] = entropy;
        NSMutableDictionary *layers = [number mutableCopy];
        layers[(__bridge NSString *)kVTPropertySupportedValueListKey] = @[@0.5, @1.0];
        props[KEY(BaseLayerFrameRateFraction)] = layers;
    }
    *out = CFBridgingRetain(props);
    return noErr;
}

static OSStatus copyProperty(Instance instance, CFStringRef name, CFAllocatorRef alloc, CFTypeRef *out) {
    (void)alloc;
    if (!name || !out) return kVTParameterErr;
    RNVCNVideoEncoder *s = state(instance);
    if (!s) return kVTInvalidSessionErr;
    @synchronized (s) {
        if (s->closed) return kVTInvalidSessionErr;
        NSString *key = (__bridge NSString *)name;
        id value = nil;
        if ([key isEqual:KEY(UsingHardwareAcceleratedVideoEncoder)]) value = s->session ? @YES : @NO;
        // The controller must supply BaseFrameQP from the first picture.
        // A running VBR session cannot switch to per-picture QPs.
        else if ([key isEqual:KEY(SupportsBaseFrameQP)])
            value = (!s->logged || s->externalQP) && rn_vk_venc_supports_external_qp(s->encoder) ? @YES : @NO;
        else if ([key isEqual:KEY(UsingGPURegistryID)] || [key isEqual:@"MetalRegistryID"]) {
            *out = s->session && s->gpuID ? CFBridgingRetain(@(s->gpuID)) : NULL;
            return noErr;
        }
        else if ([key isEqual:KEY(RealTime)]) value = @(s->timing.realTime);
        else if ([key isEqual:@"LowLatencyMode"]) value = @(s->timing.lowLatency);
        else if ([key isEqual:KEY(PrioritizeEncodingSpeedOverQuality)]) value = @(s->timing.speed);
        else if ([key isEqual:KEY(AllowFrameReordering)] || [key isEqual:KEY(AllowOpenGOP)]) value = @NO;
        else if ([key isEqual:KEY(SuggestedLookAheadFrameCount)]) value = @0;
        else if ([key isEqual:KEY(MaxFrameDelayCount)]) value = @(s->timing.maxDelay);
        else if ([key isEqual:KEY(MaxKeyFrameIntervalDuration)]) value = @(s->timing.seconds);
        else if ([key isEqual:KEY(ProfileLevel)]) value = s->selectedProfile;
        else if (s->encoding->backend == RN_VENC_H264 && [key isEqual:KEY(H264EntropyMode)])
            value = (__bridge NSString *)kVTH264EntropyMode_CABAC;
        else if (s->encoding->backend == RN_VENC_H264 && [key isEqual:KEY(BaseLayerFrameRateFraction)])
            value = s->twoLayers ? @0.5 : @1.0;
        else if ([key isEqual:KEY(ConstantBitRate)] && rn_vk_venc_cbr_limit(s->encoder))
            value = @(s->cfg.rc_mode == RN_VENC_RC_CBR ? s->cfg.target_bitrate_bps : 0);
        else if ([key isEqual:KEY(AverageBitRate)])
            value = @(s->cfg.rc_mode == RN_VENC_RC_CBR ? 0 : s->cfg.target_bitrate_bps);
        else if ([key isEqual:KEY(ExpectedFrameRate)]) value = @(s->cfg.fps_num);
        else if ([key isEqual:KEY(MaxKeyFrameInterval)])
            value = @(s->timing.explicitInterval ? s->timing.interval : s->cfg.gop_length);
        else return kVTPropertyNotSupportedErr;
        *out = CFBridgingRetain(value);
        return noErr;
    }
}

// Called under the session lock. An update to the hardware must succeed
// before the associated property can be observed by the client.
static OSStatus setTiming(RNVCNVideoEncoder *s, RNVCNTiming next) {
    uint32_t interval = frameInterval(next);
    if (s->externalQP && !next.interval) interval = s->cfg.gop_length ? UINT32_MAX : 0;
    if (interval != s->cfg.gop_length) {
        if (rn_vk_venc_update_rate_control(s->encoder, 0, 0, 0, 0, interval))
            return kVTVideoEncoderMalfunctionErr;
        s->cfg.gop_length = interval;
    }
    s->timing = next;
    return noErr;
}

static OSStatus setProperty(Instance instance, CFStringRef name, CFTypeRef value) {
    if (!name || !value) return kVTParameterErr;
    RNVCNVideoEncoder *s = state(instance);
    if (!s) return kVTInvalidSessionErr;
    @synchronized (s) {
        if (s->closed) return kVTInvalidSessionErr;
        NSString *key = (__bridge NSString *)name;
        // VT can supply the target before start(). The factory is already
        // bound to one accelerator. Never retarget it or accept a stale ID.
        if ([key isEqual:@"MetalRegistryID"]) {
            if (CFGetTypeID(value) != CFNumberGetTypeID() || CFNumberIsFloatType(value))
                return kVTParameterErr;
            return s->gpuID && CFEqual(value, (__bridge CFNumberRef)@(s->gpuID)) ? noErr :
                   kVTCouldNotFindVideoEncoderErr;
        }
        if (!s->session) return kVTInvalidSessionErr;
        if ([key isEqual:KEY(SupportsBaseFrameQP)]) return kVTPropertyReadOnlyErr;
        if ([key isEqual:KEY(ProfileLevel)]) {
            if (CFGetTypeID(value) != CFStringGetTypeID()) return kVTParameterErr;
            if ([s->selectedProfile isEqual:(__bridge NSString *)value]) return noErr;
            return [s selectProfile:(__bridge NSString *)value config:s->cfg];
        }
        if (s->encoding->backend == RN_VENC_H264 && [key isEqual:KEY(H264EntropyMode)])
            return CFEqual(value, kVTH264EntropyMode_CABAC) ? noErr : kVTPropertyNotSupportedErr;
        RNVCNTiming next = s->timing;
        if ([key isEqual:@"LowLatencyMode"] || [key isEqual:KEY(RealTime)] ||
            [key isEqual:KEY(PrioritizeEncodingSpeedOverQuality)] ||
            [key isEqual:KEY(AllowFrameReordering)] || [key isEqual:KEY(AllowOpenGOP)]) {
            if (CFGetTypeID(value) != CFBooleanGetTypeID()) return kVTParameterErr;
            if ([key isEqual:@"LowLatencyMode"]) next.lowLatency = CFBooleanGetValue(value);
            else if ([key isEqual:KEY(RealTime)]) next.realTime = CFBooleanGetValue(value);
            else if ([key isEqual:KEY(PrioritizeEncodingSpeedOverQuality)]) next.speed = CFBooleanGetValue(value);
            else return noErr; // Permission to reorder or open a GOP is optional. VCN always closes it.
            return setTiming(s, next);
        }
        if ([key isEqual:KEY(MaxFrameDelayCount)]) {
            // This is a ceiling. VCN emits frame N before encode(N) returns,
            // so the same synchronous implementation meets every valid bound.
            if (CFGetTypeID(value) != CFNumberGetTypeID()) return kVTParameterErr;
            double limit = [(__bridge NSNumber *)value doubleValue];
            if (!isfinite(limit) || limit < kVTUnlimitedFrameDelayCount ||
                limit > INT32_MAX || limit != floor(limit)) return kVTParameterErr;
            next.maxDelay = (int32_t)limit;
            return setTiming(s, next);
        }
        if ([key isEqual:KEY(SuggestedLookAheadFrameCount)] || [key isEqual:KEY(MaxKeyFrameInterval)] ||
            [key isEqual:KEY(MaxKeyFrameIntervalDuration)]) {
            if (CFGetTypeID(value) != CFNumberGetTypeID()) return kVTParameterErr;
            double n = [(__bridge NSNumber *)value doubleValue];
            if (!isfinite(n) || n < 0) return kVTParameterErr;
            if ([key isEqual:KEY(MaxKeyFrameIntervalDuration)]) next.seconds = n;
            else if (n > INT32_MAX || n != floor(n)) return kVTParameterErr;
            else if ([key isEqual:KEY(MaxKeyFrameInterval)]) {
                next.interval = (uint32_t)n;
                next.explicitInterval = YES;
            } else {
                if (n != 0) return kVTParameterErr;
                next.zeroLookAhead = YES;
            }
            return setTiming(s, next);
        }
        if (CFGetTypeID(value) != CFNumberGetTypeID()) return kVTPropertyNotSupportedErr;
        double n = [(__bridge NSNumber *)value doubleValue];
        if ([key isEqual:KEY(BaseLayerFrameRateFraction)]) {
            if (s->encoding->backend != RN_VENC_H264) return kVTPropertyNotSupportedErr;
            if ((n != 0.5 && n != 1.0) || s->externalQP) return kVTParameterErr;
            s->twoLayers = n == 0.5;
            return noErr;
        }
        if (!isfinite(n) || n < 1 || n > 200000000) return kVTParameterErr;
        rn_vk_venc_config_t cfg = s->cfg;
        if ([key isEqual:KEY(ConstantBitRate)]) {
            if (!rn_vk_venc_cbr_limit(s->encoder)) return kVTPropertyNotSupportedErr;
            if (s->specifiedAverage || s->externalQP || floor(n) != n ||
                n > rn_vk_venc_cbr_limit(s->encoder) || (s->logged && cfg.rc_mode != RN_VENC_RC_CBR))
                return kVTParameterErr;
            cfg.rc_mode = RN_VENC_RC_CBR;
            cfg.target_bitrate_bps = cfg.max_bitrate_bps = (uint64_t)n;
        } else if ([key isEqual:KEY(AverageBitRate)]) {
            if (cfg.rc_mode == RN_VENC_RC_CBR) return kVTParameterErr;
            cfg.target_bitrate_bps = (uint64_t)n;
            cfg.max_bitrate_bps = cfg.target_bitrate_bps * 3 / 2;
        } else if ([key isEqual:KEY(ExpectedFrameRate)]) {
            if (n > 240) return kVTParameterErr;
            cfg.fps_num = (uint32_t)lround(n);
        } else return kVTPropertyNotSupportedErr;
        BOOL resetBudget = cfg.target_bitrate_bps != s->cfg.target_bitrate_bps ||
                           cfg.fps_num != s->cfg.fps_num;
        if (s->highLevel && !rn_vk_venc_h264_high_fits(&cfg, s->highLevel)) {
            if (s->logged || ![s->selectedProfile isEqual:(__bridge NSString *)kVTProfileLevel_H264_High_AutoLevel])
                return kVTParameterErr;
            OSStatus status = [s selectProfile:s->selectedProfile config:cfg];
            if (status) return status;
        } else if (cfg.rc_mode == RN_VENC_RC_CBR && s->cfg.rc_mode != RN_VENC_RC_CBR) {
            if (rn_vk_venc_begin_cbr(s->encoder, cfg.target_bitrate_bps)) return kVTPropertyNotSupportedErr;
        } else if (rn_vk_venc_update_rate_control(s->encoder, cfg.target_bitrate_bps, cfg.max_bitrate_bps,
                                                  cfg.fps_num, cfg.fps_den, cfg.gop_length)) {
            return kVTVideoEncoderMalfunctionErr;
        }
        if (resetBudget) s->cbrCredit = 0;
        if ([key isEqual:KEY(AverageBitRate)]) s->specifiedAverage = YES;
        if ([key isEqual:KEY(ExpectedFrameRate)]) s->specifiedFPS = YES;
        s->cfg = cfg;
        return noErr;
    }
}

static OSStatus start(Instance instance, Session session, CMVideoDimensions d) {
    RNVCNVideoEncoder *s = state(instance);
    if (!s) return kVTInvalidSessionErr;
    @synchronized (s) { return [s open:session dimensions:d]; }
}

static OSStatus encode(Instance instance, Frame frame, CVPixelBufferRef image, CMTime pts, CMTime duration,
                       CFDictionaryRef options, VTEncodeInfoFlags *flags) {
    (void)flags;
    RNVCNVideoEncoder *s = state(instance);
    if (!frame || !s) return kVTInvalidSessionErr;
    BOOL force = options && CFDictionaryGetValue(options, kVTEncodeFrameOptionKey_ForceKeyFrame) == kCFBooleanTrue;
    uint32_t qp = 0;
    CFTypeRef baseQP = options ? CFDictionaryGetValue(options, kVTEncodeFrameOptionKey_BaseFrameQP) : NULL;
    CFTypeRef nonref = options ? CFDictionaryGetValue(options, CFSTR("RequestNonReferenceFrame")) : NULL;
    BOOL disposable = nonref == kCFBooleanTrue;
    if (nonref && CFGetTypeID(nonref) != CFBooleanGetTypeID()) {
        double value;
        if (CFGetTypeID(nonref) != CFNumberGetTypeID() ||
            !CFNumberGetValue(nonref, kCFNumberDoubleType, &value) || (value != 0 && value != 1))
            return kVTParameterErr;
        disposable = value == 1;
    }
    if (baseQP) {
        double value;
        if (s->encoding->backend != RN_VENC_H264 || CFGetTypeID(baseQP) != CFNumberGetTypeID() ||
            !CFNumberGetValue(baseQP, kCFNumberDoubleType, &value) ||
            !isfinite(value) || value < 1 || value > 51 || floor(value) != value) return kVTParameterErr;
        qp = (uint32_t)value;
    }
    @autoreleasepool {
        CMSampleBufferRef sample = NULL;
        @synchronized (s) {
            OSStatus rc = [s compress:image pts:pts duration:duration force:force qp:qp
                               nonref:disposable sample:&sample];
            if (rc) {
                // A coded reference picture might have been lost. Do not
                // continue using the same reference chain after an error.
                if (rc != kVTParameterErr) s->failed = YES;
                return rc;
            }
            if (!s->logged) {
                os_log(OS_LOG_DEFAULT, "RedNavi VCN %{public}s first packet, %{public}s, %ux%u queue %d GPU 0x%{public}llx",
                       s->encoding->name, rn_vk_device_name(s->vk), s->cfg.width, s->cfg.height,
                       rn_vk_venc_caps(s->ctx)->encode_queue_family, s->gpuID);
                s->logged = YES;
            }
        }
        // VT may call back into the client synchronously. Release our lock
        // first. The invocation holds the source frame until this returns.
        VTEncoderSessionEmitEncodedFrame(s->session, frame, noErr, 0, sample);
        CFRelease(sample);
        return noErr;
    }
}

static OSStatus complete(Instance instance, CMTime until) {
    (void)until;
    RNVCNVideoEncoder *s = state(instance);
    if (!s) return kVTInvalidSessionErr;
    @synchronized (s) {
        if (s->closed) return kVTInvalidSessionErr;
        return s->failed ? kVTVideoEncoderMalfunctionErr : noErr;
    }
}

static const BaseStorage base __attribute__((aligned(8))) = {.table = {
    .version = 1, .size = sizeof(CFTypeRef), .invalidate = invalidate, .finalize = finalize,
    .copy = copyProperty, .set = setProperty,
}};
static const EncoderStorage codec __attribute__((aligned(8))) = {.table = {
    .version = 1, .start = start, .encode = encode, .complete = complete, .properties = properties,
}};
static const VTable table = {NULL, &base.table, &codec.table};

__attribute__((visibility("default")))
OSStatus RedNaviVCNEncoderCreate(FourCharCode type, CFAllocatorRef allocator, Instance *out) {
    if (!out) return kVTParameterErr;
    *out = NULL;
    const RNEncoderFormat *encoding = formatForType(type);
    if (!encoding || !rn_vk_video_client_allowed())
        return kVTCouldNotFindVideoEncoderErr;
    RNVCNVideoEncoder *s = [RNVCNVideoEncoder new];
    if (!s) return kVTAllocationFailedErr;
    s->encoding = encoding;
    s->selectedProfile = (__bridge NSString *)profileLevel(encoding);
    Instance instance = NULL;
    OSStatus rc = CMDerivedObjectCreate(allocator, &table, VTVideoEncoderGetClassID(), &instance);
    if (rc || !instance) {
        if (instance) CFRelease(instance);
        return rc ?: kVTAllocationFailedErr;
    }
    CFTypeRef *slot = CMBaseObjectGetDerivedStorage(instance);
    if (!slot) { CFRelease(instance); return kVTAllocationFailedErr; }
    *slot = CFBridgingRetain(s);
    *out = instance;
    return noErr;
}

// A process-local registration refers to one live device. Reject a new
// session if that device has gone away since the registration.
static _Atomic uint64_t registeredID;
#ifdef RN_VT_LOCAL_CONTROL
static _Thread_local bool localSelection;
void rn_vt_local_selection(bool active) { localSelection = active; }
#endif
static OSStatus registeredFactory(FourCharCode type, CFAllocatorRef allocator, Instance *out) {
#ifdef RN_VT_LOCAL_CONTROL
    // VT may enumerate the low-priority factory again for a different
    // session. Only this thread's explicit retry may open it.
    if (!localSelection) {
        if (out) *out = NULL;
        return kVTCouldNotFindVideoEncoderErr;
    }
#endif
    OSStatus status = RedNaviVCNEncoderCreate(type, allocator, out);
    if (!status) state(*out)->gpuID = atomic_load_explicit(&registeredID, memory_order_acquire);
    return status;
}

#ifdef RN_VT_LOCAL_CONTROL
OSStatus rn_vt_register_local_codec(CMVideoCodecType type, uint64_t rid) {
    const RNEncoderFormat *encoding = formatForType(type);
    if (!encoding || !rid || rn_vt_check_installation() || rn_vt_paired_accelerator(true) != rid)
        return kVTCouldNotFindVideoEncoderErr;
    static unsigned registered;
    @synchronized ([RNVCNVideoEncoder class]) {
        if (registered && atomic_load_explicit(&registeredID, memory_order_acquire) != rid)
            return kVTCouldNotFindVideoEncoderErr;
        unsigned bit = 1u << encoding->backend;
        if (registered & bit) return noErr;
        BOOL avc = type == kCMVideoCodecType_H264;
        NSString *title = avc ? @"RedNavi local H.264" : @"RedNavi local HEVC";
        NSDictionary *matching = @{@"VTCodecType": @(encoding->sampleEntry),
                                    @"VTIsHardwareAccelerated": @YES, @"VTRating": @(-1000)};
        NSMutableDictionary *info = [matching mutableCopy];
        [info addEntriesFromDictionary:@{
            @"CMClassID": @"com.apple.videotoolbox.videoencoder",
            @"CMClassImplementationID": avc ? @RN_LOCAL_AVC : @RN_LOCAL_HEVC,
            @"CMClassImplementationName": title, @"CMClassImplementationVersion": @1,
            @"CMMatchingInfo": matching, @"VTEncoderName": title, @"VTCodecName": @(encoding->name),
            @"VTEncoderMetalRegistryID": @(rid)
        }];
        atomic_store_explicit(&registeredID, rid, memory_order_release);
        OSStatus rc = VTRegisterVideoEncoderWithInfo(type, (__bridge CFDictionaryRef)info, registeredFactory);
        if (!rc) registered |= bit;
        return rc;
    }
}
#else
// Only the registration caller changes this state. A framework callback can
// create an encoder while registration is in progress and needs only the ID.
static atomic_flag registrationInProgress = ATOMIC_FLAG_INIT;
static unsigned registeredCodecs;
static BOOL registrationComplete;

static NSDictionary *registrationInfo(const RNEncoderFormat *encoding, NSArray *implementations, uint64_t rid) {
    for (NSDictionary *impl in implementations) {
        if (![impl[@"CMClassImplementationID"] isEqual:@(encoding->identifier)]) continue;
        NSDictionary *matching = impl[@"CMMatchingInfo"];
        if (![matching[@"VTCodecType"] isEqual:@(encoding->sampleEntry)]) return nil;
        NSMutableDictionary *info = [impl mutableCopy];
        [info addEntriesFromDictionary:matching];
        info[@"VTEncoderMetalRegistryID"] = @(rid);
        return info;
    }
    return nil;
}

static OSStatus registerEncoders(void) {
    if (registrationComplete) return noErr;
    uint64_t rid = rn_vt_paired_accelerator(false);
    NSString *directory = driverDirectory();
    if (!rid || !directory ||
        (registeredCodecs && rid != atomic_load_explicit(&registeredID, memory_order_relaxed)))
        return kVTCouldNotFindVideoEncoderErr;
    rn_vk_probe_info probe = {0};
    char error[256] = {0};
    if (rn_vk_probe(directory.fileSystemRepresentation, &probe, error, sizeof(error)) || probe.vendor_id != 0x1002)
        return kVTCouldNotFindVideoEncoderErr;

    NSBundle *bundle = [NSBundle bundleForClass:[RNVCNVideoEncoder class]];
    NSArray *implementations = bundle.infoDictionary[@"CMClassImplementations"];
    atomic_store_explicit(&registeredID, rid, memory_order_release);
    unsigned availableCodecs = 0;
    OSStatus errorStatus = noErr;
    for (size_t i = 0; i < sizeof(formats) / sizeof(formats[0]); ++i) {
        const RNEncoderFormat *encoding = &formats[i];
        if (!(probe.video_codec_ops & encoding->operation)) continue;
        unsigned bit = 1u << encoding->backend;
        availableCodecs |= bit;
        if (registeredCodecs & bit) continue;
        NSDictionary *info = registrationInfo(encoding, implementations, rid);
        OSStatus status = info ? VTRegisterVideoEncoderWithInfo(encoding->type, (__bridge CFDictionaryRef)info,
                                                                registeredFactory)
                               : kVTCouldNotFindVideoEncoderErr;
        if (!status) registeredCodecs |= bit;
        else if (!errorStatus) errorStatus = status;
    }
    registrationComplete = availableCodecs && (registeredCodecs & availableCodecs) == availableCodecs;
    if (registrationComplete) return noErr;
    return errorStatus ?: kVTCouldNotFindVideoEncoderErr;
}

// The host keeps this bundle loaded for the lifetime of the process, as VT
// retains a pointer to the factory. Registration can run inside a Metal loader
// callback as VT enumerates devices. Do not wait on another registration.
__attribute__((visibility("default")))
OSStatus RedNaviVTRegisterEncoders(void) {
    if (!rn_vk_video_client_allowed()) return kVTCouldNotFindVideoEncoderErr;
    if (atomic_flag_test_and_set_explicit(&registrationInProgress, memory_order_acquire))
        return kVTVideoEncoderNotAvailableNowErr;
    OSStatus result;
    @autoreleasepool { result = registerEncoders(); }
    atomic_flag_clear_explicit(&registrationInProgress, memory_order_release);
    return result;
}
#endif
