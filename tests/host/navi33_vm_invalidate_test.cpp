// SPDX-License-Identifier: BSD-3-Clause
#if defined(__GNUC__) && !defined(__clang__)
// GCC's equivalent of the Clang anonymous-struct flags, scoped to the
// imported MES wire declarations. Keep -pedantic on our code and tests.
#include <stdint.h>
__extension__ extern "C" {
#include "mes_v11_api_def.h"
}
#endif
#include "navi33_vm_invalidate.h"

#include <cassert>
#include <cstdint>
#include <cstdio>

using namespace rn_navi33::vm_invalidate;

int main() {
    // The request of one VMID, as gfxhub_v3_0_get_invalidate_req builds it:
    // the per VMID field is a bitmask of the VMIDs to invalidate, the flush
    // type is 0, the five invalidate bits are set and the fault status
    // address is not cleared.
    const uint32_t req = request(7);
    assert((req & kPerVmidMask) == (1u << 7));
    assert((req & kFlushTypeMask) == 0);
    assert((req & kInvalidateL2PtesMask) != 0);
    assert((req & kInvalidateL2Pde0Mask) != 0);
    assert((req & kInvalidateL2Pde1Mask) != 0);
    assert((req & kInvalidateL2Pde2Mask) != 0);
    assert((req & kInvalidateL1PtesMask) != 0);
    assert((req & kClearProtectionFaultMask) == 0);
    assert(request(0) != req);
    assert(request(1) != request(2));
    // Nothing above bit 24 is touched.
    assert((req & ~0x01ffffffu) == 0);

    // The frame: a scheduler frame that writes the request and waits for the
    // acknowledge of the VMID bit.
    union MESAPI__MISC frame;
    for (unsigned i = 0; i < API_FRAME_SIZE_IN_DWORDS; ++i)
        reinterpret_cast<uint32_t *>(&frame)[i] = 0;
    // The frame carries the absolute offsets of the two registers: the base
    // of the segment from the discovery plus the offset inside it, the way
    // Linux hands them to the firmware (on this card 0x1260 + 0x16bc for the
    // request and 0x1260 + 0x16ce for the acknowledge).
    const uint32_t reqOffset = 0x1260u + 0x16bcu;
    const uint32_t ackOffset = 0x1260u + 0x16ceu;
    fillFrame(&frame, 7, reqOffset, ackOffset);
    assert(frame.header.type == MES_API_TYPE_SCHEDULER);
    assert(frame.header.opcode == MES_SCH_API_MISC);
    assert(frame.header.dwsize == API_FRAME_SIZE_IN_DWORDS);
    assert(frame.opcode == MESAPI_MISC__WAIT_REG_MEM);
    assert(frame.wait_reg_mem.op == WRM_OPERATION__WR_WAIT_WR_REG);
    assert(frame.wait_reg_mem.reg_offset1 == reqOffset);
    assert(frame.wait_reg_mem.reg_offset2 == ackOffset);
    assert(frame.wait_reg_mem.reference == request(7));
    assert(frame.wait_reg_mem.mask == (1u << 7));
    // VMID 0 (GART window) is invalidated on GFXHUB via MES (MMHUB uses rn_mmhub_gart_flush).
    const uint32_t req0 = request(0);
    assert((req0 & kPerVmidMask) == 1u);
    assert((req0 & kInvalidateL2PtesMask) != 0);
    assert((req0 & kInvalidateL1PtesMask) != 0);
    fillFrame(&frame, 0, reqOffset, ackOffset);
    assert(frame.wait_reg_mem.reference == req0);
    assert(frame.wait_reg_mem.mask == 1u);
    // The api status of the frame sits behind the header and the opcode.
    const uintptr_t base = reinterpret_cast<uintptr_t>(&frame);
    assert(reinterpret_cast<uintptr_t>(&frame.api_status) - base ==
           kApiStatusDword * sizeof(uint32_t));

    std::printf("navi33_vm_invalidate: ok\n");
    return 0;
}
