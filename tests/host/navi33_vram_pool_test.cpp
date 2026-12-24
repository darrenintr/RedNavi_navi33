// SPDX-License-Identifier: BSD-3-Clause
// The pool of local VRAM the Navi 33 hands out, without a GPU: the range
// between the window the CPU reaches and the table of the discovery.
#include "navi33_vram_pool.h"
#include "rn_vram_pool.h"

#include <cassert>
#include <cstdint>
#include <cstdio>
#include <memory>

using namespace rn_navi33::vram_pool;

namespace {

// What this card reports: 8176 MiB of VRAM it calls usable, a window of
// 256 MiB the CPU reaches, and the table of the discovery 64 KiB below the
// end of that span.
constexpr uint64_t kUsable = 8176ull << 20;              // 0x1FF000000
constexpr uint64_t kVisible = 256ull << 20;              // 0x10000000
constexpr uint64_t kDiscovery = kUsable - (64ull << 10); // 0x1FEFF0000
constexpr uint64_t kGuardedEnd = kUsable - kDefaultTopReserveBytes; // 0x1F7000000 (8048 MiB)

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

    // The pool of this card: above the window the CPU reaches, and below the
    // default 128 MiB top-of-VRAM firmware guard band (covering discovery at
    // 0x1FEFF0000, live DMCUB region4 at 0x1FEC00000, and PSP TMR at 0x1FC000000).
    {
        const Report r = inspect(input());
        assert(r.error == Error::Ok);
        assert(r.mayHandOut);
        assert(r.base == kVisible);
        assert(r.bytes == kGuardedEnd - kVisible);
        assert(r.bytes == 0x1E7000000ull);        // 7792 MiB
        assert(r.pages == r.bytes / 4096ull);
        assert(r.pages == 1994752ull);
        // It is more than the gibibyte the bridge needs before it builds a
        // device (ac_drm_query_heap_info).
        assert(r.bytes > (1ull << 30));
        // The pool is page aligned, outside the window the CPU reaches, and
        // strictly below PSP TMR, DMCUB region4, and IP discovery.
        assert((r.base % 4096ull) == 0);
        assert(r.base >= kVisible);
        assert(r.base + r.bytes <= 0x1FC000000ull);
        assert(r.base + r.bytes <= 0x1FEC00000ull);
        assert(r.base + r.bytes <= kDiscovery);
    }

    // Opting out of the guard band reproduces the raw discovery ceiling.
    {
        Input in = input();
        in.topReserveBytes = 0;
        const Report r = inspect(in);
        assert(r.error == Error::Ok && r.mayHandOut);
        assert(r.bytes == kDiscovery - kVisible);
        assert(r.bytes == 0x1EEFF0000ull);
        assert(r.pages == 2027504ull);
    }

    // Dynamic top-of-VRAM owner floor (e.g. live DMCUB window or PSP TMR):
    // clamps down (2 MiB aligned) when lower than the default guard band, and
    // never weakens the guard band when higher.
    {
        Input hiFloor = input();
        hiFloor.reservedTopOffset = 0x1FDC00000ull; // e.g. DMUB region4 - 16 MiB
        const Report hr = inspect(hiFloor);
        assert(hr.error == Error::Ok && hr.base + hr.bytes == kGuardedEnd);

        Input loFloor = input();
        loFloor.reservedTopOffset = 0x1F5100000ull; // unaligned, below 0x1F7000000
        const Report lr = inspect(loFloor);
        assert(lr.error == Error::Ok && lr.base + lr.bytes == 0x1F5000000ull);

        Input badFloor = input();
        badFloor.reservedTopOffset = kVisible;
        assert(inspect(badFloor).error == Error::NoDeviceLocalRange);

        Input hugeReserve = input();
        hugeReserve.topReserveBytes = kUsable;
        assert(inspect(hugeReserve).error == Error::NoDeviceLocalRange);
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

    // Resizable BAR (ReBAR): when BIOS exposes all 8 GiB through BAR0,
    // systemVisibleAperture caps the system/reservation window to 256 MiB
    // (or above a high boot console) so GART/VM reservations stay strictly
    // below IP discovery and the device-local VRAM pool still gets ~7.73 GiB.
    {
        // Standard 256 MiB BAR0 is returned untouched.
        assert(systemVisibleAperture(kVisible, kDiscovery, 16ull << 20) == kVisible);
        assert(systemVisibleAperture(128ull << 20, kDiscovery, 16ull << 20) == (128ull << 20));

        // Full 8 GiB ReBAR (cpuVisibleBytes == usableVramBytes == 8176 MiB).
        const uint64_t rebarSysVis = systemVisibleAperture(kUsable, kDiscovery, 16ull << 20);
        assert(rebarSysVis == kDefaultSystemVisibleWindow);
        Input in = input();
        in.cpuVisibleBytes = rebarSysVis;
        const Report r = inspect(in);
        assert(r.error == Error::Ok && r.mayHandOut);
        assert(r.base == kDefaultSystemVisibleWindow);
        assert(r.bytes == kGuardedEnd - kDefaultSystemVisibleWindow);
        assert(r.bytes > (1ull << 30));

        // Partial 512 MiB ReBAR also caps to 256 MiB when console sits low.
        assert(systemVisibleAperture(512ull << 20, kDiscovery, 32ull << 20) == kDefaultSystemVisibleWindow);

        // High boot console under full ReBAR expands the system window to leave
        // 32 MiB headroom (2 MiB aligned), still staying strictly below discovery.
        const uint64_t highConsoleVis = systemVisibleAperture(kUsable, kDiscovery, 300ull << 20);
        assert(highConsoleVis == (332ull << 20));
        assert(highConsoleVis < kDiscovery);
        Input hiIn = input();
        hiIn.cpuVisibleBytes = highConsoleVis;
        const Report hr = inspect(hiIn);
        assert(hr.error == Error::Ok && hr.base == (332ull << 20));
        assert(hr.base + hr.bytes == kGuardedEnd);
    }

    // Range allocator (rn_vram_pool::Pool) overflow safety under kMax fragmentation:
    // freePages must strictly match the sum of tracked segments, and releasing a large
    // unmergeable run must evict the smallest tracked hole rather than dropping the large run.
    {
        auto pool = std::make_unique<rn_vram_pool::Pool>();
        constexpr uint64_t kPage = 4096ull;
        // Allocate enough space for kMax alternating 1-page free holes + 1-page pinned spacers
        // plus one large 64-page block at the end.
        constexpr uint64_t kTotalPages = static_cast<uint64_t>(rn_vram_pool::Pool::kMax) * 2ull + 128ull;
        pool->init(kPage, kTotalPages * kPage);
        assert(pool->n == 1u && pool->freePages == kTotalPages);

        // Drain the entire pool in 1-page chunks up to 2*kMax + 64 pages, leaving 0 free segments.
        uint64_t off = 0;
        uint64_t holeOffs[rn_vram_pool::Pool::kMax];
        for (uint32_t i = 0; i < rn_vram_pool::Pool::kMax; i++) {
            assert(pool->alloc(kPage, &holeOffs[i]));
            assert(pool->alloc(kPage, &off)); // spacer stays allocated
        }
        uint64_t bigOff = 0;
        assert(pool->alloc(64ull * kPage, &bigOff));
        uint64_t smallExtra = 0;
        assert(pool->alloc(kPage, &smallExtra));
        // Consume remainder so the segment table is completely empty.
        uint64_t tailOff = 0;
        assert(pool->alloc(pool->freePages * kPage, &tailOff));
        assert(pool->n == 0u && pool->freePages == 0u);

        // Release all kMax non-adjacent 1-page holes to saturate seg[kMax].
        for (uint32_t i = 0; i < rn_vram_pool::Pool::kMax; i++) {
            pool->release(holeOffs[i], kPage);
        }
        assert(pool->n == rn_vram_pool::Pool::kMax);
        assert(pool->freePages == rn_vram_pool::Pool::kMax);
        assert(pool->droppedPages == 0u && pool->droppedRanges == 0u);

        // Releasing another 1-page unmergeable hole drops it without inflating freePages.
        pool->release(smallExtra, kPage);
        assert(pool->n == rn_vram_pool::Pool::kMax);
        assert(pool->freePages == rn_vram_pool::Pool::kMax);
        assert(pool->droppedPages == 1u && pool->droppedRanges == 1u);

        // Releasing a 64-page unmergeable block evicts one 1-page hole so the 64-page
        // run is preserved and allocatable!
        pool->release(bigOff, 64ull * kPage);
        assert(pool->n == rn_vram_pool::Pool::kMax);
        assert(pool->droppedPages == 2u && pool->droppedRanges == 2u);
        uint64_t sumPages = 0;
        for (uint32_t i = 0; i < pool->n; i++) {
            sumPages += pool->seg[i].pages;
            if (i > 0) assert(pool->seg[i - 1].first + pool->seg[i - 1].pages < pool->seg[i].first);
        }
        assert(sumPages == pool->freePages);
        assert(pool->largestPages() == 64ull);
        uint64_t reAlloc = 0;
        assert(pool->alloc(64ull * kPage, &reAlloc) && reAlloc == bigOff);
    }

    // Dual-ended segregated allocation: bottom-up best-fit slabs + top-down
    // transient shared-surface churn keep a huge contiguous middle free run.
    {
        auto pool = std::make_unique<rn_vram_pool::Pool>();
        constexpr uint64_t kMiB = 1ull << 20;
        constexpr uint64_t k2MiBPages = 512ull;
        constexpr uint64_t k64KiBPages = 16ull;
        pool->init(256ull * kMiB, 1024ull * kMiB);

        uint64_t slab1 = 0, slab2 = 0;
        assert(pool->allocAligned(64ull * kMiB, k2MiBPages, &slab1));
        assert(pool->allocAligned(64ull * kMiB, k2MiBPages, &slab2));
        assert(slab1 == 256ull * kMiB && slab2 == 320ull * kMiB);

        uint64_t surf[16]{};
        for (uint32_t i = 0; i < 16u; i++) {
            assert(pool->allocTopDown(4ull * kMiB, k64KiBPages, &surf[i]));
            assert((surf[i] & ((64ull << 10) - 1ull)) == 0);
            assert(surf[i] >= 1216ull * kMiB);
        }
        // Punch holes in the top-down shared-surface region.
        for (uint32_t i = 0; i < 16u; i += 2u) {
            pool->release(surf[i], 4ull * kMiB);
        }
        // The entire 832 MiB middle remains contiguous!
        assert(pool->largestPages() * 4096ull == 832ull * kMiB);
        // Best-fit aligned 4 MiB allocation picks one of the top holes instead of
        // slicing the giant middle run.
        uint64_t fit = 0;
        assert(pool->allocAligned(4ull * kMiB, k64KiBPages, &fit));
        assert(fit >= 1216ull * kMiB);
        assert(pool->largestPages() * 4096ull == 832ull * kMiB);
    }

    printf("navi33 vram pool: ok\n");
    return 0;
}