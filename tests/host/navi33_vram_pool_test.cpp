// SPDX-License-Identifier: BSD-3-Clause
// The pool of local VRAM the Navi 33 hands out, without a GPU: the range
// between the window the CPU reaches and the table of the discovery.
#include "navi33_vram_pool.h"

#include <cassert>
#include <cstdint>
#include <cstdio>

using namespace rn_navi33::vram_pool;

namespace {

// What this card reports: 8176 MiB of VRAM it calls usable, a window of
// 256 MiB the CPU reaches, and the table of the discovery 64 KiB below the
// end of that span.
constexpr uint64_t kUsable = 8176ull << 20;              // 0x1FF000000
constexpr uint64_t kVisible = 256ull << 20;              // 0x10000000
constexpr uint64_t kDiscovery = kUsable - (64ull << 10); // 0x1FEFF0000

Input input() {
    Input in{};
    in.requested = true;
    in.geometryVerified = true;
    in.usableVramBytes = kUsable;
    in.cpuVisibleBytes = kVisible;
    in.discoveryOffset = kDiscovery;
    return in;
}

} // namespace

int main() {
    // Without the boot argument there is no pool at all.
    {
        Input in = input();
        in.requested = false;
        const Report r = inspect(in);
        assert(r.error == Error::Disabled);
        assert(!r.mayHandOut);
        assert(r.base == 0 && r.bytes == 0 && r.pages == 0);
    }

    // The pool of this card: above the window the CPU reaches, below the
    // table of the discovery.
    {
        const Report r = inspect(input());
        assert(r.error == Error::Ok);
        assert(r.mayHandOut);
        assert(r.base == kVisible);
        assert(r.bytes == kDiscovery - kVisible);
        assert(r.bytes == 0x1EEFF0000ull);        // 7919 MiB and 960 KiB
        assert(r.pages == r.bytes / 4096ull);
        assert(r.pages == 2027504ull);
        // It is more than the gibibyte the bridge needs before it builds a
        // device (ac_drm_query_heap_info).
        assert(r.bytes > (1ull << 30));
        // The pool is page aligned and outside the window the CPU reaches.
        assert((r.base % 4096ull) == 0);
        assert(r.base >= kVisible);
        assert(r.base + r.bytes <= kDiscovery);
    }

    // A card whose geometry was not verified hands out nothing.
    {
        Input in = input();
        in.geometryVerified = false;
        assert(inspect(in).error == Error::BadGeometry);
    }
    {
        Input in = input();
        in.usableVramBytes = 0;
        assert(inspect(in).error == Error::BadGeometry);
    }
    {
        Input in = input();
        in.cpuVisibleBytes = 0;
        assert(inspect(in).error == Error::BadGeometry);
    }
    {
        Input in = input();
        in.discoveryOffset = 0;
        assert(inspect(in).error == Error::BadGeometry);
    }
    {
        // The window the CPU reaches cannot be larger than the VRAM.
        Input in = input();
        in.cpuVisibleBytes = kUsable + 4096ull;
        assert(inspect(in).error == Error::BadGeometry);
    }
    {
        // A window that is not page aligned is not a window.
        Input in = input();
        in.cpuVisibleBytes += 4ull;
        assert(inspect(in).error == Error::BadGeometry);
    }

    // A card whose table of the discovery sits inside the window the CPU
    // reaches has no device-local range at all.
    {
        Input in = input();
        in.discoveryOffset = kVisible - (64ull << 10);
        const Report r = inspect(in);
        assert(r.error == Error::NoDeviceLocalRange);
        assert(!r.mayHandOut);
    }
    {
        Input in = input();
        in.discoveryOffset = kVisible;
        assert(inspect(in).error == Error::NoDeviceLocalRange);
    }

    printf("navi33 vram pool: ok\n");
    return 0;
}