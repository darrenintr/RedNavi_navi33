// SPDX-License-Identifier: BSD-3-Clause
// Native VideoToolbox H.264 and HEVC encoder factory. No capture, interposition or
// application-side session emulation. Explicit registration is local to the
// caller. Loading the bundle alone never changes the client's encoder list.
#import <Foundation/Foundation.h>
#import <IOKit/IOKitLib.h>
#import <VideoToolbox/VideoToolbox.h>
#import <os/log.h>
#include <errno.h>
#include <math.h>
#include <stdatomic.h>
#include <sys/stat.h>
#include <vulkan/vulkan_core.h>
#include "rn_vk.h"
#include "rn_vk_video_encode.h"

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

// RADV opens RedNaviProbe, whereas Metal reports the RedNaviAccel2 entry.
// Advertise a GPU ID only when both services identify the same PCI device.
static io_service_t uniqueService(const char *name) {
    io_iterator_t it = IO_OBJECT_NULL;
    if (IOServiceGetMatchingServices(kIOMainPortDefault, IOServiceMatching(name), &it) != KERN_SUCCESS)
        return IO_OBJECT_NULL;
    io_service_t first = IOIteratorNext(it);
    io_service_t extra = IOIteratorNext(it);
    if (extra || !IOIteratorIsValid(it)) {
        if (extra) IOObjectRelease(extra);
        if (first) IOObjectRelease(first);
        first = IO_OBJECT_NULL;
    }
    IOObjectRelease(it);
    return first;
}

static uint64_t acceleratorID(void) {
    io_service_t probe = uniqueService("RedNaviProbe"), gpu = uniqueService("RedNaviAccel2");
    io_registry_entry_t a = IO_OBJECT_NULL, b = IO_OBJECT_NULL;
    uint64_t rid = 0;
    if (probe && gpu &&
        IORegistryEntryGetParentEntry(probe, kIOServicePlane, &a) == KERN_SUCCESS &&
        IORegistryEntryGetParentEntry(gpu, kIOServicePlane, &b) == KERN_SUCCESS &&
        IOObjectIsEqualTo(a, b) && IOObjectConformsTo(a, "IOPCIDevice")) {
        if (IORegistryEntryGetRegistryEntryID(gpu, &rid) != KERN_SUCCESS) rid = 0;
    }
    if (a) IOObjectRelease(a);
    if (b) IOObjectRelease(b);
    if (probe) IOObjectRelease(probe);
    if (gpu) IOObjectRelease(gpu);
    return rid;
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
    BOOL closed, failed, realTime, logged;
}
- (OSStatus)open:(Session)vt dimensions:(CMVideoDimensions)d;
- (OSStatus)compress:(CVPixelBufferRef)image pts:(CMTime)pts duration:(CMTime)duration
               force:(BOOL)force sample:(CMSampleBufferRef *)out;
@end

static NSString *driverDirectory(void) {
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
    uint64_t current = acceleratorID();
    if (gpuID && gpuID != current) return kVTCouldNotFindVideoEncoderErr;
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
    cfg = (rn_vk_venc_config_t){
        .codec = type, .width = d.width, .height = d.height, .bit_depth = 8,
        .fps_num = 60, .fps_den = 1, .gop_length = 60, .low_latency = true,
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

- (OSStatus)compress:(CVPixelBufferRef)image pts:(CMTime)pts duration:(CMTime)duration
               force:(BOOL)force sample:(CMSampleBufferRef *)out {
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
    if (CVPixelBufferLockBaseAddress(image, kCVPixelBufferLock_ReadOnly)) return kVTParameterErr;
    int rc;
    if (bgra) {
        rn_vk_venc_rgb_frame_in_t frame = {
            .width = cfg.width, .height = cfg.height, .format = RN_VENC_RGB_BGRA8,
            .rgb_plane = CVPixelBufferGetBaseAddress(image), .rgb_stride = CVPixelBufferGetBytesPerRow(image),
            .pts = pts.value, .force_keyframe = force,
        };
        rc = rn_vk_venc_encode_frame_rgb(encoder, &frame, &packet);
    } else {
        rn_vk_venc_frame_in_t frame = {
            .width = cfg.width, .height = cfg.height, .bit_depth = 8, .pts = pts.value, .force_keyframe = force,
            .y_plane = CVPixelBufferGetBaseAddressOfPlane(image, 0), .y_stride = CVPixelBufferGetBytesPerRowOfPlane(image, 0),
            .uv_plane = CVPixelBufferGetBaseAddressOfPlane(image, 1), .uv_stride = CVPixelBufferGetBytesPerRowOfPlane(image, 1),
        };
        rc = rn_vk_venc_encode_frame(encoder, &frame, &packet);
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
    CMBlockBufferRef block = NULL;
    if (n <= 0 || CMBlockBufferCreateWithMemoryBlock(NULL, bytes, cap, kCFAllocatorMalloc, NULL, 0, n, 0, &block)) {
        free(bytes);
        return kVTVideoEncoderMalfunctionErr;
    }
    CMSampleTimingInfo timing = {duration, pts, pts};
    size_t size = n;
    OSStatus status = CMSampleBufferCreateReady(NULL, block, format, 1, 1, &timing, 1, &size, out);
    CFRelease(block);
    if (status) return status;
    if (!packet.is_keyframe) {
        CFArrayRef a = CMSampleBufferGetSampleAttachmentsArray(*out, true);
        if (!a || !CFArrayGetCount(a)) {
            CFRelease(*out);
            *out = NULL;
            return kVTAllocationFailedErr;
        }
        CFMutableDictionaryRef dict = (CFMutableDictionaryRef)CFArrayGetValueAtIndex(a, 0);
        CFDictionarySetValue(dict, kCMSampleAttachmentKey_NotSync, kCFBooleanTrue);
    }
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
    profile[(__bridge NSString *)kVTPropertySupportedValueListKey] = @[(__bridge NSString *)profileLevel(s->encoding)];
    *out = (__bridge_retained CFDictionaryRef)@{
        KEY(UsingHardwareAcceleratedVideoEncoder): property(kVTPropertyType_Boolean, NO),
        KEY(UsingGPURegistryID): property(kVTPropertyType_Number, NO),
        KEY(RealTime): property(kVTPropertyType_Boolean, YES),
        KEY(AllowFrameReordering): property(kVTPropertyType_Boolean, YES),
        KEY(ProfileLevel): profile,
        KEY(AverageBitRate): number, KEY(ExpectedFrameRate): number, KEY(MaxKeyFrameInterval): number,
    };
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
        else if ([key isEqual:KEY(UsingGPURegistryID)]) {
            *out = s->session && s->gpuID ? CFBridgingRetain(@(s->gpuID)) : NULL;
            return noErr;
        }
        else if ([key isEqual:KEY(RealTime)]) value = s->realTime ? @YES : @NO;
        else if ([key isEqual:KEY(AllowFrameReordering)]) value = @NO;
        else if ([key isEqual:KEY(ProfileLevel)]) value = (__bridge NSString *)profileLevel(s->encoding);
        else if ([key isEqual:KEY(AverageBitRate)]) value = @(s->cfg.target_bitrate_bps);
        else if ([key isEqual:KEY(ExpectedFrameRate)]) value = @(s->cfg.fps_num);
        else if ([key isEqual:KEY(MaxKeyFrameInterval)]) value = @(s->cfg.gop_length);
        else return kVTPropertyNotSupportedErr;
        *out = CFBridgingRetain(value);
        return noErr;
    }
}

static OSStatus setProperty(Instance instance, CFStringRef name, CFTypeRef value) {
    if (!name || !value) return kVTParameterErr;
    RNVCNVideoEncoder *s = state(instance);
    if (!s) return kVTInvalidSessionErr;
    @synchronized (s) {
        if (s->closed || !s->session) return kVTInvalidSessionErr;
        NSString *key = (__bridge NSString *)name;
        if ([key isEqual:KEY(ProfileLevel)])
            return CFEqual(value, profileLevel(s->encoding)) ? noErr : kVTPropertyNotSupportedErr;
        if ([key isEqual:KEY(RealTime)] || [key isEqual:KEY(AllowFrameReordering)]) {
            if (CFGetTypeID(value) != CFBooleanGetTypeID()) return kVTParameterErr;
            // Allowing reordering does not require the use of B pictures.
            if ([key isEqual:KEY(RealTime)]) s->realTime = CFBooleanGetValue(value);
            return noErr;
        }
        if (CFGetTypeID(value) != CFNumberGetTypeID()) return kVTPropertyNotSupportedErr;
        double n = [(__bridge NSNumber *)value doubleValue];
        if (!isfinite(n) || n < 1 || n > 200000000) return kVTParameterErr;
        rn_vk_venc_config_t cfg = s->cfg;
        if ([key isEqual:KEY(AverageBitRate)]) {
            cfg.target_bitrate_bps = (uint64_t)n;
            cfg.max_bitrate_bps = cfg.target_bitrate_bps * 3 / 2;
        } else if ([key isEqual:KEY(ExpectedFrameRate)]) {
            if (n > 240) return kVTParameterErr;
            cfg.fps_num = (uint32_t)lround(n);
        } else if ([key isEqual:KEY(MaxKeyFrameInterval)]) {
            cfg.gop_length = (uint32_t)n;
        } else return kVTPropertyNotSupportedErr;
        if (rn_vk_venc_update_rate_control(s->encoder, cfg.target_bitrate_bps, cfg.max_bitrate_bps,
                                           cfg.fps_num, cfg.fps_den, cfg.gop_length))
            return kVTVideoEncoderMalfunctionErr;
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
    @autoreleasepool {
        CMSampleBufferRef sample = NULL;
        @synchronized (s) {
            OSStatus rc = [s compress:image pts:pts duration:duration force:force sample:&sample];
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
static OSStatus registeredFactory(FourCharCode type, CFAllocatorRef allocator, Instance *out) {
    OSStatus status = RedNaviVCNEncoderCreate(type, allocator, out);
    if (!status) state(*out)->gpuID = atomic_load_explicit(&registeredID, memory_order_acquire);
    return status;
}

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
    uint64_t rid = acceleratorID();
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
