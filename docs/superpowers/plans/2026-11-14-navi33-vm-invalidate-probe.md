# Navi 33 VM: the MES-driven TLB invalidation probe (0.0.82) Implementation Plan

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:subagent-driven-development (recommended) or superpowers:executing-plans to implement this plan task-by-task. Steps use checkbox (`- [ ]`) syntax for tracking.

**Goal:** Make the GFXHUB invalidate one VMID's TLB from the GFX firmware, the way Linux does it once the MES runs, and publish what the card answered.

**Architecture:** The pure part (the request value and the scheduler frame) lives in a new host-only header `RedNavi/navi33_vm_invalidate.h`. The hardware part (send the frame, read the registers around it) lives in `RedNavi/gfx11.cpp` next to `mesSendLate`, which already knows how to hand a scheduler frame to the MES and how to read the frame's api status. The boot stage that runs it lives in `RedNavi/kern_probe.cpp` behind the boot argument `rednavi_navi33_vm=1`, after the graphics queue stage.

**Tech Stack:** C++17 for the host tests, the XNU kernel SDK for the kext, the Meson/Ninja free toolchain is not needed here, Python 3 for the source audit.

## Global Constraints

- Code, comments, docs and commit messages are in English, plain prose.
- Licence is BSD-3-Clause. Do not copy code from GPL, PolyForm or other restrictive projects. The Linux driver and Mesa are references for ideas and register definitions; the frame layout in `RedNavi/mes_v11_api_def.h` is already in the tree (MIT, AMD).
- One boot, one behaviour. The new stage is opt-in through `rednavi_navi33_vm=1`; a boot without it must behave exactly as 0.0.80 does.
- The GPU is the only display device on this machine. A hang is recovered through the USB EFI.
- `RN_UAPI_VERSION` stays 14: the bridge speaks it and the Navi 33 path has to honour it, not redefine it.
- The Makefile fails the build on an unresolved `_g[A-Z]` symbol; run `nm -u` on the binary after every change that removes code.
- Do not commit vendor firmware, the VBIOS, raw EDIDs or anything generated from them.

---

### Task 1: The request value and the scheduler frame

**Files:**
- Create: `RedNavi/navi33_vm_invalidate.h`
- Test: `tests/host/navi33_vm_invalidate_test.cpp`

**Interfaces:**
- Consumes: `RedNavi/mes_v11_api_def.h` (the `MESAPI__MISC` union, `MES_API_TYPE_SCHEDULER`, `MES_SCH_API_MISC`, `API_FRAME_SIZE_IN_DWORDS`).
- Produces:
  - `rn_navi33::vm_invalidate::request(uint32_t vmid) -> uint32_t`
  - `rn_navi33::vm_invalidate::fillFrame(union MESAPI__MISC *frame, uint32_t vmid)`
  - `rn_navi33::vm_invalidate::kReqOffset`, `kAckOffset` (the register offsets of the engine 17 request and acknowledge inside the GC segment).

- [ ] **Step 1: Write the failing test**

`tests/host/navi33_vm_invalidate_test.cpp`:

```cpp
// SPDX-License-Identifier: BSD-3-Clause
#include "navi33_vm_invalidate.h"

#include <cassert>
#include <cstddef>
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
    // Nothing above bit 24 is touched.
    assert((req & ~0x01ffffffu) == 0);

    // The frame: a scheduler frame that writes the request and waits for the
    // acknowledge of the VMID bit.
    union MESAPI__MISC frame;
    for (unsigned i = 0; i < API_FRAME_SIZE_IN_DWORDS; ++i)
        reinterpret_cast<uint32_t *>(&frame)[i] = 0;
    fillFrame(&frame, 7);
    assert(frame.header.type == MES_API_TYPE_SCHEDULER);
    assert(frame.header.opcode == MES_SCH_API_MISC);
    assert(frame.header.dwsize == API_FRAME_SIZE_IN_DWORDS);
    assert(frame.opcode == MESAPI_MISC__WAIT_REG_MEM);
    assert(frame.wait_reg_mem.op == WRM_OPERATION__WR_WAIT_WR_REG);
    assert(frame.wait_reg_mem.reg_offset1 == kReqOffset);
    assert(frame.wait_reg_mem.reg_offset2 == kAckOffset);
    assert(frame.wait_reg_mem.reference == request(7));
    assert(frame.wait_reg_mem.mask == (1u << 7));
    // The api status of the frame sits behind the opcode, in dword 2.
    assert(offsetof(union MESAPI__MISC, api_status) / 4 == 2);

    std::printf("navi33_vm_invalidate: ok\n");
    return 0;
}
```

- [ ] **Step 2: Run the test to verify it fails**

Run:

```sh
c++ -std=c++17 -Wall -Wextra -Werror -pedantic -IRedNavi \
  tests/host/navi33_vm_invalidate_test.cpp -o build/navi33_vm_invalidate_test
```

Expected: the compiler cannot find `navi33_vm_invalidate.h`.

- [ ] **Step 3: Write the minimal implementation**

`RedNavi/navi33_vm_invalidate.h`:

```cpp
// SPDX-License-Identifier: BSD-3-Clause
#ifndef REDNAVI_NAVI33_VM_INVALIDATE_H
#define REDNAVI_NAVI33_VM_INVALIDATE_H
// The TLB invalidation of one VMID on the GFXHUB, asked of the GFX firmware
// instead of the CPU. Host-only: it computes the request value and fills the
// scheduler frame. It never touches a register.
//
// Linux asks the firmware for it once the GFX runs: gmc_v11_0_flush_gpu_tlb()
// hands the request to amdgpu_gmc_fw_reg_write_reg_wait(), which on a card
// with a running MES becomes amdgpu_mes_reg_write_reg_wait() and a
// MESAPI__MISC frame that writes the request and waits for the acknowledge.
// The CPU path is the fallback for the time before the KIQ and the MES exist,
// and on Navi 33 it takes the translation unit of the hub and never gives it
// back (docs/NAVI33_NATIVE_BOOT_LADDER.md, 0.0.59).
#include <stdint.h>

#include "mes_v11_api_def.h"

namespace rn_navi33 { namespace vm_invalidate {

// The invalidate engine Linux uses for the GART (gmc_v11_0_flush_gpu_tlb:
// "Use register 17 for GART"), and the addresses of the request and the
// acknowledge of that engine on this chip. These are the gc_11_0_0 offsets
// the driver programs; the gc_11_0_3 headers name the same registers at
// other addresses and nativeGcRegister() in gfx11.cpp maps them.
constexpr uint32_t kReqOffset = 0x16bc;
constexpr uint32_t kAckOffset = 0x16ce;

// The fields of GCVM_INVALIDATE_ENG0_REQ (gc_11_0_3_sh_mask.h, lines 14119
// to 14136). The per VMID field is a bitmask of the VMIDs to invalidate.
constexpr uint32_t kPerVmidShift = 0;
constexpr uint32_t kPerVmidMask = 0x0000ffffu;
constexpr uint32_t kFlushTypeShift = 16;
constexpr uint32_t kFlushTypeMask = 0x00070000u;
constexpr uint32_t kInvalidateL2PtesMask = 0x00080000u;
constexpr uint32_t kInvalidateL2Pde0Mask = 0x00100000u;
constexpr uint32_t kInvalidateL2Pde1Mask = 0x00200000u;
constexpr uint32_t kInvalidateL2Pde2Mask = 0x00400000u;
constexpr uint32_t kInvalidateL1PtesMask = 0x00800000u;
constexpr uint32_t kClearProtectionFaultMask = 0x01000000u;

// The request for one VMID, the way gfxhub_v3_0_get_invalidate_req builds
// it: the VMID bit in the per VMID field, flush type 0 (the legacy per VMID
// mode), the five invalidate bits set, the fault status address kept.
constexpr uint32_t request(uint32_t vmid) {
    return ((1u << vmid) << kPerVmidShift) |
           (0u << kFlushTypeShift) |
           kInvalidateL2PtesMask | kInvalidateL2Pde0Mask |
           kInvalidateL2Pde1Mask | kInvalidateL2Pde2Mask |
           kInvalidateL1PtesMask |
           (0u & kClearProtectionFaultMask);
}

// The scheduler frame that asks the firmware to write the request into the
// request register and to wait until the acknowledge holds the VMID bit
// (mes_v11_0_misc_op, MES_MISC_OP_WRM_REG_WR_WAIT).
inline void fillFrame(union MESAPI__MISC *frame, uint32_t vmid) {
    if (!frame) return;
    frame->header.type = MES_API_TYPE_SCHEDULER;
    frame->header.opcode = MES_SCH_API_MISC;
    frame->header.dwsize = API_FRAME_SIZE_IN_DWORDS;
    frame->opcode = MESAPI_MISC__WAIT_REG_MEM;
    frame->wait_reg_mem.op = WRM_OPERATION__WR_WAIT_WR_REG;
    frame->wait_reg_mem.reference = request(vmid);
    frame->wait_reg_mem.mask = 1u << vmid;
    frame->wait_reg_mem.reg_offset1 = kReqOffset;
    frame->wait_reg_mem.reg_offset2 = kAckOffset;
}

}} // namespace rn_navi33::vm_invalidate
#endif
```

- [ ] **Step 4: Run the test to verify it passes**

Run:

```sh
c++ -std=c++17 -Wall -Wextra -Werror -pedantic -IRedNavi \
  tests/host/navi33_vm_invalidate_test.cpp -o build/navi33_vm_invalidate_test
./build/navi33_vm_invalidate_test
```

Expected: `navi33_vm_invalidate: ok` and the exit code 0.

- [ ] **Step 5: Commit**

```bash
git add RedNavi/navi33_vm_invalidate.h tests/host/navi33_vm_invalidate_test.cpp
git commit -m "Add the host-side request and frame of the firmware TLB invalidation"
```

---

### Task 2: The hardware probe

**Files:**
- Modify: `RedNavi/gfx11.h` (the declaration and the result struct)
- Modify: `RedNavi/gfx11.cpp` (the probe, next to `mesSendLate`)

**Interfaces:**
- Consumes: `rn_navi33::vm_invalidate::fillFrame` (Task 1), `mesSendLate` (the existing static helper of `RedNavi/gfx11.cpp`).
- Produces:
  - `struct rn_navi33_vm_invalidate_result` with the fields `vmid`, `request`, `apiStatus`, `semBefore`, `ackBefore`, `cpStatBefore`, `semAfter`, `ackAfter`, `cpStatAfter`, `sent`, `ackOk`.
  - `int rn_navi33_vm_invalidate_probe(struct rn_device *adev, uint32_t vmid, struct rn_navi33_vm_invalidate_result *out)`; it returns 0 when the frame was accepted and the acknowledge holds the VMID bit, 1 when the MES did not answer, 2 when the card could not be asked at all.

- [ ] **Step 1: Write the failing test**

There is no host test for this step: the probe touches registers. The source audit of Task 4 is the test that the probe exists, is called once and is behind its gate.

- [ ] **Step 2: Declare the result and the function**

In `RedNavi/gfx11.h`, next to the other Navi 33 results:

```cpp
// What the card answered when the GFX firmware was asked to invalidate the
// TLB of one VMID.
struct rn_navi33_vm_invalidate_result {
    u32 vmid;
    u32 request;
    u32 apiStatus;
    u32 semBefore;
    u32 ackBefore;
    u32 cpStatBefore;
    u32 semAfter;
    u32 ackAfter;
    u32 cpStatAfter;
    u32 sent;
    u32 ackOk;
};
int rn_navi33_vm_invalidate_probe(struct rn_device *adev, u32 vmid, struct rn_navi33_vm_invalidate_result *out);
```

- [ ] **Step 3: Implement the probe**

In `RedNavi/gfx11.cpp`, after `mesSendLate`:

```cpp
// Asks the GFX firmware to invalidate the TLB of one VMID, the way Linux
// does it once the MES runs (gmc_v11_0_flush_gpu_tlb ->
// amdgpu_gmc_fw_reg_write_reg_wait -> amdgpu_mes_reg_write_reg_wait). The
// frame writes the request into engine 17 of the GFXHUB and waits until the
// acknowledge holds the bit of the VMID.
int rn_navi33_vm_invalidate_probe(struct rn_device *adev, u32 vmid, struct rn_navi33_vm_invalidate_result *out) {
    if (!adev || !out || vmid > 15) return 2;
    memset(out, 0, sizeof(*out));
    out->vmid = vmid;
    out->request = rn_navi33::vm_invalidate::request(vmid);
    out->semBefore = RREG32_SOC15(RN_GC, 0, regGCVM_INVALIDATE_ENG17_SEM);
    out->ackBefore = RREG32_SOC15(RN_GC, 0, regGCVM_INVALIDATE_ENG17_ACK);
    out->cpStatBefore = RREG32_SOC15(RN_GC, 0, regCP_STAT);
    union MESAPI__MISC frame;
    memset(&frame, 0, sizeof(frame));
    rn_navi33::vm_invalidate::fillFrame(&frame, vmid);
    u32 status = 0;
    out->sent = mesSendLate(adev, &frame,
                             static_cast<u32>(offsetof(union MESAPI__MISC, api_status) / 4),
                             &status) ? 1u : 0u;
    out->apiStatus = status;
    out->semAfter = RREG32_SOC15(RN_GC, 0, regGCVM_INVALIDATE_ENG17_SEM);
    out->ackAfter = RREG32_SOC15(RN_GC, 0, regGCVM_INVALIDATE_ENG17_ACK);
    out->cpStatAfter = RREG32_SOC15(RN_GC, 0, regCP_STAT);
    out->ackOk = (out->ackAfter & (1u << vmid)) ? 1u : 0u;
    if (!out->sent) return 1;
    return out->ackOk ? 0 : 1;
}
```

The file needs `#include "navi33_vm_invalidate.h"`.

- [ ] **Step 4: Build and check the symbols**

Run:

```sh
make DEBUG=1
nm -u build/Debug/RedNavi.kext/Contents/MacOS/RedNavi | grep -E "RedNavi|rn_|kRN|^ *_g[A-Z]" | grep -vE "_g(IO|OS)"
```

Expected: no output.

- [ ] **Step 5: Commit**

```bash
git add RedNavi/gfx11.cpp RedNavi/gfx11.h
git commit -m "Ask the GFX firmware to invalidate the TLB of one VMID"
```

---

### Task 3: The boot stage

**Files:**
- Modify: `RedNavi/kern_probe.cpp` (the native stage, after the graphics queue)
- Test: `tests/host/navi33_vm_gate_test.py`

**Interfaces:**
- Consumes: `rn_navi33_vm_invalidate_probe` (Task 2).
- Produces: the property `navi33-vm-invalidate` with the keys `vmid`, `request`, `api_status`, `sem_before`, `ack_before`, `cp_stat_before`, `sem_after`, `ack_after`, `cp_stat_after`, `sent`, `ack_ok`, `ok`.

- [ ] **Step 1: Write the failing test**

`tests/host/navi33_vm_gate_test.py`:

```python
"""Host source audit of the Navi 33 VM ladder: the first stage asks the GFX
firmware to invalidate one VMID, and only behind its boot argument."""
from pathlib import Path
import re
import unittest


ROOT = Path(__file__).resolve().parents[2]
KERN = ROOT / "RedNavi/kern_probe.cpp"
GFX = ROOT / "RedNavi/gfx11.cpp"

STAGE_START = "// 8. The GPU VM ladder (checkpoint 0.0.82)"
STAGE_END = "// The buffer the GPU computed into"


class Navi33VmGateTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.source = KERN.read_text(encoding="utf-8")
        cls.gfx = GFX.read_text(encoding="utf-8")

    def stage(self):
        head = self.source.index(STAGE_START)
        return self.source[head:self.source.index(STAGE_END, head)]

    def test_the_stage_is_opt_in(self):
        block = self.stage()
        self.assertIn('"rednavi_navi33_vm"', block)
        self.assertIn("navi33VmArg == 1", block)
        self.assertLess(block.index("rednavi_navi33_vm"),
                        block.index("rn_navi33_vm_invalidate_probe("))

    def test_the_probe_uses_a_vmid_that_nothing_uses(self):
        block = self.stage()
        # VMID 7 is free on this card: the user VMIDs are 1 to 7 and no
        # connection has one yet.
        self.assertIn("kProbeVmid", block)
        self.assertRegex(block, r"kProbeVmid\s*=\s*7")

    def test_the_probe_is_called_once(self):
        self.assertEqual(len(re.findall(r"rn_navi33_vm_invalidate_probe\(&",
                                         self.source)), 1)

    def test_the_result_is_published(self):
        block = self.stage()
        self.assertIn('"navi33-vm-invalidate"', block)
        for key in ("vmid", "request", "api_status", "sem_before", "ack_before",
                    "cp_stat_before", "sem_after", "ack_after", "cp_stat_after",
                    "sent", "ack_ok", "ok"):
            self.assertIn(f'"{key}"', block)

    def test_the_probe_reads_the_registers_around_the_request(self):
        head = self.gfx.index("int rn_navi33_vm_invalidate_probe(")
        body = self.gfx[head:self.gfx.index("\n}\n", head)]
        self.assertLess(body.index("semBefore ="), body.index("mesSendLate("))
        self.assertLess(body.index("mesSendLate("), body.index("semAfter ="))
        self.assertIn("regGCVM_INVALIDATE_ENG17_ACK", body)
        self.assertIn("regCP_STAT", body)


if __name__ == "__main__":
    unittest.main()
```

- [ ] **Step 2: Run the test to verify it fails**

Run:

```sh
python3 tests/host/navi33_vm_gate_test.py
```

Expected: an error, because the stage does not exist yet.

- [ ] **Step 3: Add the stage**

In `RedNavi/kern_probe.cpp`, right after the graphics queue stage and before the comment `// The buffer the GPU computed into`:

```cpp
                    // 8. The GPU VM ladder (checkpoint 0.0.82). The first
                    //    stage asks the GFX firmware to invalidate the TLB
                    //    of one VMID, the way Linux does it once the MES
                    //    runs. On this card the CPU path wedges the
                    //    translation unit of the hub (0.0.59), so the
                    //    firmware path is the one that has to work. Opt-in:
                    //    rednavi_navi33_vm=1.
                    uint32_t navi33VmArg = 0;
                    if (PE_parse_boot_argn("rednavi_navi33_vm", &navi33VmArg,
                                           sizeof(navi33VmArg)) &&
                        navi33VmArg == 1) {
                        constexpr uint32_t kProbeVmid = 7;   // no connection has a VMID yet
                        static struct rn_navi33_vm_invalidate_result vmInvResult;   // static: the kernel stack is 16 KB
                        const int vmInvRc = rn_navi33_vm_invalidate_probe(&gpu, kProbeVmid, &vmInvResult);
                        const char *const vn[] = {
                            "vmid", "request", "api_status", "sem_before",
                            "ack_before", "cp_stat_before", "sem_after",
                            "ack_after", "cp_stat_after", "sent", "ack_ok", "ok"
                        };
                        const uint32_t vv[] = {
                            vmInvResult.vmid, vmInvResult.request,
                            vmInvResult.apiStatus, vmInvResult.semBefore,
                            vmInvResult.ackBefore, vmInvResult.cpStatBefore,
                            vmInvResult.semAfter, vmInvResult.ackAfter,
                            vmInvResult.cpStatAfter, vmInvResult.sent,
                            vmInvResult.ackOk,
                            static_cast<uint32_t>(vmInvRc == 0)
                        };
                        rnPublish(this, "navi33-vm-invalidate", vn, vv,
                                  sizeof(vv) / sizeof(vv[0]));
                    }
```

- [ ] **Step 4: Run the test to verify it passes**

Run:

```sh
python3 tests/host/navi33_vm_gate_test.py
```

Expected: all tests pass.

- [ ] **Step 5: Commit**

```bash
git add RedNavi/kern_probe.cpp tests/host/navi33_vm_gate_test.py
git commit -m "Run the firmware TLB invalidation probe behind its boot argument"
```

---

### Task 4: The test target, the build and the documentation

**Files:**
- Modify: `Makefile` (the `test` target)
- Modify: `docs/NAVI33_NATIVE_BOOT_LADDER.md` (what 0.0.82 does and what to read on the card)
- Modify: `docs/ROADMAP.md` (the Navi 33 paragraph)

**Interfaces:**
- Consumes: the test of Task 1 and the audit of Task 3.
- Produces: `make test` runs the new test; the ladder document names the boot argument, the property and the recovery point.

- [ ] **Step 1: Add the tests to the Makefile**

In the `test` target, after the `mes_workspace_test` line:

```make
	$(HOST_CXX) -std=c++17 -Wall -Wextra -Werror -pedantic -IRedNavi tests/host/navi33_vm_invalidate_test.cpp -o build/navi33_vm_invalidate_test
	./build/navi33_vm_invalidate_test
	python3 tests/host/navi33_vm_gate_test.py
```

- [ ] **Step 2: Run the whole test suite**

Run:

```sh
make test
```

Expected: every test passes and the exit code is 0.

- [ ] **Step 3: Build the kext and check the symbols**

Run:

```sh
make DEBUG=1
nm -u build/Debug/RedNavi.kext/Contents/MacOS/RedNavi | grep -E "RedNavi|rn_|kRN|^ *_g[A-Z]" | grep -vE "_g(IO|OS)"
```

Expected: no output.

- [ ] **Step 4: Write the documentation**

In `docs/NAVI33_NATIVE_BOOT_LADDER.md`, add a section "0.0.82 asks the GFX firmware to invalidate a VMID" that says: what the stage does, that it is behind `rednavi_navi33_vm=1`, that the VMID is 7 and holds no mapping, what the property `navi33-vm-invalidate` holds, what the three outcomes are (the acknowledge holds the VMID bit, the frame was not answered, the frame was refused), and that the CPU path is not used any more on this path.

In `docs/ROADMAP.md`, add the same stage to the Navi 33 paragraph, and say that the result on the card is not yet known.

- [ ] **Step 5: Commit**

```bash
git add Makefile docs/NAVI33_NATIVE_BOOT_LADDER.md docs/ROADMAP.md
git commit -m "Run the new host tests and document the invalidation probe"
```

---

### Task 5: The boot

**Files:**
- Modify: none in the tree; the boot is a deployment.

**Interfaces:**
- Consumes: the kext of Task 4 and the deployment tool `tools/native_boot/native_init_control.py`.
- Produces: the log `docs/logs/navi33/native-init-082-vm-invalidate.json` and the ladder entry with what the card answered.

- [ ] **Step 1: Deploy the kext to the USB EFI**

Run:

```sh
python3 tools/native_boot/native_init_control.py deploy 5 082-vm-invalidate \
  rednavi_navi33_native_mes_step=5 rednavi_uc_anyone=1 rednavi_navi33_irq=1 \
  rednavi_navi33_gfx_queue=1 rednavi_navi33_vm=1
```

Expected: the tool prints the new label and the recovery point.

- [ ] **Step 2: Read the result after the reboot**

After the machine is back, wait four minutes and read the property:

```sh
ioreg -rn RedNaviProbe -l -x | python3 -c "import sys,re;t=sys.stdin.read();m=re.search(r'\"navi33-vm-invalidate\" = \{([^\n]*)\}',t);print(m.group(1) if m else 'not found')"
```

Expected: the keys of the property, with `sent` 1 and `ack_ok` 1 when the firmware path works.

- [ ] **Step 3: Capture the log and write down the answer**

Run:

```sh
python3 tools/native_boot/native_init_control.py capture 082-vm-invalidate
```

Then write in `docs/NAVI33_NATIVE_BOOT_LADDER.md` what the card answered, and whether the VM ladder can go on with the firmware path or has to take the fallback of the design (section 5.3).