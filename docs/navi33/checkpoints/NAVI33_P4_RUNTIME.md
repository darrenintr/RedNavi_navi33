# Navi 33 P4 — real-device discovery gate for compute bring-up

<!-- rn-card-note -->
> **Which card this file is about.** The **RX 7800 XT** (Navi 32, `1002:747E`, GC 11.0.3)
> named in this file is the **other** card: the one the older Navi 32 line of this
> repository was written for. The card in the machine today is the **RX 7600**
> (Navi 33, `1002:7480`, subsystem `1DA2:E452`, rev `0xCF`, 8 GB VRAM, GC 11.0.2).
> Numbers, register offsets and firmware versions measured on the Navi 32 do **not**
> hold for the Navi 33; `docs/navi33/NAVI33_HARDCODING_AUDIT.md` lists them one by one.


Status: implemented in `feature/navi33-p4-runtime`. On the card (RX 7600,
2026-11-14): the GPU computed a 32-bit marker into a buffer and the fence
completed, and a user process read the value back (the ladder is in
[NAVI33_NATIVE_BOOT_LADDER.md](../../NAVI33_NATIVE_BOOT_LADDER.md)). As of 0.0.71 the submit comes
from user space as well: the program builds the command buffer itself
and the GPU runs it. **A 65,536-value kernel is not done yet**.

## Why this is on the path to GPU compute

On gfx1102 (RX 7600) the correct firmware, memory mappings, queue
descriptors and hardware IP register bases must be chosen from the actual
device before the macOS kernel driver can execute compute commands. Passing
a host-only planner does not prove the GPU accepted a single command.

The P4 Kext now recognizes PCI `1002:7480` and validates the full copied
IP Discovery table with `rn_navi33::inspectRuntimeDiscovery`:
- binary signature, size, binary checksum, table and die bounds;
- instance-0 GC 11.0.2, SDMA 6.0.2, PSP/SMU 13.0.7,
  DCN 3.2.1, MMHUB 3.0.2;
- a separate code path returning **before** all existing Navi 32 firmware
  loading, GART/SDMA, framebuffer and Metal/WindowServer initialization;
- `navi33-identity-verified`, `navi33-discovery-error`,
  `navi33-blocks-found`, `navi33-binary-header-major` and
  `navi33-ip-table-version` IORegistry properties.

The probe maps BAR5 and performs GPU VRAM-index reads to discover IP
information, so it is **not** a zero-side-effect probe. It does not attempt
MES / VM / PSP initialization on Navi 33 yet, and it refuses to assume 16 GiB
of VRAM if the Navi 33 memory-size register is invalid.

## Build/test

```sh
make test
clang++ -std=c++17 -Wall -Wextra -Werror -pedantic -IRedNavi \
  tests/host/navi33_runtime_test.cpp -o build/navi33_runtime_test
./build/navi33_runtime_test
```

GitHub Actions builds Kexts on macOS and runs the host tests on Linux.

## What must be implemented to achieve physical RX 7600 compute

1. **PSP/SMU**: verified Navi 33-specific firmware acquisition, component
   order and PSP command responses; no copying Navi 32 signed firmware.
2. **GMC11 / GART**: real VRAM/FB address discovery, protected memory
   allocations, page tables and invalidation fences, not the Navi 32
   `RN_VRAM_MC_BASE` constant.
3. **MES / KIQ**: correctly allocated MQD and queues, verified
   `MAP_QUEUES` completion, doorbell and GFX HQD `MAPPED` read-back.
4. **Compute acceptance**: one GPU-written 32-bit marker and a fence,
   then a 65,536-value kernel with correct GPU read-back. CPU writes into
   scanout/VRAM do not count as physical GPU compute.
   *Done on the card (0.0.69, 2026-11-14): the marker 0x600dc0de and the fence
   0xf00df00d, read back by a user process. The 65,536-value kernel is not
   done.*
   *The queue announces its fence with a hardware interrupt (0.0.75): the
   driver owns the end-of-pipe interrupt of the compute pipe, and the wait
   for the fence ends on it. 0.0.74 tried this and the owner never came up
   (the setup asked the policy before the ring existed); 0.0.75 drives the
   setup from the policy and reports what it did. Not yet run on the card.*
5. **RADV/Metal**: bind the gfx1102 backend and new UAPI after these lower
   hardware steps are verified.

With a sole display GPU, experiments that reset or reprogram its PSP/MES/DCN
can black-screen the host. Test writes on a separately recoverable
macOS+passthrough or native test system. WSL2 host tests cannot attest to
these operations.

**Do not claim Navi 33 Metal or compute acceleration from P4 alone.**
