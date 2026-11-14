// SPDX-License-Identifier: BSD-3-Clause
#include "navi33_dev_info.h"

#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstring>

// How Mesa identifies a gfx11 card: the family has to be the one of the RDNA 3
// chips (src/amd/common/ac_gpu_info.c, the FAMILY_NV3 case of identify_chip)
// and the chip is then picked from the external revision, whose ranges are in
// src/amd/addrlib/src/amdgpu_asic_addr.h.
static const uint32_t kFamilyNv3 = 145;
static const uint32_t kNavi31Lo = 0x01, kNavi31Hi = 0x10;
static const uint32_t kNavi33Lo = 0x10, kNavi33Hi = 0x20;
static const uint32_t kNavi32Lo = 0x20, kNavi32Hi = 0xFF;

int main() {
    drm_amdgpu_info_device d;
    rn_navi33::fillDevInfo(d);

    // The card itself.
    assert(d.device_id == 0x7480);
    assert(d.pci_rev == 0xcf);
    assert(std::strcmp(rn_navi33::cardName(), "AMD Radeon RX 7600") == 0);

    // Mesa refuses a card whose family it does not know, and picks the chip
    // from the external revision: this card is the Navi 33 and not the 7800 XT.
    assert(d.family == kFamilyNv3);
    assert(d.external_rev >= kNavi33Lo && d.external_rev < kNavi33Hi);
    assert(!(d.external_rev >= kNavi32Lo && d.external_rev < kNavi32Hi));
    assert(!(d.external_rev >= kNavi31Lo && d.external_rev < kNavi31Hi));

    // The compute units: two shader engines of two shader arrays of eight.
    assert(d.num_shader_engines == 2);
    assert(d.num_shader_arrays_per_engine == 2);
    assert(d.num_cu_per_sh == 8);
    assert(d.cu_active_number == 32);
    assert(d.cu_bitmap[0][0] == 0xff && d.cu_bitmap[0][1] == 0xff);
    assert(d.cu_bitmap[1][0] == 0xff && d.cu_bitmap[1][1] == 0xff);
    assert(d.cu_bitmap[2][0] == 0 && d.cu_bitmap[3][3] == 0);

    // The address space: 47 bits, the range the bridge hands out.
    assert(d.virtual_address_offset == 0x10000);
    assert(d.virtual_address_max == (1ull << 47));
    assert(d.virtual_address_alignment == 4096);
    assert(d.pte_fragment_size == 2097152);
    assert(d.gart_page_size == 4096);

    // The render backends and the wave size of this chip.
    assert(d.enabled_rb_pipes_mask == 0xff);
    assert(d.num_rb_pipes == 8);
    assert(d.wave_front_size == 32);
    assert(d.num_shader_visible_vgprs == 1024);

    // The caches: this card has no MALL, and Mesa works around that.
    assert(d.mall_size == 0);
    assert(d.num_tcc_blocks == 8);

    // The IP version Mesa reads the graphics and the compute IP from: GC 11.0.2.
    drm_amdgpu_info_hw_ip ip;
    rn_navi33::fillHwIpInfo(ip, 1);
    assert(ip.hw_ip_version_major == 11);
    assert(ip.hw_ip_version_minor == 0);
    assert(ip.ip_discovery_version == 0x000b0002);
    assert(((ip.ip_discovery_version >> 16) & 0xff) == 11);
    assert(((ip.ip_discovery_version >> 8) & 0xff) == 0);
    assert((ip.ip_discovery_version & 0xff) == 2);
    assert(ip.ib_start_alignment == 32);
    assert(ip.ib_size_alignment == 32);
    assert(ip.available_rings == 1);

    // The firmware versions Mesa asks for: the ME, the PFP and the MEC. A firmware this card does not
    // have is refused, not answered with the numbers of the other card.
    uint32_t version = 0, feature = 0;
    assert(rn_navi33::firmwareVersion(AMDGPU_INFO_FW_GFX_ME, version, feature) && version == 2390 && feature == 29);
    assert(rn_navi33::firmwareVersion(AMDGPU_INFO_FW_GFX_PFP, version, feature) && version == 2530 && feature == 29);
    assert(rn_navi33::firmwareVersion(AMDGPU_INFO_FW_GFX_MEC, version, feature) && version == 2600 && feature == 29);
    assert(!rn_navi33::firmwareVersion(AMDGPU_INFO_FW_SMC, version, feature));

    // The register RADV reads for this card.
    assert(rn_navi33::kGbAddrConfig == 0x343);

    std::printf("navi33_dev_info: ok\n");
    return 0;
}
