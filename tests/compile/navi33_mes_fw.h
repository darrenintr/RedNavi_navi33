// Compile-only fake MES payloads; NEVER DEPLOY ON GPU.
// The program counters are the ones the pinned MES headers carry (the
// scheduler and the KIQ both start at 0xf0005000, their data at 0xf0100000);
// the bytes here are empty on purpose.
#pragma once
#define RN_NAVI33_MES_FW_METADATA_V1 1
#define RN_NAVI33_MES_FW_PC_METADATA_V1 1
#define RN_NAVI33_MES_FW_SOURCE_VERIFIED 1
#define kRNNavi33MesIpMajor 11u
#define kRNNavi33MesIpMinor 0u
#define kRNNavi33MesIpRevision 2u
#define kRNNavi33MesSchedSourceBytes 256288u
#define kRNNavi33MesSchedVersion 0u
#define kRNNavi33MesSchedCodeBytes 16u
#define kRNNavi33MesSchedDataBytes 16u
#define kRNNavi33MesSchedStartLo 0xf0005000u
#define kRNNavi33MesSchedStartHi 0xffffffffu
#define kRNNavi33MesSchedDataStartLo 0xf0100000u
#define kRNNavi33MesSchedDataStartHi 0xffffffffu
#define kRNNavi33MesSchedSourceBlob "fixture-only"
#define kRNNavi33MesSchedSourceSha256 "fixture-only"
#define kRNNavi33MesKiqSourceBytes 218400u
#define kRNNavi33MesKiqVersion 0u
#define kRNNavi33MesKiqCodeBytes 16u
#define kRNNavi33MesKiqDataBytes 16u
#define kRNNavi33MesKiqStartLo 0xf0005000u
#define kRNNavi33MesKiqStartHi 0xffffffffu
#define kRNNavi33MesKiqDataStartLo 0xf0100000u
#define kRNNavi33MesKiqDataStartHi 0xffffffffu
#define kRNNavi33MesKiqSourceBlob "fixture-only"
#define kRNNavi33MesKiqSourceSha256 "fixture-only"
static const unsigned char kRNNavi33MesSchedCodeFw[16] = {};
static const unsigned char kRNNavi33MesSchedDataFw[16] = {};
static const unsigned char kRNNavi33MesKiqCodeFw[16] = {};
static const unsigned char kRNNavi33MesKiqDataFw[16] = {};
