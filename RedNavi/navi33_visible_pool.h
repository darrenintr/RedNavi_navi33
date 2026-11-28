// SPDX-License-Identifier: BSD-3-Clause
#ifndef REDNAVI_NAVI33_VISIBLE_POOL_H
#define REDNAVI_NAVI33_VISIBLE_POOL_H
//
// The pool of CPU-visible VRAM of the Navi 33 (checkpoint 0.0.95).
//
// Host-only: it computes the ranges. It never touches a register, never
// writes a page of VRAM and never hands out a buffer.
//
// The CPU reaches the first 256 MiB of the VRAM through BAR0, and the
// driver owns four ranges of that window. All four are measured in the
// boot:
//
//   - the boot console: the first thing BAR0 shows is the console of the
//     card, so it sits at the start of the window and is as large as the
//     mode of the card needs;
//   - the TMR of the GPU: the region the firmware uses as its scratch
//     memory, carved by the driver out of the window;
//   - the tables of the driver: the pool of the trees of the user VMIDs,
//     the table of the GART and the two probe pages, at the end of the
//     window;
//   - the hardware cursor image: 64 KB at kRNCursorVramOff, which the
//     display engine reads directly (RedNaviFB feeds it through the
//     probe's platform functions). It is an owner only when the boot
//     measured it (cursorBytes != 0); the cursor pages must never be
//     handed out as a buffer.
//   - the SMU driver/tool DRAM tables: 256 KB at 0x0C300000 (128 KB driver
//     table + 128 KB tools table), which PMFW reads and writes over DMA.
//     It is an owner whenever smuTableBytes != 0 so visible VRAM buffers
//     never collide with SMU table transfers.
//
// What is left between them is what this pool hands out, the way Linux
// hands out the part of the VRAM the CPU may map (amdgpu_bo with
// AMDGPU_GEM_DOMAIN_VRAM and CPU access). Without it the memory type of
// the bridge that is device local and host visible has nothing in it, and
// every buffer of a program ends up in host memory.
//
// The plan refuses when an owner of the window was not measured: the
// window is handed out only when the whole of it is accounted for. A
// range that is not on a page boundary takes the pages it touches, so a
// console that ends in the middle of a page keeps that page.
#include <stdint.h>

namespace rn_navi33 { namespace visible_pool {

constexpr uint64_t kPage = 4096ull;
constexpr uint32_t kMaxRanges = 6u;   // five owners leave at most six gaps

enum class Error : uint8_t {
    Ok = 0,
    Disabled,        // the boot did not ask for the pool
    BadGeometry,     // the window the CPU reaches is not usable
    OwnerUnknown,    // an owner of the window was not measured
    NoFreeRange,     // nothing is left in the window
};

struct Input {
    bool requested = false;
    uint64_t cpuVisibleBytes = 0;   // the window the CPU reaches (BAR0)
    uint64_t consoleOffset = 0;     // the boot console
    uint64_t consoleBytes = 0;
    uint64_t tmrOffset = 0;         // the TMR of the GPU
    uint64_t tmrBytes = 0;
    uint64_t ledgerOffset = 0;      // the tables of the driver
    uint64_t ledgerBytes = 0;
    uint64_t cursorOffset = 0;      // the hardware cursor image (optional: cursorBytes == 0 means it is not an owner)
    uint64_t cursorBytes = 0;
    uint64_t smuTableOffset = 0;    // SMU driver/tool DRAM tables (optional: smuTableBytes == 0 means it is not an owner)
    uint64_t smuTableBytes = 0;
};

struct Range {
    uint64_t offset = 0;
    uint64_t bytes = 0;
};

struct Report {
    Error error = Error::Disabled;
    Range range[kMaxRanges];
    uint32_t count = 0;
    uint64_t bytes = 0;
    bool mayHandOut = false;
};

constexpr uint64_t alignDown(uint64_t v) { return v & ~(kPage - 1u); }
constexpr uint64_t alignUp(uint64_t v) { return (v + kPage - 1u) & ~(kPage - 1u); }
constexpr bool pageAligned(uint64_t v) { return (v & (kPage - 1u)) == 0u; }
constexpr bool validRange(uint64_t off, uint64_t bytes, uint64_t limit) {
    return bytes && off <= limit && bytes <= limit - off;
}
constexpr bool overlaps(const Range &a, const Range &b) {
    return a.bytes && b.bytes && a.offset < b.offset + b.bytes &&
           b.offset < a.offset + a.bytes;
}

inline Report inspect(const Input &in) {
    Report r{};
    if (!in.requested) return r;
    if (!in.cpuVisibleBytes || !pageAligned(in.cpuVisibleBytes)) {
        r.error = Error::BadGeometry;
        return r;
    }
    // Every owner of the window has to be known: the window is handed out
    // only when the whole of it is accounted for.
    if (!in.consoleBytes || !in.tmrBytes || !in.ledgerBytes) {
        r.error = Error::OwnerUnknown;
        return r;
    }
    const uint64_t limit = in.cpuVisibleBytes;
    uint64_t ownStart[5] = {alignDown(in.consoleOffset), alignDown(in.tmrOffset),
                            alignDown(in.ledgerOffset), alignDown(in.cursorOffset),
                            alignDown(in.smuTableOffset)};
    uint64_t ownEnd[5] = {alignUp(in.consoleOffset + in.consoleBytes),
                          alignUp(in.tmrOffset + in.tmrBytes),
                          alignUp(in.ledgerOffset + in.ledgerBytes),
                          alignUp(in.cursorOffset + in.cursorBytes),
                          alignUp(in.smuTableOffset + in.smuTableBytes)};
    Range own[5];
    const uint64_t ownLen[5] = {in.consoleBytes, in.tmrBytes, in.ledgerBytes,
                                in.cursorBytes, in.smuTableBytes};
    // The owners that are outside the window are not owners of it, and the
    // ones that reach past its end are cut there. An owner of zero bytes
    // (the cursor or SMU table window when omitted) is not an owner at all.
    uint32_t n = 0;
    for (uint32_t i = 0; i < 5u; i++) {
        if (!ownLen[i]) continue;                        // empty
        if (ownEnd[i] <= ownStart[i]) continue;          // empty
        if (ownStart[i] >= limit) continue;
        if (ownEnd[i] > limit) ownEnd[i] = limit;
        own[n++] = {ownStart[i], ownEnd[i] - ownStart[i]};
    }
    // The owners are sorted by their offset, so that the gaps between them
    // can be walked in one go.
    for (uint32_t i = 1; i < n; i++) {
        const Range key = own[i];
        uint32_t j = i;
        while (j > 0 && own[j - 1].offset > key.offset) {
            own[j] = own[j - 1];
            j--;
        }
        own[j] = key;
    }
    uint64_t cursor = 0;
    for (uint32_t i = 0; i < n; i++) {
        if (own[i].offset > cursor) {
            if (r.count < kMaxRanges) {
                r.range[r.count].offset = cursor;
                r.range[r.count].bytes = own[i].offset - cursor;
                r.count++;
            }
            r.bytes += own[i].offset - cursor;
        }
        if (own[i].offset + own[i].bytes > cursor) cursor = own[i].offset + own[i].bytes;
    }
    if (cursor < limit) {
        if (r.count < kMaxRanges) {
            r.range[r.count].offset = cursor;
            r.range[r.count].bytes = limit - cursor;
            r.count++;
        }
        r.bytes += limit - cursor;
    }
    if (!r.bytes || !r.count) {
        r.error = Error::NoFreeRange;
        return r;
    }
    r.error = Error::Ok;
    r.mayHandOut = true;
    return r;
}

}} // namespace rn_navi33::visible_pool
#endif
