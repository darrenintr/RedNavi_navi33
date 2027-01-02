// SPDX-License-Identifier: BSD-3-Clause
#pragma once
#include <VideoToolbox/VideoToolbox.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// Explicit opt-in. No interposition, startup constructor or global settings.
// Only H.264 / HEVC Main 8-bit are qualified. Ask VT for the actual EncoderID.
// The caller owns the returned VT session and uses normal VT APIs thereafter.
enum {
    RNVTNativeEncoder = 1u << 0,
    RNVTMatchedRequiredGPU = 1u << 1,
    RNVTReplacedAppleGVA = 1u << 2,
    RNVTLowDelay = 1u << 3  // RedNavi RealTime, no frame reordering or lookahead.
};
typedef struct {
    uint64_t gpuRegistryID; // Live accelerator ID for a native route, zero for passthrough.
    uint32_t flags;         // Zero on passthrough or failure.
    uint32_t reserved;
} RNVTSelection;

#define RNVT_API __attribute__((visibility("default")))

// Returns zero unless there is a unique, paired RX 7600 accelerator.
RNVT_API uint64_t RNVTGetRX7600RegistryID(void);

// Same arguments as VTCompressionSessionCreate. Opting in allows the known
// Apple GVA encoder to be replaced by the native encoder on the RX 7600, and
// EnableLowLatencyRateControl to select RedNavi low delay, not Apple VCP.
RNVT_API OSStatus RNVTCompressionSessionCreate(
    CFAllocatorRef allocator, int32_t width, int32_t height, CMVideoCodecType codec,
    CFDictionaryRef specification, CFDictionaryRef sourceAttributes,
    CFAllocatorRef dataAllocator, VTCompressionOutputCallback callback, void *context,
    VTCompressionSessionRef *sessionOut);

// Same semantics, with an optional caller-owned report. No CF objects in it.
RNVT_API OSStatus RNVTCompressionSessionCreateWithInfo(
    CFAllocatorRef allocator, int32_t width, int32_t height, CMVideoCodecType codec,
    CFDictionaryRef specification, CFDictionaryRef sourceAttributes,
    CFAllocatorRef dataAllocator, VTCompressionOutputCallback callback, void *context,
    VTCompressionSessionRef *sessionOut, RNVTSelection *selection);

// Both output pointers are optional. CFRelease each non-null returned object.
RNVT_API OSStatus RNVTCopySupportedPropertyDictionaryForEncoder(
    int32_t width, int32_t height, CMVideoCodecType codec, CFDictionaryRef specification,
    CFStringRef *encoderIDOut, CFDictionaryRef *propertiesOut);

#undef RNVT_API
#ifdef __cplusplus
}
#endif
