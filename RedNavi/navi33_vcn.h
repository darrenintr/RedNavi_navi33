#ifndef REDNAVI_NAVI33_VCN_H
#define REDNAVI_NAVI33_VCN_H
// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026 Helemen7 and RedNavi contributors
//
// Pure host-testable contract for Navi 33 (RX 7600) VCN 4.0.4 unified queue bring-up,
// firmware shared-memory layout, and ring command emission. No IOKit dependency.
//
// Hardware references:
//   - RX 7600 IP Discovery: UVD_HWID (12) instance 0, version 4.0.4, seg0=0x7800, seg1=0x7E00
//   - Linux drivers/gpu/drm/amd/amdgpu/amdgpu_vcn.h & vcn_v4_0.c (MIT reference only)
#include <stddef.h>
#include <stdint.h>
#include <string.h>

namespace rn_navi33 { namespace vcn {

constexpr uint16_t kHwId = 12u;              // UVD_HWID in AMD IP Discovery
constexpr uint8_t  kExpectedMajor = 4u;
constexpr uint8_t  kExpectedMinor = 0u;
constexpr uint8_t  kExpectedRevision = 4u;

constexpr uint32_t kPspCmdLoadIpFw = 0x06u;  // GFX_CMD_ID_LOAD_IP_FW
constexpr uint32_t kPspFwTypeVcn = 13u;      // GFX_FW_TYPE_VCN (psp_gfx_if.h)
constexpr uint32_t kPspFwTypeVcn0Ram = 49u;  // GFX_FW_TYPE_VCN0_RAM, the register list of the dynamic power gating start

constexpr uint64_t kPage = 4096ull;
constexpr uint32_t kUnifiedRingBytes = 4096u;
constexpr uint32_t kUnifiedRingDwords = kUnifiedRingBytes / 4u;
// The doorbell of the unified ring in dwords: (AMDGPU_NAVI10_DOORBELL64_VCN0_1 << 1) + 2 (vcn_v4_0_sw_init).
constexpr uint32_t kUnifiedDoorbellDword = (0x188u << 1) + 2u;
constexpr uint32_t kSharedBufBytes = 4096u;
constexpr uint32_t kVcpuStackBytes = 128u * 1024u;
constexpr uint32_t kVcpuContextBytes = 512u * 1024u;   // AMDGPU_VCN_CONTEXT_SIZE
constexpr uint64_t kMaxFwBytes = 1ull << 20;

// VCN 4.0 unified queue ring opcodes (amdgpu_vcn.h)
constexpr uint32_t kCmdNoOp     = 0x00000000u; // VCN_ENC_CMD_NO_OP
constexpr uint32_t kCmdEnd      = 0x00000001u; // VCN_ENC_CMD_END
constexpr uint32_t kCmdIb       = 0x00000002u; // VCN_ENC_CMD_IB
constexpr uint32_t kCmdFence    = 0x00000003u; // VCN_ENC_CMD_FENCE
constexpr uint32_t kCmdTrap     = 0x00000004u; // VCN_ENC_CMD_TRAP
constexpr uint32_t kCmdRegWrite = 0x0000000bu; // VCN_ENC_CMD_REG_WRITE
constexpr uint32_t kCmdRegWait  = 0x0000000cu; // VCN_ENC_CMD_REG_WAIT

// VCN 4.0 unified IB header tokens (Mesa ac_vcn.h / Linux amdgpu_vcn.h)
constexpr uint32_t kIbEngineInfo     = 0x30000001u; // RADEON_VCN_ENGINE_INFO
constexpr uint32_t kIbSignature      = 0x30000002u; // RADEON_VCN_SIGNATURE
constexpr uint32_t kIbEngineCommon   = 0x00000001u;
constexpr uint32_t kIbEngineEncode   = 0x00000002u;
constexpr uint32_t kIbEngineDecode   = 0x00000003u;
constexpr uint32_t kIbEngineInfoSize = 0x00000010u;
constexpr uint32_t kIbSignatureSize  = 0x00000010u;

// Firmware shared present_flag_0 bits (amdgpu_vcn.h)
constexpr uint32_t kFwSharedFlagUnifiedQueue = (1u << 2);  // AMDGPU_VCN_FW_SHARED_FLAG_0_UNIFIED_QUEUE
constexpr uint32_t kFwSharedFlagSmuDpm       = (1u << 11); // AMDGPU_VCN_SMU_DPM_INTERFACE_FLAG
constexpr uint8_t  kFwQueueRingReset         = 0x01u;      // FW_QUEUE_RING_RESET
constexpr uint8_t  kFwQueueDpgHoldOff        = 0x02u;      // FW_QUEUE_DPG_HOLD_OFF
constexpr uint32_t kFwSharedQueueStatusDone  = 0x01u;

// Exact VCN 4.0 firmware shared-memory layout (struct amdgpu_vcn4_fw_shared)
struct FwSharedUnifiedQueue {
    uint8_t is_enabled;
    uint8_t queue_mode;
    uint8_t queue_status;
    uint8_t padding[5];
};
static_assert(sizeof(FwSharedUnifiedQueue) == 8u, "sq size");

struct FwSharedFwLogging {
    uint8_t  is_enabled;
    uint32_t addr_lo;
    uint32_t addr_hi;
    uint32_t size;
};
static_assert(sizeof(FwSharedFwLogging) == 16u, "fw_log size");

struct FwSharedRbSetup {
    uint32_t is_rb_enabled_flags;
    uint32_t rb_addr_lo;
    uint32_t rb_addr_hi;
    uint32_t rb_size;
    uint32_t rb4_addr_lo;
    uint32_t rb4_addr_hi;
    uint32_t rb4_size;
    uint32_t reserved[6];
};
static_assert(sizeof(FwSharedRbSetup) == 52u, "rb_setup size");

struct FwSharedSmuInterface {
    uint8_t flags;
    uint8_t reserved[3];
};
static_assert(sizeof(FwSharedSmuInterface) == 4u, "smu_dpm_interface size");

struct FwSharedDrmKeyWa {
    uint8_t method;
    uint8_t reserved[3];
};
static_assert(sizeof(FwSharedDrmKeyWa) == 4u, "drm_key_wa size");

struct FwSharedQueueDecouple {
    uint8_t is_enabled;
    uint8_t reserved[7];
};
static_assert(sizeof(FwSharedQueueDecouple) == 8u, "decouple size");

struct FwSharedVcn4 {
    uint32_t present_flag_0;
    uint8_t  pad[12];
    FwSharedUnifiedQueue sq;
    uint8_t  pad1[8];
    FwSharedFwLogging fw_log;
    uint8_t  pad2[20];
    FwSharedRbSetup rb_setup;
    FwSharedSmuInterface smu_dpm_interface;
    FwSharedDrmKeyWa drm_key_wa;
    uint8_t  pad3[9];
    FwSharedQueueDecouple decouple;
};

// What Linux puts into the shared page of a VCN 4.0.4 on a discrete card (vcn_v4_0_fw_shared_init): the
// unified queue, and the SMU interface of a discrete GPU (type 0).
inline void initFwShared(FwSharedVcn4 &s) {
    memset(&s, 0, sizeof(s));
    s.present_flag_0 = kFwSharedFlagUnifiedQueue | kFwSharedFlagSmuDpm;
    s.sq.is_enabled = 1u;
    s.smu_dpm_interface.flags = 0u;
}

inline uint32_t computeIbChecksum(const uint32_t *dwords, uint32_t count) {
    uint32_t sum = 0u;
    for (uint32_t i = 0; i < count; ++i) sum += dwords[i];
    return sum;
}

// If an IB starts with [ENGINE_INFO (4 dwords), SIGNATURE (4 dwords)], populate the checksum
// field at dword 6 over all remaining dwords (matches Linux amdgpu_vcn_unified_ring_ib_checksum).
inline bool patchUnifiedIbSignature(uint32_t *dwords, uint32_t count) {
    if (!dwords || count < 8u) return false;
    if (dwords[0] != kIbEngineInfoSize || dwords[1] != kIbEngineInfo) return false;
    if (dwords[4] != kIbSignatureSize || dwords[5] != kIbSignature) return false;
    dwords[6] = computeIbChecksum(dwords + 8u, count - 8u);
    return true;
}

// Unified ring job packet builder: emits IB + FENCE + TRAP + END (11 dwords total).
// Returns number of dwords written (0 on error).
inline uint32_t buildUnifiedJob(uint32_t *out, uint32_t maxDwords,
                                uint32_t vmid, uint64_t ibVa, uint32_t ibDwords,
                                uint64_t fenceVa, uint32_t fenceSeq, bool emitTrap = true) {
    const uint32_t need = emitTrap ? 11u : 10u;
    if (!out || maxDwords < need || ibDwords == 0u || (ibVa & 3ull) || (fenceVa & 3ull))
        return 0u;
    uint32_t n = 0u;
    // 1. VCN_ENC_CMD_IB (5 dwords)
    out[n++] = kCmdIb;
    out[n++] = vmid;
    out[n++] = static_cast<uint32_t>(ibVa & 0xffffffffu);
    out[n++] = static_cast<uint32_t>(ibVa >> 32);
    out[n++] = ibDwords;
    // 2. VCN_ENC_CMD_FENCE (4 dwords) + optional VCN_ENC_CMD_TRAP (1 dword)
    out[n++] = kCmdFence;
    out[n++] = static_cast<uint32_t>(fenceVa & 0xffffffffu);
    out[n++] = static_cast<uint32_t>(fenceVa >> 32);
    out[n++] = fenceSeq;
    if (emitTrap) out[n++] = kCmdTrap;
    // 3. VCN_ENC_CMD_END (1 dword)
    out[n++] = kCmdEnd;
    return n;
}

// Self-test fence-only packet (no IB, tests that VCN VCPU fetches from the ring and writes fence).
inline uint32_t buildFenceOnlyTest(uint32_t *out, uint32_t maxDwords,
                                   uint64_t fenceVa, uint32_t fenceSeq) {
    if (!out || maxDwords < 6u || (fenceVa & 3ull)) return 0u;
    uint32_t n = 0u;
    out[n++] = kCmdNoOp;
    out[n++] = kCmdFence;
    out[n++] = static_cast<uint32_t>(fenceVa & 0xffffffffu);
    out[n++] = static_cast<uint32_t>(fenceVa >> 32);
    out[n++] = fenceSeq;
    out[n++] = kCmdEnd;
    return n;
}

// Opt-in admission gate for VCN 4.0.4 bring-up.
// Never touches hardware unless rednavi_navi33_vcn=1 AND all prerequisites are satisfied.
enum class Error : uint8_t {
    Ok = 0,
    Disabled,
    IdentityUnverified,
    VcnIpMismatch,
    VcnBasesMissing,
    MmhubNotReady,
    PspNotReady,
    FirmwareMissing,
    FirmwareSourceUnverified,
    FirmwareInvalid,
    RingAddressInvalid,
    SharedAddressInvalid,
};

struct Input {
    bool     requested = false;          // rednavi_navi33_vcn=1
    bool     identityVerified = false;
    uint8_t  vcnMajor = 0;
    uint8_t  vcnMinor = 0;
    uint8_t  vcnRevision = 0;
    uint32_t vcnSeg0Dword = 0;
    uint32_t vcnSeg1Dword = 0;
    bool     mmhubReady = false;
    bool     pspRingReady = false;
    bool     tmrAccepted = false;
    bool     firmwarePresent = false;
    bool     firmwareSourceVerified = false;
    uint32_t firmwareIpMajor = 0;
    uint32_t firmwareIpMinor = 0;
    uint64_t firmwareBytes = 0;
    uint64_t ringGpuVa = 0;
    uint32_t ringBytes = 0;
    uint64_t sharedGpuVa = 0;
    uint32_t sharedBytes = 0;
    uint64_t gartStart = 0;
    uint64_t gartEnd = 0;                // inclusive
};

struct Report {
    Error error = Error::Disabled;
    bool  mayStart = false;
    uint32_t pspLoadWords[4]{};          // [stage_lo, stage_hi, fw_bytes, kPspFwTypeVcn]
};

// SOC15_DPG_MODE_OFFSET of Linux (vcn_v4_0.c) for the first instance: the address a register has inside
// the VCN, which is what the indirect register list names. `regDword` is the register's MMIO dword index.
constexpr uint32_t kDpgVidSocAddress = 0x1fb00u;
constexpr uint32_t kDpgAonSocAddress = 0x1f800u;
constexpr uint32_t kDpgVidIpAddress = 0x0u;
constexpr uint32_t kDpgAonIpAddress = 0x30000u;
inline uint32_t dpgInternalOffset(uint32_t regDword) {
    const uint32_t addr = (regDword << 2) & 0xFFFFFu;
    uint32_t internal = addr;
    if (addr >= kDpgVidSocAddress && addr < kDpgVidSocAddress + 0x2600u)
        internal = addr - kDpgVidSocAddress + kDpgVidIpAddress;
    else if (addr >= kDpgAonSocAddress && addr < kDpgAonSocAddress + 0x600u)
        internal = addr - kDpgAonSocAddress + kDpgAonIpAddress;
    return internal >> 2;
}

inline bool rangeInGart(uint64_t va, uint64_t bytes, uint64_t start, uint64_t end) {
    if (!va || !bytes || (va & (kPage - 1u)) || (bytes & (kPage - 1u))) return false;
    if (end < start || va < start || va > end) return false;
    return (bytes - 1u) <= (end - va);
}

inline Report inspect(const Input &in, uint64_t fwStageGpuVa = 0) {
    Report r{};
    if (!in.requested) return r;
    if (!in.identityVerified) { r.error = Error::IdentityUnverified; return r; }
    if (in.vcnMajor != kExpectedMajor || in.vcnMinor != kExpectedMinor || in.vcnRevision != kExpectedRevision) {
        r.error = Error::VcnIpMismatch; return r;
    }
    if (!in.vcnSeg0Dword || !in.vcnSeg1Dword) { r.error = Error::VcnBasesMissing; return r; }
    if (!in.mmhubReady) { r.error = Error::MmhubNotReady; return r; }
    if (!in.pspRingReady || !in.tmrAccepted) { r.error = Error::PspNotReady; return r; }
    if (!in.firmwarePresent) { r.error = Error::FirmwareMissing; return r; }
    if (!in.firmwareSourceVerified) { r.error = Error::FirmwareSourceUnverified; return r; }
    if (in.firmwareIpMajor != kExpectedMajor || in.firmwareIpMinor != kExpectedMinor ||
        !in.firmwareBytes || (in.firmwareBytes & 3u) || in.firmwareBytes > kMaxFwBytes) {
        r.error = Error::FirmwareInvalid; return r;
    }
    if (in.ringBytes < kUnifiedRingBytes || !rangeInGart(in.ringGpuVa, in.ringBytes, in.gartStart, in.gartEnd)) {
        r.error = Error::RingAddressInvalid; return r;
    }
    if (in.sharedBytes < kSharedBufBytes || !rangeInGart(in.sharedGpuVa, in.sharedBytes, in.gartStart, in.gartEnd)) {
        r.error = Error::SharedAddressInvalid; return r;
    }
    r.pspLoadWords[0] = static_cast<uint32_t>(fwStageGpuVa & 0xffffffffu);
    r.pspLoadWords[1] = static_cast<uint32_t>(fwStageGpuVa >> 32);
    r.pspLoadWords[2] = static_cast<uint32_t>(in.firmwareBytes);
    r.pspLoadWords[3] = kPspFwTypeVcn;
    r.error = Error::Ok;
    r.mayStart = true;
    return r;
}

}} // namespace rn_navi33::vcn

#endif
