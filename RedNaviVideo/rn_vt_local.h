// SPDX-License-Identifier: BSD-3-Clause
#pragma once
#import <VideoToolbox/VideoToolbox.h>

// A separate class and IDs allow the installed Metal bundle to load its
// normal provider before or after this one in the same process.
#define RN_LOCAL_AVC "org.rednavi.vcn.local.h264"
#define RN_LOCAL_HEVC "org.rednavi.vcn.local.hevc"
#define RN_LOCAL_HEVC_GVA "com.apple.videotoolbox.videoencoder.hevc.gva"
OSStatus rn_vt_check_installation(void);
OSStatus rn_vt_register_local_codec(CMVideoCodecType codec, uint64_t rid);
void rn_vt_local_selection(bool active);
