// SPDX-License-Identifier: BSD-3-Clause
// The identity of the Navi 33 (the RX 7600, PCI id 1002:7480, GC 11.0.2).
//
// The DRM device info of this card: the values the Linux kernel reports for this PCI id. They are taken from
// Mesa's device table (src/amd/common/amdgpu_devices.c, the "navi33" entry, MIT licence), which holds the same
// information per PCI id. The Navi 32 card keeps the capture of its own kernel run (RedNavi/linux_info_navi32.h):
// the two cards differ in nearly every field, so the capture of one must never be answered for the other.
//
// Mesa identifies a gfx11 card by the family (FAMILY_NV3, 145) and the external revision, and picks the chip
// from it with ASICREV_IS: the revision of this card is 0x10, which is in the range of the Navi 33
// (AMDGPU_NAVI33_RANGE, 0x10 to 0x20) and not in the one of the Navi 32 (0x20 and up). A card whose family or
// revision Mesa does not know is refused.
#ifndef REDNAVI_NAVI33_DEV_INFO_H
#define REDNAVI_NAVI33_DEV_INFO_H

#include <stdint.h>
#include <string.h>

#include "rn_drm_uapi.h"

namespace rn_navi33 {

// The name this card is sold under. System Information reads it from the "model" property of the PCI node.
inline const char *cardName() { return "AMD Radeon RX 7600"; }

// The DRM device info of this card. The address ranges are the ones the bridge uses for its own address space
// manager, so they are the same ones the kernel hands out.
inline void fillDevInfo(drm_amdgpu_info_device &d)
{
   memset(&d, 0, sizeof(d));
   d.device_id = 0x7480;
   d.chip_rev = 0x00;
   d.external_rev = 0x10;                   // in the range of the Navi 33 (0x10 to 0x20)
   d.pci_rev = 0xcf;                       // the revision id this card reads in its PCI config space
   d.family = 145;                         // FAMILY_NV3 (AMDGPU_FAMILY_GC_11_0_0)
   d.num_shader_engines = 2;
   d.num_shader_arrays_per_engine = 2;
   d.gpu_counter_freq = 100000;            // kHz
   d.max_engine_clock = 2356000;           // kHz
   d.max_memory_clock = 1124000;           // kHz
   d.cu_active_number = 32;
   d.cu_ao_mask = 0;
   d.cu_bitmap[0][0] = 0xff;
   d.cu_bitmap[0][1] = 0xff;
   d.cu_bitmap[1][0] = 0xff;
   d.cu_bitmap[1][1] = 0xff;
   d.enabled_rb_pipes_mask = 0xff;
   d.num_rb_pipes = 8;
   d.num_hw_gfx_contexts = 8;
   d.pcie_gen = 3;
   d.ids_flags = 0x8;
   d.virtual_address_offset = 0x10000;
   d.virtual_address_max = 0x800000000000ull;
   d.virtual_address_alignment = 4096;
   d.pte_fragment_size = 2097152;
   d.gart_page_size = 4096;
   d.ce_ram_size = 0;
   d.vram_type = 9;                        // GDDR6
   d.vram_bit_width = 128;
   d.wave_front_size = 32;
   d.num_shader_visible_vgprs = 1024;
   d.num_cu_per_sh = 8;
   d.num_tcc_blocks = 8;
   d.gs_vgt_table_depth = 32;
   d.gs_prim_buffer_depth = 1792;
   d.max_gs_waves_per_vgt = 32;
   d.pcie_num_lanes = 8;
   d.high_va_offset = 0xffff800000000000ull;
   d.high_va_max = 0xffffffffffbfe000ull;
   d.min_engine_clock = 255000;
   d.min_memory_clock = 96000;
   d.tcp_cache_size = 32;
   d.num_sqc_per_wgp = 1;
   d.sqc_data_cache_size = 16;
   d.sqc_inst_cache_size = 32;
   d.gl1c_cache_size = 256;
   d.gl2c_cache_size = 2048;
   d.mall_size = 0;                        // the firmware of this card reports no MALL
   d.enabled_rb_pipes_mask_hi = 0;
}


// The IP version of this card: GC 11.0.2 (bits 23:16 major, 15:8 minor, 7:0 revision). Mesa reads the
// version of the graphics and of the compute IP from this field, so the version of the other card must
// never be answered for this one.
inline constexpr uint32_t kIpDiscoveryVersion = 0x000b0002;   // major 11 in bits 23:16, minor 0, revision 2

// The graphics and the compute IP of this card. The rings are the ones the kext can submit to.
inline void fillHwIpInfo(drm_amdgpu_info_hw_ip &ip, uint32_t rings)
{
   memset(&ip, 0, sizeof(ip));
   ip.hw_ip_version_major = 11;
   ip.hw_ip_version_minor = 0;
   ip.capabilities_flags = 0;
   ip.ib_start_alignment = 32;
   ip.ib_size_alignment = 32;
   ip.available_rings = rings;
   ip.ip_discovery_version = kIpDiscoveryVersion;
}

// The firmware versions Mesa asks for: the ME, the PFP and the MEC (plus VCN when the opt-in VCN 4.0.4
// unified queue is active, and SDMA when opt-in user SDMA 6.0.2 is active). Firmware not known here is
// refused rather than answered with Navi 32 values.
inline constexpr uint32_t kVcnIpDiscoveryVersion  = 0x00040004u; // VCN 4.0.4 (UVD_HWID 12 on RX 7600)
inline constexpr uint32_t kVcnFwVersion           = 0x09118037u; // Linux RX 7600 capture: DEC 9, ENC 1.24, rev 55
inline constexpr uint32_t kSdmaIpDiscoveryVersion = 0x00060002u; // SDMA 6.0.2 (Linux RX 7600 capture)
inline constexpr uint32_t kSdmaFwVersion          = 24u;         // Linux RX 7600 capture: 0x18
inline constexpr uint32_t kSdmaFwFeature          = 60u;         // Linux RX 7600 capture: 0x3c

inline bool firmwareVersion(uint32_t type, uint32_t &version, uint32_t &feature,
                            bool includeVcn = false, bool includeSdma = false)
{
   switch (type) {
   case AMDGPU_INFO_FW_GFX_ME: version = 2390; feature = 29; return true;
   case AMDGPU_INFO_FW_GFX_PFP: version = 2530; feature = 29; return true;
   case AMDGPU_INFO_FW_GFX_MEC: version = 2600; feature = 29; return true;
   case AMDGPU_INFO_FW_SDMA:
      if (!includeSdma) return false;
      version = kSdmaFwVersion;
      feature = kSdmaFwFeature;
      return true;
   case AMDGPU_INFO_FW_VCN:
      if (!includeVcn) return false;
      version = kVcnFwVersion;
      feature = 0;
      return true;
   default: return false;
   }
}

// SDMA 6.0.2 HW IP info matching the Linux RX 7600 capture (docs/logs/navi33/rx7600-frame121/amdgpu_info_raw.txt).
// Exposes ring 0 (available_rings = 1) when opt-in user SDMA is active.
inline void fillSdmaHwIpInfo(drm_amdgpu_info_hw_ip &ip, bool sdmaReady)
{
   memset(&ip, 0, sizeof(ip));
   ip.hw_ip_version_major = 6;
   ip.hw_ip_version_minor = 0;
   ip.capabilities_flags = 0;
   ip.ib_start_alignment = 256;
   ip.ib_size_alignment = 4;
   ip.available_rings = sdmaReady ? 1u : 0u;
   ip.ip_discovery_version = kSdmaIpDiscoveryVersion;
}

// VCN 4.0.4 HW IP info matching the Linux RX 7600 capture (docs/logs/navi33/rx7600-frame121/amdgpu_info_raw.txt).
// VCN 4.0 uses a single unified queue exposed on AMDGPU_HW_IP_VCN_ENC (available_rings = 1 when vcnReady).
inline bool fillVcnHwIpInfo(drm_amdgpu_info_hw_ip &ip, uint32_t ipType, bool vcnReady)
{
   if (ipType != AMDGPU_HW_IP_VCN_DEC && ipType != AMDGPU_HW_IP_VCN_ENC && ipType != AMDGPU_HW_IP_VCN_JPEG)
      return false;
   memset(&ip, 0, sizeof(ip));
   ip.hw_ip_version_major = 4;
   ip.hw_ip_version_minor = 0;
   ip.capabilities_flags = 0;
   ip.ib_start_alignment = 256;
   ip.ib_size_alignment = (ipType == AMDGPU_HW_IP_VCN_ENC) ? 4u : 64u;
   ip.available_rings = (vcnReady && ipType == AMDGPU_HW_IP_VCN_ENC) ? 1u : 0u;
   ip.ip_discovery_version = kVcnIpDiscoveryVersion;
   return true;
}

// The video capabilities Linux reports for Navi 33 (VCN 4.0.4, Linux v6.12 soc21.c
// vcn_4_0_0_video_codecs_{decode,encode}_array_vcn0; decode also cross-checked against
// docs/logs/navi33/rx7600-frame121/amdgpu_info_raw.txt query 0x21).
inline bool fillVcnVideoCaps(drm_amdgpu_info_video_caps &caps, uint32_t capType)
{
   memset(&caps, 0, sizeof(caps));
   if (capType == AMDGPU_INFO_VIDEO_CAPS_DECODE) {
      caps.codec_info[AMDGPU_INFO_VIDEO_CAPS_CODEC_IDX_MPEG4_AVC] = {1u, 4096u, 4096u, 0x01000000u, 52u, 0u};
      caps.codec_info[AMDGPU_INFO_VIDEO_CAPS_CODEC_IDX_HEVC]      = {1u, 8192u, 4352u, 0x02200000u, 186u, 0u};
      caps.codec_info[AMDGPU_INFO_VIDEO_CAPS_CODEC_IDX_JPEG]      = {1u, 16384u, 16384u, 0x10000000u, 0u, 0u};
      caps.codec_info[AMDGPU_INFO_VIDEO_CAPS_CODEC_IDX_VP9]       = {1u, 8192u, 4352u, 0x02200000u, 0u, 0u};
      caps.codec_info[AMDGPU_INFO_VIDEO_CAPS_CODEC_IDX_AV1]       = {1u, 8192u, 4352u, 0x02200000u, 0u, 0u};
      return true;
   }
   if (capType == AMDGPU_INFO_VIDEO_CAPS_ENCODE) {
      caps.codec_info[AMDGPU_INFO_VIDEO_CAPS_CODEC_IDX_MPEG4_AVC] = {1u, 4096u, 4096u, 0x01000000u, 0u, 0u};
      caps.codec_info[AMDGPU_INFO_VIDEO_CAPS_CODEC_IDX_HEVC]      = {1u, 8192u, 4352u, 0x02200000u, 0u, 0u};
      caps.codec_info[AMDGPU_INFO_VIDEO_CAPS_CODEC_IDX_AV1]       = {1u, 8192u, 4352u, 0x02200000u, 0u, 0u};
      return true;
   }
   return false;
}

// GB_ADDR_CONFIG, the register RADV reads for this card (the dword at the offset the DRM interface numbers
// it 0x263e). It counts the shader engines, the tile size and the GPUs of the chip.
inline constexpr uint32_t kGbAddrConfig = 0x343;

}   // namespace rn_navi33

#endif