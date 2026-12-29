// SPDX-License-Identifier: BSD-3-Clause
// The rn-m2v desktop plug-in verifies the host identity before loading this
// private module. No Metal provider, decoder registration or global VT change.
#import <Foundation/Foundation.h>
#import <VideoToolbox/VideoToolbox.h>
#import <os/log.h>
#include <dlfcn.h>
#include <unistd.h>
#include <vulkan/vulkan_core.h>
#include "rn_vt_bridge.h"

void rn_log(const char *fmt, ...) {
    char line[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(line, sizeof(line), fmt, ap);
    va_end(ap);
    os_log(OS_LOG_DEFAULT, "RedNavi streaming: %{public}s", line);
}

// The bridge owns the video queues until process exit. Only open the device
// when a client actually creates a session. Never consult a client's ICD path.
static NSString *directory;
static rn_vk *streamDevice(void) {
    static dispatch_once_t once;
    static rn_vk *device;
    dispatch_once(&once, ^{
        char error[256] = {0};
        device = rn_vk_open(directory.fileSystemRepresentation, error, sizeof(error));
        if (!device) rn_log("cannot open VCN device: %s", error);
    });
    return device;
}

__attribute__((visibility("default")))
OSStatus RedNaviVTRegisterEncoders(void) {
    const char *name = getprogname();
    if (!name || (strcmp(name, "StarDeskServer") && strcmp(name, "rn_stardesk_encoder_test")) ||
        !rn_vk_video_client_allowed() || getenv("RN_VT_BRIDGE_DISABLE") || getenv("RN_VT_ENCODE_DISABLE"))
        return kVTCouldNotFindVideoEncoderErr;
    static dispatch_once_t once;
    static OSStatus result = kVTCouldNotFindVideoEncoderErr;
    dispatch_once(&once, ^{
        Dl_info image = {0};
        if (!dladdr((const void *)streamDevice, &image) || !image.dli_fname || image.dli_fname[0] != '/') return;
        NSString *mac = @(image.dli_fname).stringByDeletingLastPathComponent;
        directory = [mac.stringByDeletingLastPathComponent stringByAppendingPathComponent:@"Resources/vk"];
        rn_vk_probe_info probe = {0};
        char error[256] = {0};
        if (rn_vk_probe(directory.fileSystemRepresentation, &probe, error, sizeof(error)) ||
            probe.vendor_id != 0x1002 || probe.device_id != 0x7480) {
            rn_log("VCN device probe failed: %s", error);
            return;
        }
        uint32_t ops = probe.video_codec_ops & (VK_VIDEO_CODEC_OPERATION_ENCODE_H264_BIT_KHR |
                                                VK_VIDEO_CODEC_OPERATION_ENCODE_H265_BIT_KHR |
                                                VK_VIDEO_CODEC_OPERATION_ENCODE_AV1_BIT_KHR);
        if (rn_vt_bridge_install_lazy(ops, probe.device_name, streamDevice)) result = noErr;
    });
    return result;
}
