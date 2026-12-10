#ifndef REDNAVI_NAVI33_VRAM_POOL_H
#define REDNAVI_NAVI33_VRAM_POOL_H
// SPDX-License-Identifier: BSD-3-Clause
//
// The pool of local VRAM the Navi 33 hands out (checkpoint 0.0.91).
//
// Host-only: it computes the range. It never touches a register, never
// writes a page of VRAM and never hands out a buffer.
//
// The shape is the one Linux gives the VRAM of a card:
//   - the CPU reaches a window of the VRAM through the PCI aperture. On
//     this card FB_OFFSET is 0, so the window is the first 256 MiB of the
//     VRAM;
//   - the rest of the VRAM is device-local: the GPU reaches it, the CPU
//     does not. Linux hands it out as one heap (amdgpu_bo with
//     AMDGPU_GEM_DOMAIN_VRAM), and the bridge needs that heap to be larger
//     than a gibibyte before it builds a device;
//   - the IP discovery table sits 64 KiB below the end of the VRAM
//     (amdgpu_discovery.c: adev->discovery.offset = (vram_size << 20) -
//     DISCOVERY_TMR_OFFSET) and belongs to no client.
//
// The pool of this card is therefore the range above the window the CPU
// reaches and below the table of the discovery. Nothing else is in it: the
// boot console, the images of the firmware, the table of the GART and the
// trees of the user VMIDs all live in the window the CPU reaches, which
// this pool does not touch.

#include <stdint.h>

namespace rn_navi33 { namespace vram_pool {

constexpr uint64_t kPage = 4096ull;
// Standard 256 MiB low CPU-visible system aperture used for boot console,
// firmware, visPool, user VMID page-table trees, and the VMID0 GART table.
// When PCIe Resizable BAR exposes all of VRAM (e.g. 8 GiB BAR0), cap the
// system-visible reservation window here (unless the boot console extends
// further) so GART/VM reservations stay inside [0, 256 MiB) away from IP
// discovery and the device-local VRAM pool still gets [window, discovery).
constexpr uint64_t kDefaultSystemVisibleWindow = 256ull << 20;
constexpr uint64_t kSystemVisibleAlign = 2ull << 20;
constexpr uint64_t kSystemVisibleHeadroom = 32ull << 20;

inline uint64_t systemVisibleAperture(uint64_t cpuVisibleBytes,
                                      uint64_t discoveryOffset,
                                      uint64_t consoleEnd = 0) {
    if (cpuVisibleBytes <= kDefaultSystemVisibleWindow)
        return cpuVisibleBytes;
    uint64_t cap = kDefaultSystemVisibleWindow;
    if (consoleEnd > 0 && consoleEnd <= UINT64_MAX - kSystemVisibleHeadroom - kSystemVisibleAlign) {
        const uint64_t need =
            (consoleEnd + kSystemVisibleHeadroom + kSystemVisibleAlign - 1ull) &
            ~(kSystemVisibleAlign - 1ull);
        if (need > cap) cap = need;
    }
    if (cap > cpuVisibleBytes) cap = cpuVisibleBytes;
    if (discoveryOffset > kSystemVisibleAlign) {
        const uint64_t maxBeforeDiscovery =
            (discoveryOffset - 1ull) & ~(kSystemVisibleAlign - 1ull);
        if (cap > maxBeforeDiscovery) cap = maxBeforeDiscovery;
    }
    return cap;
}

enum class Error : uint8_t {
    Ok = 0,
    Disabled,        // the boot did not ask for the pool
    BadGeometry,     // the card did not report a usable window
    NoDeviceLocalRange,  // nothing is left between the window and the table
};

struct Input {
    bool requested = false;       // the boot asked for the pool
    bool geometryVerified = false;
    uint64_t usableVramBytes = 0; // the conservative span the card reports
    uint64_t cpuVisibleBytes = 0; // the window the CPU reaches
    uint64_t discoveryOffset = 0; // the IP discovery table
};

struct Report {
    Error error = Error::Disabled;
    uint64_t base = 0;   // the first byte of the pool
    uint64_t bytes = 0;  // its size
    uint64_t pages = 0;
    bool mayHandOut = false;
};

constexpr bool aligned(uint64_t v) { return (v & (kPage - 1u)) == 0u; }

inline Report inspect(const Input &in) {
    Report r{};
    if (!in.requested) return r;
    if (!in.geometryVerified || !in.usableVramBytes || !in.cpuVisibleBytes ||
        in.cpuVisibleBytes > in.usableVramBytes || !in.discoveryOffset ||
        !aligned(in.cpuVisibleBytes) || !aligned(in.discoveryOffset)) {
        r.error = Error::BadGeometry;
        return r;
    }
    // The pool starts above the window the CPU reaches: the CPU writes
    // there (the boot console lives in it) and the pool is for the GPU.
    const uint64_t base = in.cpuVisibleBytes;
    // The pool ends at the table of the discovery, which is not ours, and
    // never above the span the card reports as usable.
    const uint64_t end = in.discoveryOffset < in.usableVramBytes ?
        in.discoveryOffset : in.usableVramBytes;
    if (end <= base) {
        r.error = Error::NoDeviceLocalRange;
        return r;
    }
    r.base = base;
    r.bytes = end - base;
    r.pages = r.bytes / kPage;
    if (!r.pages) {
        r.error = Error::NoDeviceLocalRange;
        return r;
    }
    r.error = Error::Ok;
    r.mayHandOut = true;
    return r;
}

}} // namespace rn_navi33::vram_pool
#endif