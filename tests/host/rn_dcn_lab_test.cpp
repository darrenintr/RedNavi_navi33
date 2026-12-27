// The validation of the display-engine laboratory batch (checkpoint 0.0.118): every operation is checked against
// the limits before anything runs, the first bad operation is reported, the register index lands inside the BAR,
// and the DMCUB mailbox window is derived from its four registers only when it is whole and inside VRAM.

// rn_drm_uapi.h (reached through rn_uapi.h) declares anonymous unions that -pedantic rejects; it is the shared
// user-interface header and is compiled by the kernel too, so the test looks past that one warning.
#if defined(__clang__)
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wnested-anon-types"
#endif
#include "rn_dcn_lab.h"
#if defined(__clang__)
#pragma clang diagnostic pop
#endif

#include <cstdint>
#include <cstdio>

static int failures = 0;

static void check(bool ok, const char *what) {
    if (!ok) {
        std::printf("FAIL %s\n", what);
        failures++;
    }
}

static rn_uc_dcn_lab_op op(uint32_t o, uint32_t reg, uint32_t value, uint32_t mask,
                           uint32_t timeout, uint32_t hi) {
    rn_uc_dcn_lab_op r {};
    r.op = o; r.reg = reg; r.value = value; r.mask = mask; r.timeout_us = timeout; r.hi = hi;
    return r;
}

static rn_dcn_lab::Limits limits() {
    rn_dcn_lab::Limits l {};
    l.segBase[1] = 0x100;
    l.segBase[2] = 0x200;
    l.barDwords = 0x10000;
    l.vramBytes = 0x100000;
    l.mailboxStart = 0x8000;
    l.mailboxBytes = 0x1000;
    l.anyVramWrite = false;
    return l;
}

static rn_dcn_lab::Check one(const rn_uc_dcn_lab_op &o, const rn_dcn_lab::Limits &l, unsigned *bad) {
    rn_uc_dcn_lab_op a[1] = {o};
    return rn_dcn_lab::validate(a, 1, l, bad);
}

int main() {
    const rn_dcn_lab::Limits l = limits();
    unsigned bad = 0;

    {   // the count of the batch
        rn_uc_dcn_lab_op a[1] = {op(RN_DCN_LAB_READ, (1u << 16) | 0x10, 0, 0, 0, 0)};
        check(rn_dcn_lab::validate(a, 0, l, &bad) == rn_dcn_lab::Check::BadCount && bad == 0, "zero operations is BadCount");
        rn_uc_dcn_lab_op big[RN_DCN_LAB_MAX + 1];
        for (unsigned i = 0; i <= RN_DCN_LAB_MAX; i++) big[i] = a[0];
        check(rn_dcn_lab::validate(big, RN_DCN_LAB_MAX + 1, l, &bad) == rn_dcn_lab::Check::BadCount && bad == 0,
              "more than the maximum is BadCount");
    }

    {   // an unknown operation
        check(one(op(7, 0, 0, 0, 0, 0), l, &bad) == rn_dcn_lab::Check::BadOp && bad == 0, "operation 7 is BadOp");
    }

    {   // the segment of a register operand is 1 or 2
        check(one(op(RN_DCN_LAB_READ, (0u << 16) | 0x10, 0, 0, 0, 0), l, &bad) == rn_dcn_lab::Check::BadSegment,
              "segment 0 is BadSegment");
        check(one(op(RN_DCN_LAB_READ, (3u << 16) | 0x10, 0, 0, 0, 0), l, &bad) == rn_dcn_lab::Check::BadSegment,
              "segment 3 is BadSegment");
    }

    {   // the offset of a register operand
        check(one(op(RN_DCN_LAB_READ, (1u << 16) | 0x4000, 0, 0, 0, 0), l, &bad) == rn_dcn_lab::Check::BadOffset,
              "offset 0x4000 is BadOffset");
        rn_dcn_lab::Limits edge = l;
        edge.segBase[1] = edge.barDwords - 0x10;                    // base + 0x10 == barDwords
        check(one(op(RN_DCN_LAB_READ, (1u << 16) | 0x10, 0, 0, 0, 0), edge, &bad) == rn_dcn_lab::Check::BadOffset,
              "base + offset == barDwords is BadOffset");
        check(one(op(RN_DCN_LAB_READ, (1u << 16) | 0x0f, 0, 0, 0, 0), edge, &bad) == rn_dcn_lab::Check::Ok,
              "base + offset == barDwords - 1 is Ok");
        edge.segBase[1] = 0;
        check(one(op(RN_DCN_LAB_READ, (1u << 16) | 0x10, 0, 0, 0, 0), edge, &bad) == rn_dcn_lab::Check::BadOffset,
              "a zero segment base is BadOffset");
    }

    {   // the mask of WRITE and WAIT
        check(one(op(RN_DCN_LAB_WRITE, (1u << 16) | 0x10, 1, 0, 0, 0), l, &bad) == rn_dcn_lab::Check::BadMask,
              "WRITE with mask 0 is BadMask");
        check(one(op(RN_DCN_LAB_WAIT, (1u << 16) | 0x10, 0, 0, 1000, 0), l, &bad) == rn_dcn_lab::Check::BadMask,
              "WAIT with mask 0 is BadMask");
    }

    {   // the timeout of WAIT
        check(one(op(RN_DCN_LAB_WAIT, (1u << 16) | 0x10, 0, 0xffffffffu, 0, 0), l, &bad) == rn_dcn_lab::Check::BadTimeout,
              "WAIT with timeout 0 is BadTimeout");
        check(one(op(RN_DCN_LAB_WAIT, (1u << 16) | 0x10, 0, 0xffffffffu, 500001, 0), l, &bad) == rn_dcn_lab::Check::BadTimeout,
              "WAIT with timeout 500001 is BadTimeout");
        check(one(op(RN_DCN_LAB_WAIT, (1u << 16) | 0x10, 0, 0xffffffffu, 500000, 0), l, &bad) == rn_dcn_lab::Check::Ok,
              "WAIT with timeout 500000 is Ok");
    }

    {   // fields that an operation does not use
        check(one(op(RN_DCN_LAB_READ, (1u << 16) | 0x10, 0, 0, 1, 0), l, &bad) == rn_dcn_lab::Check::BadField,
              "READ with timeout_us 1 is BadField");
        check(one(op(RN_DCN_LAB_READ, (1u << 16) | 0x10, 0, 0, 0, 1), l, &bad) == rn_dcn_lab::Check::BadField,
              "a register operation with hi 1 is BadField");
        check(one(op(RN_DCN_LAB_DELAY, 5, 100001, 0, 0, 0), l, &bad) == rn_dcn_lab::Check::BadDelay,
              "DELAY 100001 is BadDelay");
        check(one(op(RN_DCN_LAB_RETIME, 0, 1, 0, 0, 0), l, &bad) == rn_dcn_lab::Check::BadField,
              "RETIME with value 1 is BadField");
    }

    {   // the budget of waits and delays: four of 500000 us fit, the fifth does not
        rn_uc_dcn_lab_op waits[5];
        for (unsigned i = 0; i < 5; i++) waits[i] = op(RN_DCN_LAB_WAIT, (1u << 16) | 0x10, 0, 0xffffffffu, 500000, 0);
        check(rn_dcn_lab::validate(waits, 4, l, &bad) == rn_dcn_lab::Check::Ok, "four waits of 500000 us fit the budget");
        check(rn_dcn_lab::validate(waits, 5, l, &bad) == rn_dcn_lab::Check::BadBudget && bad == 4,
              "the fifth wait of 500000 us is BadBudget at op 4");
    }

    {   // VRAM reads
        check(one(op(RN_DCN_LAB_VRAM_READ, 0x1001, 0, 0, 0, 0), l, &bad) != rn_dcn_lab::Check::Ok,
              "an unaligned VRAM_READ is refused");
        check(one(op(RN_DCN_LAB_VRAM_READ, l.vramBytes - 256 - 4, 0, 0, 0, 0), l, &bad) == rn_dcn_lab::Check::Ok,
              "a VRAM_READ ending at vramBytes - 256 is Ok");
        check(one(op(RN_DCN_LAB_VRAM_READ, l.vramBytes - 256, 0, 0, 0, 0), l, &bad) == rn_dcn_lab::Check::BadVram,
              "a VRAM_READ at vramBytes - 256 is BadVram");
        rn_dcn_lab::Limits tiny = l;
        tiny.vramBytes = 100;
        check(one(op(RN_DCN_LAB_VRAM_READ, 0, 0, 0, 0, 0), tiny, &bad) == rn_dcn_lab::Check::BadVram,
              "a VRAM_READ with vramBytes 100 is BadVram");
    }

    {   // VRAM writes: only the mailbox window without the second lab level
        check(one(op(RN_DCN_LAB_VRAM_WRITE, 0x8000, 1, 0, 0, 0), l, &bad) == rn_dcn_lab::Check::Ok,
              "a write to the first dword of the window is Ok");
        check(one(op(RN_DCN_LAB_VRAM_WRITE, 0x8ffc, 1, 0, 0, 0), l, &bad) == rn_dcn_lab::Check::Ok,
              "a write to the last dword of the window is Ok");
        check(one(op(RN_DCN_LAB_VRAM_WRITE, 0x7ffc, 1, 0, 0, 0), l, &bad) == rn_dcn_lab::Check::BadVram,
              "a write one dword before the window is BadVram");
        check(one(op(RN_DCN_LAB_VRAM_WRITE, 0x9000, 1, 0, 0, 0), l, &bad) == rn_dcn_lab::Check::BadVram,
              "a write one dword after the window is BadVram");
        rn_dcn_lab::Limits noWindow = l;
        noWindow.mailboxBytes = 0;
        check(one(op(RN_DCN_LAB_VRAM_WRITE, 0x8000, 1, 0, 0, 0), noWindow, &bad) == rn_dcn_lab::Check::BadVram,
              "a VRAM_WRITE with no known window is BadVram");
        rn_dcn_lab::Limits wide = l;
        wide.anyVramWrite = true;
        check(one(op(RN_DCN_LAB_VRAM_WRITE, 0x12340, 1, 0, 0, 0), wide, &bad) == rn_dcn_lab::Check::Ok,
              "with anyVramWrite a write anywhere below the reserve is Ok");
        check(one(op(RN_DCN_LAB_VRAM_WRITE, wide.vramBytes - 256, 1, 0, 0, 0), wide, &bad) == rn_dcn_lab::Check::BadVram,
              "with anyVramWrite a write past vramBytes - 256 is still BadVram");
    }

    {   // a batch with one of every operation
        rn_uc_dcn_lab_op all[] = {
            op(RN_DCN_LAB_READ,  (1u << 16) | 0x10, 0, 0, 0, 0),
            op(RN_DCN_LAB_WRITE, (2u << 16) | 0x20, 1, 0xffffffffu, 0, 0),
            op(RN_DCN_LAB_WAIT,  (1u << 16) | 0x30, 0, 0xffffffffu, 1000, 0),
            op(RN_DCN_LAB_DELAY, 0, 100, 0, 0, 0),
            op(RN_DCN_LAB_VRAM_READ, 0x1000, 0, 0, 0, 0),
            op(RN_DCN_LAB_VRAM_WRITE, 0x8000, 0xdead, 0, 0, 0),
            op(RN_DCN_LAB_RETIME, 0, 0, 0, 0, 0),
        };
        check(rn_dcn_lab::validate(all, 7, l, &bad) == rn_dcn_lab::Check::Ok, "a mixed batch of all seven is Ok");
    }

    {   // the reported index is the first bad operation
        rn_uc_dcn_lab_op two[] = {
            op(7, 0, 0, 0, 0, 0),                                        // BadOp at 0
            op(RN_DCN_LAB_READ, (9u << 16) | 0x10, 0, 0, 0, 0),          // BadSegment at 1
        };
        check(rn_dcn_lab::validate(two, 2, l, &bad) == rn_dcn_lab::Check::BadOp && bad == 0,
              "the first bad operation is reported");
        rn_uc_dcn_lab_op two2[] = {
            op(RN_DCN_LAB_READ, (1u << 16) | 0x10, 0, 0, 0, 0),
            op(RN_DCN_LAB_WRITE, (2u << 16) | 0x20, 1, 0, 0, 0),        // BadMask at 1
            op(RN_DCN_LAB_READ, (9u << 16) | 0x10, 0, 0, 0, 0),          // BadSegment at 2, never reached
        };
        check(rn_dcn_lab::validate(two2, 3, l, &bad) == rn_dcn_lab::Check::BadMask && bad == 1,
              "the first bad operation of three is reported");
    }

    {   // the register index for both segments
        uint32_t d = 0;
        check(rn_dcn_lab::regIndex(l, (1u << 16) | 0x55, &d) && d == 0x100 + 0x55, "regIndex of segment 1");
        check(rn_dcn_lab::regIndex(l, (2u << 16) | 0x55, &d) && d == 0x200 + 0x55, "regIndex of segment 2");
        check(!rn_dcn_lab::regIndex(l, (3u << 16) | 0x55, &d), "regIndex refuses segment 3");
        check(!rn_dcn_lab::regIndex(l, (1u << 16) | 0x4000, &d), "regIndex refuses offset 0x4000");
    }

    {   // the mailbox window of the DMCUB
        uint64_t start = 0, bytes = 0;
        // Linux dcn_3_2_1_offset.h: CW4_OFFSET 0xfec40000/0x81, CW4_BASE 0x04000000, CW4_TOP 0x8400ffff (UNVERIFIED on this card)
        check(rn_dcn_lab::mailboxWindow(0xfec40000u, 0x81u, 0x04000000u, 0x8400ffffu,
                                        0x8000000000ull, 8ull << 30, &start, &bytes) &&
              start == 0x1fec40000ull && bytes == 0x10000,
              "the mailbox window is found at 0x1fec40000, 0x10000 bytes");
        check(rn_dcn_lab::mailboxWindow(0xfec40000u, 0x81u, 0x04000000u, 0x84010000u,
                                        0x8000000000ull, 8ull << 30, &start, &bytes) &&
              start == 0x1fec40000ull && bytes == 0x10000,
              "an exclusive-style top gives the same window");
        check(!rn_dcn_lab::mailboxWindow(0xfec40000u, 0x81u, 0x04000000u, 0x0400ffffu,
                                         0x8000000000ull, 8ull << 30, &start, &bytes),
              "a window with the enable bit clear is refused");
        check(!rn_dcn_lab::mailboxWindow(0xfec40000u, 0x81u, 0x04000000u, 0x84000000u,
                                         0x8000000000ull, 8ull << 30, &start, &bytes),
              "a window with top <= base is refused");
        check(!rn_dcn_lab::mailboxWindow(0xfec40000u, 0x81u, 0x00000000u, 0x86000000u,
                                         0x8000000000ull, 8ull << 30, &start, &bytes),
              "a 2 MiB window is refused");
        check(!rn_dcn_lab::mailboxWindow(0x40000000u, 0x7full, 0x04000000u, 0x8400ffffu,
                                         0x8000000000ull, 8ull << 30, &start, &bytes),
              "an MC address below the VRAM base is refused");
        check(!rn_dcn_lab::mailboxWindow(0xfec40000u, 0x81u, 0x04000000u, 0x8400ffffu,
                                         0x8000000000ull, 0x10000, &start, &bytes),
              "a window past the end of VRAM is refused");
    }

    if (failures) { std::printf("%d failure(s)\n", failures); return 1; }
    std::printf("rn_dcn_lab_test: ok\n");
    return 0;
}
