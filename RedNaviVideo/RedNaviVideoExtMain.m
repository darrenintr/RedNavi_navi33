// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026 Helemen7 and RedNavi contributors
//
// ExtensionKit entry point for RedNaviVideoDecoderExt.appex
// (com.apple.mediaextension.videodecoder).

#import <Foundation/Foundation.h>
#import "RedNaviVideoDecoder.h"

extern int EXExtensionMain(int argc, char * _Nullable argv[_Nullable]);

int main(int argc, char *argv[]) {
#if RN_HAVE_MEDIA_EXTENSION_SDK
    if (@available(macOS 14.0, *)) {
        (void)[RedNaviMEVideoDecoderExtension class];
    }
#endif
    return EXExtensionMain(argc, argv);
}
