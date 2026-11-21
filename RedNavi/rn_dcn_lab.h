#ifndef REDNAVI_RN_DCN_LAB_H
#define REDNAVI_RN_DCN_LAB_H
// SPDX-License-Identifier: BSD-3-Clause
// The laboratory switch of the display engine (checkpoint 0.0.118), the pure part: the limits of a batch, the
// validation of every operation before anything runs, the index of a register inside the BAR, and the window of
// the DMCUB mailbox in VRAM. No kernel includes; the probe kext and the host test share it.
#include <stdint.h>

#include "rn_uapi.h"

namespace rn_dcn_lab {

struct Limits {
    uint32_t segBase[3];      // [1] and [2]: dword base of DMU segment 1 and 2; [0] unused
    uint32_t barDwords;       // length of the register BAR in dwords
    uint64_t vramBytes;
    uint64_t mailboxStart;    // VRAM byte offset of the DMCUB mailbox window
    uint64_t mailboxBytes;    // 0: no window known, every VRAM_WRITE is refused
    bool anyVramWrite;        // lab level 2: VRAM_WRITE anywhere below vramBytes - 256
};

enum class Check : uint32_t { Ok, BadCount, BadOp, BadSegment, BadOffset, BadMask, BadDelay, BadTimeout, BadBudget, BadVram, BadField };

// One operation against the limits, without the batch budget. The first problem found is the answer.
inline Check checkOp(const rn_uc_dcn_lab_op &o, const Limits &l) {
    switch (o.op) {
    case RN_DCN_LAB_READ:
    case RN_DCN_LAB_WRITE:
    case RN_DCN_LAB_WAIT: {
        const uint32_t seg = o.reg >> 16, off = o.reg & 0xffff;
        if (seg != 1 && seg != 2) return Check::BadSegment;
        if (off >= 0x4000 || !l.segBase[seg] ||
            static_cast<uint64_t>(l.segBase[seg]) + off >= l.barDwords) return Check::BadOffset;
        if (o.hi) return Check::BadField;
        if (o.op == RN_DCN_LAB_READ) {
            if (o.value || o.mask || o.timeout_us) return Check::BadField;
        } else if (o.op == RN_DCN_LAB_WRITE) {
            if (!o.mask) return Check::BadMask;
            if (o.timeout_us) return Check::BadField;
        } else {
            if (!o.mask) return Check::BadMask;
            if (o.timeout_us < 1 || o.timeout_us > 500000) return Check::BadTimeout;
        }
        return Check::Ok;
    }
    case RN_DCN_LAB_DELAY:
        if (o.value > 100000) return Check::BadDelay;
        if (o.reg || o.mask || o.hi || o.timeout_us) return Check::BadField;
        return Check::Ok;
    case RN_DCN_LAB_RETIME:
        if (o.reg || o.value || o.mask || o.timeout_us || o.hi) return Check::BadField;
        return Check::Ok;
    case RN_DCN_LAB_VRAM_READ:
    case RN_DCN_LAB_VRAM_WRITE: {
        const uint64_t off = (static_cast<uint64_t>(o.hi) << 32) | o.reg;
        const uint64_t limit = l.vramBytes > 256 ? l.vramBytes - 256 : 0;   // the last 256 bytes of VRAM stay out of reach
        bool ok;
        if (o.op == RN_DCN_LAB_VRAM_READ) {
            ok = !(off & 3) && off <= limit && limit - off >= 4;
        } else if (l.anyVramWrite) {
            ok = !(off & 3) && off <= limit && limit - off >= 4;
        } else {
            ok = !(off & 3) && l.mailboxBytes >= 4 && off >= l.mailboxStart &&
                 off - l.mailboxStart <= l.mailboxBytes - 4;
        }
        if (!ok) return Check::BadVram;
        if (o.op == RN_DCN_LAB_VRAM_READ) { if (o.value || o.mask) return Check::BadField; }
        else if (o.mask) return Check::BadField;
        if (o.timeout_us) return Check::BadField;
        return Check::Ok;
    }
    default:
        return Check::BadOp;
    }
}

// Validates the whole batch before anything runs. On failure *bad is the index of the first offending op (0 for
// BadCount). The budget of waits and delays is 2000000 microseconds; the operation that takes the running sum
// above it is BadBudget.
inline Check validate(const rn_uc_dcn_lab_op *ops, unsigned n, const Limits &l, unsigned *bad) {
    if (bad) *bad = 0;
    if (!ops || n < 1 || n > RN_DCN_LAB_MAX) return Check::BadCount;
    uint64_t budget = 0;
    for (unsigned i = 0; i < n; i++) {
        const rn_uc_dcn_lab_op &o = ops[i];
        const Check c = checkOp(o, l);
        if (c != Check::Ok) { if (bad) *bad = i; return c; }
        budget += (o.op == RN_DCN_LAB_DELAY) ? o.value
               : (o.op == RN_DCN_LAB_WAIT)  ? o.timeout_us : 0;
        if (budget > 2000000) { if (bad) *bad = i; return Check::BadBudget; }
    }
    return Check::Ok;
}

// Dword index into the BAR of a register operand; false if segment/offset are out of range.
inline bool regIndex(const Limits &l, uint32_t reg, uint32_t *dword) {
    const uint32_t seg = reg >> 16, off = reg & 0xffff;
    if (seg != 1 && seg != 2) return false;
    if (off >= 0x4000 || !l.segBase[seg]) return false;
    const uint64_t idx = static_cast<uint64_t>(l.segBase[seg]) + off;
    if (idx >= l.barDwords) return false;
    *dword = static_cast<uint32_t>(idx);
    return true;
}

// The mailbox window (CW4) from the four DMCUB registers. top bit 31 is the enable; address fields are bits 28:0.
// The MC address of the window is (offsetHigh << 32) | offsetLow; the window must start at or above vramMcBase,
// and its size, ((top & 0x1fffffff) - (base & 0x1fffffff) + 1) & ~3, may not pass 1 MiB nor the end of VRAM.
inline bool mailboxWindow(uint32_t offsetLow, uint32_t offsetHigh, uint32_t base, uint32_t top,
                          uint64_t vramMcBase, uint64_t vramBytes, uint64_t *start, uint64_t *bytes) {
    if (!(top & 0x80000000u)) return false;
    const uint32_t hi = top & 0x1fffffffu, lo = base & 0x1fffffffu;
    if (hi <= lo) return false;
    const uint64_t n = (static_cast<uint64_t>(hi) - lo + 1) & ~3ull;
    if (!n || n > 0x100000) return false;
    const uint64_t mc = (static_cast<uint64_t>(offsetHigh) << 32) | offsetLow;
    if (mc < vramMcBase) return false;
    const uint64_t s = mc - vramMcBase;
    if (s >= vramBytes || n > vramBytes - s) return false;
    if (start) *start = s;
    if (bytes) *bytes = n;
    return true;
}

} // namespace rn_dcn_lab

#endif
