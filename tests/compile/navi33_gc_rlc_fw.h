// Compile-only RLC-G and supplement declaration fixture. NO REAL FIRMWARE.
// NEVER DEPLOY. The supplemental images are the ones the pinned
// gc_11_0_2_rlc.bin carries in its common header v2.3; the bytes here are
// empty on purpose.
#pragma once
#define RN_NAVI33_GC_RLC_FW_METADATA_V1 1
#define RN_NAVI33_GC_RLC_FW_COMPONENTS_V1 1
#define RN_NAVI33_GC_RLC_FW_SOURCE_VERIFIED 1
#define kRNNavi33GcRlcIpMajor 11u
#define kRNNavi33GcRlcIpMinor 0u
#define kRNNavi33GcRlcIpRevision 2u
#define kRNNavi33GcRlcSourceBytes 178848u
#define kRNNavi33GcRlcVersion 1u
#define kRNNavi33GcRlcHeaderMajor 2u
#define kRNNavi33GcRlcHeaderMinor 3u
#define kRNNavi33GcRlcGBytes 16u
#define kRNNavi33GcRlcSupplementCount 6u
#define kRNNavi33GcRlcGpmBytes 16u
#define kRNNavi33GcRlcGpmType 20u
#define kRNNavi33GcRlcSrmBytes 16u
#define kRNNavi33GcRlcSrmType 21u
#define kRNNavi33GcRlcIramBytes 16u
#define kRNNavi33GcRlcIramType 26u
#define kRNNavi33GcRlcDramBytes 16u
#define kRNNavi33GcRlcDramType 48u
#define kRNNavi33GcRlcPBytes 16u
#define kRNNavi33GcRlcPType 25u
#define kRNNavi33GcRlcVBytes 16u
#define kRNNavi33GcRlcVType 7u
#define kRNNavi33GcRlcSourceBlob "fixture-not-trusted"
#define kRNNavi33GcRlcSourceSha256 "fixture-not-trusted"
static const unsigned char kRNNavi33GcRlcGFw[16] = {};
static const unsigned char kRNNavi33GcRlcGpmFw[16] = {};
static const unsigned char kRNNavi33GcRlcSrmFw[16] = {};
static const unsigned char kRNNavi33GcRlcIramFw[16] = {};
static const unsigned char kRNNavi33GcRlcDramFw[16] = {};
static const unsigned char kRNNavi33GcRlcPFw[16] = {};
static const unsigned char kRNNavi33GcRlcVFw[16] = {};
