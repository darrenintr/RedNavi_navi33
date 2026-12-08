// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026 Helemen7 and RedNavi contributors
//
// Host application container for RedNaviVideoDecoderExt.appex.
// Launches cleanly so LaunchServices / ExtensionKit discovers the embedded
// com.apple.mediaextension.videodecoder appex and optionally probes VCN 4.0.

#import <Foundation/Foundation.h>
#import <VideoToolbox/VideoToolbox.h>
#include <stdio.h>
#include <string.h>

int main(int argc, const char *argv[]) {
    @autoreleasepool {
        if (@available(macOS 15.0, *)) {
            VTRegisterSupplementalVideoDecoderIfAvailable(kCMVideoCodecType_AV1);
            VTRegisterSupplementalVideoDecoderIfAvailable(kCMVideoCodecType_VP9);
            VTRegisterSupplementalVideoDecoderIfAvailable(kCMVideoCodecType_HEVC);
            VTRegisterSupplementalVideoDecoderIfAvailable(kCMVideoCodecType_H264);
        }
        bool quiet = false;
        for (int i = 1; i < argc; i++) {
            if (strcmp(argv[i], "--quiet") == 0) quiet = true;
        }
        if (!quiet) {
            NSBundle *bundle = [NSBundle mainBundle];
            printf("RedNaviVideoHost: bundle=%s id=%s\n",
                   bundle.bundlePath.UTF8String ?: "(none)",
                   bundle.bundleIdentifier.UTF8String ?: "(none)");
            printf("Hardware decode support: avc1=%d hvc1=%d vp09=%d av01=%d\n",
                   (int)VTIsHardwareDecodeSupported(kCMVideoCodecType_H264),
                   (int)VTIsHardwareDecodeSupported(kCMVideoCodecType_HEVC),
                   (int)VTIsHardwareDecodeSupported(kCMVideoCodecType_VP9),
                   (int)VTIsHardwareDecodeSupported(kCMVideoCodecType_AV1));
        }
    }
    return 0;
}
