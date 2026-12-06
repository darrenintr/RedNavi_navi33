// Compile-only Navi 33 VCN 4.0.0 firmware fixture (no actual firmware bytes).
#pragma once
#define RN_NAVI33_VCN_FW_METADATA_V1 1
#define RN_NAVI33_VCN_FW_SOURCE_VERIFIED 1
#define kRNNavi33VcnIpMajor 4u
#define kRNNavi33VcnIpMinor 0u
#define kRNNavi33VcnSourceBytes 64u
#define kRNNavi33VcnFwVersion 0x09118037u
#define kRNNavi33VcnUcodeBytes 16u
static const char kRNNavi33VcnSourceSha256[] = "fixture-not-trusted";
static const char kRNNavi33VcnSourceGitBlobSha1[] = "fixture-not-trusted";
static const unsigned char kRNNavi33VcnFw[16] = {};
