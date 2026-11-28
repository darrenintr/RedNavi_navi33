# Navi 33: a Linux-shaped GPU VM

<!-- rn-card-note -->
> **Which card this file is about.** The **RX 7800 XT** (Navi 32, `1002:747E`, GC 11.0.3)
> named in this file is the **other** card: the one the older Navi 32 line of this
> repository was written for. The card in the machine today is the **RX 7600**
> (Navi 33, `1002:7480`, subsystem `1DA2:E452`, rev `0xCF`, 8 GB VRAM, GC 11.0.2).
> Numbers, register offsets and firmware versions measured on the Navi 32 do **not**
> hold for the Navi 33; `docs/navi33/NAVI33_HARDCODING_AUDIT.md` lists them one by one.


Status: approved by the user on 2026-11-14. The [native boot ladder](../NAVI33_NATIVE_BOOT_LADDER.md#what-0082-does-about-it) records the firmware invalidation probe introduced in 0.0.82.

## 1. Purpose

Give the Navi 33 (RX 7600) native boot path the same GPU virtual memory model
that the Navi 32 path already has, and make the Mesa bridge (RADV over the
IOKit user client) run on the card.

The bridge speaks `RN_UAPI_VERSION` 15 and the Linux model: buffers live in a
pool, the user space allocates virtual addresses, the driver maps them into
an address space per connection, and each submission carries the VMID of its
connection. On Navi 32 all of that exists. On Navi 33 the native path has
none of it: one address space (VMID 0) and a 512 MiB GART window that every
buffer is wired into directly.

The goal of this design is therefore not "a new memory manager" but "the
existing Linux-shaped model, on the Navi 33 path, with the one piece that
Navi 33 does not have yet: a TLB invalidation that does not wedge the
GFXHUB".

## 2. What exists today

### 2.1 The Navi 32 path (works, the bridge runs on it)

* Every connection takes a VMID from 1 to 7 (`vmAlloc`, `kern_probe.cpp`).
* `rn_vm_enable_contexts` programs `GCVM_CONTEXT1_*` for VMIDs 1 to 7 with
  `PAGE_TABLE_DEPTH` 3 over a 48 bit address space, the way Linux's
  `setup_vmid_config` does (`amdgpu_vm_adjust_size(256 TB, 9, 3, 48)`).
* Each VMID owns a page table tree in VRAM: PDB2, PDB1, PDB0 and one page
  table per 2 MB of address space, taken from a pool of 32 MB per VMID at
  `kVmTables` (`kern_probe.cpp`, `vmPtb`, `vmPageAlloc`).
* Virtual addresses come from the lower half of the address space
  (`kVmMin` = 0x10000, the `virtual_address_offset` Linux reports for this
  card) and from the canonical upper half (`0xffff800000000000` up).
* Host memory reaches the GPU through system page table entries
  (`VALID | SYSTEM | SNOOPED | EXECUTABLE | READABLE | WRITEABLE`, MTYPE_UC
  in bits 50:48), device-local memory through local entries.
* Buffer objects live in a device-local pool and a CPU-visible pool; both
  are hard-coded Navi 32 addresses today (`devPool.init`, `visPool.init`).
* `rn_vm_flush` invalidates one VMID through invalidate engine 17, written
  by the CPU.

### 2.2 The Navi 33 native path (what runs today)

* One address space, VMID 0, whose page table is the GART: a flat table of
  PTEs at the Linux high GART placement (`0x7fff00000000` and up, 512 MiB).
* Buffers of a connection are wired into that window above the pages the
  native path owns (`createNavi33HostBo`). Their GPU address is their GART
  address; there is no user virtual address, no mapping call, and no
  isolation between connections.
* The native path's own memory (queue memory, firmware staging, the GART
  page table) is reserved in VRAM and published as properties.

### 2.3 The problem that decides the design

Invalidating one VMID from the CPU wedges the GFXHUB on this chip. Measured
in 0.0.59: the command processor was idle before the request, `CP_STAT`
read `0x80004000` (`CP_BUSY` and `UTCL2IU_BUSY`) from 5 us after the write,
and stayed there for the whole observation window. The invalidate engine
never acknowledged, the request never left the register, and halting the ME
and the PFP did not release the translation unit. The global pulse of
`GCVM_L2_CNTL2` does not wedge, but the hardware does not clear its bits on
this chip either, so it is not proven to invalidate anything.

Linux does not write that request from the CPU once the GFX runs. In
`gmc_v11_0_flush_gpu_tlb` the driver checks whether the KIQ or the MES
scheduler ring is ready, and if so calls `amdgpu_gmc_fw_reg_write_reg_wait`,
which hands the write to the GFX firmware. The firmware writes the
invalidate request and waits for the acknowledge. The CPU path is the
fallback for the window before the KIQ and the MES exist.

The MES scheduler runs on this card since 0.0.62, so the firmware path is
available now. The frame it needs is in the tree already:
`MESAPI_MISC__WRITE_REG` and `MESAPI_MISC__WAIT_REG_MEM` with
`WRM_OPERATION__WR_WAIT_WR_REG` are defined in `RedNavi/mes_v11_api_def.h`,
and `mesSendLate` in `RedNavi/gfx11.cpp` sends a scheduler API frame.

## 3. The target shape

```
                 VMID 0                     VMID 1 .. 7 (one per connection)
             +--------------+             +---------------------------+
 address     |  GART        |             |  page table tree in VRAM   |
 space       |  flat PTE    |             |  PDB2/PDB1/PDB0/PTB        |
             |  table       |             |  depth 3 over 48 bits      |
             +--------------+             +---------------------------+
 backing     |  queue memory|             |  host pages  -> system PTE |
             |  firmware    |             |  local VRAM  -> local PTE  |
             |  staging     |             |  user VAs    -> bridge     |
             +--------------+             +---------------------------+
 invalid.    |  global pulse|             |  per VMID, written by the   |
             |  (unchanged) |             |  MES firmware              |
             +--------------+             +---------------------------+
```

VMID 0 keeps the native path exactly as it is: the queue memory, the
firmware staging and the GART window are proven on the card and are not
touched by this work. The user VMIDs 1 to 7 are new on this card. They do
not collide with the KFD VMIDs 8 to 15, which `gfx_v11_0_init_compute_vmid`
already programs.

Virtual addresses per connection:

* lower half: `0x10000` to `2^47 - 1`, the range the bridge's user space
  allocator hands out;
* upper half: `0xffff800000000000` up to `2^64 - 4 MB`, canonical form, for
  the buffers that ask for `AMDGPU_VA_RANGE_32_BIT`.

A command buffer must lie in the lower half; a command buffer in the upper
half hangs the queue on this card (`docs/COMPAT.md`), and the bridge already
keeps to that rule.

## 4. Memory model

### 4.1 Host memory (GTT)

Unchanged in form from what the card already proves: the DMA command gives
the bus address of every page, the page table entry is a system entry with
MTYPE_UC, and the pages are wired for the whole life of the buffer. The
difference is only that the entry now goes into the connection's page table
instead of the GART table.

### 4.2 Device-local VRAM

Linux writes the MC FB offset plus the VRAM offset into the entry
(`vm_manager.vram_base_offset`, which `gmc_v11_0_vram_gtt_location` sets
from the MMHUB's `get_mc_fb_offset`). The repository currently says
something different in two places: `rn_vram_pte` in `RedNavi/gfx11.cpp`
writes the bare offset and says so in its comment, while
`navi33_address_spaces.h` computes `FB_OFFSET + offset` and requires the
MMHUB and the GFXHUB to agree on the FB offset. The Navi 32 path works with
the bare offset. Which form is right on Navi 33 is decided by reading the
two hub registers on the card during the VRAM checkpoint, not by assumption.
Both forms are implemented behind one helper so the choice is one line.

### 4.3 VRAM geometry

The Navi 32 pools are hard-coded addresses. On Navi 33 the usable VRAM
comes from the SMU (the P5 table the native path already reads): base,
size, and the CPU-visible part of it. The page tables of the user VMIDs and
the pools are carved out of that region, above the pages the native path
already reserves. The accounting lives in `navi33_vram_ledger.h` and
`navi33_allocator_carve.h`; those two modules are host-only and are where
the carve is computed.

### 4.4 The page table tree

Depth 3 over 48 bits, 512 entries per level, the same shape Linux uses:
PDB2, PDB1, PDB0, and a page table per 2 MB of address space. A pool of
table pages per VMID is needed; the Navi 32 path uses 32 MB per VMID, which
is more than enough for the first milestones and is the starting point.

## 5. TLB invalidation

### 5.1 The path

For one VMID:

1. build the request the way `gfxhub_v3_0_get_invalidate_req` does:
   `PER_VMID_INVALIDATE_REQ` = the VMID mask, `FLUSH_TYPE` 0,
   `INVALIDATE_L2_PTES`, `INVALIDATE_L2_PDE0/1/2`, `INVALIDATE_L1_PTES` set,
   `CLEAR_PROTECTION_FAULT_STATUS_ADDR` 0;
2. send it as a scheduler API frame: `MES_SCH_API_MISC` with
   `MESAPI_MISC__WAIT_REG_MEM`, `op` = `WRM_OPERATION__WR_WAIT_WR_REG`,
   `reg_offset1` = the address of `GCVM_INVALIDATE_ENG17_REQ`, `reg_offset2`
   = the address of `GCVM_INVALIDATE_ENG17_ACK`, `reference` = the request
   value, `mask` = the VMID bit;
3. the MES writes the request and waits until the acknowledge register
   holds the VMID bit;
4. the driver reads the semaphore, the acknowledge and `CP_STAT` before and
   after, and publishes them.

The register addresses, the request layout and the frame layout are taken
from `gmc_v11_0.c`, `amdgpu_gmc.c`, `amdgpu_mes.c` and `mes_v11_0.c` of the
Linux tree, and from `RedNavi/mes_v11_api_def.h`.

### 5.2 The first probe

The first checkpoint does not invalidate anything that is in use. It sends
the request for a VMID that holds no mapping, at a point where no work is
queued, and publishes the acknowledge, the semaphore and `CP_STAT` around
it. If the machinery is healthy, the acknowledge arrives with the VMID bit
set and the command processor stays idle.

### 5.3 If the firmware path wedges as well

Then the per-VMID invalidation is not available on this chip at all, and
the design falls back, in this order:

1. **Never reuse a virtual address.** The allocator hands out addresses
   from a monotonically growing cursor and never hands the same address
   twice, so no translation is ever stale for an address that is in use.
   Unmapping cannot be made safe without an invalidation, so the pages stay
   reserved until the connection closes and the memory is quarantined.
2. **The global CPU pulse** (`GCVM_L2_CNTL2`, all L1 TLBs and the L2 cache),
   which is proven not to wedge, applied to every mapping change. It is
   coarse: it costs every other VMID its translations.

Both fallbacks are worse than the firmware path and are only taken if the
firmware path is proven to wedge. The decision is taken at the first
checkpoint and written into the ladder document either way.

## 6. Components

| File | Role |
| --- | --- |
| `RedNavi/navi33_vm.h` (new) | Host-only model of the Navi 33 user VM: VMID leases, the page table tree, the table page pool, the virtual address cursor, the entry builders. No MMIO, no allocation. |
| `RedNavi/navi33_vm_invalidate.h` (new) | Host-only builder of the scheduler API frame for the invalidation, and the plan of what to read back. |
| `RedNavi/gfx11.cpp` | The hardware side: sending the frame with `mesSendLate`, programming `GCVM_CONTEXT1_*`, writing the entries into VRAM. |
| `RedNavi/kern_probe.cpp` | The user client: a connection on Navi 33 takes a VMID, its fence page lives in the VM, `RN_UC_VA_MAP` and `RN_UC_VA_UNMAP` work, submissions carry the VMID of the connection. |
| `RedNavi/rn_uapi.h` | Unchanged. Version 14 already describes the model the bridge expects; the Navi 33 path has to honour it, not redefine it. |

The Navi 32 code paths are not rewritten. The new modules are used by the
Navi 33 path; where the Navi 32 path already has an implementation of the
same thing, the two are kept apart rather than merged, because the Navi 32
path is proven on the card and must not change behaviour.

## 7. Staged checkpoints

One boot each, one behaviour each, in the order of the ladder in
`docs/NAVI33_NATIVE_BOOT_LADDER.md`. The new work goes behind
`rednavi_navi33_vm=1`; without it the boot behaves exactly as it does now.

**0.0.82, the invalidation probe.** Send one invalidation request for an
unused VMID through the MES, and publish the frame, the semaphore, the
acknowledge and `CP_STAT` before and after. Nothing else changes.

**0.0.83, one address space.** Program `GCVM_CONTEXT1_*` for VMID 1, build
its page table tree in VRAM, map one host page into it with a system entry,
and have the compute queue write the marker through a virtual address in
VMID 1. The host reads the marker back.

**0.0.84, the user client.** A connection on Navi 33 takes a VMID, its fence
page is mapped into that VM, `RN_UC_VA_MAP` and `RN_UC_VA_UNMAP` map and
unmap buffers at an address the caller picks, and submissions carry the
VMID of the connection. The bridge's `bridge_test` passes against it.

**0.0.85, device-local VRAM.** The VRAM pools on Navi 33, carved out of the
P5 geometry, with local entries for device-local buffers and CPU-visible
buffers for the ones the CPU maps.

**0.0.86, the bridge.** Mesa `bd830ce` with the Darwin patch, built with
`-Dllvm=disabled` (ACO is the default compiler and needs no LLVM), running
`vk_dispatch` against Navi 33. This is the first end-to-end Vulkan on this
card: a compute dispatch, a buffer in host memory, a virtual address, a
fence.

The triangle is not in this ladder. On gfx11 there is no standalone vertex
shader program: the vertex stage is always the merged NGG program, so a
draw needs a compiler in the loop. That is a separate piece of work with its
own risk, and it comes after the bridge is up.

## 8. Verification

* **Host tests.** `navi33_vm.h` and `navi33_vm_invalidate.h` are host-only,
  so the page table walk, the address cursor, the entry bits and the frame
  layout are covered by `tests/host/` without a GPU.
* **Gate tests.** A test that the new path is off without
  `rednavi_navi33_vm=1`, and that each stage publishes its own progress, as
  the existing `navi33_gfx_queue_gate_test.py` does for the graphics queue.
* **One boot per checkpoint**, each publishing what it did as properties on
  `RedNaviProbe`, and each with its own recovery point on the USB EFI.
* **The bridge tests** `vk_dispatch`, `vk_stress`, then the graphics tests,
  once the compute path is up.

## 9. Risks

* **The MES hangs on the wait.** The invalidation is the one place where a
  wrong step can take the whole GPU, and on this card the GPU is the
  display. The USB EFI stays the way back.
* **The firmware does not support the wait.** The MES version on the card is
  known; if the frame is refused, the api status says so and the fallback in
  section 5.3 is taken.
* **The GFXHUB needs the context configured before the first translation.**
  Linux programs the VMID contexts before any user address exists; the same
  order is kept.
* **The bridge on Navi 33 has never run.** It talks to the kext, not to the
  card, so the risk is in the kext, not in the bridge; the bridge itself is
  proven on Navi 32.
* **The VRAM geometry differs.** Navi 33 has 8 GB, not 16, and the CPU
  visible part is a different size. The pools are computed from the SMU, not
  hard-coded.

## 10. Open questions

* Which form the local VRAM entry takes on this card, the bare offset or
  the MC FB offset plus the offset (section 4.2). Answered by reading the
  two hub registers during 0.0.85.
* Whether the invalidate engine 17 is the engine Linux uses for the GFXHUB
  on this chip. The request layout matches `gfxhub_v3_0_get_invalidate_req`
  and the measurements of 0.0.58 to 0.0.60, but the engine number is worth
  one more check against `gmc_v11_0_flush_gpu_tlb`.
* How much of the GTT the bridge needs for RADV. The kext reports a host
  memory budget; RADV wants a heap of a few gigabytes.

## 11. Not in this work

* The triangle, the graphics pipeline and the presentation path on Navi 33.
  The graphics queue is up (0.0.80); a draw needs an NGG shader.
* Any change to the Navi 32 path.
* A change to the UAPI, and any change to the bridge's code.
* The `UTCL2_FAULT` burst that is still unexplained. It follows the compute
  work and does not affect the result of the work.