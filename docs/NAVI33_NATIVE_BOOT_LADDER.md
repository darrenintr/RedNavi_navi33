# Navi33 native boot ladder (`rnsmu=N`)

<!-- rn-card-note -->
> **Which card this file is about.** The **RX 7800 XT** (Navi 32, `1002:747E`, GC 11.0.3)
> named in this file is the **other** card: the one the older Navi 32 line of this
> repository was written for. The card in the machine today is the **RX 7600**
> (Navi 33, `1002:7480`, subsystem `1DA2:E452`, rev `0xCF`, 8 GB VRAM, GC 11.0.2).
> Numbers, register offsets and firmware versions measured on the Navi 32 do **not**
> hold for the Navi 33; `docs/navi33/NAVI33_HARDCODING_AUDIT.md` lists them one by one.


**Experimental. Not for automatic injection.** One checkpoint per boot, each
one strictly after the one before it was verified on the card. A checkpoint
that has not been read back from a boot is not a result.

Pinned Linux source: torvalds/linux
7475ea8b58616b33c04afb976cf0fbaad9dd63fb.

## Why a ladder and not one boot

The probe executes these stages at boot time only. Every step that writes to
the card is opt-in through a `rednavi_*` boot argument, and the native path
adds one more: `rnsmu=N` on the Navi33 PCI device `1002:7480` (RX 7600).

| `rnsmu` | What the boot does | Verified on hardware |
|---|---|---|
| 1 | PSP chain, PMFW, SMU `GetSmuVersion` | yes, 2026-11-13 |
| 2 | the same plus `SETUP_TMR` | yes, 2026-11-13 |
| 3 | the same plus the 20 remaining firmware loads, PSP fence 4 to 23 | yes, 2026-11-13 |
| 4 | the native-order tail: RLC supplements, RLC-G, `AUTOLOAD_RLC`, the SMU bring-up, `DisallowGfxOff`, then the RLC boot status | yes, 2026-11-13 (0.0.57): the PSP took all thirteen images and the autoload, and the RLC reported `BOOTLOAD_COMPLETE` |
| 5 | checkpoint 4 plus the GFXHUB, the RS64 entry points, the MES and one bounded dispatch | yes, 2026-11-13 (0.0.67): the GPU wrote the magic 0x600dc0de into a buffer of its own and the fence 0xf00df00d, read back by the CPU; the GFXHUB, the queue memory, the MMHUB invalidation, the doorbell, the RS64 entry points, the MES and the legacy compute queue are all in place (0.0.63 to 0.0.67 tell what each step showed) |

Each checkpoint keeps every earlier step. A checkpoint stops at its own
prerequisite: nothing is written past a stage that was not observed.

## The order the firmware is loaded in

Linux walks `adev->firmware.ucode[]` by index and loads each entry with its
own `LOAD_IP_FW`, so the order is the order of the `AMDGPU_UCODE_ID_*` enum
(`amdgpu_ucode.h`):

    CP_MES, CP_MES_DATA, CP_MES1, CP_MES1_DATA,
    IMU_I, IMU_D,
    RLC_RESTORE_LIST_CNTL, RLC_RESTORE_LIST_GPM_MEM, RLC_RESTORE_LIST_SRM_MEM,
    RLC_IRAM, RLC_DRAM, RLC_P, RLC_V, RLC_G
    -> psp_rlc_autoload_start right after RLC_G

`amdgpu_ucode.c` gives each of those entries its own source range and its own
size: the restore lists and the IRAM, DRAM, RLC-P and RLC-V images live
inside the *same* `gc_11_0_2_rlc.bin` container and are addressed by the
offsets of the common header v2.x. The container is one file, the PSP
requests are thirteen.

`RLC_RESTORE_LIST_CNTL` is only loaded when the header gives it a size. The
pinned Navi33 container leaves it empty, so the effective order is GPM, SRM,
IRAM, DRAM, P, V, RLC-G. The driver checks the count (six supplements) before
it loads anything; a different count stops the sequence.

The PSP firmware types (`psp_gfx_if.h`):

| Image | Type | | Image | Type |
|---|---:|---|---|---:|
| MES scheduler code | 33 | | RLC restore list CNTL | 22 |
| MES scheduler data | 34 | | RLC restore list GPM | 20 |
| MES KIQ code | 81 | | RLC restore list SRM | 21 |
| MES KIQ data | 82 | | RLC IRAM | 26 |
| IMU I | 68 | | RLC DRAM boot | 48 |
| IMU D | 69 | | RLC P | 25 |
| RLC-G | 8 | | RLC V | 7 |

## The entry points come from the headers

Nothing in the native path invents a program counter.

* The RS64 CP entry points are the `ucode_start_addr_lo/hi` of the
  `gfx_firmware_header_v2_0` of the PFP, ME and MEC images. Linux writes
  `(hi << 30) | (lo >> 2)` to `CP_*_PRGRM_CNTR_START` and `hi >> 2` to
  `CP_*_PRGRM_CNTR_START_HI` (`gfx_v11_0_config_gfx_rs64`).
* The MES program counters are the `mes_uc_start_addr_lo/hi` of the
  `mes_firmware_header_v1_0`. Linux writes `uc_start_addr >> 2` to
  `CP_MES_PRGRM_CNTR_START` (`mes_v11_0_enable`). Both the scheduler and the
  KIQ of the pinned images start at `0xfffffffff0005000`.
* In the PSP load path Linux writes **no** `CP_MES_IC_BASE`, `CP_MES_MIBASE`
  or `CP_MES_MDBASE`: those belong to the direct (backdoor) load only
  (`mes_v11_0_load_microcode`, called for `AMDGPU_FW_LOAD_DIRECT` alone).
  RedNavi's MES start follows the PSP path and writes the program counter
  and `CP_MES_CNTL` only.

The generators emit these values
(`kRNNavi33GcPfpStartLo`, `kRNNavi33MesSchedStartLo`, ...) and the probe
passes them to the native adapter; a build without the generated headers has
no entry points at all and the adapter refuses to touch the GC.

## The GC 11.0.2 register map

GC 11.0.2 uses `gfxhub_v3_0`, which includes `gc_11_0_0_offset.h`. GC 11.0.3
uses `gfxhub_v3_0_3` with `gc_11_0_3_offset.h`, where the memory hub
registers sit at different addresses (`docs/COMPAT.md`). `RedNavi/gc_regs.h`
is generated from the 11.0.3 headers, so the native path resolves the
registers that differ per ASIC (`nativeGcRegister` in `RedNavi/gfx11.cpp`).

Of the 199 registers the driver programs, **44 have a different offset in
11.0.0 and 11.0.3**, and all 44 are resolved that way, with the values of
`gc_11_0_0_offset.h` checked one by one. The base indices of those 44
registers are the same in both headers. `GCVM_L2_CNTL3_DEFAULT` is
`0x80120007` for 11.0.0 and `0x80100007` for 11.0.3; the driver picks the
one of the ASIC it runs on.

## Checkpoint 4 on the card: the RLC booted

The 0.0.57 boot (2026-11-13 20:04:33,
`docs/logs/navi33/native-init-057-smu.json`) closed checkpoint 4:

* all thirteen images accepted by the PSP (`status = 0`, fence 16 to 29), the
  `AUTOLOAD_RLC` accepted (fence 29 to 30), `DisallowGfxOff` accepted;
* every step of the Linux `smu_smc_hw_setup` sequence answered with
  `PPSMC_Result_OK` (`navi33-native-smu-setup`, six steps, no timeout);
* `bootload_status = 0xc00000bf`: bit 31 `BOOTLOAD_COMPLETE`, bit 0
  `GFX_INIT_DONE`, bit 3 `RLC_GPM_IRAM_LOADED` and bit 4 `RLC_GPM_IRAM_DONE`
  are all set;
* `cp_stat = 0`, the idle state Linux waits for;
* `rlc_bootload_complete = 1`, `blocker = 0`.

The RLC was already complete at the **first** poll, one millisecond after the
SMU bring-up.

### What this does and does not prove

It proves that the RLC boots on this card with this firmware set, and that the
whole of checkpoint 4 is reproducible. It does **not** yet separate the cause:
the 0.0.56 boot polled for 250 ms without the SMU bring-up and saw nothing,
while the 0.0.57 boot polls for the first time after the SMU bring-up has run
(whose duration was not measured). The RLC may need the SMU bring-up, or it may
simply need longer than 250 ms. Nothing in the ladder depends on the answer:
Linux performs the SMU bring-up anyway.

### The earlier attempt

The 0.0.56 boot (2026-11-13 19:34:47,
`docs/logs/navi33/native-init-056-rlc.json`) loaded all thirteen images in the
Linux order, the PSP accepted every one of them
(`status = 0`, `fence_ok = 1`, fence 16 to 29), and the `AUTOLOAD_RLC` command
was accepted as well (fence 29 to 30, `status = 0`). `DisallowGfxOff` was
accepted. Then:

* `cp_stat = 0`: the CP is idle, which is the normal state.
* `bootload_status = 0`: not `0xffffffff`, so the register is readable, but
  **every** bit is clear, including `GFX_INIT_DONE` (bit 0),
  `RLC_GPM_IRAM_LOADED` (bit 3) and `RLC_GPM_IRAM_DONE` (bit 4). The GPM
  microcode never ran.
* `imu_scratch0 = 0x0b200000`: a live value, so the graphics block is out of
  reset and its registers are readable.

The two facts are kept apart: the PSP confirmed the autoload command, the RLC
never confirmed the boot. A PSP acknowledgement is not a running engine.

### What was checked against Linux and eliminated

* The register addresses. Linux reads `adev->reg_offset[GC][0][seg] + reg`,
  with `seg` taken from `reg##_BASE_IDX` (`soc15.h`). For this card that is
  `gc0 = 0x1260` and `gc1 = 0xa000`, giving byte offsets 34432 (`CP_STAT`,
  base index 0), 244232 (`RLC_RLCS_BOOTLOAD_STATUS`, base index 1) and 229792
  (`GFX_IMU_SCRATCH_0`, base index 1). The probe reads exactly those three
  addresses.
* The command. `GFX_CMD_ID_AUTOLOAD_RLC = 0x21` (`psp_gfx_if.h`), the
  `psp_gfx_cmd_load_ip_fw` layout, and every firmware type (33, 34, 81, 82, 68,
  69, 20, 21, 26, 48, 25, 7, 8) are the Linux ones.
* The order. The thirteen images follow the declaration order of
  `enum amdgpu_ucode_id` (`amdgpu_ucode.h`), which is what Linux walks.
* The wait. Linux waits `adev->usec_timeout` (`AMDGPU_MAX_USEC_TIMEOUT`, 100 ms;
  only multiplied in emulation mode). The 0.0.56 boot waited 250 ms, so the
  window was not the problem.
* The clear state buffer. Linux programs `RLC_CSIB_ADDR_HI/LO` in
  `gfx_v11_0_rlc_resume`, which runs **after** the wait, so the CSB is not a
  precondition for `BOOTLOAD_COMPLETE`.

### The gap that was left, and what closed it

Linux's wait sits inside `gfx_v11_0_hw_init`, and `amdgpu_smu_init` runs
before it. Between the PSP autoload and the wait Linux therefore brings the
SMU up: `smu_smc_hw_setup` tells the power firmware where its driver and tool
tables are in VRAM, runs the DC BTC and enables the SMU features.

The native path never did any of that. It asked for the SMU version and
disallowed GFXOFF, and nothing else; the 0.0.56 telemetry says so in
`smu_feature_setup_performed = 0`. That is the one difference left between the
two runs, and the 0.0.57 run, which has it, boots the RLC.

### What 0.0.57 does about it

One checkpoint, one new hardware action, in Linux's order:

1. the same thirteen images and the same `AUTOLOAD_RLC`;
2. **new**: the `smu_smc_hw_setup` sequence, between the autoload and the wait:
   `SetDriverDramAddrHigh/Low`, `SetToolsDramAddrHigh/Low`, `RunDcBtc`,
   `EnableAllSmuFeatures`. The allowed feature mask is not sent: the firmware
   rejects it here (SCPM) and Linux does not send it either. The enable
   without the two table addresses made the power firmware stop answering
   messages a few seconds later, which is why the tables come first;
3. `DisallowGfxOff`, as before;
4. the wait, now 1000 ms instead of 250 ms, with `BOOTLOAD_STATUS` sampled at
   1, 100, 250, 500, 750 and 1000 ms.

The reply of every SMU step is published, so a boot that still does not boot
the RLC says which step the firmware refused.

## Checkpoint 5 on the card: the GFXHUB invalidation

The first `rnsmu=5` boot ran on 2026-11-13 with 0.0.57. Checkpoint 4 was
reproduced exactly (the RLC reported `BOOTLOAD_COMPLETE` on the first poll,
`blocker` 0), and the GFXHUB was written for the first time without hanging
the machine. The step the checkpoint stopped at was the TLB invalidation:
`rn_gart_flush()` returned -1, so no acknowledge came for the invalidation
request of engine 17.

Everything around that step worked. The queue memory was allocated, its DMA
pages were mapped into the GART, and every page table entry was read back and
compared with the value the driver wrote. The MMHUB invalidation of the same
page table was acknowledged (`0x10001`: the VMID 0 bit and the semaphore
bit). The missing acknowledge is specific to the GFXHUB.

### What was checked against Linux and eliminated

* The addresses. Linux computes the engine 17 registers from
  `regGCVM_INVALIDATE_ENG0_REQ` plus `hub->eng_distance` (1) times the
  engine number, and the address window from `eng_addr_distance` (2):
  request 0x16bc, acknowledge 0x16ce, semaphore 0x16aa, range 0x16f1 and
  0x16f2. Those are the values written at run time; the header holds the
  11.0.3 addresses and `nativeGcRegister()` maps the ones that differ to
  their 11.0.0 values.
* The field masks. The masks of the invalidate registers are the same in
  `gc_11_0_0_sh_mask.h` and `gc_11_0_3_sh_mask.h`, and every mask the
  driver uses is equal in both.
* The request. `gfxhub_v3_0_get_invalidate_req()` sets the same fields to
  the same values, `1 << vmid` for the per VMID mask.
* The engine and the window. Engine 17 is the one Linux reserves for the
  GART ("Use register 17 for GART"), and the whole 48 bit address window is
  programmed.
* The semaphore. Linux takes the invalidate semaphore on MMHUB0 only
  (`gmc_v11_0_use_invalidate_semaphore`); the GFXHUB never takes it.
* The write path. Linux writes the request with `WREG32_RLC_NO_KIQ`, which
  on bare metal ends in `amdgpu_rlc_wreg()` and is a plain MMIO write
  (`amdgpu_device_wreg` with no flags), the same write the driver makes.
  The indirect RLC path is only taken for an SRIOV virtual function.
* The wait. Linux waits `adev->usec_timeout` (100 ms) for the acknowledge;
  the driver waits the same.

What is left is structural. Linux does not drive the GFXHUB invalidation from
the CPU once the GFX runs: `gmc_v11_0_flush_gpu_tlb()` hands the request to
the GFX firmware (`amdgpu_gmc_fw_reg_write_reg_wait`, a write and a wait
emitted into the KIQ or the MES ring) as soon as the KIQ or the MES is
ready, and it skips the GFXHUB entirely while the GFX is off. The CPU path
is the one that exists before the KIQ and the MES do, and that is the path
the driver is on, because the MES is what the next step of the ladder
brings up.

### What 0.0.58 does about it

Two things: one change of behaviour, and the measurement around it.

* The acknowledge is no longer a gate. Linux does not treat it as one
  (`gmc_v11_0_flush_gpu_tlb()` returns void and only logs), and the mapping
  does not depend on it: the page table was read back page by page, and the
  flush invalidates the whole L1 TLB and the L2 cache of the GFXHUB, which
  is what a stale translation would need. `gfxhub_flush_rc` still carries
  the missing acknowledge, and `gfxhub_ack_ok` says whether it came.
* Every step of the request is published in `navi33-native-gfxhub-flush`: the
  semaphore before and after (bit 0 says whether the engine was busy), the
  request that was written and what read back, the acknowledge before and
  after, the programmed address window, and the state of the GFXHUB
  registers that `rn_gfxhub_enable()` wrote. The MMHUB numbers are in the
  same property, so the hub that answers and the hub that does not can be
  compared inside one boot.

The mapping itself is not in doubt: the pages were mapped by this driver for
the first time and every entry was read back. What is left to prove is that
the GPU can reach that memory, and that is what the MES step does.

### What the first rnsmu=5 boot showed (0.0.58)

Checkpoint 4 was reproduced exactly, the GFXHUB was written for the first
time without hanging the machine, the queue memory was mapped and read back
page by page, the MMHUB invalidation of the same page table was acknowledged
(`0x10001`: the VMID 0 bit and the semaphore bit), and the doorbell was
mapped. The step that did not work was the GFXHUB invalidation, and the
measurement says exactly how it failed:

* the engine was **free** before the request (the semaphore read 1), so
  nothing else was holding it;
* the request was written and **stayed in the register** (the read back
  equals the value written, `0xf80001`, the same value
  `gfxhub_v3_0_get_invalidate_req()` builds);
* the engine went **busy** afterwards (the semaphore reads 0) and never came
  back: the acknowledge stayed `0x10000` (the semaphore bit only, no per VMID
  bit) for the whole poll, and even the global `INVALIDATE_ALL_L1_TLBS` and
  `INVALIDATE_L2_CACHE` bits of `GCVM_L2_CNTL2` were still set after the
  write, so **the invalidation machinery of the GFXHUB did not run at all**;
* the GFXHUB register block itself is alive: every register the driver wrote
  reads back exactly (the L1 TLB control, the L2 control, the context 0
  control, the page table base), and no MMU fault is recorded;
* the command processor was **busy**: `CP_STAT` read `0x80002000`, which is
  `CP_BUSY` and `DC_BUSY`.

Linux puts the command processor to rest before it touches the GC:
`gfx_v11_0_cp_gfx_enable(adev, false)` halts the ME and the PFP and then
waits for `CP_STAT` to become 0, and only then does it program the RS64
entry points. The driver did neither, so it wrote the invalidation request
into a GC that was busy.

### What 0.0.59 does about it

* The invalidation is watched over time: the command processor, the
  acknowledge and the engine semaphore are sampled every 100 ms while the
  request waits, and published in `navi33-native-gfxhub-trail`. The question
  the first boot could not answer is whether the acknowledge ever arrives
  when the command processor falls idle.
* When the request is not acknowledged and the command processor is still
  busy, the driver does what Linux does: it halts the ME and the PFP, waits
  for `CP_STAT` to become 0, sends the request again, and then gives the
  command processor back what it took. The result of the second request, the
  wait and the state of the command processor are published next to the first
  one.
* The driver still does not program the RS64 entry points while the command
  processor is busy: the check stays, because the CP status is the only thing
  that says the GC is quiet enough to write to.

### What the second rnsmu=5 boot showed (0.0.59)

The time series turned a guess into a measurement. Before the request was
sent the command processor was **idle**: `CP_STAT` read `0x00000000`. From
5 µs after the write it read `0x80004000`, which is `CP_BUSY` and
`UTCL2IU_BUSY`, and it stayed there for the whole 800 ms window. The
request did not arrive into a busy hub: the request is what makes the
translation unit busy, and it never comes free again.

* the semaphore went from 1 to 0 and stayed 0;
* the acknowledge stayed `0x10000` (the semaphore bit only, no per VMID
  bit);
* the request stayed in the register;
* `GCVM_L2_CNTL2` still held the invalidation bits.

The way out did not work either. The driver halted the ME and the PFP the
way `gfx_v11_0_cp_gfx_enable(adev, false)` does and waited 100 ms for
`CP_STAT` to become 0; it never did (`cp_stat_after_halt` was
`0x80004000`), so the second request was never sent. Halting the command
processor does not release the translation unit.

One detail points the same way: `rn_gfxhub_enable()` writes the same global
L1 TLB and L2 cache invalidation pulse into `GCVM_L2_CNTL2` before this
request is sent, and the command processor was idle at that moment. The
global pulse does not wedge anything. The per VMID request of the invalidate
engine does.

### What 0.0.60 does about it

* The per VMID request is not sent on this path any more. It stays behind
  the boot argument `rednavi_navi33_native_gart_flush=1`, which is a
  diagnostic only. What runs instead is the global invalidation: the
  `INVALIDATE_ALL_L1_TLBS` and `INVALIDATE_L2_CACHE` bits of
  `GCVM_L2_CNTL2`, the same bits `gfxhub_v3_0_init_cache_regs()` writes.
  The register is read back afterwards to see whether the hardware cleared
  them (`gfxhub_l2cntl2_cleared`), and `gfxhub_flush_mode` says which of
  the two paths ran.
* The command processor is no longer a precondition for the RS64 entry
  points. What is checked instead is that the RLC is still the one that
  reported `BOOTLOAD_COMPLETE` at checkpoint 4. The status of the command
  processor is recorded, not waited for: a request written by the driver can
  leave the command processor busy for good, and a driver that waits for it
  can block itself.
* The RS64 entry points are read back before they are written: the program
  counter start of the PFP, the ME and the MEC, low and high. Linux does
  not program them in the PSP load path (`gfx_v11_0_cp_resume` skips the
  microcode load), so the firmware may have done it already. The driver
  writes them only when all six registers read zero, and
  `navi33-native-compute:rs64_programmed` says which of the two happened.
* The compute still stops after the GC, because `mes_step` defaults to 0.
  This boot starts no MES firmware and sends no dispatch.

### What the third rnsmu=5 boot showed (0.0.60)

The global invalidation does not wedge the hub, and the compute reached the
RS64 entry points for the first time.

* The global invalidation ran (`gfxhub_flush_mode` 0) and the command
  processor was idle before it (`CP_STAT` 0) and idle after it
  (`CP_STAT` 0), for the whole 61 ms the driver waited for the bits. The
  per VMID request did the opposite: it took the translation unit and never
  gave it back.
* The invalidation bits of `GCVM_L2_CNTL2` were **not** cleared by the
  hardware (`gfxhub_l2cntl2_after` reads 3, `gfxhub_l2cntl2_cleared` is
  0). They were not cleared by the same pulse that `rn_gfxhub_enable()`
  writes either, so the bit is not a self-clearing "the invalidation ran"
  flag on this chip. The queue memory does not need it here: those pages
  were mapped for the first time and were never accessed, so there is no
  stale translation to throw away.
* The compute stopped at step 2 with no error, and the command processor
  was idle before and after the GC constants were written.
* **The RS64 entry points were not programmed.** The PFP and the ME program
  counter read 0, which is the reset default of `CP_PFP_PRGRM_CNTR_START`
  and `CP_ME_PRGRM_CNTR_START`, and the MEC read `0x800`, which is the
  reset default of `CP_MEC_RS64_PRGRM_CNTR_START` (the register default in
  the ASIC headers is `0x00000800`). All three were at their reset value:
  nothing had programmed them.

Linux answers that last point. `gfx_v11_0_gfx_init` calls
`gfx_v11_0_config_gfx_rs64()` when the load type is
`AMDGPU_FW_LOAD_PSP` and `rs64_enable` is set, so in the PSP load path
**the driver** programs the entry points, not the firmware. The microcode
load inside `gfx_v11_0_cp_resume` is a different thing and does not run in
that path.

The guard of 0.0.60 was wrong in two ways: it compared the six registers
against zero, and the MEC default is `0x800` and not zero, so a card
without any entry point was taken for one that had them; and it read the
MEC from instance 0, while Linux writes it to instance 1.

### What 0.0.61 does about it

* The driver programs the entry points, the way Linux does in the PSP load
  path. `CP_PFP_PRGRM_CNTR_START` gets `(hi << 30) | (lo >> 2)` and
  `CP_PFP_PRGRM_CNTR_START_HI` gets `hi >> 2`, and the same for the ME
  and the MEC, followed by the pipe resets of the three processors. The
  addresses come from the firmware headers the PSP loaded: the PFP, the ME
  and the MEC all start at `0x7000000003000`.
* The values are read back before the write and compared against the
  **reset defaults** of the six registers, not against zero, and the MEC is
  read from the instance Linux writes it to. `rs64_previously_programmed`
  says whether the card already held them.
* After the write the six registers are read back again and compared with
  the values that were written: `rs64_write_ok`.
* The command processor is watched for 50 ms once the entry points and the
  GC constants are in place: `cp_stat_final` and `cp_busy_polls` say
  whether it started and whether it stayed busy. The GC fault registers are
  read at that point too, so a processor that faults right away is visible
  even though the MES is not started.
* The compute still stops after the GC (`mes_step` defaults to 0), so no
  MES firmware is started and no dispatch is sent.

### What the fourth rnsmu=5 boot showed (0.0.61)

The driver programmed the entry points, the read back after the write is the
value that was written, and nothing broke.

* `rs64_previously_programmed` is 0: the card held nothing before.
* `rs64_programmed` is 1 and `rs64_write_ok` is 1: the six registers read
  back exactly what was written, so the write landed.
* The command processor was idle before the write, after the write and at
  the end of the 50 ms watch (`CP_STAT` 0 in all three, `cp_busy_polls` 0),
  and the GC fault registers are clear.
* Checkpoint 4 reproduced, the GFXHUB, the queue memory and the doorbell
  are unchanged, and the compute stopped at step 2 with no error.

The command processor staying idle is the expected state, not a problem:
the command processor is started by the RLC and the MES, not by having an
entry point.

### What 0.0.62 does about it

* The MES is started. `rednavi_navi33_native_mes_step=1` makes the compute
  step run the first MES checkpoint: the MES area is cleared, the event log
  is cleared, the scratch address of the log is programmed, both MES pipes
  are reset, each pipe gets its program counter and both pipes are
  activated.
* Both pipes are right for this chip. `amdgpu_discovery.c` sets
  `enable_mes_kiq` for GC 11.0.2, so Linux resets and activates the KIQ
  pipe as well, and it takes the program counters from the CP_MES image
  (firmware type 33) and the CP_MES1 image (type 81), which is what the
  headers of this project hold.
* The MES bring-up gets a property of its own, `navi33-native-mes`: the
  program counter of both pipes and the version each pipe reports say
  whether the image the PSP loaded is running at all, next to the state
  the card was in before the MES was touched.

### What the fifth rnsmu=5 boot showed (0.0.62)

The MES is alive. Both of its pipes run an image the PSP loaded, and they
report different versions, which is what two different images look like.

* `mes_fw_ver0` is `0x01024075` and `mes_fw_ver1` is `0x06034122`:
  the scheduler image on pipe 0 and the KIQ image on pipe 1, each writing
  its own version into `CP_MES_GP3_LO`. The version is written by the
  firmware itself, so the firmware ran.
* `CP_MES_CNTL` reads `0x0c000000`: `MES_PIPE0_ACTIVE` and
  `MES_PIPE1_ACTIVE` are set and `MES_HALT` is clear, and the same
  register read `0x40000000` (the MES halted) before the step. Both pipes
  were started.
* The program counter of pipe 0 moved from `0x800` to `0x704c` and the
  program counter of pipe 1 moved from `0x800` to `0x4f74`, and then
  both stood still. A program counter that stands still is the state of a
  firmware that waits for work.
* No GC fault: the fault status and the fault address are clear.
* The command processor was idle before the MES start, and the compute
  stopped at step 2 with no error.

Two numbers in the same boot looked like problems and are not:

* `CP_ME_CNTL` reads `0x01000000`, and bit 24 of that register is
  `CE_HALT`, the compute engine. Linux does not write that bit either; it
  is the state the firmware leaves the card in before a compute queue
  exists. `CP_MEC_RS64_CNTL` reads `0x3c000000`, the value Linux has
  after its bring-up, and `MEC_HALT` is clear in it.
* `RLC_CP_SCHEDULERS` reads `0x00003038` before the MES starts, and
  `0x000030e8` is what the KIQ setting writes into it: the low byte is
  `(me << 5) | (pipe << 3) | queue` plus `0x80`. The card's value and
  Linux's value are the same register with the KIQ selected.

### What 0.0.63 does about it

* The KIQ queue is registered. `rednavi_navi33_native_mes_step=2` runs the
  second MES checkpoint: the RLC is told which queue is the KIQ, the
  compute MQD is written, the KIQ ring is filled with the NOP `0xffff1000`
  and the queue is registered through the `CP_HQD` registers. The
  `RLC_CP_SCHEDULERS` write is the same as Linux's
  `gfx_v11_0_kiq_setting`, down to the `(me << 5) | (pipe << 3) | queue`
  and the `| 0x80`.
* The result is read back. The queue is registered, so the command
  processor may pick it up on its own: after a short wait the read pointer
  of the KIQ ring, the active bit of the queue and the program counter of
  both MES pipes are read again. A read pointer that moved says the ring is
  being consumed, and a program counter that moved says the firmware is
  running. `mes_kiq_rptr`, `mes_kiq_active` and `mes_p0_pc_after` and
  `mes_p1_pc_after` are published.

### What the sixth rnsmu=5 boot showed (0.0.63)

The KIQ queue is registered, and nothing consumed it, which is the right
state before anything has been submitted to it.

* `mes_kiq_active` is 1: the queue is active.
* `mes_kiq_doorbell_ctl` is `0x40000060`: the doorbell is enabled and its
  offset is 24 dwords. That is `AMDGPU_NAVI10_DOORBELL_MES_RING1` (0x0c)
  doubled, the same value Linux gives the KIQ of the MES pipe, so the queue
  and the doorbell agree.
* `mes_kiq_rptr` is 0 and the program counter of both pipes did not move
  between the start and 50 ms later. Nothing had been submitted to the ring
  yet, so nothing consumed it.

### What 0.0.64 does about it

* The scheduler is mapped. `rednavi_navi33_native_mes_step=3` runs the
  third MES checkpoint: the scheduler's MQD is written and a
  `MAP_QUEUES` packet is submitted to the KIQ ring, with the NOP padding
  the KIQ ring needs. The result is the active bit of the scheduler queue,
  the read pointer of the KIQ ring, the HQD the KIQ made of the scheduler's
  MQD and the program counter of both pipes.
* The MES event log is read out. The firmware writes into that log ring, so
  its first sixteen words are published as `mes_log0` to `mes_log15`.
  When the firmware does not do what it is told, that is where it says why.

### What the seventh rnsmu=5 boot showed (0.0.64)

The `MAP_QUEUES` packet was submitted and the KIQ did not take it. The KIQ
did not consume anything at all: neither the map nor the ring test.

* `mes_step` is 3, so the third checkpoint ran to its end.
* `mes_sched_active` is 0: the scheduler queue was not loaded.
* `mes_kiq_rptr` is 0: the KIQ ring was not consumed. On the 7800 XT the
  same packet left the read pointer at 8.
* `mes_ktest0` is `0xca87edead`: the marker the driver wrote into
  `SCRATCH_REG0` is still there, so the `WRITE_DATA` packet that was to
  put `0xdeadbeef` into it through the ring did not run.
* `mes_ktest1` is `0x4f74`, the value the KIQ pipe had before the test:
  the pipe never left its idle loop.
* `mes_log0` to `mes_log15` are all 0: the MES event log is empty.
* No GC fault: `mes_fault_status` is 0.

A packet the firmware had rejected would still have been consumed, and the
queue would have moved on. Nothing moved at all, which points at the
doorbell: it is written into the BAR, and the queue never hears of it.

### What 0.0.65 does about it

The doorbell steering entries are written, the way Linux writes them.

* Linux writes the two S2A doorbell entries in `gfx_v11_0_gfx_init`
  (`nbio_v4_3_gc_doorbell_init`), for every gfx11 chip:
  `S2A_DOORBELL_ENTRY_0_CTRL` 0x30000007 and `S2A_DOORBELL_ENTRY_3_CTRL`
  0x3000000d. They are what points the doorbell BAR at the GC. On the
  7800 XT they read 0 before the driver writes them, so the card does not
  come up with them, and the Navi32 bring-up had to write them to get a
  doorbell through. The native Navi33 path enabled the aperture but never
  wrote the entries: a write into BAR2 stayed in the BAR and no queue was
  woken.
* The values before and after the write are published as
  `navi33-native-doorbell`: `aper_en_before`, `s2a0_before`,
  `s2a3_before`, `aper_en_after`, `s2a0_after`, `s2a3_after` and
  `length_kb`.
* The chain that wakes the KIQ is read from its own ends and published in
  `navi33-native-mes`: the doorbell word read back from the BAR
  (`mes_db_readback`), the write pointer of the KIQ queue
  (`mes_kiq_wptr_lo`), its queue status (`mes_kiq_pq_status`) and the
  first eight dwords of the KIQ ring (`mes_kiq_ring0` to
  `mes_kiq_ring7`), which hold the `MAP_QUEUES` packet exactly as the
  firmware finds it.

### What the eighth rnsmu=5 boot showed (0.0.65)

The doorbell arrived and the KIQ took the packet. The scheduler queue is
loaded.

* `navi33-native-doorbell`: `aper_en_before`, `s2a0_before` and
  `s2a3_before` are all 0, so the card comes up with the doorbell
  steering entries unset, exactly as on the 7800 XT. After the write they
  read 0x30000007 and 0x3000000d, the values Linux writes.
* `mes_kiq_rptr` is 256: the KIQ consumed the `MAP_QUEUES` packet and its
  padding. It was 0 before.
* `mes_ktest0` is `0xdeadbeef`: the ring test wrote the value into
  `SCRATCH_REG0` through the KIQ ring, so the marker `0xcafedead` the
  driver wrote before it is gone.
* `mes_sched_active` is 1: the scheduler queue is loaded.
* `mes_kiq_doorbell_ctl` is `0xc0000060`: `DOORBELL_HIT` is set, so the
  hardware took the doorbell. It was `0x40000060` before.
* `mes_kiq_pq_status` is 2: `CP_PQ_STATUS.DOORBELL_ENABLE` is set on the
  KIQ queue.
* `mes_kiq_ring0` to `mes_kiq_ring7` are the `MAP_QUEUES` packet as it
  lies in the ring: `0xc005a200` (PACKET3, MAP_QUEUES, five dwords),
  `0x34080000` (ME 2, engine select 5, one queue), `0x58` (the doorbell
  offset, 22 dwords), the MQD and write pointer addresses, and the NOP
  padding. That is the encoding of the `nvd.h` macros bit for bit.
* `mes_db_readback` is `0xffffffff`: the doorbell aperture reads back as
  all ones, so the doorbell word cannot be read from the host side.
* `compute_error` is 0 and `blocker` is 0. `policy_blocker` is 9, the
  interrupt owner: the policy asks for an owner of the interrupt before
  a queue may start, and that is the next gate after the MES.

So the cause of the lost `MAP_QUEUES` was that the doorbell BAR was never
pointed at the GC: the entries that do that were not written, and the card
does not come up with them.

### What 0.0.66 does about it

The fourth MES checkpoint runs.

* `rednavi_navi33_native_mes_step=4` sends `SET_HW_RESOURCES` and, since
  the scheduler firmware is 0x475 and not below 0x52,
  `SET_HW_RESOURCES_1`. Each frame is followed by a
  `QUERY_SCHEDULER_STATUS` whose fence proves that the scheduler got
  through it. The frame is the one of `mes_v11_0_set_hw_resources`:
  the VMID masks 0xff00, the compute, graphics and SDMA queue masks
  0xc, 0x2 and 0xfc, one aggregated doorbell per priority level, the
  five GC, MMHUB and OSSSYS register bases, and the event log area.
* The proof is published: `mes_hw_res_ok`, `mes_ring_fence` (the fence
  the scheduler wrote), `mes_api_status` and `mes_hw_res1_status`.
* The HQD the firmware made of the scheduler's MQD is published
  (`mes_sched_hqd0` to `mes_sched_hqd9`): the queue base, the MQD base,
  the queue control, the doorbell control, the read and write pointers,
  the active bit and the two address registers. It says what the
  firmware understood of the MQD image this driver wrote.
* When the scheduler does not answer, the state it saw is published as
  `mes_ring_head0` to `mes_ring_head7`: the first words of the scheduler
  ring, its read and write pointer words, the fence and the completion
  word.

### What the ninth rnsmu=5 boot showed (0.0.66)

The scheduler took the hardware resources and answered both frames.

* `mes_hw_res_ok` is 1: `SET_HW_RESOURCES` was accepted.
* `mes_ring_fence` is 2: the fence of the second frame, the
  `QUERY_SCHEDULER_STATUS` that follows `SET_HW_RESOURCES_1`, reached its
  value. The scheduler ran through both frames.
* `mes_api_status` and `mes_hw_res1_status` are 1: both frames wrote
  their completion word.
* `mes_sched_active` is still 1 and `mes_ktest0` is still `0xdeadbeef`:
  the scheduler queue is loaded and the KIQ ring still works.
* `mes_sched_hqd0` to `mes_sched_hqd9` are the ten registers of the
  scheduler queue as the firmware programmed them: the ring base
  `0xff010000` and its high word `0x7f`, the MQD base `0x222000` (ours),
  the queue control `0xd82000ac` (queue size 44, read pointer block
  size 10, unordered dispatch, private state, kernel queue, no read
  pointer update), the doorbell control `0x60000018` (offset 6 dwords),
  the read and write pointers 0, the active bit 1, and the two address
  registers `0x221000` and `0x221008` (ours).

The firmware took the two address words of our MQD and the MQD base, but
programmed the ring base, the queue size and the doorbell of the queue
itself. Its ring base is not the one we gave it (our ring is at
`0x7fff00225000`, so the queue base would be `0x7fff002250`), and it is
not inside the window our page table maps. Why the firmware puts the
scheduler queue somewhere else is not known; the frames the driver sends
are still answered, so the scheduler reads them from the ring we gave it.

* `mes_log0` to `mes_log15` are still 0 and there is no GC fault.
* `compute_error` and `blocker` are 0, `policy_blocker` is still 9: the
  interrupt owner. The bring-up policy is a report, and it asks for an
  owner of the interrupt before a queue may start.

### What 0.0.67 does about it

The fifth MES checkpoint runs: a legacy kernel compute queue is mapped
through the scheduler.

* `rednavi_navi33_native_mes_step=5` sends `SET_RESOURCES` on the KIQ
  ring (the queue mask of every queue, as `amdgpu_gfx_mes_enable_kcq`
  does), the ring test again, and then the `ADD_QUEUE` frame of
  `mes_v11_0_map_legacy_queue`: the pipe and the queue, the doorbell
  offset 6 dwords, the MQD and write pointer addresses, the compute queue
  type and `map_legacy_kq`. The frame is answered with a
  `QUERY_SCHEDULER_STATUS` whose fence proves it.
* The ten registers of the queue the scheduler mapped are published
  (`mes_q_hqd0` to `mes_q_hqd9`), with `mes_q_pipe` and `mes_q_queue`:
  they say what the firmware made of the MQD of the compute queue, and
  whether it took our ring base the way it took the two address words of
  the scheduler's MQD.
* When the queue is mapped, the dispatch follows: a shader in the
  workspace, an indirect buffer, and a fence that the GPU has to write.
  That fence is the last proof checkpoint 5 asks for.

### What 0.0.68 does about it

The tenth rung: the result of the compute leaves the driver and reaches a
user process.

* The native path allocates a second host buffer next to the queue memory: one
  page of its own, at GART page 692 (the workspace ends at 691). It is mapped
  into the VMID 0 page table like the workspace and its PTE is read back
  before the invalidation that follows, so the hub sees both pages.
* The dispatch writes into that buffer instead of into a slot of the
  workspace. What the GPU writes (0x600dc0de) is therefore in a buffer a
  program can map and read.
* The user client works on this card now. It did not before: the driver kept
  the doorbell BAR of the Navi 32 path, which this card does not have, and
  the buffers of a connection were wired into the Navi 32 GART window (base
  0x2000000000, page table at VRAM 0x0c100000), which this card does not have
  either. On Navi 33 a connection has one address space (VMID 0), no
  per-connection fence, and one memory type that is not a handle:
  `RN_UC_MEMORY_COMPUTE_OUT`, the buffer the native path computed into.
  Nothing of the Navi 32 path is called on this card: no GPU VM, no Navi 32
  GART window, no doorbell keep.
* `RN_UC_BO_CREATE` is refused on this card (`kIOReturnUnsupported`): a
  buffer of a connection needs the GART side of the driver, which is the next
  rung.

What it does not do: it submits nothing from user space and gives a
connection no buffer of its own. The program reads a buffer the driver owns.

### What the tenth rnsmu=5 boot showed (0.0.68)

The buffer the GPU wrote into is a buffer of its own, and the card filled it:
`navi33-native-user-buffer` says `mapped = 1`, `verified = 1`,
`page = 0x2b4` (692, the page after the workspace) and
`gpu_va = 0x7fff002b4000`, the address in the GART window. The dword in it is
`0x600dc0de`, the value the shader was told to write; the pre-fill was
`0xdead0000`, and the dispatch's own fence is still 0xf00df00d with
`output_before = 0xdead0000` and `fault_status = 0`. So the GPU wrote into
the user-visible page, and the driver read it back from the same host memory.

The user program could not open the connection, though: `IOServiceOpen`
answered 0xe00002c7. That is `kIOReturnUnsupported`, and it is what IOKit
reports when `newUserClient` did not answer with success. The reason is
`gpuLive`: that flag says the memory hub is on and the GART window is set
up, and it is set in the Navi 32 path only. On Navi 33 the native path never
sets it, so the guard at the top of `newUserClient` refused every connection
before the Navi 33 branch was even reached.

### What 0.0.69 does about it

The guard at the top of `newUserClient` is now the card's own: on Navi 33 a
connection is refused until the native path is up (`navi33NativeReady`), and
on Navi 32 nothing changes (`gpuLive` and `doorbellKeep`).

Nothing else of the 0.0.68 boot needed a change: the buffer, its mapping, the
PTE read back and the value the GPU wrote into it were all as intended.

### What the eleventh rnsmu=5 boot showed (0.0.69)

The connection opens now, and a program reads the GPU's own result out of the
buffer the driver computed into.

* `tools/native_boot/navi33_uc_read.c` opened the user client, called
  `RN_UC_INFO` (version 11, `gart_base` 0x7fff00000000, `doorbell_mapped`
  1, `vmid` 0), mapped the buffer with `RN_UC_MEMORY_COMPUTE_OUT` (4096
  bytes) and read its first dword: **0x600dc0de**, the value the shader was
  told to write. The pre-fill was 0xdead0000, so the two cannot be mistaken
  for each other. The program answered PASS, twice, in two separate processes
  with two different mappings
  (`docs/logs/navi33/navi33-uc-read-069.txt`).
* `navi33-native-user-buffer` says the same from the kernel's side:
  `mapped = 1`, `verified = 1`, `page = 0x2b4`,
  `gpu_va = 0x7fff002b4000`, `value = 0x600dc0de`.
* The dispatch itself is unchanged: `fence = 0xf00df00d`,
  `fault_status = 0`, `output_before = 0xdead0000`.

So on this card the chain a Mesa backend needs is there end to end: host
memory a program owns, wired into the GART, written by the GPU, and read back
by the program. What is not there yet: a buffer of the connection's own (the
driver owns this one) and a submit from user space.

### What 0.0.70 does about it

The twelfth rung: the buffer is the connection's own, and the program asks for
the compute.

* The dispatch is now a function of its own (`rn_navi33_run_marker`): the
  boot path and the user client's request path run the same code, so a buffer
  of a program goes through exactly what the boot-time buffer went through.
* A connection can ask for a buffer of its own (`RN_UC_BO_CREATE`). On Navi
  33 it is wired into the GART window the native path opened, above the pages
  the native path owns (the first is page 693), and its PTE is read back
  before it is handed out. The pages are new to the hub, so they need no
  invalidation, the same reason the queue memory needs none.
* `RN_UC_NATIVE_COMPUTE` runs the diagnostic dispatch into that buffer and
  waits for the GPU's fence: the answer is the value, the value before it,
  the fence, how often the fence was read and where the GPU wrote.
* The program (`tools/native_boot/navi33_uc_read.c own`) asks for a buffer,
  asks for the compute, maps the buffer and reads it.

What it still does not do: the program does not build the command buffer
itself. The driver still builds the shader and the indirect buffer, so the
program cannot yet choose what the GPU computes.

### What the twelfth rnsmu=5 boot showed (0.0.70)

The buffer is the connection's own now, and the program asks for the compute.

* `RN_UC_BO_CREATE` answered a buffer of the connection: handle 1, `gpu_va`
  0x7fff002b6000, 4096 bytes. The page is 0x2b6 (694), the one after the
  native output buffer (692) and the first the allocator hands out. The next
  run of the same program got 0x7fff002b7000 and the one after that
  0x7fff002b8000: the addresses are never reused (docs/COMPAT.md on
  remapping).
* `RN_UC_NATIVE_COMPUTE` answered `status 0`, `value 0x600dc0de`,
  `value_before 0xdead0000`, `fence 0xf00df00d`, `submit_rc 0`,
  `polls 2`: the driver ran the same dispatch as the boot, on the queue the
  native path mapped, into the buffer of the program.
* The program mapped its own buffer and read 0x600dc0de out of it. PASS.
* The boot-time buffer is unchanged: `navi33-native-user-buffer` says
  `verified = 1`, `value = 0x600dc0de`.

So the queue is not one-shot: the same compute queue took a second and a
third dispatch, each into a different buffer, and each wrote the value the
driver asked for.

The program found one thing on the way, and it was in the program: the first
run reported FAIL although the value was right, because its helper returned 0
for success and the caller read 0 as failure. The kext and the card were
never in question.

### What 0.0.71 does about it

The thirteenth rung: the program builds the command buffer itself.

* A program has to know where the compute state registers are on this card,
  and that is a property of the chip, not of the driver. `RN_UC_COMPUTE_CAPS`
  (new in UAPI version 12) answers with the six addresses a `SET_SH_REG`
  packet names for a compute state (`pgm_lo`, `pgm_rsrc1`, `pgm_rsrc3`,
  `start_x`, `num_workgroups_x`, `resource_limits`) and the base of the GC
  segment. The driver takes them from `rn_compute_state_addresses()`, the
  same function its own dispatch uses, so the two cannot drift apart.
* The program writes the GFX11 shader (the same diagnostic shader the driver
  used, 11 dwords) and the PM4 that sets the state and dispatches (34 dwords)
  into a buffer of its own, and hands the address of that buffer to
  `RN_UC_SUBMIT`. Nothing of the command buffer is built by the driver
  any more: the program chooses the shader, the address it writes to and the
  workgroup count.
* On Navi 33 a submitted command buffer has to lie inside one of the
  connection's own GART buffers (`inGartBuffer`), not in a mapped address
  space: this card has one address space (VMID 0) and no per-connection
  mapping. On Navi 32 the same check is `inMap`.
* The submit goes to the compute queue the native path mapped, with the same
  packets the driver uses: the indirect buffer, then `RELEASE_MEM` of the
  sequence number. The fence page of the connection is a buffer of the
  connection's own on Navi 33 (on Navi 32 it is a buffer in the GPU VM), so
  the GPU can write the sequence number into it.
* The program (`tools/native_boot/navi33_uc_submit.c`) asks for the caps,
  asks for a buffer, maps it, writes the shader and the command buffer into
  it, submits it, waits for the fence and reads the result.

What it still does not do: the shader is a fixed one, there is no assembler
on this machine, the dispatch is one workgroup of one lane, and there is no
command buffer parser, no queue scheduler and no more than one buffer in
flight.

One hazard to close in a later rung: the watchdog of `RN_UC_WAIT_SEQ` calls
the **Navi 32** queue reset (`resetQueue`, which drives the Navi 32 SDMA
queue) when the fence has not moved for `rednavi_hang_ms`. On this card the
compute queue belongs to the MES, and that reset is not the right thing to
run here. The program of this rung waits 2000 ms and the default hang time is
8000 ms, so the watchdog cannot fire; a program that waits longer than
`rednavi_hang_ms` would reach it. The gate belongs there before a program
that waits long is written.

### What the thirteenth rnsmu=5 boot showed (0.0.71)

The program builds the command buffer itself, and the GPU runs it.

* The boot is the usual one: `navi33-native-compute` says `verified = 1`,
  `output = 0x600dc0de`, `output_before = 0xdead0000`,
  `fence = 0xf00df00d`, `q_active = 1`, `add_queue_ok = 1`,
  `mes_step = 5`, `submit_rc = 0`, `fault_status = 0`, and
  `policy_blocker = 9` (the interrupt owner is still missing).
* The driver answered `RN_UC_COMPUTE_CAPS` with the compute state of this
  card: `pgm_lo 0x0000020c`, `pgm_rsrc1 0x00000212`,
  `pgm_rsrc3 0x00000228`, `start_x 0x00000204`,
  `num_workgroups_x 0x00000207`, `resource_limits 0x00000215`,
  `gc_base 0x00001260`. The program needed no register map of its own.
* The program asked for a buffer (handle 1, `gpu_va 0x7fff002b6000`, 4096
  bytes), mapped it, wrote the GFX11 shader (11 dwords at offset 0x400) and
  the PM4 (34 dwords at offset 0) into it, and gave the driver the address of
  the command buffer. The result was to be at offset 0x300, the address the
  program put into the shader itself.
* `RN_UC_SUBMIT` took the buffer and answered seq 1; `RN_UC_WAIT_SEQ`
  answered `reached 1`, `status 0`.
* The program's own buffer holds **0x600dc0de** at the offset it chose. The
  GPU ran the command buffer the program built. PASS
  (`docs/logs/navi33/navi33-uc-submit-071.txt`).
* The queue is not one-shot: the program ran six times in this boot, each
  time with its own page (0x7fff002b6000, 0x7fff002bb000, 0x7fff002bd000,
  0x7fff002bf000, 0x7fff002c1000, 0x7fff002c3000), each one a PASS. The
  addresses are never reused, and each connection starts its own sequence
  numbers at 1.
* The older paths are unchanged: `navi33_uc_read` still reads 0x600dc0de
  from the native output buffer, `navi33_uc_read own` still has the driver
  compute into a buffer of its own. Both PASS.

So the chain a Mesa backend needs is complete up to the shader: a program can
ask the driver where the compute state is, build a command buffer in its own
memory, submit it to the compute queue and wait for the GPU's fence. What is
not there yet: a shader of the program's own (the one in the program is the
diagnostic one; this machine has no GFX11 assembler), more than one workgroup
of one lane, more than one buffer in flight, and the interrupt owner
(`policy_blocker = 9`).

### What 0.0.72 does about it

The fourteenth rung: a queue that stops making progress must not be reset
with the Navi 32 reset on this card.

* The reset the driver has (`RedNaviProbe::resetQueue`) drives the Navi 32
  SDMA queue. On Navi 33 the compute queue belongs to the MES and that reset
  does not exist on the card: running it there would touch registers the
  firmware owns.
* The decision is pure policy in a new header,
  `RedNavi/rn_queue_hang_policy.h`: `inspect()` says what may be done on a
  card, `lostRange()` says which sequence numbers did not run, and
  `countLost()` says how many. The header has no driver dependency, and the
  kernel only applies what it decides.
* Two call sites were open:
  * The watchdog of `RN_UC_WAIT_SEQ`: when the fence has not moved for
    `rednavi_hang_ms` the queue is stuck. On Navi 33 the reset is not run.
    The work that was queued is reported as lost instead: the fence of the
    connection moves to the last number it submitted and the numbers in
    between are marked lost, so a program that waits is told
    `RN_UC_SEQ_LOST` (the work did not run) instead of waiting for ever.
  * `RN_UC_QUEUE_RESET`, which a client may ask for at any time: on Navi 33
    it is refused with `RN_UC_RESET_UNSUPPORTED` (0xfe) and nothing is
    touched.
* The counters are a property, `navi33-queue-stall` (`stalls`, `lost`,
  `seq`, `reset`, `refused_resets`), because IOLog does not always reach
  the log and a stall that cannot be seen cannot be diagnosed.
* The UAPI version is 13: a method can now answer that there is no reset on
  this card.

What it still does not do: there is no reset for the MES queue at all. A
queue that is stuck on this card stays stuck until the next boot, and only
the connections that wait learn that their work was lost. A reset for the MES
queue (re-running `MAP_QUEUES` and the ring setup) is a later rung.

The tests:

* `tests/host/rn_queue_hang_policy_test.cpp`: the policy (Navi 32 may
  reset, Navi 33 may not) and the arithmetic of the lost range (the compute
  ring, the graphics ring with its bit 31, the empty range and the wrap at
  2^31).
* `tests/host/navi33_queue_hang_gate_test.py`: the kernel consults the
  policy, the reset call sits behind the decision that allows it, the Navi 33
  branch of the watchdog does not call it, and the explicit reset is refused
  before the reset it keeps away from.

### What the fourteenth rnsmu=5 boot showed (0.0.72)

A queue that stops making progress is not reset with the Navi 32 reset on
this card.

* The boot is the usual one: `navi33-native-compute` says `verified = 1`,
  `output = 0x600dc0de`, `fence = 0xf00df00d`, `q_active = 1`,
  `add_queue_ok = 1`, `mes_step = 5`, `policy_blocker = 9`.
* The new property is there at boot: `navi33-queue-stall` says
  `stalls = 0`, `lost = 0`, `seq = 0`, `reset = 0`,
  `refused_resets = 0`.
* The refusal is real. `tools/native_boot/navi33_uc_reset.c` asked the
  driver to reset the compute queue and got `status 254 (0xfe)`
  (`RN_UC_RESET_UNSUPPORTED`), `resets 0`, `lost 1..0`: nothing was
  reset and nothing was touched. The property counted it:
  `refused_resets = 1`
  (`docs/logs/navi33/navi33-uc-reset-072.txt`).
* The three older paths are unchanged: `navi33_uc_submit` still has the GPU
  run the command buffer the program built (0x600dc0de in its own buffer),
  `navi33_uc_read` still reads the marker out of the native output buffer,
  `navi33_uc_read own` still has the driver compute into a buffer of its
  own. All PASS, and the driver reports version 13.

What is **not** proven on the card is the watchdog branch itself: a queue that
stops making progress cannot be produced on purpose without hanging the card,
so the branch that reports the work as lost is covered by the host test of the
policy and by the source audit, not by a run on the card.

### What 0.0.73 does about it

The fifteenth rung: the queue of this card has a reset of its own.

* The Navi 32 reset drives the Navi 32 SDMA queue and does not exist on this
  card. The Navi 33 queue belongs to the MES, and the MES has an API for
  exactly this: the scheduler takes a queue away (`MES_SCH_API_REMOVE_QUEUE`,
  what `amdgpu_mes_stop_queue` sends) and maps it again
  (`MES_SCH_API_ADD_QUEUE`).
* `rn_navi33_mes_reset()` (in `RedNavi/gfx11.cpp`) replays the mapping of
  the bring-up without the rest of the bring-up:
  1. the scheduler is asked to take the queue away (`REMOVE_QUEUE`, with
     `unmap_legacy_queue`),
  2. the MQD is written again. The same write empties the software ring and
     puts its two pointers back to zero (`writeComputeMqdImage`), so the
     queue ends up exactly as it was after the bring-up. Without that the GPU
     would run the packets of the round before again, because the ring starts
     at zero,
  3. the KIQ is told about the queues again (`SET_RESOURCES` on the KIQ
     ring, as `amdgpu_gfx_mes_enable_kcq` does before it maps the legacy
     queue),
  4. the queue is mapped again (`ADD_QUEUE`, with the MQD and the write
     pointer of the queue),
  5. the HQD that carries the queue is looked for again, because the
     scheduler may have picked another one.
* The policy (`RedNavi/rn_queue_hang_policy.h`) grew a third action:
  `ResetMesQueue`. On Navi 33 the watchdog of `RN_UC_WAIT_SEQ` and the
  explicit `RN_UC_QUEUE_RESET` now do this instead of refusing.
* The work that was queued when the queue was reset did not run, so the
  numbers between the fence and the last submitted one are marked lost and
  the fence of the connection moves to the last submitted number, exactly as
  the Navi 32 reset does it for every connection.
* The counters of the resets are in the property `navi33-queue-stall`
  (`mes_resets`).

What it still does not do: it cannot recover a queue that is stuck in the
hardware. The scheduler is asked to take the queue away, and if it does not
answer, the reset fails (`RN_NAVI33_COMPUTE_REMOVE_FAILED`) and the work is
reported as lost. A queue that hangs in the GPU's own machinery is still a
card that has to be rebooted.

The tests:

* `tests/host/navi33_mes_reset_test.cpp`: the actual driver, compiled into
  the test, is reset against a host-backed workspace. The test checks the
  frames the driver sends (the opcode, the queue, the doorbell, the MQD and
  the write pointer), the state of the ring afterwards (empty, both pointers
  at zero, the MQD written), that the HQD is found again, and the two failure
  paths: a scheduler that does not answer (the reset fails and the queue is
  left untouched) and a card that is not a Navi 33.
* `tests/host/rn_queue_hang_policy_test.cpp`: the policy of the three
  actions and the arithmetic of the lost range.
* `tests/host/navi33_queue_hang_gate_test.py`: the kernel consults the
  policy, and the Navi 33 branches call the MES reset and not the Navi 32 one.

### What the fifteenth rnsmu=5 boot showed (0.0.73)

The queue of this card has a reset of its own, and the queue works again
after it.

* The boot is the usual one: `navi33-native-compute` says `verified = 1`,
  `output = 0x600dc0de`, `fence = 0xf00df00d`, `q_active = 1`,
  `add_queue_ok = 1`, `mes_step = 5`, `submit_rc = 0`,
  `fault_status = 0`, `policy_blocker = 9`.
* `tools/native_boot/navi33_uc_reset.c` ran a command buffer, asked for the
  reset and ran another one:
  * before the reset: the program built a command buffer, the GPU ran it, the
    program's own buffer holds **0x600dc0de**,
  * the reset: `status 0` (`rn_uc_reset_result.status` is 0 when the queue
    was reset and mapped again), `resets 1`, `lost 2..1` (nothing was in
    flight: the range is empty),
  * after the reset: the program built a second command buffer, the GPU ran
    it again, **0x600dc0de**.
  The card did not hang: the scheduler took the queue away and mapped it
  again.
* The reset is repeatable: a second `navi33_uc_reset` answered `status 0`
  again (`resets 2`) and the queue ran the work after it as well. The
  property counted both: `navi33-queue-stall` says `mes_resets 0x1` after
  the first and `mes_resets 0x2` after the second, with `stalls = 0` and
  `lost = 0`.
* The three older paths are unchanged: `navi33_uc_submit`,
  `navi33_uc_read` and `navi33_uc_read own` all PASS
  (`docs/logs/navi33/navi33-mes-reset-073.txt`).

What is **not** proven on the card: the watchdog branch. A queue that stops
making progress cannot be produced on purpose without hanging the card, so
the branch that resets it is covered by the host test of the actual driver and
by the source audit, not by a run on the card. And a queue that is stuck in
the GPU's own machinery is still a card that has to be rebooted: the reset
asks the scheduler to take the queue away, and it cannot make the firmware
forget a queue that has hung.

### What 0.0.75 does about it

The sixteenth rung: the fence of the queue is announced by the card, not by a
poll.

0.0.74 tried this and the owner never came up. The reason was in the driver,
not in the card: the setup asked the policy whether it might own the
interrupt *before* the ring of the interrupt handler existed, and the policy
rightly said no, so the setup stopped before it touched the card at all. The
property `navi33-irq` was never published, which is what the boot showed.
The platform was never asked for an interrupt source either, so 0.0.74
cannot say whether macOS offers one for this card at all.

0.0.75 fixes the order and makes the setup report what it did:

* The policy is a state machine now (`RedNavi/navi33_irq_owner.h`): it says
  which step comes next — map the ring, look for a source, program the
  hardware — and the driver walks those steps in that order. The driver
  cannot ask a question that the policy answers from a state which does not
  exist yet.
* Owning the interrupt and the delivery of the interrupt are two things now.
  The driver owns the interrupt when the ring of the interrupt handler is
  programmed and the pipe raises the end-of-pipe interrupt: the card writes
  its entries into host memory and the driver reads them there. The
  platform delivers the interrupt when macOS gives the card an interrupt
  source. A card without a source is still owned; the wait then ends on the
  entries the card wrote.
* The three things Linux does, in the same order:
  1. the ring of the interrupt handler of the OSSSYS block is programmed
     (`ih_v6_0_enable_ring`: the ring in the address space of the card, the
     write pointer written back to memory, the read pointer re-armed),
  2. the interrupt is enabled in the pipe (`CP_ME1_PIPE0_INT_CNTL`,
     `TIME_STAMP_INT_ENABLE` and `GENERIC0_INT_ENABLE`, the two bits
     Linux sets in `gfx_v11_0_set_compute_eop_interrupt_state`),
  3. an interrupt source is attached to the card, when the platform has one.
* Two deviations from Linux, both written down in the code: the dummy read
  of the NBIO is switched off (this driver has no dummy page for it; Linux
  reads one when the interrupt is not message-signalled), and the read
  pointer always re-arms the interrupt (this driver has no doorbell for the
  read pointer; Linux rings one).
* The entries arrive as the client `GRBM_CP` (0x14) with the source
  `CP_EOP_INTERRUPT` (181), the pair Linux names in
  `soc15_ih_clientid.h` and `irqsrcs_gfx_11_0_0.h`. The entry is 32
  bytes: the client, the source and the ring of the interrupt in the first
  word, the timestamp in the next three, and the doorbell offset of the
  queue in the fifth (`amdgpu_ih_decode_iv_helper`).
* The ring is in the GART window, so the card writes its entries into host
  memory and the driver reads them through its own mapping. The ring and
  the word the card writes the write pointer back to are two pages of that
  window: the word must not lie in the ring, because the card writes the
  entries over it. The queue
  already carried an EOP buffer (the MQD has `cp_hqd_eop_base_addr` and
  `cp_hqd_eop_control`), so the card had somewhere to write the end of the
  pipe all along.
* The wait of `RN_UC_WAIT_SEQ` ends on the interrupt: it watches the entries
  the card wrote into the ring of the interrupt handler (the hardware
  interrupt) and, when the platform delivers one, the interrupt the
  platform delivered. The fence word is read to confirm it, and every
  10 ms as the fallback for an interrupt that does not come, so a lost
  interrupt cannot hang a program. The answer carries `served_by_irq`.
* Everything is opt-in: boot-argument `rednavi_navi33_irq=1`. Without it
  the boot is exactly the boot of 0.0.73: this card is the only display of
  the machine, and a mistake in the interrupt registers is a black screen.
* The telemetry is in the property `navi33-irq`, and it is published
  whatever the setup does: `reason` (why the owner is where it is), `step`
  (the step that was reached), `platform` (1 when the platform delivers the
  interrupt), `source_index` and `source_type` (the source of the card the
  driver attached to), `type0` … `type7` (what the platform offers for the
  eight sources of the card, `0xffffffff` when it offers none), and the
  counters `owner_up`, `interrupts` (the interrupts the platform
  delivered), `ring_entries` (the entries the card wrote, whoever read
  them), `eop`, `last_client`, `last_src`, `last_ring_id`, `last_data0`,
  `waits_by_irq`, `waits_total`, `ih_rb_cntl` and `me_int_cntl`. The
  difference between `interrupts` and `ring_entries` says whether the card
  raised the interrupt and the platform did not deliver it, or the card did
  not raise one at all.
* The user client has a new method, `RN_UC_IRQ_STATE`, that answers the
  same counters to a program, and `tools/native_boot/navi33_uc_irq.c`
  prints the property of the owner as well, so that one run says why the
  owner is where it is.

What the card says (boot of 2026-11-14, 09:08, kext 0.0.75):

* The owner is up: `owner_up 1`, `reason 0` (ready), `step 4` (done), and
  `policy_blocker` fell from 9 to **0** — the gate that was closed is open.
  The registers are the ones Linux writes, word for word: `ih_rb_cntl`
  `0x40330115` (the ring on, the interrupts on, the write pointer written
  back, the read pointer re-armed, the ring in the address space of the
  card, 4 KB) and `me_int_cntl` `0x84000000` (both bits of
  `CP_ME1_PIPE0_INT_CNTL`).
* macOS gives the card a **message-signalled interrupt**: the source 1 with
  the type `0x10000` (`kIOInterruptTypePCIMessaged`); the source 0 is a
  pin (`0x1`) and the sources 2 to 7 do not exist. The driver attached to
  the message-signalled one and the platform delivers it.
* The card writes real entries into the ring and the platform delivers them:
  28 entries and 28 interrupts after two submissions, none lost
  (`overflow 0`). The IH ring and the platform delivery **work**.
* But the entries are not the end-of-pipe interrupt of the compute queue:
  the client is `0x12` (the virtual memory controller) and the source is
  `0`, never `0x14` (the command processor) with `181`. So `eop` stays 0 and
  the wait is never ended by an interrupt (`waits_by_irq 0`): it ends on the
  fence word, as it did before.
* The interrupts come with the work, not with the queue: nothing arrives
  while the card is idle, 33 entries arrive with one submission, and the
  wait itself sees none of them (the count does not change while the wait
  runs).
* The queue is on the pipe the driver enabled: `mes_q_pipe 0` and
  `mes_q_queue 0`, and the MQD carries the end-of-pipe buffer of Linux
  (`cp_hqd_eop_base_addr` and `cp_hqd_eop_control` with `EOP_SIZE 8`, the
  2048 bytes of the buffer Linux uses).

So the chain *card → interrupt handler ring → platform* is proven, and what
is missing is the last step: the card does not raise the end-of-pipe
interrupt of the compute queue.

> The hypothesis this paragraph carried — that the dispatch has to be the
> newer one (`PKT3_COMPUTE_DISPATCH`, which carries the address of the
> end-of-pipe buffer) — is **wrong**, and 0.0.77 says why. The packet table
> of gfx11 has no `COMPUTE_DISPATCH` at all: from gfx10 on, a computation
> goes out as `DISPATCH_DIRECT`, and the packet this driver sends matches
> `gfx_v11_0_ring_emit_fence` word for word. What the queue was missing is
> the machinery that lets the card end the job with a timestamp, not a
> different packet. Before changing the dispatch of a path that works, 0.0.76
> measures what the card wrote:

### What 0.0.76 does about it

The seventeenth rung: no behaviour changes, only the two measurements that
say whether the card ever wrote an end-of-pipe timestamp.

* The raw words of the first entry the card wrote (`ent0` … `ent7`): the
  client, the source and the ring of the interrupt, the timestamp and the
  data of the source, exactly as the card put them there.
* The end-of-pipe buffer of the compute queue (`eop_buf0` … `eop_buf3`) and
  the end-of-pipe write pointer of the queue (`eop_wptr`, `eop_rptr`): the
  CP puts the timestamp of every finished job into that buffer. When the
  buffer stays empty, the fetcher that fills it never ran, and no interrupt
  can come from it — 0.0.77 says which fetcher.
* How many entries came from which client (`cli_gfx`, `cli_vmc`, `cli_cp`,
  `cli_other`), and when the last entry arrived (`entry_ms`) against the
  moment the last wait saw the fence (`wait_ms`).

The rest of 0.0.75 stands: the owner is up, the interrupt handler ring is
programmed the way Linux programs it, and the platform delivers the
interrupts of the card.

* `tests/host/navi33_irq_owner_test.cpp`: the actual driver, compiled into
  the test, programs the interrupt owner against a register file. The test
  checks the registers of the ring (enabled, the interrupts on, the write
  pointer written back, the read pointer re-armed, the size of the ring), the
  routing registers of the NBIO, the two bits in `CP_ME1_PIPE0_INT_CNTL`,
  and the entries the card writes: the client, the source, the doorbell
  offset, the acknowledgement of the read pointer, the overflow of the ring,
  and the two refusals (a card that is not a Navi 33, a ring that is not a
  power of two).
* `tests/host/navi33_irq_owner_policy_test.cpp`: the policy of the owner —
  the order of the steps, who may own the interrupt, what the platform
  offers and which source the driver takes — and of the wait (poll or
  interrupt, the ring or the platform).
* `tests/host/navi33_irq_gate_test.py`: the default boot path does not
  touch the interrupt registers, the setup follows the policy and nothing
  else, a card without an interrupt source does not stop the owner, the
  telemetry is published on every way out, and the wait consults the
  policy.

What is **not** proven on the card: 0.0.75 has not run on the card yet.
The order of the setup is proven by the host tests and by the source audit,
the registers are the ones Linux writes, but whether the card writes its
entries into the ring of the interrupt handler on this machine, and whether
macOS gives the card an interrupt source at all, is what the next boot
answers.

### What 0.0.77 does about it

The eighteenth rung: the end-of-pipe machinery of the compute queue.

The card raises the end-of-pipe interrupt of the compute pipe (the client of
the command processor, source 181) when the queue has finished a job. Two
things have to be in place for that, and 0.0.76 showed that neither was:
a buffer the queue writes its end-of-pipe entries to, and the fetcher that
writes them.

Linux gives every queue a buffer of its own, 2048 bytes in the GTT domain
(`mes_v11_0_allocate_eop_buf`), and it starts the fetcher when it loads the
queue: "Start the EOP fetcher" in `amdgpu_amdkfd_gfx_v11.c`, the bit
`INIT_FETCHER` (31) of `CP_HQD_EOP_RPTR`. This driver never started it.
The seventeenth boot measured that: the write pointer of the buffer stayed
where the reset left it (`CP_HQD_EOP_WPTR` = 0x01FF8008, with `EOP_EMPTY`
set) and the register of the read pointer (`CP_HQD_EOP_RPTR` = 0x40000008)
had bit 31 clear.

0.0.77 does what Linux does:

* The buffer is a page of its own in the GART window, like the ring of the
  interrupt handler. It is **not** the region at +0x4000 of the workspace of
  the firmware: that region holds structures of the firmware (the words
  there are not a valid packet of gfx11 either), and the card would write
  over them.
* The address of the buffer, the size of the entries (`CP_HQD_EOP_CONTROL`,
  `EOP_SIZE` = 8 for 2048 bytes) and the state of the fetcher go into the
  queue context (the words 165 to 168 of `v11_compute_mqd`), so that the
  firmware loads a queue whose machinery is armed, and into the registers of
  the queue itself.
* The fetcher starts with the bit `INIT_FETCHER` of `CP_HQD_EOP_RPTR`; the
  read pointer of the queue stays where it is.

The telemetry says what the card did with it: `eop_armed` (the driver armed
the machinery), `eop_base_lo` and `eop_base_hi` (the address of the
buffer), `eop_control` (the size of the entries) and `eop_fetch` (the
register of the read pointer, with the bit that starts the fetcher), next to
`eop_wptr`, `eop_rptr` and the first words of the buffer.

What the boot has to show: an entry of the client 0x14 with the source 181
among the entries of the ring of the interrupt handler (`cli_cp` grows), the
write pointer of the buffer moves off its reset value, and the wait for a
fence ends on the interrupt.

`tests/host/navi33_irq_eop_test.cpp`: the fields of the registers of the
end-of-pipe machinery — the size of the buffer in the control register, the
bit that starts the fetcher, the read pointer that stays, the empty flag and
the counters of the write pointer.

### What the eighteenth rnsmu=5 boot showed (0.0.77)

The card took the end-of-pipe machinery and used it.

* The write pointer of the buffer of the queue moved off the value the reset
  left it at (`CP_HQD_EOP_WPTR` 0x01FF8008 → 0x01FF8010) and the flag that
  says the buffer is empty cleared: the command processor wrote one entry,
  the timestamp of the job that finished. **The fetcher works.**
* The end-of-pipe interrupt still did not come: no entry of the client 0x14
  with the source 181 among the entries of the ring of the interrupt handler
  (`cli_cp` 0), and the wait still ended on the fence word (`waits_by_irq`
  0).
* The entries the card did write are faults of the virtual memory: the
  client 0x12 with the source 0 is `UTCL2_FAULT` in the source id table of
  gfx11. They come with the work, and the address of the fault says which
  page the card could not reach.

The telemetry of that boot was wrong about the machinery:
`rn_navi33_irq_owner_enable` clears the whole result it is given, and it
ran after the arming, so the state of the end-of-pipe buffer was published
as zero. 0.0.78 fixes that and measures the rest.

### What 0.0.78 does about it

The nineteenth rung: no change to the card, only the measurements that say
where the end-of-pipe interrupt is lost.

* The order of the setup is fixed: the ring and the interrupt of the pipe
  first, the end-of-pipe machinery after them, because
  `rn_navi33_irq_owner_enable` clears the result it is given. The state of
  the machinery survives in the telemetry (`eop_armed`, `eop_base_lo`,
  `eop_base_hi`, `eop_control`, `eop_fetch`).
* The words of the buffer of the queue (`eop_buf0` … `eop_buf7`): the first
  entry lands at the dword the write pointer started at, which is 8. The
  words say whether the timestamp of the job is in the buffer of the driver
  or somewhere else.
* The register of the events the queue counts (`CP_HQD_EOP_EVENTS`) and the
  register of the interrupt of the pipe (`CP_ME1_PIPE0_INT_CNTL`), read
  again after the work: the first says which events raise the interrupt, the
  second whether the pipe still has the timestamp interrupt on.
* The last fault of the memory controller (`fault_status`,
  `fault_addr_lo`, `fault_addr_hi`): the address of the fault says which
  page the card could not reach.

`tests/host/navi33_irq_eop_mask_test.py`: the constants the driver uses for
the fields of the end-of-pipe registers must be the ones of the chip's own
header (`CP_HQD_EOP_RPTR__INIT_FETCHER_MASK` and the rest).

### What the nineteenth rnsmu=5 boot showed (0.0.78)

The card kept the machinery of the queue, and the interrupt still did not
come.

* The machinery was armed and it stayed armed (`eop_armed` 1), the buffer of
  the driver was a page of its own (`eop_base_lo` 0xFF0002B70, `eop_base_hi`
  127), and the control register carried the size of the buffer (`eop_control`
  8, `CP_HQD_EOP_SIZE` for 2048 bytes).
* The pipe still had the timestamp interrupt on (`eop_me_int` 0x84000000, the
  same value Linux writes: `TIME_STAMP_INT_ENABLE` and
  `GENERIC0_INT_ENABLE`).
* The write pointer of the buffer moved again (0x01FF8008 → 0x01FF8010): the
  command processor wrote one more entry. The events the queue counts stayed
  at zero (`eop_events` 0).
* The first eight words of the buffer were all zero. **The timestamp of the
  job is not in the buffer of the driver** — at least not in the words the
  telemetry looked at, and the write pointer said the entry lands at the
  dword 8, which the telemetry did not read.
* No entry of the client 0x14 with the source 181, no interrupt of the
  platform, and the wait ended on the fence word again.

The read of the buffer was the weak point: the entry lands at the dword the
write pointer started at, which is 8, and only the words 0 to 7 were read.

### What 0.0.79 does about it

The root cause is in the packet that writes the fence, and the Linux sources
say so.

Linux asks for the interrupt in every driver fence: `amdgpu_fence.c` emits
it with `flags | AMDGPU_FENCE_FLAG_INT`, and `gfx_v11_0_ring_emit_fence`
puts that into the packet as `INT_SEL 2`, "send interrupt after write
confirm" (`cp_pm4_table_data_gfx11.json`). The card then raises the
end-of-pipe interrupt of the pipe, and the entry lands in the ring of the
interrupt handler, where `gfx_v11_0_eop_irq` turns it into a fence.

This driver sent the same packet with `INT_SEL 0`: the fence word was
written, and no interrupt was ever asked for. The card could not raise an
interrupt that nothing requested. Everything else was in place: the ring of
the interrupt handler, the interrupt of the pipe, the fetcher of the buffer.

So the twentieth rung changes one thing: the fence of a job on the compute
queue asks for the interrupt, and only when the driver owns it.

* `RedNavi/navi33_irq_owner.h` decides it, as pure policy:
  `releaseMemIntSel(ownerUp)` is 2 when the driver owns the interrupt and 0
  when it does not. A boot without `rednavi_navi33_irq=1` sends the old
  packet and behaves as it did before.
* `RedNavi/gfx11.cpp` applies it: the word of the packet that carries
  `DATA_SEL` and `INT_SEL` is `(1u << 29) | (releaseMemIntSel(...) << 24)`.
  The flag that says the driver owns the interrupt follows the hardware: it is
  cleared when the owner is programmed and set when the machinery of the
  queue is armed, so a fence never asks for an interrupt that nobody reads.
* The measurements of 0.0.78 are corrected and extended: the words 8 to 15 of
  the buffer of the queue (`eop_buf8` … `eop_buf15`), where the entry
  lands, and the registers of the queue read again (`eop_hw_base_lo`,
  `eop_hw_base_hi`, `eop_hw_control`), which say whether the firmware
  changed the address of the buffer behind the back of the driver.

The next boot answers two things: whether the card writes the entry of the
job into the buffer of the driver, and whether the entry of the client 0x14
with the source 181 arrives at all.

### What the twentieth rnsmu=5 boot showed (0.0.79)

The card raised the end-of-pipe interrupt of the compute pipe, and the wait
for the fence ended on it.

* The entry of the interrupt arrived: the client 0x14 (GRBM_CP) with the
  source 181 (CP_EOP_INTERRUPT) is the last entry the card wrote
  (`last_client` 0x14, `last_src` 181), and the ring of the interrupt
  handler counted it among the end-of-pipe interrupts (`eop` 1, `cli_cp` 1).
  The ring of the interrupt handler did not overflow (`overflow` 0).
* The wait ended on the hardware: `waits_total` 1, `waits_by_irq` 1, and the
  program reports `served by the interrupt 1`. The fence word is only read to
  confirm it.
* The platform delivered the interrupt as well (`interrupts` 5 for five
  entries): the card has a message-signalled source (`source_type` 0x10000).
* **The timestamp of the job is in the buffer of the driver**, at the dwords
  8 to 15 where the write pointer said it would land:
  `eop_buf8` … `eop_buf15` = 0xC0060D10 0x06603514 0x22000000 0x002B8000
  0x00007FFF 0x00000001 0 0. The write pointer moved from 0x01FF8008 to
  0x01FF8010 and the read pointer from 0x40000008 to 0x40000010: one entry
  of eight dwords, written and consumed.
* The registers of the queue read back what the driver wrote
  (`eop_hw_base_lo` 0xFF002B70, `eop_hw_base_hi` 0x7F, `eop_hw_control`
  0x8): **the firmware did not change the address of the buffer behind the
  back of the driver.** The idea that it restored the queue context from the
  image it had at map time is wrong, and the read settles it.
* The pipe still had the timestamp interrupt on (`eop_me_int` 0x84000000)
  and the events the queue counts stayed at zero (`eop_events` 0).

What is left is not the interrupt any more: four entries of the client 0x12
with the source 0 (`UTCL2_FAULT`, data0 0x5010) come with the work of the
boot, before the owner is even armed. They are a fault of the virtual memory,
not of the interrupt path, and they are the next thing to look at.

### What 0.0.80 does about it

The compute queue is mapped, started and completes a job; the graphics queue
is not there at all. The code for it exists in this driver and was verified
on the 7800 XT, but it was cut off on this chip: `rn_gfx_queue_map` returned
before it did anything on GC 11.0.2, because the block the graphics queue
uses belongs to the Navi 32 M4 linear MES memory convention, and that
convention puts the block inside the area the MES firmware owns.

The twenty-first rung maps the graphics queue on Navi 33 and reports what
the card says about it.

* **The block of the queue moves into the driver's own area**, 0xA0000,
  behind the firmware's. The area the firmware owns ends there: the KIQ, the
  scheduler, the shared area, the queue area, the event log and the dbgext
  buffer. The legacy Navi 32 block (0x9C000) lies inside that area — its
  MQD would sit in the dbgext buffer — so that path keeps its block and
  this one gets its own. A compile-time assertion in
  `RedNavi/rn_mes_workspace.h` refuses a block that lies in the firmware's
  area again, and the layout check of the native path validates the driver
  block (`validateLayout(workspace, kGraphicsBlockDriver)`).
* **The mapping itself is the implementation that was verified on the 7800
  XT**, unchanged except for the block: it writes the graphics MQD, sends
  the scheduler the ADD_QUEUE frame (`MES_QUEUE_TYPE_GFX` with
  `map_legacy_kq`), reads the hardware queue back, sends the clear state
  and runs the self test (a scratch register write, a write to memory and a
  RELEASE_MEM fence). The doorbell is the one Linux uses:
  `AMDGPU_NAVI10_DOORBELL_GFX_RING0` (0x8B) times two, in dwords, which is
  what `gfx_v11_0_cp_set_doorbell_range` writes into the doorbell range of
  the graphics engine, and the same NBIO steering entries (0x30000007 and
  0x3000000d) that already carry the doorbell of the compute queue.
* **The stage is opt-in** (`rednavi_navi33_gfx_queue=1`) and it waits for
  the policy that allows a graphics queue to exist at all
  (`RedNavi/navi33_gc_queue_bringup.h`, `mayExposeGraphicsQueue`). A boot
  without the argument behaves exactly as 0.0.79.
* **Every step publishes itself before it runs**
  (`navi33-gfx-queue-progress`), and the result of the whole sequence is
  published in `navi33-gfx-queue`: the step it reached, the answer of the
  scheduler, the registers of the hardware queue, the three self tests and
  the fault registers.

This is a diagnostic queue: it is mapped, it is started, it runs a self test
on its ring. It is not a display queue, nothing is scanned out of it, and
nothing is submitted to it by a user program.

The next boot answers two things: whether the scheduler maps the graphics
queue on this chip at all, and whether the queue runs what it is given.

### What the twenty-first rnsmu=5 boot showed (0.0.80)

The scheduler mapped the graphics queue on the first try, and the queue ran
everything it was given. The sequence reached its last step (`step` 7,
`ok` 1).

* **The scheduler answered.** The ADD_QUEUE frame of type GFX came back
  with a status of 1 (`add_ok` 1, `add_status` 1), and the hardware queue
  went from inactive (`hqd_active_before` 0) to active (`hqd_active` 1).
* **The firmware programmed the queue out of our MQD.** `mqd_base` reads
  0x2A2000 — the GPU address of the MQD we wrote at 0xA0000 + 0x2000 — and
  `hqd_base` reads 0xFF002A50, the ring at 0xA5000. The doorbell register
  of the queue (`doorbell_ctl` 0x40000458) has the enable bit (bit 30) set
  and the offset 0x116, which is `AMDGPU_NAVI10_DOORBELL_GFX_RING0` (0x8B)
  times two: the doorbell Linux programs.
* **The clear state went out**: 960 dwords (5 + 934 + 2 x 7 + 7), the
  default values of all context registers between the preamble and the
  CLEAR_STATE, as `gfx_v11_0_cp_gfx_start` sends them.
* **All three self tests passed.** The scratch register holds 0xDEADBEEF
  (the queue executed the SET_UCONFIG_REG), the word in memory holds
  0x600DC0DE (the WRITE_DATA), and the fence word holds 0x77 (the
  RELEASE_MEM wrote it). The read pointer in memory stands at 976 dwords:
  960 + 3 + 5 + 8, exactly the content of the ring. The queue consumed what
  was written, nothing more and nothing less. (The register
  `CP_GFX_HQD_RPTR` read back 0; the word in memory is the authoritative
  one.)
* **Nothing hung and nothing faulted**: the command processor is idle
  (`cp_stat` 0), the memory controller has no fault (`fault_status` 0).

The interrupt path of the compute queue is untouched: the program that
submits a job of its own still ends its wait on the hardware interrupt
(`eop` 1, the client 0x14 with the source 181, `waits_by_irq` 1 of
`waits_total` 1, "served by the interrupt 1"), and the result is in the
program's own buffer.

The faults of the virtual memory are still not explained, and the graphics
queue is not the cause of them: the queue's own work did not fault (the
memory controller has no fault status, the three self tests passed) and the
queue was idle the whole time. What is clear is that they follow the
compute work and that the card reports them late. The job of the boot ran
at about 20 s and the burst of eighteen entries arrived about 207 s after
the boot; the count then stood still for 75 s, and the next job of the user
program brought twenty-six more, minutes later. The status is the same
every time (0x5010) and the address differs every time. The job itself
still returns the right result. What causes them is still open.

### What 0.0.81 does about it

The graphics queue of 0.0.80 is mapped, started and passed its self test,
but it is still a queue of the driver: the user client refuses a submission
to it, because the flag that says "the graphics queue is up" is only set by
the legacy Navi 32 path.

The twenty-second rung opens the queue to user space. Nothing about the
queue changes: the same MQD, the same clear state, the same ring. What
changes is that the driver now says the queue is there, and the user client
takes a command buffer for it.

* The flag `gfxQueueOk` is set when the native stage reached step 7, the
  same way the Navi 32 path sets it after its own graphics queue. With it,
  `RN_UC_INFO` reports the graphics queue, the AMDGPU hardware-IP answers
  report one graphics ring (the bridge hands RADV a graphics queue family
  on its own), and `RN_UC_SUBMIT` with `RN_SUBMIT_GFX` is accepted.
* A program of its own (`tools/native_boot/navi33_uc_gfx.c`) builds a
  command buffer, submits it to the graphics queue, waits for the fence and
  reads back what the card wrote. The command buffer is one WRITE_DATA: the
  smallest thing the queue can execute without a shader. It is not a
  picture, and it does not pretend to be one; it proves that work submitted
  from user space runs on the graphics queue and that its fence comes back.
* The address space is the one of Navi 33: the GART window in VMID 0, the
  same one the compute queue uses.

What is still missing for a picture: a vertex shader, a fragment shader, a
render target and the gfx11 graphics descriptor that ties them together. The
shaders are GFX11 ISA, and this driver has one hand-assembled GFX11 shader
(the diagnostic compute shader in the user program), so the way is open; the
descriptor is the layout Mesa's RADV uses, and that is what the next round
reads out of the Mesa sources.

### What 0.0.82 does about it

The GFXHUB invalidation of one VMID is the one thing the Navi 33 path cannot
do from the CPU. Measured in 0.0.59: the request took the translation unit of
the hub (`UTCL2IU_BUSY`) and never gave it back, and the engine never
acknowledged. Linux does not write that request from the CPU once the GFX
runs: `gmc_v11_0_flush_gpu_tlb()` hands it to the GFX firmware through
`amdgpu_gmc_fw_reg_write_reg_wait()`, which on a card with a running MES
becomes `amdgpu_mes_reg_write_reg_wait()` and a `MESAPI__MISC` frame that
writes the request and waits for the acknowledge. The MES has been running
since 0.0.62, so that path is available now.

The twenty-third rung asks the firmware to invalidate one VMID and publishes
what the card answered.

* The stage is behind `rednavi_navi33_vm=1`, the gate of the whole GPU VM
  ladder (the design is in `docs/navi33/NAVI33_LINUX_GPU_VM_DESIGN.md`). Without
  the argument the boot behaves exactly as 0.0.80 does.
* The VMID asked for is 7. The user VMIDs are 1 to 7 and no connection has
  one yet, so the request invalidates nothing that is in use. It is a
  measurement, not a change of any mapping.
* The frame is the one Linux builds: a scheduler frame
  (`MES_SCH_API_MISC`) with `MESAPI_MISC__WAIT_REG_MEM` and
  `WRM_OPERATION__WR_WAIT_WR_REG`, which writes
  `GCVM_INVALIDATE_ENG17_REQ` (engine 17 is the one Linux uses for the
  GART, "Use register 17 for GART") with the request
  `gfxhub_v3_0_get_invalidate_req()` builds, and waits until
  `GCVM_INVALIDATE_ENG17_ACK` holds the bit of the VMID.
* The property `navi33-vm-invalidate` holds the request, the api status of
  the frame, the semaphore, the acknowledge and `CP_STAT` before and after
  the request, and whether the acknowledge holds the bit of the VMID.

Three answers are possible, and the ladder document says which one the card
gave:

1. the acknowledge holds the bit of the VMID and the command processor stays
   idle: the firmware path works, and the GPU VM can be built on it;
2. the frame is not answered: the MES does not do this frame, and the ladder
   takes the fallback of the design (a virtual address that is never reused,
   or the global pulse of `GCVM_L2_CNTL2`);
3. the frame is answered with an error: the MES refuses the opcode, and the
   same fallback applies.

Nothing has run on the card yet: this section says what 0.0.82 does, not
what it answered.

### What 0.0.83 does about it

The driver was answering as the other card. The DRM device info, the IP
version, the firmware versions and the register RADV reads for the card were
the capture of a Linux run of the RX 7800 XT
(`RedNavi/linux_info_navi32.h`), so a bridge on this card built a Vulkan
device out of the numbers of that card: 60 compute units instead of 32, the
IP version 11.0.3 instead of 11.0.2, the firmware of the other card, and the
name of the other card. Mesa identifies a gfx11 card by the family and the
external revision and refuses a card it does not know, so the answer has to
be the one of the card in the machine.

0.0.83 answers with the identity of this card:

* the device info of the RX 7600 (`RedNavi/navi33_dev_info.h`, the values
  Mesa's device table holds for the PCI id 1002:7480): the device id, the
  family (145, the one of the RDNA 3 chips), the external revision 0x10 (in
  the range of the Navi 33 and not in the one of the Navi 32), two shader
  engines of two shader arrays of eight compute units, the render backends,
  the address space (47 bits) and the caches;
* the IP version of this card (GC 11.0.2, `ip_discovery_version`
  0x000b0002), with the rings the driver can submit to;
* the firmware versions Mesa asks for (the ME, the PFP and the MEC). The
  firmware of this card that is not known here is refused rather than
  answered with the numbers of the other card;
* `GB_ADDR_CONFIG`, 0x343 for this card;
* the name of the card and its VRAM size as properties of the PCI node, so
  System Information shows the RX 7600 and 8176 MB, the size the card
  reports in `RCC_CONFIG_MEMSIZE` and not the 16 GiB of the other card.

The Navi 32 card keeps its own capture. The bridge no longer names the card
by a constant: it reads the PCI device id out of the device info and takes
the name from it, and it reads the place of the card on the bus from the
registry (the `pcidebug` property of the PCI node), so no number of one
card is reported for the other.

Nothing of this touches the card: no register is written and no queue is
touched, so it rides along with the 0.0.82 boots. What has to be read back
after a boot: the `model` and `VRAM,totalMB` properties of the PCI node
(`ioreg -rn RedNaviProbe -l -x`), and the device info through the bridge
test (`make -C mesa-bridge test`, then `./bridge_test`), which now takes
the card it runs on out of the device info instead of expecting the numbers
of one of the two cards.

### What the twenty-second boot showed (0.0.83, 2026-11-14)

The boot of 0.0.83 with the graphics queue on (`rednavi_navi33_gfx_queue=1`,
`rnsmu=5`, the interrupt owner on) and without the VM stage
(`rednavi_navi33_vm` not set) answered three things.

**The card answers as itself.** The properties of the PCI node carry
`model` "AMD Radeon RX 7600" and `VRAM,totalMB` 8176, the size the card
reports in `RCC_CONFIG_MEMSIZE`. The bridge sees the card the way Linux
would: asic 0x7480, family 145, two shader engines of two shader arrays, 32
compute units, `GB_ADDR_CONFIG` 0x343, the ME firmware 2390, and the place
of the card on the bus (0:9:0.0 in the numbering macOS gives it). Before
this boot every one of those numbers was the number of the RX 7800 XT.

**The compute path still works.** The program of user space built its own
command buffer, the card ran it, the end-of-pipe interrupt of the compute
pipe arrived (client 0x14, source 181), the wait ended on it, and the result
word was the one the card was asked to write.

**The graphics queue runs the command buffer of user space, but its fence
does not come back.** The program submitted a command buffer of one
WRITE_DATA to the graphics queue, the driver took it (sequence
0x80000001), and the card wrote the word: the buffer of the program holds
0x5eed1234, the value it was asked to write. The fence did not come: the
wait ended after its five seconds with the sequence not reached, and the
driver did not take the queue for stuck (no stall, no reset, no work marked
lost).

So the queue of the driver takes the packets of user space and runs them,
and what is missing is the write that tells the program that the work is
done. That write is the `RELEASE_MEM` packet of
`gfx_v11_0_ring_emit_fence`. The driver builds the packet the way Linux
builds it, with one difference: Linux asks for the interrupt with the fence
(`INT_SEL 2`, `AMDGPU_FENCE_FLAG_INT` in every driver fence), and the
graphics fence of this driver asks for none (`INT_SEL 0`). The compute
fence of the driver asks for it when the driver owns the interrupt, and the
compute fence works. Whether that difference is the reason is not known;
the graphics queue of Linux also gets a PFP_SYNC_ME and a whole preamble
that this driver does not send.

Two more things are worth writing down:

* The faults of the virtual memory are still there. The ring of the
  interrupt handler holds eight entries of the memory controller (client
  0x12, source 0 = `UTCL2_FAULT`, status 0x5010), the same signature as
  in every boot before, and the address of the first one is another one
  (0x8e34ed2f). The identity of 0.0.83 does not touch the card, so this is
  what was expected.
* The program that reads the ring prints "the entries the card wrote: 0":
  it reads keys the driver does not publish under those names. The numbers
  that matter are in the property `navi33-irq`: nine entries, eight of
  them from the memory controller and one from the command processor.

### What the twenty-third rnsmu=5 boot showed (0.0.83 with the VM stage)

The boot of 2026-11-14 at 16:40:14, with `rednavi_navi33_vm=1` on top of the
arguments of the twenty-second boot, asked the GFX firmware to invalidate the
TLB of VMID 7. The card did not answer:

    "navi33-vm-invalidate" = {"vmid"=0x7,"request"=0xf80080,"api_status"=0x0,
      "sem_before"=0x0,"ack_before"=0x10000,"sem_after"=0x0,
      "ack_after"=0x10000,"cp_stat_before"=0x0,"cp_stat_after"=0x0,
      "sent"=0x0,"ack_ok"=0x0,"ok"=0x0}

The request is the one Linux builds (`gfxhub_v3_0_get_invalidate_req` with the
five invalidate bits and the bit of the VMID), and it was handed to the MES as
the `MESAPI__MISC` frame of `amdgpu_mes_reg_write_reg_wait`. Nothing
answered it: the api status stayed zero, the completion fence never reached
the value of the frame, and the acknowledge of the invalidate engine did not
change.

The acknowledge register needs a word of explanation, because its value looks
like a VMID bitmask and is not one. `GCVM_INVALIDATE_ENG0_ACK` holds the
per-VMID acknowledge in its bits 0 to 15 and the semaphore in its bit 16
(`gc_11_0_0_sh_mask.h`). The value 0x10000 is the semaphore bit, so the
engine acknowledged neither VMID 7 (bit 7) nor any other VMID.

What the offline reading of the sources settled, and what it did not:

* **The frame is the one Linux builds.** `mes_v11_0_misc_op` fills
  `MESAPI__MISC` with the opcode `MESAPI_MISC__WAIT_REG_MEM`, the operation
  `WRM_OPERATION__WR_WAIT_WR_REG`, the reference, the mask and the two
  register offsets, and `mes_v11_0_submit_pkt_and_poll_completion` writes the
  api status address at `offsetof(MESAPI__MISC, api_status)`, which is dword
  2. The frame of this driver was compiled and dumped: dword 0 the header,
  dword 1 the opcode, dwords 2 to 5 the api status, dword 6 the operation,
  dword 7 the reference 0x00f80080, dword 8 the mask 0x80, dword 9 the
  request register 0x16bc, dword 10 the acknowledge register 0x16ce. The
  `mes_v11_api_def.h` of this repository is byte for byte the file of the
  kernel tree.
* **The registers are the ones of this chip.** `gc_11_0_0_offset.h` puts
  `GCVM_INVALIDATE_ENG17_SEM` at 0x16aa, `..._REQ` at 0x16bc and `..._ACK`
  at 0x16ce; Linux reaches the same three registers through
  `hub->vm_inv_eng0_sem + hub->eng_distance * 17`. The engine 17 is the one
  Linux uses for the GART ("Use register 17 for GART").
* **The address range of the engine is programmed.**
  `rn_gart_prepare_invalidation` writes the full 48-bit range into the
  engine 17 before the MES comes up, as `gfxhub_v11_5_0_program_invalidation`
  does for all eighteen engines.
* **The path works.** The `ADD_QUEUE` frame of the graphics queue goes
  through the same `mesSendLate`, the same scheduler ring and the same
  doorbell, and the boot answered `add_ok` 1 with the api status 1. The
  scheduler was alive and took frames when the graphics queue was mapped,
  which was a few steps before the probe.

Two things are left, and neither is settled:

* The MES was told that the hub has the VMIDs of the mask 0xff00, the value
  Linux reports for this card in
  `docs/logs/linux-reference/mes_dmesg_linux.txt` (bits 8 to 15). VMID 7 is
  outside it. The driver hands out the VMIDs 1 to 7, which that mask does not
  cover: a real inconsistency of the driver, but not yet the cause of this
  failure.
* The graphics queue was mapped before the probe ran, and the command buffer
  of user space did not come back with its fence. A scheduler that is busy
  with a queue that never finishes may not take another frame.

### What 0.0.84 does about it

The probe now reports the layer that failed instead of one bit, and the boot
runs it three times, so that one boot answers all of it:

| property | VMID | when | what it answers |
|---|---|---|---|
| `navi33-vm-invalidate-early` | 9 | before the graphics queue | does the MES path work at all? VMID 9 is inside the mask 0xff00 |
| `navi33-vm-invalidate-late` | 9 | after the graphics queue | does the graphics queue take the MES down? |
| `navi33-vm-invalidate` | 7 | after the graphics queue | does the VMID have to be inside the mask? |

The VMID 7 attempt is last, so that a firmware that waits for an acknowledge
that never comes cannot take the two other attempts with it.

Every attempt adds to its property: the guards of the send (`ctx_valid`,
`mem_valid`), whether the two frames went into the scheduler ring
(`frame_submitted`, `query_submitted`), the completion fence before and
after (`fence_before`, `fence_after`, `polls`), the read pointer of the
scheduler ring before and after (`sched_rptr_before`,
`sched_rptr_after`), the program counter of the pipe that runs the scheduler
(`mes_pc`), the address range of the engine (`range_lo`, `range_hi`) and
the first words of the MES event log (`log0` to `log7`).

The read pointer is what tells the two apart. If it did not move, the
firmware never got to the frame. If it moved by the two frames and the
acknowledge did not change, the firmware had the frame and the invalidate
engine did not answer it.

### What the twenty-fourth rnsmu=5 boot showed (0.0.84, 2026-11-14)

The boot of 2026-11-14 at 16:55:19 with the three attempts of the ladder answered all three
questions, and every answer is a "no".

* The attempt before the graphics queue, with VMID 9 (inside the mask the MES was told the
  hub has): the frame went into the scheduler ring (`frame_submitted` 1, `query_submitted`
  1) and the firmware took it (the read pointer of the ring moved from 0x180 to 0x200, the
  two frames of the attempt), but nothing answered it: the api status stayed 0, the
  completion fence stayed at 3 and the acknowledge of the engine stayed 0x10000.
* The attempt after the graphics queue, with the same VMID: the read pointer did not move at
  all (still 0x200). The two frames of this attempt were never taken.
* The attempt with VMID 7, outside the mask: the same, the read pointer stayed at 0x200.

So the firmware took the first frame and stopped there. The program counter of the pipe that
runs the scheduler moved between the two readings (0x36c7 and 0x36c3), which is what a wait
loop looks like, and the read pointer of the ring never moved again: the scheduler was stuck
inside the frame.

The boot confirms this from the other side. The graphics queue, which comes after the first
attempt, did not get its `ADD_QUEUE` answered any more (`navi33-gfx-queue`: `add_ok` 0,
`add_status` 0, `step` 3). The compute path of the boot was fine (`verified` 1, the
marker 0x600dc0de), because it runs before the first attempt.

Three hypotheses are out:

* **The mask.** VMID 9 is inside the mask 0xff00 and it fails exactly like VMID 7, which is
  outside it.
* **The graphics queue.** The first attempt runs before the graphics queue and fails the
  same way.
* **The range of the engine.** `range_lo` 0xffffffff and `range_hi` 0x1f, the full range,
  as Linux programs it.

What is left is the frame itself and the state of the engine. The next boot asks the
firmware to write a register, the way Linux writes one through the firmware
(`amdgpu_mes_wreg`), and reads the request register of the engine before and after the
attempt.

### What 0.0.85 does about it

One measurement and one change:

* The probe asks the MES to write SCRATCH_REG0, the register the graphics queue self test
  already writes and reads back, so that its offset on this chip is known to be right
  (`navi33-mes-wreg`). Linux writes a register through the firmware the same way
  (`amdgpu_mes_wreg`, a `MESAPI__MISC` frame with the opcode
  `MESAPI_MISC__WRITE_REG`). If the firmware writes it, the register write of the firmware
  works and the invalidate frame differs from it only in the wait. If it does not, the
  firmware writes the registers of the hub somewhere else, and the base it was given in
  `SET_HW_RESOURCES` is the place to look.
* The attempt reads the request register of the engine before and after (`req_before`,
  `req_after`): the value the firmware wrote, if it wrote one.
* The context of VMID 9 is enabled before the request (`rn_vm_enable_contexts`). The
  invalidate engine acknowledges a VMID that has a context, and on Linux every invalidation
  names a VMID that has one, because the KFD creates the context before it maps anything.
* The attempt runs after the graphics queue, not before it: a frame the firmware does not
  finish takes the scheduler with it, and the graphics queue needs a frame of its own.
  0.0.84 paid for that: the graphics queue of that boot never got its `ADD_QUEUE`.

One more thing is worth writing down, because it is a decision for the whole ladder. Linux
gives the VMIDs of the userspace to the KFD from the eighth on
(`amdgpu_vmid_uq_mask_init`: the mask is the pool at or above `first_kfd_vmid`), which is
why the mask of the MES is 0xff00 on this card. The VMIDs 1 to 7 that this driver hands out
are the VMIDs of the kernel there, so the design of the VM ladder has to follow: the
connections get the VMIDs 8 to 15.

**Correction (2026-11-14, after 0.0.87): the last sentence is wrong.** The pool at or
above `first_kfd_vmid` is the pool of the *user queues*, of the KFD and of the MES. It is
not the pool of the processes. Linux says so in the same place (`gmc_v11_0.c`: "VMID 0
is reserved for System, amdgpu graphics/compute will use VMIDs 1-7, amdkfd will use VMIDs
8-15"), and the two pools are set apart there: the id manager of the processes gets the
VMIDs 1 to 7 (`GENMASK(first_kfd_vmid - 1, 1)`), the user queue mask gets the ones from
the eighth on. The bridge has the DRM shape, not the KFD shape: its connections are
processes, so they get the VMIDs **1 to 7**, and VMID 0 stays the system VM that holds the
GART window. The design document says this from the start
(`docs/navi33/NAVI33_LINUX_GPU_VM_DESIGN.md`: "The user VMIDs 1 to 7 are new on this card. They
do not collide with the KFD VMIDs 8 to 15"), and so does the code of the other card
(`vmAlloc` hands out 1 to 7; `gfx11.h`: "The user VMIDs 1 to 7 (the MES owns 8 to 15)").
Only this paragraph was wrong.

The probes of 0.0.85 and 0.0.86 invalidated VMID 9, which was harmless: the engine
invalidates any VMID that has a context, and those two boots were about the offset of the
request register, not about the number of the VMID.

### What the twenty-fifth rnsmu=5 boot showed (0.0.85, 2026-11-14)

The boot of 2026-11-14 at 17:27:36 (0.0.85, sha256
0e77c542704f7d1fc82b2e08e5ab0492911f8a0a771ecc85b2cae275ccea19ba) answered the two
questions of 0.0.85, and the answer is where the write went.

The register write through the firmware (`navi33-mes-wreg`): the frame was
accepted and the firmware answered it (`sent` 1, `api_status` 1, the completion
fence moved from 3 to 4), but the register did not change: `before` 0 and `after` 0,
`ok` 0. The frame carried 0x2040, the offset of the scratch register inside its
segment, and the driver read 0x32a0, the base of segment 0 plus that offset. The
scratch register of this card is at 0xa000 + 0x2040 = 0xc040 (the graphics queue
self test of 0.0.83 writes and reads back that address), so the frame named one
address and the driver read another.

The invalidate attempt (`navi33-vm-invalidate`): the request register of engine 17
holds 0x2f80000 before the attempt and 0x2f80000 after it. That is the reset
default of the register (`regGCVM_INVALIDATE_ENG17_REQ_DEFAULT` 0x02f80000), and
the request that was sent was 0xf80200. The request never reached the request
register: the firmware wrote it somewhere else, and the acknowledge stayed at
0x10000 through the 2000 polls of the wait.

Both results point at the same thing: the offset the frame carried was not the
offset of the register.

### The offset the frame carried was the offset inside the segment

Linux hands the firmware an absolute offset, and the firmware writes the offset it
is given into the register file of the hub:

* `gmc_v11_0_flush_gpu_tlb()` takes the request and the acknowledge from the hub
  (`hub->vm_inv_eng0_req`, `hub->vm_inv_eng0_ack`), adds the distance between the
  invalidate engines (`eng_distance`, one dword on this chip) times the engine
  number 17, and gives both to `amdgpu_gmc_fw_reg_write_reg_wait()`;
* `hub->vm_inv_eng0_req` is `SOC15_REG_OFFSET(GC, 0, regGCVM_INVALIDATE_ENG0_REQ)`,
  the base of the segment from the IP discovery plus the offset of the register
  inside the segment (`soc15_common.h`: `adev->reg_offset[ip][inst][BASE_IDX] + reg`);
* `amdgpu_mes_reg_write_reg_wait()` puts those values into the frame unchanged
  (`reg_offset1`, `reg_offset2`).

The units are dwords: `soc15_common.h` multiplies the offset by four for the PCIe
path, and `gfx_v11_0_rreg32` reads `ports[hwip].base + (reg << 2)`. The compat layer
of this repository does the same (`rn_rreg32` multiplies by four).

What the frame carried instead was the offset inside the segment alone: 0x16bc for
the request and 0x16ce for the acknowledge. The base of segment 0 on this card is
0x1260 dwords (the IP discovery of the boot), so the two addresses the firmware was
given were 0x4980 bytes below the registers they were meant to be. The write went
to an address of the aperture that this driver does not name, and the wait for an
acknowledge that the request register never produced could not end.

The numbers Linux would have given are 0x1260 + 0x16bc = 0x291c for the request
and 0x1260 + 0x16ce = 0x292e for the acknowledge. The scratch register, whose base
index is 1, is at 0xa000 + 0x2040 = 0xc040, and the graphics queue self test of
0.0.83 already hands that absolute dword to the firmware
(`pk[2] = 0xa000u + regSCRATCH_REG0`): the same rule, already working on this card.

### What 0.0.86 does about it

One change, in one place: the frame and the write-register probe carry the
absolute offset of the register.

* `fillFrame()` takes the two offsets as arguments instead of holding the offset
  inside the segment (`navi33_vm_invalidate.h`).
* The probe resolves them with `rn_navi33_gc_offset()`, which is the
  `SOC15_REG_OFFSET` of this repository: the base of the segment from the IP
  discovery plus the offset of the register inside it, with the translation of the
  GC registers of this chip (`nativeGcRegister`) applied.
* The write-register probe resolves its register the same way, and the CPU reads
  the address it gave the firmware, so `before` and `after` are the register the
  frame named and not another one.

The measurement stays the same, so the next boot answers the question the frame now
asks: the request register of engine 17 has to change from 0x2f80000 to the request
that was sent, and the acknowledge has to hold the bit of the VMID.

### What the twenty-sixth rnsmu=5 boot showed (0.0.86, 2026-11-14)

The boot of 2026-11-14 at 17:39:43 (0.0.86, sha256
4716211e2d3f042019abd783fd53cc91117a13e6569519d3bbe64c994a70c91a) answered the question the frame now asks, and the answer is yes.

* The request register of invalidate engine 17 holds 0x2f80000 before the attempt
  and 0xf80200 after it (`req_before`, `req_after`): the firmware wrote the request
  that was sent, into the register it was meant to write. The frame carried 0x291c
  and 0x292e (`req_offset`, `ack_offset`), the absolute offsets.
* The acknowledge holds the bit of the VMID: 0x10000 before, 0x10200 after
  (`ack_after`), so bit 9 is set (`ack_ok` 1).
* The frame completed on the first poll (`polls` 1, where the failed attempts spent
  2000 polls of a wait that never ended), the api status is 1 and the completion
  fence moved from 5 to 6.
* The scheduler ring moved by the two frames of the attempt (0x180 dwords) and the
  program counter of the pipe stands at 0x703c, the idle value of a healthy MES,
  not the 0x36c7 the failed attempts spun at.
* The register write through the firmware works as well: the MES wrote 0xcafebabe
  into the scratch register at 0xc040 (`absolute`) and the driver read 0xcafebabe
  back (`after`, `ok` 1). The value before the write was 0xdeadbeef, the one the
  graphics queue self test of 0.0.83 left there, which says the same address holds
  the scratch register of this card.
* The rest of the boot is unchanged and green: the compute path is verified (the
  marker 0x600dc0de is in the user buffer) and the graphics queue mapped and passed
  its three self tests (`navi33-gfx-queue`: `ok` 1, `add_ok` 1, `scratch`
  0xdeadbeef).

So the first rung of the VM ladder is done: the firmware invalidates the TLB of a
VMID on this card, and the VMID it invalidates (9) is one of the VMIDs the userspace
will get. What is left of the ladder is the mapping behind the VMID: a page table of
its own, an address of the connection's own, and work that runs through it.

### What 0.0.87 does about it

The plan for this rung was the page table tree of a VMID. It was put aside before the
boot, because the bridge could not build a Vulkan device at all and the reason was in
the driver, so that was the rung.

`AMDGPU_INFO_HW_IP_INFO` answered with the descriptor of the graphics IP for every IP
type, whatever the caller asked for. Mesa turns the number of rings of an IP into the
number of queues of that IP (`ac_fill_hw_ip_info`), so the card looked like it had a
video queue as well. Mesa then asked for the firmware version of the VCN
(`ac_gpu_info_init`), which this card does not have and which the driver refuses to
answer, and it gave up: `vkEnumeratePhysicalDevices` returned
`VK_ERROR_INITIALIZATION_FAILED` and zero devices.

0.0.87 answers the query per IP type: the compute IP has one ring, the graphics IP has
one when the graphics queue came up, and every other IP has none.

The page table tree moves to 0.0.88.

### What the twenty-seventh rnsmu=5 boot showed (0.0.87, 2026-11-14)

The boot of 2026-11-14 at 17:53:16 (0.0.87, sha256
0c153fac083924fd302892a29c8ef1d4ed92fb83e31c2c5868520e86e0502e41) builds a Vulkan
device for the first time.

* The loader (built from the Khronos sources, no patch) creates an instance and
  `vkEnumeratePhysicalDevices` returns **one** device: the vendor 0x1002 and the
  device id 0x7480 of this card. The same program on the boot of 0.0.86 returned
  `VK_ERROR_INITIALIZATION_FAILED` and zero devices, and the driver printed
  `amdgpu: ac_drm_query_firmware_version(vcn) failed.`; that message is gone.
* The bridge names the card after the device id the driver answers with ("AMD Radeon
  RX 7600"), reads the place of the card on the bus out of the registry (0:9:0.0,
  macOS's own numbering) and reports the numbers of this card (family 145, 2 SE x 2
  SA, 32 CU, `GB_ADDR_CONFIG` 0x343).
* The rest of the boot is unchanged and green: the invalidation of the VM ladder still
  works (`navi33-vm-invalidate`: `req_offset` 0x291c, `ack_ok` 1, `polls` 1, the
  pipe of the MES at its idle value 0x703c), the compute path is verified (the marker
  0x600dc0de is in the user buffer) and the graphics queue mapped and passed its three
  self tests (`navi33-gfx-queue`: `ok` 1, `add_ok` 1, `scratch` 0xdeadbeef).
* The bridge test still stops at the VRAM heap: `FAILED: vram heap 0`. The Navi 33 has
  no pool of its own yet, so the driver has nothing to allocate a buffer in. That is
  the next rung of the ladder, not a fault of this one.

### What 0.0.88 does about it

One rung, one behaviour: a VMID with a page table of its own.

The probe of 0.0.86 enabled the context of VMID 9 but the page table behind it is
still the one of the native path. 0.0.88 builds a page table tree of its own for one
VMID, maps one address of the connection's own through it, points the context of the
VMID at that tree, and has the compute queue write through that address, so that the
driver reads the marker back from the page the mapping names. That is the smallest
step that shows the hardware walking a page table the driver built.

Two things had to be settled before the code was written. The first one is settled, by
reading the kernel tree again for the shape the bridge has (a process, not a user queue):

* the VMID of a dispatch travels in the `INDIRECT_BUFFER` packet. Linux builds the
  control dword of that packet as `INDIRECT_BUFFER_VALID | ib->length_dw | (vmid << 24)`
  (`gfx_v11_0.c`), with the VMID of the job (`AMDGPU_JOB_GET_VMID`, the one the id
  manager gave the process). The VMID sits in the bits 27 to 24 of the dword, four bits
  wide (`AMDGPU_NUM_VMID` is 16).
* `CP_HQD_VMID` (0x1fac) is the other thing, and it is not the same knob: it is the
  VMID the command processor uses for the memory of the queue itself (the ring, the
  end-of-pipe buffer, the doorbell, the fetch of the indirect buffer). On the DRM path
  Linux leaves it at 0 (`gfx_v11_0.c`: `mqd->cp_hqd_vmid = 0`), because that memory is
  in the GART window, which is the page table of VMID 0. The KFD sets it to the VMID of
  the queue (`kfd_mqd_manager_v11.c`), because there the queue lives in the VMID of its
  own.

So the model of the bridge is the DRM one, and the driver of the other card already
implements it (`docs/COMPAT.md`): a connection owns a VMID from 1 to 7, the tree of
that VMID holds the buffers the connection maps, the memory of the queue stays in the
GART window under VMID 0, and the dispatch carries the VMID of the connection in the
bits 27 to 24 of the indirect buffer packet. The page table of the VMID goes to
`GCVM_CONTEXT<vmid>_PAGE_TABLE_BASE_ADDR` (0x16f3 + 2 vmid, two dwords per VMID), and
the TLB of that VMID is dropped through the firmware, the way 0.0.86 proved it can.

The second thing is still open: where the tree lives in VRAM, and how the CPU writes it.
What the card says about its memory is known now (the boot of 0.0.87 publishes it): the
usable VRAM is 8176 MiB (`navi33-address-space-audit`: `usable_mib` 0x1ff0), the CPU
sees 256 MiB of it (`bar0_mib` 0x100), the framebuffer starts at 0x80_0000_0000 and
ends at 0x81FE_FFFF_FFF, and the framebuffer offset of a page table entry is 0, so a
local entry holds the bare VRAM offset.

The reservation of that VRAM is already done and checked: the ledger of the boot owns
the GART page table at 0xff00000, a page of it for a probe and a page for a scratch
(`navi33-vram-reservation-ledger`: `page_table_offset` 0xff00000, `dummy_offset`
0xfeff000, `scratch_offset` 0xfefe000, `reserved_bytes` 0x102000, `ledger_owned` 1,
`geometry_verified` 1, `console_verified` 1). What the ledger did not allow yet was
the writing: `may_write_vram` was 0, `may_install_gart_ptes` is 0, and
`allocator_inactive` is 1 with `allocator_carve_required` 1. The model of the
allocator that would carve the visible window around that reservation exists
(`navi33_allocator_carve.h`: the tail from 0x0d000000 to 0x10000000, with
`kHardwareWritesEnabled` false).

The second question — where the tree lives in VRAM and how the CPU writes it — is
settled by the boot of 0.0.87 and by the ledger:

* The pool of the table pages is a range the ledger owns. The reservation planner puts
  the 1 MiB page table of the GART at the top of the window the CPU reaches
  (0xff00000 on this card), the two probe pages right below it (0xfeff000, 0xfefe000)
  and, new in 0.0.88, the pool of the table pages of the user VMIDs below those two
  pages: a mebibyte at 0x0fdfe000. It is inside the window the CPU reaches, above the
  boot console (8294528 bytes at offset 0) and below the page table of the GART, and
  the ledger checks it against the console the way it checks the other ranges.
* The tables are written through the index and data registers of the memory hub
  (`rn_vram_wr32`). That path is neither new nor untested: the SDMA test writes
  0xa1a1a1a1 into the VRAM at 0x0c000000 and reads it back, and the IP discovery
  table is read through it at every boot.
* The write gate opens, but only over the range the ledger owns: `may_write_vram` is
  1 from this rung on, `may_install_gart_ptes` stays 0, and the number of reserved
  bytes grows from 0x102000 to 0x202000.

What the rung does, in order:

1. The boot argument `rednavi_navi33_vm=1` is read at the start of `start()`, before
   the ledger, because the ledger has to own the pool of the tables.
2. The ledger runs when the ladder is on, not only when the owner probe is on, and it
   reports the offset of the pool (`vm_trees_offset`).
3. When the native path is up, the contexts of the VMIDs 1 to 7 are enabled the way
   Linux enables them (`PAGE_TABLE_DEPTH` 3 over the 48-bit space, the pool of 1 to 7
   for the processes) and the pool is armed.
4. A connection takes a VMID from the lease of the seven, takes a page of the pool for
   the root of its tree, writes the tree through the memory hub and points the context
   of the VMID at it. The invalidation of the tree goes through the firmware, the way
   0.0.86 proved it can: the CPU path (`rn_vm_bind` writes `PAGE_TABLE_BASE_ADDR` and
   then invalidates) takes the translation unit of the hub and never gives it back
   (0.0.59).
5. The fence page of the connection is mapped into the tree of its VMID. The page is a
   page of host memory in the window of the GART, but the work of the connection runs
   in the address space of its own VMID — the VMID of a job travels in the indirect
   buffer packet, and the fence of a job belongs to the address space of the job
   (`amdgpu_ib.c`) — so the page is mapped into the tree at the same address.
6. `RN_UC_VA_MAP` is refused for a connection without a VMID (`kIOReturnUnsupported`),
   instead of walking the page table machinery of the other card and ending in the CPU
   invalidation of 0.0.59.
7. The command buffer of a connection with a VMID has to be inside the tree of that
   VMID: the check of the submit path changes from "inside a buffer of the GART" to
   "inside a mapping of the connection".

The telemetry is `navi33-vm`: `enabled` (the boot argument), `ready` (the pool and
the contexts), `pool` (the base of the pool in VRAM), `visible` (the window the CPU
reaches), `vmid_used` (the bit mask of the lease), `vmid` (the VMID of the last
connection that took one), `root` (the root of its tree), `ack_ok` (whether the
firmware acknowledged the invalidation of that tree) and `mapped` (the pages a
connection has mapped).

The pool of one VMID is sixteen pages: the root, the three directories and thirteen
page tables of 2 MB, so a connection can map about 26 MB of its own address space
before the pool of that VMID is empty. The card has no pool of VRAM of its own yet,
which is the next rung (0.0.89) and the reason the bridge still has no memory to
allocate a buffer in.

Nothing of this has run on the card yet.

### What the twenty-eighth rnsmu=5 boot showed (0.0.88, 2026-11-14)

The boot of 2026-11-14 at 19:49:42 (0.0.88, sha256
27c76c1ff228170b07f1092129ba19ddc5865f7eb6fc34e6adbee9ca9d569ac9) loads the kext
and arms the user VM, but the ladder stops before the first firmware image, so
nothing of the VM was ever used.

What the boot says:

* The VM is armed: `navi33-vm` has `enabled` 1, `ready` 1 and `pool` 0xfdfe000,
  the range the ledger owns for the table pages of the user VMIDs, and the ledger
  says the same (`navi33-vram-reservation-ledger`: `vm_trees_offset` 0xfdfe000,
  `vm_enabled` 1, `ledger_owned` 1, `may_write_vram` 1, `reserved_bytes`
  0x202000). No connection took a VMID (`vmid` 0), because nothing opened the
  driver.
* The ladder stopped at the PSP chain: `navi33-p7-psp-runtime` has `chain_done`
  0 (four components in the boot of 0.0.87), `psp_ok` 0, `gart_ready` 0,
  `may_issue_psp_bootloader` 0, and the four C2PMSG replies of the chain are
  all zero. The SMU version was never asked (`navi33-native-smu-version`:
  `command_sent` 0, `transport_rc` -EAGAIN, the value it starts with), the RLC
  chain was never loaded (`navi33-native-rlc`: `blocker` 3, "the SMU handshake
  is not verified"), and everything behind them (the compute, the MES, the
  graphics queue) is zero.
* The reason is in the allocator carve, which is software only and runs before
  the chain: `navi33-p6-allocator-carve` has `error` 6,
  `ReservationOutsidePool`, and `carve_verified` 0.

The chain of the failure is this one. The visible window the allocator may use
ends at 0x10000000. The range the driver gave it as "reserved" started at the
scratch page (0xfefe000) with the length of the whole owned range (0x202000),
so it ended at 0x10100000, one mebibyte past the end of the window. The carve
refuses a reservation that leaves the pool, so `carve_verified` was 0, and the
execution gate of P7 needs it (`navi33_p7_runtime.h`: no carve, no gate). The
gate stopped before it may program the GART, so the GART was never ready, and
the PSP chain, which the gate holds back with the GART, was never loaded.

This is a fault of 0.0.88 itself, not of the card: the pool of the table pages
of the user VMIDs was added below the two probe pages, so the owned range grew
by a mebibyte and grew downwards, while the two places that take the owned
range as the reserved range still started it at the scratch page.

### What 0.0.89 does about it

The ledger reports the range it owns as one range, from the pool of the table
pages of the user VMIDs to the end of the page table of the GART
(`navi33-vram-reservation-ledger`: `reserved_offset` 0xfdfe000,
`reserved_bytes` 0x202000), and the two places that need it — the carve of the
visible allocator and the plan of the TMR — take that range instead of
building one from the scratch page. The range ends exactly at the top of the
window now, which is what the carve needs.

The host tests say the same: the ledger test checks that the owned range
starts at the pool of the table pages and ends at the end of the page table of
the GART, and the carve test cuts the range the ledger reports out of the
visible window and refuses the range that starts one mebibyte too high.

Nothing else changes, and the user VM of 0.0.88 is still not on the card: the
ladder of that boot never reached the point where a connection could take a
VMID.

### What the twenty-ninth rnsmu=5 boot showed (0.0.89, 2026-11-14)

The boot of 2026-11-14 at 19:57:09 (0.0.89, sha256
62577abc9020ef973517fca7cb95da709bdc00655223fba9c446d301041b92cc) puts the ladder
back where it was, and then the bridge finds no device.

The ladder is whole again. The carve is verified (`navi33-p6-allocator-carve`:
`error` 0, `carve_verified` 1, `reservation_start` 0xfdfe000,
`reservation_bytes` 0x202000, `reserved_pages` 0x202), the PSP chain is loaded
again (`navi33-p7-psp-runtime`: `chain_done` 4, `psp_ok` 1, `gart_ready` 1),
and the compute, the invalidation of the VM ladder, the write of a register
through the firmware, the graphics queue and the buffer the GPU computed into
are **identical to the boot of 0.0.87, field for field**. The VM is armed on top
of it: `navi33-vm` has `ready` 1 and `pool` 0xfdfe000, and the ledger
publishes the range it owns (`reserved_offset` 0xfdfe000, `reserved_bytes`
0x202000).

But the loader finds **no physical device** (`vkEnumeratePhysicalDevices` returns
`VK_ERROR_INITIALIZATION_FAILED`, zero devices), and the VM telemetry says why:
`navi33-vm` has `vmid` 0, `vmid_used` 0, `root` 0, `mapped` 0. No connection
ever took a VMID.

The reason is in the gate of the take. It asked for `gpuLive`, and that flag
belongs to the other card: the code says so where it is used ("gpuLive belongs
to the Navi 32 path and is never set on this card"), and the SDMA test that sets
it is behind `rednavi_sdma_test=1`, which is not in the boot arguments of this
card. So the gate was never true, every connection was refused, the open of the
user client failed, and the bridge built no device. The failure was clean: no
screen, no hang, and the ladder itself was untouched.

### What 0.0.90 does about it

The gate of the take is the native path of this card (`navi33NativeReady`, the
flag the fence page of the connection already needs), and not the flag of the
other card.

The telemetry says why a connection did not get a VMID: `navi33-vm` has
`fail` (1 the ladder, the pool or the native path is not there, 2 the pool of
the VMID is empty, 3 the firmware did not acknowledge the invalidation of the
tree) and `native_ready`.

What is still open after this: the invalidation of a tree has been measured for
VMID 9, the one inside the mask the MES was told the hub has (0xff00). A
connection of the bridge gets a VMID from 1 to 7, outside that mask, so whether
the firmware acknowledges the invalidation of such a VMID is not known yet. The
request is written by the firmware and the wait for the acknowledge is bounded,
so a firmware that does not answer costs a failed connection, not a screen.
### What the thirtieth rnsmu=5 boot showed (0.0.90, 2026-11-14)

The boot of 2026-11-14 at 20:02:57 (0.0.90, sha256
34386edf9fd7a01ba38461b7b9aac048adb0c6904b571f85d29baad6be9fcb77) is the first
boot in which a connection of the bridge has an address space of its own.

* The connection takes a VMID of its own and builds a tree: `navi33-vm` has
  `vmid` 1, `root` 0xfdfe000 (the first page of the pool of the table pages,
  in the range the ledger owns), `ack_ok` 1, `fail` 0 and `native_ready` 1.
  The acknowledge is the answer of the firmware to the invalidation of the
  tree of that VMID, and it is the first one outside the mask the MES was
  told the hub has (0xff00, VMIDs 8 to 15): the invalidation of a VMID of
  1 to 7 works.
* The bridge builds a device again: `vkEnumeratePhysicalDevices` returns one
  device (the vendor 0x1002 and the device id 0x7480 of this card), where the
  boot of 0.0.89 returned none.
* The ladder is untouched. Compared with the boot of 0.0.87, every property
  that is not a timing or an address of the run is the same: the compute is
  verified, the invalidation of the VM ladder is acknowledged, the register
  write through the firmware works, the graphics queue passed its three self
  tests, the buffer the GPU computed into holds the marker, and the queue
  never stalled (`navi33-queue-stall`: 0). The only differences are the
  ranges of the ledger (the pool of the table pages is in it now) and the
  write gate, which is open over that range (`may_write_vram` 1).

What this does not say: the tree has not been walked by the hardware yet. The
driver wrote it, the firmware acknowledged the invalidation of it, but
nothing has been fetched through it, because the command buffer of a
connection has to be inside the tree of its VMID and the card has no pool of
VRAM to allocate that command buffer in yet (the bridge test stops at the
VRAM heap, which is 0 on this card).

The telemetry is a snapshot of the moment the VMID was taken: the page the
fence page of the connection was mapped at and the state of the lease after
the connection closed are not in it yet.

### What 0.0.91 does about it

The card gets a pool of VRAM of its own, so that the bridge can allocate. The
pool is the device-local range: the VRAM above the window the CPU reaches
(256 MiB at the bottom of the VRAM, because FB_OFFSET is 0 on this card) and
below the table of the discovery (64 KiB below the end of the VRAM the card
reports, 0x1feff0000 here). That is 7919 MiB and 960 KiB, more than the
gibibyte the bridge asks for before it builds a device
(`ac_drm_query_heap_info`, the heap of the VRAM domain). The pool is planned
in `RedNavi/navi33_vram_pool.h` (a host-only contract, with its own test),
built only when the native path is up, and only behind the boot argument
`rednavi_navi33_vram_pool=1`. `navi33-vram-pool` says where it is and
whether the allocator hands out of it.

Three places knew only about the other card, and are fixed with it:

* `createVramBo` asked for `gpuLive`, a flag of the Navi 32 path that is
  never set here (the same mistake as the gate of the take in 0.0.90). It
  asks for the native path of this card now.
* `navi33VmMap` only knew host pages: the entry of a page of host memory
  carries the bus address of the page. A page of local VRAM carries its
  offset in VRAM instead (the PTE of a local page takes the offset, not the
  MC address), and a buffer of local VRAM is contiguous, so the entry of its
  page i is the offset of the buffer plus i * 4096. Without this, a buffer of
  the new pool could not be mapped into the tree of a connection.
* The visible pool is not built at all in this rung, and a request for a
  visible buffer is refused. The window the CPU reaches holds the boot
  console, the images of the firmware (the PSP put them at 0xda2df00 to
  0xe2d0000 and up), the plan of the TMR (0xd100000, 19 MiB) and the range
  the ledger owns (0xfdfe000 to 0x10000000). The model of the carve of
  0.0.89 only removes the last of them; nothing has measured the others, and
  a pool that handed out a page of the firmware images would take the ladder
  down with it. The device-local pool is enough for the bridge (the heap of
  the VRAM domain is the sum of both pools) and the visible one can wait for
  a measurement of its free parts.

The telemetry of the VM is published when the state of the tree is complete:
after the mapping of the fence page of the connection and after the release
of the VMID. Before this, `mapped` and `vmid_used` were a snapshot of the
moment the VMID was taken.

What is still open: the pool is planned from the geometry the card reports
and from the address of the table of the discovery, and nothing in it has
been written or read yet. The first use of it is a buffer of the bridge, and
the first thing that proves it is the bridge test passing the heap of the
VRAM and allocating a buffer out of it.

### What the thirty-first rnsmu=5 boot showed (0.0.91, 2026-11-14)

The boot of 2026-11-14 at 20:16:36 (0.0.91, sha256
de2a3a4c15a0f7a27f8f6bb6b930e5265a42c5609871883cefb3a39054963f6c, UUID
A82A04DE-D7F8-3B7D-B8F9-6DB5D907B688) is the first boot in which the hardware
walks a tree of a user VMID.

* The pool of local VRAM is there: `navi33-vram-pool` has `enabled` 1,
  `ready` 1, `error` 0, `base` 0x10000000 (above the 256 MiB the CPU
  reaches) and `pages` 2027504. The pool is 7919 MiB and 960 KiB. Two of
  its fields are cut to 32 bits (`bytes` is 0xeeff0000 and `discovery` is
  0xfeff0000, the low halves of 0x1eeff0000 and 0x1feff0000), so `pages` is
  the field to read; the addresses above 4 GiB want a wider field, and that
  is a job for a later rung.
* The bridge finds the memory it asked for: the heap of the VRAM domain is
  7919 MB (the device-local pool; there is no visible pool on this card yet)
  and the heap of the GTT is 2048 MB. The bridge allocates its hundred
  buffers, maps them, creates its context and its sync objects, and
  submits.
* **The hardware walks the tree of the VMID for the first time**: the
  dispatch of the bridge test gives the right answer, `0x600dc0de`, in the
  buffer of the test. The shader read its code and wrote its result through
  the tree of VMID 1, so the four levels of the tree, the shape of the
  directory entries and the form of the system entries are the ones the card
  expects.
* The ladder is untouched. The compute of the native path is verified, the
  graphics queue passed its three self tests, the buffer of the user holds
  the marker, and the queue never stalled (`navi33-queue-stall`: 0). The
  telemetry of the VM is published when the tree is complete now: after the
  run `navi33-vm` has `vmid` 1, `vmid_used` 0 (the VMID is back in the pool),
  `root` 0xfdfe000, `ack_ok` 1, `mapped` 5 and `fail` 0.

What this does not say: **the fence of the connection does not come back.**
The job runs (the result is right), but the wait for the sequence number ends
on the timeout (-101), the query of the fence answers `expired = 0`, the wait
for the sync object times out, and the timeline stays at 0. The queue itself
is not stuck: the write pointer of the end-of-pipe buffer moved, and the card
raised ten interrupts, nine of them from the memory controller (client 0x12,
the faults of the virtual memory) and none from the command processor (no
end-of-pipe interrupt, which is what the fence asks for once the write is
confirmed).

Two more things the boot says, both beside the fence:

* A buffer of 64 MB cannot be mapped: the pool of the table pages of a VMID
  has 16 pages, and a buffer of that size needs 32 page tables, so the
  mapping is refused (-102). The pool has to grow, or the buffer has to be
  split.
* A command buffer in the upper half of the address space is refused, as it
  always was (-102).

### What the fence of a connection does not come back, and what 0.0.92 does about it

The work of a connection runs in the address space of its own VMID, and the
fence of that work never reaches the page of the connection. The diagnosis
of 0.0.92 was made from user space, without a boot of its own:
`tools/native_boot/navi33_uc_vm_probe.c` takes a VMID of its own, maps a
buffer of host memory into the tree of that VMID, reads the tree back out of
the VRAM, builds a command buffer in it, submits it and waits for the fence.

What the card said on the boot of 0.0.91 (the program ran on it):

* The tree is the one the driver built, and the hardware walks it. The four
  levels are at the addresses of the pool of the VMID (the root at
  0xfdfe000, then 0xfe02000, 0xfe03000 and 0xfe04000), and the entry of the
  page the program mapped is a system entry with the bus address of that
  page (flags 0x77, MTYPE_UC).
* The fence page of the connection is in that tree, at the address of the
  GART window that the driver mapped it at (VA 0x7fff04324000, entry
  0x00030003d6b5b077), and the RELEASE_MEM packet of the submit carries
  exactly that address. The two agree.
* The dispatch runs: the shader stored 0x600dc0de in the buffer of the
  program, which is the value the card writes in its own compute.
* The fence does not move: `seq_signaled` stays 0, the wait ends on the
  timeout, and the card raises no end-of-pipe interrupt (the fence asks for
  it once the write is confirmed).
* Every dispatch of a connection costs the card five faults of the virtual
  memory (the count of the client 0x12 of the interrupt ring grew by five
  per dispatch), and the status of those faults is the same 0x5010 the
  faults of 0.0.79 and 0.0.80 have.

So the tree is not the problem, and the address of the fence is not the
problem either. What is missing is the other side of the memory path.

Linux's gfx11 has two memory hubs, and each of them has a page table base
of its own for every VMID: the GFXHUB has
`GCVM_CONTEXT0_PAGE_TABLE_BASE_ADDR` and the MMHUB has
`MMVM_CONTEXT0_PAGE_TABLE_BASE_ADDR` (gfxhub_v3_0.c and mmhub_v3_0.c:
`gfxhub_v3_0_setup_vm_pt_regs` and `mmhub_v3_0_setup_vm_pt_regs` are the
same function for the two hubs, and the VMID walks the hubs of the device).
The engines reach memory through the GFXHUB and the command processor
reaches it through the MMHUB, so the write of the fence of a job - the
RELEASE_MEM packet - belongs to the context of the MMHUB of that job's
VMID.

This driver pointed only the GFXHUB at the tree of a connection
(`rn_navi33_vm_bind`), and the MMHUB had only the VMID 0 of the GART
(`rn_mmhub_enable`). The write of the fence therefore had no page table to
be translated with, and the card answered with a fault of the virtual
memory instead of with the value.

0.0.92 gives the MMHUB the same contexts the GFXHUB has: the control of the
context (enabled, PAGE_TABLE_DEPTH 3 over the 48-bit space, the fault
defaults, no retry), the range of addresses, and the page table base, which
is set when the VMID is bound and cleared when it is given back. The state
of the context and the fault of each of the two hubs are published as
`navi33-mmhub-vm`, so a boot that still does not write the fence says
which hub could not translate what.

What is still open: the invalidation of the TLB of the MMHUB for a VMID.
The GFXHUB is invalidated through the firmware (0.0.86), the MMHUB is not,
so a connection that takes a VMID again can meet the entries of the tree
before it. The addresses of the GART window are never reused, so the fence
page of a new connection has an address of its own and is not affected;
the buffers of a program are mapped at the addresses the program picks, and
those can be. That is the next rung.

### What the thirty-second rnsmu=5 boot showed (0.0.92, 2026-11-14), and what the fence needs

The boot of 0.0.92 answered the question of 0.0.91: the fence of a
connection comes back. The program of user space
(`tools/native_boot/navi33_uc_vm_probe.c`) submitted its dispatch, the
fence of the connection reached the sequence number, and the wait ended on
the end-of-pipe interrupt of the card. The MMHUB was given the contexts of
the user VMIDs, and the write of the fence had a page table to be
translated with.

The bridge did not. `mesa-bridge/bridge_test` still ends with

    FAILED: map 64 MB: -102
    FAILED: wait for the syncobj -101
    FAILED: fence 2 0 0
    dispatch: sequence 2, result 0x600dc0de

The dispatch is right (the shader stored 0x600dc0de in the buffer of the
program) and the fence of that dispatch does not come back.

The difference between the two programs was measured, from user space, on
the card of the boot of 0.0.92 (no boot of its own was needed).
`tools/native_boot/navi33_uc_fence_bisect.c` does the work of the bridge
one step at a time and asks for the fence after every step, and
`mesa-bridge/test/bridge_bisect.c` does the same through the functions the
bridge itself uses. What came out of it:

* The failure is not the layout of the bridge. A program that puts its
  command buffer at 0x10000 and its data in the upper half
  (0xffff800000000000), the way the bridge does, gets its fence back.
* The failure is not the mapping of 64 MB that the pool of the tables
  cannot hold. A program that asks for it, is refused with the same
  `-102`, and then submits its dispatch, gets its fence back.
* The failure follows the bridge's test and not the program: the same
  program that worked a moment before the bridge's test fails after it, and
  a program that failed a moment before works after a few more
  connections. The card heals by itself.
* The failure is not the address space of the VMID. A connection that holds
  the VMID 1 open and a second connection that works in the VMID 2, which
  the card has never seen, fails as well.
* At the moment of the failure, everything the driver programs is right.
  The MMHUB has the tree of the VMID (`base_lo` 0xfdfe001, the control
  word 0x1effe07: the context is on, the depth is 3), the entry of the
  fence page in the tree of the VMID is a system entry with the bus
  address of that page, and the entry of the same page in the table of the
  GART window of the card is the same entry, bit for bit
  (0x00030005040e6077 in both, read back out of the VRAM in the same run).
  The end-of-pipe interrupt of the job arrives, so the job ran.
* The memory controller of the card reports faults of the virtual memory
  while this happens (the count of the client 0x12 of the interrupt ring
  grows), and the status of the faults of the GFXHUB that the driver reads
  is 0.

So the write of the fence - the RELEASE_MEM packet of the submit - does
not land, although both page tables that could translate it hold the
right entry, and although the job itself ran to the end.

What was ruled out, and how:

* "The address of the fence is wrong": the RELEASE_MEM carries the address
  of the fence page of the connection, and that page is in the tree of the
  VMID at exactly that address.
* "The tree of the VMID is wrong": the whole tree was read back out of the
  VRAM, page by page, and the entry of the fence page is right.
* "The table of the GART window is wrong": the entry of the same page in
  the table of the window is the same entry.
* "The MMHUB has no context for this VMID": the context of the VMID is on
  and points at the tree.
* "The MMHUB holds the entries of an earlier tree": a VMID the card has
  never used fails the same way.
* "The work of the connection runs in the wrong address space": the shader
  stored its result in the right page, so the GFXHUB translated it right.

What is left is the state of the two hubs between the binding of a tree
and the write of the fence: the TLB of the MMHUB is never invalidated by
this driver (the GFXHUB is invalidated through the firmware, 0.0.86), and
the TLB of the GART window of the VMID 0 is invalidated only when a buffer
is released (`rn_gart_flush` in `destroyBo`), never when one is mapped.
Both are gaps against Linux, which invalidates the TLB of both hubs for a
VMID whenever its tree changes (amdgpu_vm_flush calls the flush of the
gfxhub and the flush of the mmhub).

What this rung does not do: it does not change the behaviour of the driver.
The two programs of user space and the log of the boot are what it adds,
and the question it leaves for the next one is narrow: does the write of
the fence fault in the MMHUB, and where does it go when it does not fault.
The MMHUB latches its faults in registers of its own, and the driver reads
the ones of the GFXHUB for both hubs; the registers of the MMHUB are in
the headers of Linux (mmhub_3_0_2_offset.h), and the next rung has to
read them and publish them next to the state of the context.

### What 0.0.93 does about it: the second memory hub forgets the tree as well

Linux drops what a hub translated for a VMID whenever the tree of that VMID
changes, and it does it on both hubs of the device.
`amdgpu_gpu_set_user_gpu_addr` walks the hubs of the device and
`gmc_v11_0_flush_gpu_tlb` takes the hub as an argument, so the MMHUB gets
the same request as the GFXHUB. The request goes to engine 17 of the hub
(the comment of Linux says "Use register 17 for GART"), and it carries the
bits of the VMID and the levels that are to be invalidated
(`mmhub_v3_0_get_invalidate_req`).

This driver invalidated only the GFXHUB when it bound the tree of a VMID
(`rn_navi33_vm_bind`), and the MMHUB kept every translation it had made for
that VMID. That is the shape of the failure of 0.0.92: the write of the
fence went to a translation the hub had made before, the fault status of
the MMHUB stayed 0, and the two page tables that could translate the write
were both right.

0.0.93 asks the firmware to invalidate the TLB of the MMHUB for the VMID
that is bound, with the frame of the GFXHUB (MESAPI__MISC,
MESAPI_MISC__WAIT_REG_MEM) and with the absolute offsets of the request and
of the acknowledge of the MMHUB, the way Linux hands them to the firmware.
The request goes through the firmware rather than through the CPU, because
a request written by the CPU takes the translation unit of the hub and
never gives it back (0.0.59). The private invalidation of the MMHUB (bit
25 of `regMMVM_L2_BANK_SELECT_RESERVED_CID2`) is not done: Linux does it
on the CPU path, and this card does not use that path.

The result of the invalidation is published as `inv_sent`, `inv_ack_ok`
and `inv_ack` next to the state of the context of the MMHUB, so that a
boot can say whether the firmware took the request for the second hub and
whether it acknowledged it for that VMID. This is the only behaviour change
of the rung: the binding of a tree now invalidates the MMHUB as well, and
the result of that invalidation is measured and published. The binding
still reports the result of the GFXHUB, because Linux only logs the result
of the second hub as well.

What the rung cannot answer on its own: whether the second hub was the
reason the fence did not land. The measurement of the rung is the
acknowledgment of the hub, and an acknowledgment says that the request was
carried out, not that the write of the fence was translated right
afterwards. If the fence comes back, the gap against Linux was the gap. If
it does not, the tree of the MMHUB is still to be looked at.

### What the thirty-third rnsmu=5 boot showed (0.0.93, 2026-11-15)

The boot of 0.0.93 answered the question the rung was built for: the second
memory hub did not acknowledge the invalidation. The request went to the
firmware (`inv_sent` 1), and the acknowledge of engine 17 of the MMHUB
never held the bit of the VMID (`inv_ack_ok` 0, `inv_ack` 0). The
request register of the MMHUB was not read back in this boot, so it is not
known whether the firmware wrote the request into the hub at all; that is
what the telemetry of 0.0.94 asks.

The comparison with Linux came out the same for every part that could be
checked offline: the MMHUB's invalidate engine 17 sits at the same address
as in Linux (`mmhub_3_0_2_offset.h`: SEM 0x06e2, REQ 0x06f4, ACK 0x0706,
and the address range of the engine at 0x0729 and 0x072a), the request
value has the same layout as `mmhub_v3_0_get_invalidate_req` builds, and
Linux writes the request of the MMHUB to the same register this driver
writes it to (`gmc_v11_0_flush_gpu_tlb` takes the hub of the device and
adds the distance between the invalidate engines to the base of engine 0;
the base of the MMHUB is `regMMVM_INVALIDATE_ENG0_REQ`).

What the boot showed about the bridge is the more useful part:

* The fence of a connection comes back. The program of user space
  (`tools/native_boot/navi33_uc_vm_probe.c`) submitted its dispatch, the
  fence of the connection reached the sequence number, and the wait ended on
  the end-of-pipe interrupt of the card.
* The bridge's own fence comes back as well, as long as nothing faults:
  `mesa-bridge/test/bridge_bisect` got the fence after the maps, after a
  hundred buffers and after the buffer of 64 MB the driver refused, and the
  value the shader stored was 0x600dc0de every time.
* The faulting dispatch is what stops it. The fourth step of the bisect
  dispatches into a page that is not mapped, and from then on no fence of
  that card comes back: the fifth step, the sixth step and the whole of
  `bridge_test` after it wait for a fence that never comes.

So the chain of the failure of the bridge is: the driver refuses to map 64
MB, the bridge dispatches into the buffer it was refused, the dispatch
faults, and the fault takes the fence path of the card down with it.

Why the driver refuses the 64 MB is a matter of arithmetic: the pool of the
table pages had sixteen pages for each VMID, and a window of 64 MB needs
thirty-two page tables of 2 MB and the three directories above them. The
refusal was never a question of the size of the buffer but of the size of
the pool.

The fault of the virtual memory is latched on the GFXHUB and never cleared
(`gfx_fault_status` 0x14115d, the address 0x8_0000_41ff), and Linux
clears the status of a fault when it handles it. That is the next question
after the pool.

### What 0.0.94 does about it: the pool of the table pages is shared

Linux takes the tables of a process from the pool of the device and gives
them back when the process is gone (amdgpu_vm_ptb_alloc,
amdgpu_vm_ptb_free). This driver gave every VMID a slice of its own, and
the slice was too small for one window of 64 MB.

0.0.94 makes the pool shared: a page belongs to one connection at a time
and goes back to the pool when that connection gives its VMID back. The
pool is the whole mebibyte the VRAM ledger owns for the trees, which is 256
pages, and a connection that maps 64 MB takes 38 of them. The state of the
pool is published (`pool_used`, `pool_free`).

The rung also publishes what the invalidation of the second memory hub
left behind: the api status of the frame, the request register of the hub
after the frame and the semaphore of the engine, so that the next boot can
say whether the request reached the hub at all.

### What the thirty-fourth rnsmu=5 boot showed (0.0.94, 2026-11-15): the bridge runs, and RADV computes on this card

The boot of 0.0.94 answered the two questions of the rung.

The second memory hub acknowledges the invalidation now. The request
register of engine 17 of the MMHUB holds the request the driver built
(`inv_req` 0xf80002: the bit of the VMID 1 and the five invalidate bits),
the acknowledge holds the bit of the VMID (`inv_ack` 0x10002), the api
status of the frame is 1 and the semaphore of the engine is free. On the
boot of 0.0.93 the same three words were zero. The registers, the request
value and the frame are the ones of Linux, so the difference is in the
state of the card and not in the request; what 0.0.93 lacked was the
second hub with a tree of its own to invalidate.

And the bridge runs. `mesa-bridge/bridge_test` ends with `PASS` for the
first time on this card: the buffer of 64 MB is mapped (the driver refused
it with -102 before), the fence of every dispatch comes back, the wait of
the syncobj returns, the timeline reaches the point of the submitted work,
and the command buffer at an address that is not mapped is refused, which
is what the test asks for.

`mesa-bridge/test/bridge_bisect` says the same step by step:

    after the maps                    : seq 1, r 0, expired 1, value 0x600dc0de -> the fence is there
    after the hundred buffers         : seq 2, r 0, expired 1, value 0x600dc0de -> the fence is there
    map 64 MB: 0
    after the 64 MB buffer            : seq 3, r 0, expired 1, value 0x600dc0de -> the fence is there
    the dispatch into a page not mapped: seq 4, r 0, expired 1 -> the fence is there
    the submit with the syncobj       : seq 6, syncobj wait 0, expired 1, value 0x600dc0de -> the fence is there
    PASS

The step that was the end of the road on 0.0.93, the dispatch into a page
that is not mapped, no longer takes the fence path of the card down with
it. The reason is the pool: the dispatch went into the buffer of 64 MB
that the driver had refused, so it faulted, and the fault was the end of
the fences of that card. With the pool shared, the buffer is mapped, the
dispatch writes the last page of it (the value the shader stored is
0x600dc0de), and there is no fault.

### Vulkan on the RX 7600, 2026-11-15

With the bridge running, RADV computes on this card. The loader is the
one of the Khronos sources without a patch (1.4.368) and the ICD is the
`libvulkan_radeon.dylib` of the Mesa tree with the Darwin patch (ACO as
the compiler).

    device: AMD Radeon RX 7600 (RADV NAVI33)
    queue family 0: flags 0xf, 1 queue(s)
    queue family 1: flags 0xe, 1 queue(s)
    device and queue created
    buffer 256 bytes, memory type 2 (flags 0x6)
    buffer allocated, bound, mapped
    pipeline compiled (ACO)
    submitting
    wait for fence: 0
    PASS: 64 values right (v[63] = 196)

The stress test of the bridge (`mesa-bridge/test/vk_stress.c`, plain
Vulkan 1.1, compute only) passes in every mode that runs on the RX 7800 XT:

* `burst 200`: 200 separate submits of one dispatch each, 12800 values,
  0 wrong.
* `barrier 200`: a chain of 200 dependent dispatches in one command
  buffer, and the same chain over four submits tied by semaphores; 16384
  values, 0 wrong in both.
* `saturate 100`: 100 submits of 64 dependent dispatches over 2 M words,
  6400 dispatches in 8.66 s, 0 of 2097152 values wrong.
* `multi 3`: three rounds of 24 storage buffers alive at once (36 to
  41 MB per round), every value right in every round. This is the mode
  that uses more than one connection at a time, and it is the one that
  shows the shared pool of the table pages (0.0.94) doing its work.

The telemetry of the VM after the stress test: 64766 pages mapped in all,
the pool of the table pages empty again (every connection gave its VMID
back), the fault status of the MMHUB latched at 0x933 with the address
0x5010 (the dispatch of the bridge into the page that is not mapped), and
the fault status of the GFXHUB clear.

What is not done on this card yet: the graphics path (the queue of the
graphics IP is mapped and the compute path of it works, but gfx11 has no
separate program registers for a vertex shader, so a draw needs NGG),
the swap chain and the presentation, the memory in local VRAM (every
buffer is host memory), and the fault status of the MMHUB is never
cleared, the way Linux clears it when it handles a fault.

### What 0.0.95 does about it: the CPU-visible VRAM of the card

The bridge offers RADV a memory type that is device local and host
visible, and on this card that heap was empty. The driver had no pool of
visible VRAM: `createVramBo` refused a visible buffer on the Navi 33
("the window the CPU reaches holds the console, the images of the
firmware and the tables of the driver, and no part of it has been
measured to be free"), so every buffer of a program ended up in host
memory.

0.0.95 measures that window and builds the pool out of what is left.

The CPU reaches the first 256 MiB of the VRAM through BAR0. Three owners
live in that window, and all three are measured in the boot:

* the boot console of the card: the first thing BAR0 shows is the console
  (`console_offset_lo` 0), and it is as large as the mode needs
  (0x7e9080 bytes at the mode of this card);
* the TMR of the GPU: the region the firmware uses as its scratch memory,
  which the driver carves out of the window (0x0d100000, 19 MiB);
* the tables of the driver: the pool of the trees of the user VMIDs, the
  table of the GART and the two probe pages, at the end of the window
  (0x0fdfe000, 2 MiB).

What is left between them is the pool: 227 MiB in two ranges on this card
(0x07ea000 for 201 MiB and 0x0e400000 for 25 MiB). The plan refuses when
one of the owners of the window was not measured, because the window is
handed out only when the whole of it is accounted for; a range that ends
in the middle of a page takes that page with it, so the console keeps the
page it ends in.

A buffer of a visible range is mapped into the address space of the
connection the way the other buffers are (the offset of the buffer in the
VRAM, the way a local page takes its offset), and the CPU reaches it
through the aperture of BAR0, write-combined, the way the other card does
it. The driver already knew how to give such a buffer to a user program
(`clientMemoryForType` returns the descriptor of the buffer and the
write-combined option); what was missing was the pool behind it.

The state of the pool is published as `navi33-visible-pool`: the ranges
it hands out, their sizes, and why there is none when there is none.

### What the thirty-fifth rnsmu=5 boot showed (0.0.95, 2026-11-15): the pool of visible VRAM, and the 64 MB the bridge takes out of it

The boot of 0.0.95 (2026-11-15 09:56:51, sha256
82ba11aadbddb5c0432c159e509b803a92831eeae49dc123388f4a718462fbb8) answered
the question the rung was built for: the pool of CPU-visible VRAM is there,
and the bridge takes 64 MB out of it, the GPU writes into that buffer and the
CPU reads it back.

The pool, read from the card after the boot:

    "navi33-visible-pool" = {"bytes"=0xe314000,"count"=2,"error"=0,"ready"=1,
                              "r0_bytes"=0xc916000,"r0_off"=0x7ea000,
                              "r1_bytes"=0x19fe000,"r1_off"=0xe400000}

227 MiB in two ranges, exactly what the plan of 0.0.95 says: 201 MiB at
0x07ea000 and 25 MiB at 0x0e400000. All three owners of the window the CPU
reaches (the console of the card, the TMR of the GPU and the tables of the
driver) were measured in this boot, so the plan ran; had one of them been
missing, the pool would have been refused as a whole and `ready` would be 0.

The bridge asks the driver for the buffer in the VRAM domain (`preferred_heap`
`AMDGPU_GEM_DOMAIN_VRAM`, `flags` `AMDGPU_GEM_CREATE_CPU_ACCESS_REQUIRED`),
and the driver takes it out of that pool. A request for VRAM alone is never
served from host memory: the bridge asks the driver and refuses the allocation
when there is none, so the size of the request has to fit the pool.

    rn-bridge: bo 3, 67108864 bytes, domain 0x4 flags 0x1 -> placement 2
    64 MB of visible vram: the pool of the cpu-visible vram is 227 MB, 64 MB of it in use
    64 MB of visible vram at 0xffff800000200000: the shader stored 0x600dc0de in its last page, the cpu read it back

Three things in those lines:

* the placement is 2 (`RN_BO_VRAM_VISIBLE`): the buffer is in the VRAM inside
  the aperture of BAR0, not in host memory;
* the pool of the visible VRAM grew by exactly 64 MB, so the driver really
  took the buffer out of that pool (the heap query of the driver answers with
  the pages the pool has in use);
* the shader stored 0x600dc0de in the last page of the 64 MB and the CPU read
  the same value back through BAR0: the GPU wrote into the VRAM of the card
  and the CPU saw it, over the same 64 MB.

The whole test ends with `PASS`. The pages of the pool of the table pages are
back in the pool (256 free, `fail` 0), the fault status of the MMHUB is the
one latched in 0.0.93 (0x933 at 0x5010) and the fault status of the GFXHUB is
clear. The stress test of the bridge passes in every mode again (`burst 200`,
`barrier 200`, `saturate 100`, `multi 3`), so the pool of visible VRAM does
not disturb the rest of the memory path.

What this does not prove:

* the buffer a Vulkan program asks for as *host visible* is still served from
  host memory on purpose: a read of the visible VRAM is write-combined and
  slow, and `RN_BRIDGE_VRAM_FIRST=1` is the switch that puts those in the
  visible VRAM instead. What ran here is a request for the VRAM domain with
  the CPU access required, the shape a program asks for when it wants VRAM
  that the CPU may also touch;
* the device-local pool (the VRAM above the window the CPU reaches, 7919 MB)
  is untouched by this: a request that says `NO_CPU_ACCESS` goes there, and
  the CPU cannot map it at all;
* one buffer has to fit in one range of the pool. The allocator of the driver
  does not split a request, so the largest visible buffer on this card is the
  201 MiB of the first range, not the 227 MiB of the pool.

The evidence is in `docs/logs/navi33/native-init-095-navi33-visible-vram.json`
(the telemetry of the boot) and in the test itself
(`mesa-bridge/test/bridge_test.c`).

### What 0.0.96 does about it: the protection faults of the second memory hub

Two things kept the faults of the second memory hub from being usable.

The first is that nothing cleared them. Linux clears the status and the
address of a protection fault when it handles the fault — the hub keeps the
first one until then — and this driver had the path for the first hub
(`rn_vm_clear_fault`: the bit
`GCVM_L2_PROTECTION_FAULT_CNTL.CLEAR_PROTECTION_FAULT_STATUS_ADDR`) but not
for the second one. The fault of 0.0.93 — 0x933 at 0x5010 — has therefore
been on the card ever since, and every fault after it looked like that one.
0.0.96 clears the fault of the second hub the same way: the same bit of the
same kind of register
(`MMVM_L2_PROTECTION_FAULT_CNTL.CLEAR_PROTECTION_FAULT_STATUS_ADDR`, the
first bit of the control of the fault of the hub), written once with the bit
set and once without it, the way `rn_vm_clear_fault` does it for the first
hub. The request that asks for it is the one the user client already has
(`RN_UC_DIAG_CLEAR_FAULT`), and the number of clears is published as
`fault_clears` in `navi33-mmhub-vm`.

The register is the one of the 3.0.2 map, which is the map of this card
only: on the 3.0.0 of the other card the same register is at 0x0708, so the
clear is only done on the Navi 33. This is the trap the notes of the project
warn about: the two maps of the hub are not the same.

The second is that the context of a user VMID did not ask for the
write-protection fault. Linux sets the seven protection fault enable bits of
the context of every VMID (`mmhub_v3_0_setup_vmid_config`), and this driver
sets six of them: the seventh, the write one, went to the wrong bit. The
cause is in the generated register header, which had been edited by hand. The
shift of `MMVM_CONTEXT1_CNTL.WRITE_PROTECTION_FAULT_ENABLE_DEFAULT` was
0x13 while its mask is 0x00100000 (bit 20), and `REG_SET_FIELD` shifts the
value by the shift and masks it with the mask:

    #define REG_SET_FIELD(orig, reg, field, val) (((orig) & ~reg##__##field##_MASK) | (reg##__##field##_MASK & ((u32)(val) << reg##__##field##__SHIFT)))

With the shift of 0x13 the expression is `0x00100000 & (1 << 0x13)`, which
is zero: the bit was cleared instead of set. The write-protection fault of
the second hub was therefore never asked for, where Linux asks for it.

The header is generated (`tools/gen_gc_regs.py` with the spec of the MMHUB
in `tools/mmhub_regs_spec.txt`) and it now is generated again, from the AMD
mmhub_3_0_2 headers: the shift is the one of the headers (0x14) and the
register of the clear is in it. A check of every field of the four
generated headers — the mask has to fit in the bits that start at the shift —
finds no other pair like this one.

What this does not change: every mapping the driver makes is readable and
writeable (`rn_system_pte` and `rn_vram_pte` both carry the read, write
and execute bits, and the flags of the request of a mapping are not looked
at), so no page of a program is write-protected and the fault this bit asks
for cannot happen yet. The bit makes the hub behave the way Linux makes it
behave, and it is the bit that will matter when a page of a program is
mapped without the write permission.

What the boot cannot show: the control of the context of the VMID on the
second hub does not give its value back. `navi33-mmhub-vm` publishes
`cntl` (the control of the context), `base_lo` and `base_hi` (the base
of the tree of the VMID), and on this card they read 0x1effe07, zero and
zero: the control is the value the register has after a reset, and the base
of the tree is zero although the driver wrote it when the VMID was bound.
The write lands — the write of the fence of a job is translated with the tree
of that VMID, and only the driver knows that tree — but the registers of the
context do not give their value back. So the evidence that the context of a
VMID is the right one is the fence that comes back and not the published
control, and the evidence for the bit this rung fixes is the code and not a
register. The statement of 0.0.92, that the published state of the context
says which hub could not translate what, is too strong and is corrected here.
The fault of the hub is read from a status register and that one does give
its value back: it is the fault of 0.0.93, 0x933 at 0x5010, and it is what
this rung clears.

What this does not do either: it does not handle the fault. The driver has
no interrupt handler for the protection faults of the second hub; the clear
is something the ladder asks for, the way it asks for a reset of a queue.

### What the thirty-sixth rnsmu=5 boot showed (0.0.96, 2026-11-15): the fault of the second hub can be cleared, and it comes back with ordinary work

The boot of 0.0.96 (2026-11-15 10:20:06, sha256
d467a820dd084d283be300fc763fa8a68b03b1cb90f4f13bf99e4aef4f758d63, UUID
96C8A4D1-591D-3979-8A61-A4346BE718A7) answered the question the rung was
built for: the fault of the second memory hub can be cleared, and it comes
back — from ordinary work, not only from a page that is not mapped.

The first thing the boot gives is a clean slate, which no rung before it
had: the status of the fault of the second hub is zero at the start of the
boot, because nothing has latched on it yet. The fault of 0.0.93 has been
on the card since that boot, and every fault after it looked like that one.

The bridge test passes, and after it the status of the fault of the second
hub is not zero:

    "navi33-mmhub-vm" = {"fault_status"=0x932,"fault_addr_lo"=0x5010,...,
                          "fault_clears"=0x0,...}

The new command of the user space program asks the driver to clear it
(`rn_test fault`), and the status and the address go to zero while the
number of clears goes to one:

    "navi33-mmhub-vm" = {"fault_status"=0x0,"fault_addr_lo"=0x0,...,
                          "fault_clears"=0x1,...}

And then a plain dispatch brings it back. `rn_test vram` is a compute
dispatch into a buffer of device-local VRAM, nothing unusual, and after it
the status is 0x933 at the same address 0x5010.

So the fault of the second hub is provoked by the work itself. That is what
the ladder could not see before: the latch of 0.0.93 was still on the card,
so a new fault was indistinguishable from the old one. Now it can be
cleared, and a fault that comes after a clear is a fault that happened
after the clear.

What is still not known: what the address 0x5010 is. It is the same address
as the one of the fault of 0.0.93, and the same status appears in the
entries of the interrupt ring of the boot of 0.0.80 (0x5010 there is the
status of the entry, not an address). The fault is now clearable and
reproducible, which is the position to look at it from.

The rest of the boot is the same as the boot of 0.0.95: the pool of
CPU-visible VRAM is there with its two ranges (227 MiB), the bridge test
ends with `PASS` (the 64 MB of visible VRAM among it), `vk_dispatch` passes
with 1 and 64 groups, and the stress test of the bridge passes in every
mode (`burst 200`, `barrier 200`, `saturate 100`, `multi 3`).

One thing the boot does not settle: the published control of the context of
the VMID reads 0x1fffe07 here and 0x1effe07 in the boot of 0.0.95, so bit
24 differs between the two boots while the driver never writes it, and the
bit this rung fixed — the write-protection fault of the context, bit 20 —
is set in both. The published control therefore still does not show what
the driver wrote, as the section above says; what the write does to the
hub is not to be read from that register.

### Who owns the fault of the second hub (read on the boot of 0.0.96, 2026-11-15)

The status of the fault is a word that Linux decodes in
`mmhub_v3_0_2_print_l2_protection_fault_status()`: the client that made the
access, the direction of it, the VMID it used and three kinds of error. The
status 0x932 of the boot of 0.0.96 says:

| field | value | meaning |
|---|---|---|
| MORE_FAULTS | 0 | one fault since the clear |
| WALKER_ERROR | 0x8 | the walker reported an error |
| PERMISSION_FAULTS | 0x3 | the page did not allow the access |
| MAPPING_ERROR | 1 | the address is not mapped at all |
| CID | 4 | DCEDMC, the DMA of the display engine (`mmhub_client_ids_v3_0_2[]` of Linux) |
| RW | 0 | a read |
| ATOMIC | 0 | not an atomic access |
| VMID | 0 | the context of the GART window, not the VMID of a connection (which is 1) |

So the fault is not in the compute path at all: the GFXHUB has no fault
(`gfx_fault_status` is zero), the queue of the compute IP runs, the bridge
test and RADV pass, and the client that made the access is the display
engine. The address 0x5010 is inside the console region of BAR0 (the
console is at offset 0 and is 0x7e9080 bytes long,
`navi33-boot-framebuffer`), so the display engine read the console
framebuffer at offset 0x5010 and the second hub could not map it.

What the earlier reading of this fault got wrong: the rung of 0.0.96 and the
bisection that followed it said that the fault comes from the bridge test's
timeline (a submit with a timeline point and a wait for it). That was an
artifact of the measurement, not a property of the fault. The fault latches
on the hub until it is cleared, so a fault that happened *before* a program
started is still there when the program ends. A program that reads the fault
at its start and again at its end cannot tell the two apart unless it
clears it in between, and the bisection did clear it before every run — but
the display engine reads the console in every one of those runs too, so the
fault of the run before it was still latched when the next one started.

The way out is a program that reads the fault between the steps of one run,
and that is what a copy of the bridge test in /tmp does now (the repository's
test is untouched): it reads the property `navi33-mmhub-vm` between the
steps, and the result is that no step of the bridge test provokes the
fault — the fault of 0x933 was already latched when the first of those runs
started, and the runs that followed did not latch a new one.

So the fault of the second hub is a fault of the display engine, it is not in
the path of the GPU VM, and it does not stop the bridge test or RADV. What
is still open is why the display engine's read of the console cannot be
mapped: the system aperture of the second hub is programmed the way Linux
programs it (`gfx11.cpp`) and the identity aperture is disabled the way
Linux disables it, so what is left to look at is the address the display
engine is given and the region it lives in.

What the experiments on the boot of 0.0.96 say about when it happens:

* it does not happen while the machine is idle: the fault is cleared and the
  machine is left alone for ninety seconds, and the status stays zero.
* it does not happen when a buffer of host memory is made and freed without
  any work on the GPU (a program that opens a connection, allocates a 4 MB
  buffer, frees it and closes again). The GART pages are unmapped and the
  TLB of the hub is invalidated in that case, and the fault does not come.
* it does not happen when a dispatch writes into a buffer of device-local
  VRAM (`rn_test vram`).
* it came once with the smallest program of the driver (`rn_test`, the
  dispatch into the buffer of the connection and the wait for its fence),
  and once at the end of a run of the bridge test — after its last step, so
  after the program had read the fault for the last time.

So it is a rare event of the display side, not something a program of the
GPU VM does. The address of the console is the one macOS gave (XNU's
console, `PE_current_console`, at the start of BAR0), and the pool of
CPU-visible VRAM (0.0.95) starts above it, so the read is not into a
buffer of the pool. What is left to look at is the address the display
engine is given and the region it lives in.

The boot of 0.0.97 says more about the timing. The copy of the bridge test
that reads the fault between the steps of one run was run three times with
the fault cleared at the start of each run, and the fault was seen at a
different place every time: after the section of the plain dispatch in the
first run, not at all in the second, and during the fifty milliseconds of
the wait for a point that nobody signals in the third. So it is not a step
of the program that does it: the fault comes from the display engine while
the program runs, and where it is noticed depends on when it is looked
for. The rate is about one run in two or three of the bridge test, and the
machine on its own does not do it at all (ninety seconds with nothing
running).

### What 0.0.97 does about it: the pages of the GART window come back

The GART window of this card is 512 MB, 131072 pages of 4 KB, and a buffer
of host memory takes a run of pages of it: the address of the buffer in the
window is the start of the run and its pages are the run, because a buffer
has one address and the run has to be in one piece. Until 0.0.97 the driver
only ever handed out pages at the end of the window (`navi33BoNextPage`)
and gave none of them back: `destroyBo` unmapped the pages of a buffer that
was freed, but the counter did not go back, so the window was used up for
good. The bridge test takes 64 MB of it plus a hundred small buffers, so
after eight runs of the bridge test the driver refused every buffer of host
memory with ENOMEM — and a Vulkan program, which allocates and frees buffers
all the time, would have run into the same wall in minutes. That is what
happened on the boot of 0.0.96: the ninth run of the bridge test could not
get its 64 MB of host memory, and the run after it could not either.

0.0.97 gives the pages of a freed buffer back. The window has a pool, the
same range allocator as the pools of VRAM (a sorted list of free ranges that
merge when they touch), a buffer takes a run of pages from it and gives the
run back when it is freed. The pages are given back after the invalidation
of the TLB of the hub has been acknowledged, so a later buffer may take them
only when the hardware has let go of the old translation; a buffer whose
invalidation did not come is kept until the reboot, as before. The property
`navi33-gart-pool` says how many pages the window has, how many are free and
how many a buffer holds.

What this changes for a program: the address of a buffer in the GART window
may be given to another buffer after the first one is freed. It did not
before, because the pages were never given back. What it does not change:
the pages the native path owns are not in the pool, and the buffers of
device-local and CPU-visible VRAM do not live in the window at all.

### What the thirty-seventh rnsmu=5 boot showed (0.0.97, 2026-11-15): the pages of the GART window come back

The boot of 0.0.97 (2026-11-15 10:50:39, sha256
a95514483d77ecbeac39e421d0d27fe401c93efae8a105b39f290ece5ea107ac, UUID
F653E340-A420-3715-8E36-DB98E1A04364) is the boot that answers the question
the rung was built for: does the window of the GART survive a program that
allocates and frees buffers?

It does. The property of the pool says what the window has and what is
free:

    "navi33-gart-pool" = {"total_pages"=0x1fd4a,"free_pages"=0x1fd47,
                          "used_pages"=0x3}

That is 130378 pages of the window (the pool starts above the 694 pages
the native path owns), 130375 of them free, and the three that are in use
are the ring of the interrupt handler, the buffer of the end-of-pipe
interrupt and the page the fence of the last connection had.

The bridge test is run five times in a row, and every one of them ends with
`PASS` and every one of them gets its 64 MB of host memory:

    run 1: PASS  free_pages 0x1fd47  used_pages 3
    run 2: PASS  free_pages 0x1fd47  used_pages 3
    run 3: PASS  free_pages 0x1fd47  used_pages 3
    run 4: PASS  free_pages 0x1fd47  used_pages 3
    run 5: PASS  free_pages 0x1fd47  used_pages 3

The pages of the 64 MB buffer and of the hundred small ones come back every
time. On the boot of 0.0.96 the ninth run of the same test could not get
its 64 MB any more (`FAILED: a 64 MB buffer: -12`) and neither could the
tenth; here the hundredth run would get it. That was the point of the
rung: a Vulkan program allocates and frees buffers all the time, and it
would have run into that wall in minutes.

The rest of the boot is the boot of 0.0.96: the pool of CPU-visible VRAM is
there with its two ranges (227 MiB), the pages of the pool of the table
pages are all back (`pool_free` 0x100), the bridge test ends with `PASS`,
`vk_dispatch` passes with 1 and 64 groups, and the stress test of the
bridge passes in every mode (`burst 200`, `barrier 200`, `saturate 100`,
`multi 3`). The fault of the second hub is zero at the start of the boot
and latches 0x933 at 0x5010 later on, which is the fault of the display
engine the section above describes.

### What 0.0.98 does about it: a mapping that fails leaves nothing behind

The VM of a connection is a tree of four levels in VRAM, and the pool of the
table pages is 256 pages, shared by the VMIDs. A mapping that needs a table
the pool does not have has to fail, and when it fails in the middle of a
range the entries that were already written have to go away again: a page
the program never got must not stay reachable by the GPU, and a buffer that
is freed later must not stay reachable either. Before 0.0.98 the entries
stayed: the function returned false, the program was told that the mapping
failed, and the tree still pointed at the buffer. The comment of `vmMap`
already said what should happen ("the pool ran out (nothing stays mapped)"),
and the code did not do it.

0.0.98 takes the entries back when the mapping fails in the middle, and also
when the invalidation at the end of a mapping is not taken by the firmware
(the tree would then say something the program was not told). The TLBs of the
VMID are invalidated again after the entries are gone, so the hardware
forgets them too. The tables of the tree stay: they are the structure of the
VMID and they go back to the pool with it, which is what Linux does with the
directories of a VM.

The property `navi33-vm` has two new fields: `map_rollbacks` (the mappings
that failed and were taken back) and `map_rollback_pages` (the pages whose
entries were taken back).

The program `tools/native_boot/navi33_uc_vm_rollback.c` brings the failure
about on purpose: it maps buffers of device-local VRAM one after another,
each of them at an address of its own, until the pool of the table pages runs
out. The buffers are in VRAM on purpose, so that they take no page of the
GART window and what runs out is the pool of the table pages, in the middle
of a range.

### What the thirty-eighth rnsmu=5 boot showed (0.0.98, 2026-11-15): a mapping that fails leaves nothing behind

The boot of 0.0.98 (2026-11-15 16:55:15, sha256
bd9f754a4f7314f5063c55ded0ab92cd4ccd5c3d1f301afaf39c038761bcf66f, UUID
1239780B-F43D-3F51-8F98-977873AB7EED) answers the question of the rung with
the program that brings the failure about
(`tools/native_boot/navi33_uc_vm_rollback.c`):

    before: rollbacks 0, rollback pages 0, pool free 252, mapped 1
    mapping 0 at 0x10000: mapped, pool free 217, mapped 16385
    mapping 1 at 0x4010000: mapped, pool free 185, mapped 32769
    mapping 2 at 0x8010000: mapped, pool free 153, mapped 49153
    mapping 3 at 0xc010000: mapped, pool free 121, mapped 65537
    mapping 4 at 0x10010000: mapped, pool free 89, mapped 81921
    mapping 5 at 0x14010000: mapped, pool free 57, mapped 98305
    mapping 6 at 0x18010000: mapped, pool free 25, mapped 114689
    mapping 7 at 0x1c010000: refused, pool free 0, mapped 114689
    after:  rollbacks 1, rollback pages 13296, pool free 0, mapped 114689
    taken back: 1 mappings, 13296 pages

The eight mappings are of device-local VRAM, so they take no page of the
GART window and what runs out is the pool of the table pages: 32 tables of
2 MB and the directories above them for every 64 MB, 252 pages at the start
and 25 before the last one. The last mapping fails in the middle of its
range, the driver takes 13296 pages of entries back and says so
(`map_rollbacks` 1, `map_rollback_pages` 13296), and the count of the
pages that are mapped stays at 114689 — the seven mappings that worked.
Before 0.0.98 the entries of the range that failed would have stayed in the
tree, and the tree would have pointed at a buffer the program never got.

The tables of the range stay in the pool until the connection closes (the
pool is 0 pages free at that moment), because they are the structure of the
VMID and they go back to the pool with it. When the connection closed, the
pool was whole again: `pool_free` 256.

The rest of the boot is the boot of 0.0.97: the bridge test passes three
times in a row and the pages of the GART window come back every time
(`free_pages` 0x1fd47 after each of them), `vk_dispatch` passes with 1 and
64 groups, and the stress test of the bridge passes in every mode.

### What 0.0.99 does about it: a buffer of VRAM that is refused says why

The allocator of the buffers of VRAM refuses a request in several places,
and all of them answered with the same -1: the card is not in its native
state, the table of the buffers is full, the size is not allowed, the window
the CPU reaches is not there, the pool of VRAM has no room for the request,
the sub-range of the window has no memory descriptor, or the mapping of that
sub-range does not come. A program that got no buffer could not tell which
of them it was, and the driver kept no trace of it either.

0.0.99 gives every one of those steps a number and counts them. The
property `vram-bo` says how many buffers of VRAM were made (`ok`), how
many were refused (`fail_total`), why the last one was refused
(`last_reason`), how big that request was (`last_size`, in bytes) and how
much room the pool had at that moment (`last_largest_mib`, the largest run
of free pages, and `last_free_mib`, the free pages of the pool). Every
reason has its own counter: `fail_not_live`, `fail_no_slot`,
`fail_bad_size`, `fail_no_aperture`, `fail_pool_full`,
`fail_vis_pool_full`, `fail_no_descriptor` and `fail_no_mapping`.

    1  the card is not in its native state
    2  the table of the buffers is full
    3  the size is zero or above the limit
    4  a visible buffer with no window to reach it
    5  the pool of device-local VRAM has no room
    6  the pool of CPU-visible VRAM has no room
    7  the sub-range of the window has no descriptor
    8  the sub-range of the window could not be mapped

The property is written when a request is refused, every 64th buffer that
was made, and once when the native path comes up, so that it is there from
the boot. The numbers of the pool are in MiB, because the pool of local
VRAM is larger than 32 bits of bytes. The counters of the refusals are
exact; the counter of the buffers that were made is the one of the last
write of the property.

One of the reasons cannot be reached from a program: the user client
refuses a size that is zero or above the limit before the driver sees it,
so the counter of the reason 3 stays at zero. It is the guard of the
allocator itself.

The program `tools/native_boot/navi33_uc_vram_bo.c` is the test of it. It
takes a small visible buffer, maps it into the program and reads it back
through BAR0, and then asks for a visible buffer that is bigger than the
largest range of the pool, which must be refused with the reason 6. The
second half does the same with the pool of device-local VRAM: the buffers
of 1 GiB fill the range of that pool, the one that does not fit is refused
with the reason 5, and the pool has to be whole again when the buffers are
given back.

### What the thirty-ninth rnsmu=5 boot showed (0.0.99, 2026-11-15): a buffer of VRAM that is refused says why

The boot of 0.0.99 (2026-11-15 17:08:51, sha256
d90a230859dfe08c2b183f0a2eb1dcda1d917df9d7ef689336207338a7127f00, UUID
97C30BDC-7B8C-3848-8C87-B20772AB404B) answers the question of the rung with
the program that brings the refusals about
(`tools/native_boot/navi33_uc_vram_bo.c`). Right after the boot, before
anything else had run:

    before: ok 0, refusals 0, last reason 0
    visible buffer: handle 1, placement 2, size 1048576
    the CPU wrote 0x600dc0de and reads 0x600dc0de
    a visible buffer of 220 MiB: 0xe00002be
    after: ok 1, refusals 1, last reason 6, last size 230686720, largest free 201 MiB, free 227 MiB
    refused for the visible pool: 1

The property is there from the boot, with its counters at zero, because the
native path publishes it when it comes up. The visible buffer of 1 MiB is
made and it is in the visible VRAM (placement 2), and the CPU reaches it:
it writes 0x600dc0de into it and reads the same word back, over the
aperture of BAR0 and write-combined. The request of 220 MiB is refused
(kIOReturnNoResources) and the property says why: reason 6, the pool of
CPU-visible VRAM has no room. The numbers agree with the plan of the pool:
the request was 230686720 bytes, the largest run of free pages was 201 MiB
(the first range of the pool, at 0x07ea000) and the whole pool had 227 MiB
free. The allocator does not split a request, so a buffer has to fit in one
range, and 220 MiB fits in neither of the two ranges of this card.

The second half of the program ran after the tests of the bridge and of
RADV, which is why the counters before it are higher:

    the pools: device-local 7919 MiB free, visible 227 MiB free
    a device-local buffer of 1 GiB: refused with 0xe00002be after 7 of them
    after: ok 19, refusals 4, last reason 5, last size 1073741824, largest free 751 MiB, free 751 MiB
    the pools after the buffers are given back: device-local 7919 MiB free, visible 227 MiB free

Seven buffers of 1 GiB fit into the range of 7919 MiB and the eighth does
not: the reason is 5 this time, the pool of device-local VRAM, the size of
the request is 1073741824 and the room that was left is 751 MiB. When the
buffers are given back, both pools are whole again (7919 MiB and 227 MiB).

The rest of the boot is the boot of 0.0.98 and 0.0.97: the bridge test
passes three times in a row and the pages of the GART window come back every
time (`free_pages` 0x1fd47), `vk_dispatch` passes with 1 and 64 groups, and
the stress test of the bridge passes in every mode. The fault of the second
memory hub latched again at 0x933 and 0x5010, the same fault of the display
engine as in 0.0.96.

### What 0.0.100 does about it: the tables of a failed mapping go back to the pool

0.0.98 took the entries of a mapping that failed out of the tree, but the
tables that the mapping had taken from the pool of the table pages stayed
there: the tree of the connection pointed at them and the pool was smaller
for every mapping that came after. A connection that ran out of tables was
dead after that, and the pool is small (256 pages, shared by the VMIDs): the
seventh mapping of 64 MB filled it, and the eighth was refused in the middle
of its range with 25 pages of tables left in the tree of the connection.

Linux gives the tables of a mapping that failed back
(`amdgpu_vm_map_to_gpu` gives the pages of `vm_allocated_pages` back), so
the driver does that now. The tables that a mapping takes are remembered,
with the entry of the parent that points at them, and a mapping that fails
gives them back: the entry of the parent goes away first, so that the tree
does not point at a page that belongs to somebody else now, and the tables
below a table go back before it (the order of the creation is the order of
the walk of the tree, so the reverse of it is the other way round).

The pages only go back when both hubs have taken the invalidation of the
VMID: the GFXHUB has to have acknowledged it and the second memory hub as
well, because the command processor reaches memory through it. A
translation of a table that is given to another buffer would translate to
the wrong place. When the firmware does not take the invalidation, the
tables stay in the pool of the VMID, and the counter of the tables that
were held says so.

The property `navi33-vm` has two new fields: `map_rollback_tables` (the
table pages that went back to the pool) and `map_rollback_tables_held` (the
ones that stayed because the firmware did not acknowledge the invalidation).

The program `tools/native_boot/navi33_uc_vm_rollback.c` checks it: the pool
of the table pages has to be what it was before the failed mapping, and a
smaller mapping has to work after it.

### What the fortieth rnsmu=5 boot showed (0.0.100, 2026-11-15): the tables of a failed mapping go back to the pool

The boot of 0.0.100 (2026-11-15 17:20:53, sha256
7a08e1ebdea3df10d9b663c21e1b42784790a915ced2daa6bff3a6d0c3da5808, UUID
48C7AC65-5D7A-32FA-B49D-76AB238D996D) answers the question of the rung with
the program that brings the failure about
(`tools/native_boot/navi33_uc_vm_rollback.c`):

    before: rollbacks 0, rollback pages 0, rollback tables 0, pool free 252, mapped 1
    mapping 0 at 0x10000: mapped, pool free 217, mapped 16385
    mapping 1 at 0x4010000: mapped, pool free 185, mapped 32769
    mapping 2 at 0x8010000: mapped, pool free 153, mapped 49153
    mapping 3 at 0xc010000: mapped, pool free 121, mapped 65537
    mapping 4 at 0x10010000: mapped, pool free 89, mapped 81921
    mapping 5 at 0x14010000: mapped, pool free 57, mapped 98305
    mapping 6 at 0x18010000: mapped, pool free 25, mapped 114689
    mapping 7 at 0x1c010000: refused, pool free 25, mapped 114689
    after:  rollbacks 1, rollback pages 13296, rollback tables 25, rollback tables held 0, pool free 25, mapped 114689
    taken back: 1 mappings, 13296 pages, 25 tables
    a mapping of 32 MiB after the failure: mapped
    PASS: the mapping that failed left nothing behind and the connection lives on

The line that matters is the eighth one: the pool of the table pages has 25
free pages after the failed mapping, the same number it had before it. On
the boot of 0.0.98 the same line said 0, because the 25 tables the mapping
had taken stayed in the pool of the VMID and every mapping after that was
refused. The driver counted what it gave back: 25 table pages, and none
that was held, so both hubs took the invalidation of the VMID.

The count of the mapped pages is the same as in 0.0.98 (114689, the seven
mappings that worked), so the entries of the range that failed are gone as
well. And the connection is not dead: a mapping of 32 MiB after the failure
works, which it could not do before this rung.

The rest of the boot is the boot of 0.0.99 and 0.0.97: the bridge test
passes three times in a row and the pages of the GART window come back every
time (`free_pages` 0x1fd47), `vk_dispatch` passes with 1 and 64 groups, and
the stress test of the bridge passes in every mode. The pool of the table
pages is whole again when the connections are gone (`pool_free` 256).

### What 0.0.101 does about it: the count says what the connection has mapped now

The property `navi33-vm` published `mapped`, the number of the pages a
connection had mapped. The number was the sum of everything the connection
had mapped since it started: it went up when a mapping was made and never
came down, not when a mapping was unmapped and not when the connection gave
its VMID back. The property said more than it meant, and a program that
wanted to know what its address space holds had to count it itself.

0.0.101 makes the count one counter per VMID. It goes up when a mapping is
made, down when the mapping is taken back (0.0.98) or unmapped, and back to
zero when the connection gives its VMID back with its tree. The count of a
VMID never goes below zero: a mapping that is taken back twice must not
turn it into a huge number.

The counter lives in `RedNavi/navi33_vm.h` next to the pool of the table
pages, so that the host test covers it: the counts of the VMIDs are apart,
the count does not go below zero, the count of a connection that is gone is
zero, and a VMID outside the pool of the connections has no count.

The program `tools/native_boot/navi33_uc_vm_mapped.c` is the test of it on
the card: it maps two buffers, unmaps them one after the other, and closes
the connection with a mapping still in it.

One thing the program found out about itself: a connection that has just
started has one page mapped and not zero. The page is the fence of the
connection, which is mapped into the tree of its VMID when the connection
opens (checkpoint 0.0.90), because the fence of a job belongs to the
address space of the job.

### What the forty-first rnsmu=5 boot showed (0.0.101, 2026-11-15): the count says what the connection has mapped now

The boot of 0.0.101 (2026-11-15 17:27:20, sha256
5a04d0cbf2120077903345616364399da14e78d3401b29d1f1d5aad8671b072b, UUID
B44EC82C-01FF-3EA6-8EC2-88B3E613E7C0) answers the question of the rung with
the program that counts (`tools/native_boot/navi33_uc_vm_mapped.c`):

    the connection has VMID 1 and 1 pages mapped (the page of its fence)
    the mapping of the first buffer: 0x0
    the mapping of the second buffer: 0x0
    two mappings (4096 and 1024 pages): 5121 pages mapped
    after the unmapping of the first one: 1025 pages mapped
    after the unmapping of the second one: 1 pages mapped
    the mapping of the third buffer: 0x0
    one mapping again: 4097 pages mapped
    after the connection is closed: 0 pages mapped
    PASS: the count says what the connection has mapped now

The count follows the mappings: it starts at one (the page of the fence of
the connection), goes up to 5121 with the two mappings of 16 MB and 4 MB,
comes down to 1025 when the first one is unmapped and back to one when the
second one is, and it is zero when the connection is closed with a mapping
still in it, because the VMID goes back to the pool with its tree.

Before 0.0.101 the count of that program would have been 1, 5121, 5121,
5121, 5121 and 5121: it never came down.

The rest of the boot is the boot of 0.0.100 and 0.0.99: the program that
brings the failed mapping about still passes (the pool of the table pages
has its 25 free pages back, the 25 tables it took went back to the pool,
and a mapping of 32 MiB after the failure works), the bridge test passes
three times in a row and the pages of the GART window come back every time
(`free_pages` 0x1fd47), `vk_dispatch` passes with 1 and 64 groups, and the
stress test of the bridge passes in every mode.

### Why the bridge cannot run yet, and what that says about this rung

(This was written when the bridge had nothing to map. It runs since 0.0.101,
and the correction is in the section on the first triangle below.)

The path a Vulkan program takes on this card is the one of M4 and M5: the bridge
asks the driver for a buffer (`RN_UC_BO_CREATE`), for a place to put it
(`RN_UC_VA_MAP`) and then submits work (`RN_UC_SUBMIT`). On this card the first
of those is the only one that is safe, and the second one is the reason:

* the client of a connection on the Navi 33 does not take a VMID of its own. The
  open path of the client says so (`vmid = 0`, one address space, the fence page
  is a buffer of its own in the GART window) and the comment next to it says that
  the GPU VM of the other card is not set up here and that none of that path may be
  called. The open path keeps to it: it never calls `vmAlloc`.
* `RN_UC_VA_MAP` has no such guard. It calls `vmMap`, which walks the page table
  machinery of the other card (the tables at 0x60000000, a layout this card does
  not have) and ends in `rn_vm_flush`, which is the CPU invalidation of 0.0.59:
  the request is written from the CPU, the engine takes the translation unit of the
  hub and never gives it back, and the command processor stays busy from then on.

So a Vulkan program on this card does not fail, it takes the screen down. The
driver has to refuse the mapping of a connection until the VM of 0.0.88 exists,
and the bridge needs that VM to have anything to map. This is why the rung is the
rung, and why the loader finding a device (0.0.87) was as far as the bridge could
go: the device exists, the memory under it does not.

Nothing of this was found by running it. It was found by reading the path of the
user client before running a program on it.

### The control boot of 0.0.80, and what the faults are not

The faults of the virtual memory (`UTCL2_FAULT`) were not explained after
0.0.80: four of them in 0.0.79, eighteen in 0.0.80, the same status every
time and a different address every time. The graphics queue was the obvious
suspect, because it is the thing 0.0.80 added. So the same kext was booted
again with the graphics queue switched off (`rednavi_navi33_gfx_queue=0`;
the kext and every other boot argument unchanged: 0.0.80, sha256
d1b48906895bea015077b1d2a04cda19f17bd1ce514c50e4f9de5e56ae22b1a9).

What the card said (2026-11-14, boot 15:59:17):

* the graphics queue was not mapped: the property `navi33-gfx-queue` is not
  there at all, and the boot argument was read before the stage ran;
* the compute path was whole: `navi33-native-compute` is verified, the
  marker 0x600dc0de is in the user buffer, and the program that submits its
  own command buffer gets the marker back and ends its wait on the
  end-of-pipe interrupt;
* **the faults are still there**: at boot+330 s the ring of the interrupt
  handler was empty, and one second after the program's own compute job
  arrived **forty-eight** entries from the memory controller (client 0x12,
  source 0, `UTCL2_FAULT`) and one from the command processor (the
  end-of-pipe interrupt). The first fault entry reads
  `0x80990012 0xac516e7c 0x00000001 0x00000000 0x00005010 0x00000040`: the
  same status 0x5010 as in 0.0.80 and a different address, as before;
* the count did not grow over the following 200 s.

So the graphics queue is not what makes the faults: with it off they still
come, and they come with the compute work. What the control boot changes is
the moment they are delivered. In 0.0.80 the eighteen arrived on their own
at boot+207 s; here nothing had been delivered at boot+330 s, and the
forty-eight came with the first job the user program submitted. The card
seems to hold the faults until the next work, and the number of entries is
not a fixed property of a boot: four in 0.0.79, eighteen in 0.0.80,
forty-eight here, and 0.0.80's own user job brought twenty-six more.

What stays open: why the memory controller faults at all, and why the
delivery waits for the next work. The faults do not touch the result of the
work: every program that ran got the right answer. The evidence is in
`docs/logs/navi33/native-init-080-navi33-nogfx.json` and
`docs/logs/navi33/080-navi33-nogfx-uc-irq.txt`.

### The first triangle on this card (the build of 0.0.101, 2026-11-15): the graphics path runs

The rung that was missing was the graphics path: until now the bridge and RADV
computed on this card and nothing drew. The question was whether RADV could
build a draw for a gfx11 card at all. The answer turned out to be that the
driver was never the problem.

What the sources said before anything was run:

* gfx11 has no separate program registers for a vertex shader, so a draw needs
  NGG, and NGG cannot be turned off on gfx11.
* NGG is a userspace artifact. The Linux driver provides nothing NGG-specific
  for gfx11: there is no NGG buffer, no NGG register and no NGG ioctl in the
  current amdgpu. The kernel provides the generic graphics queue machinery
  (the clear state, the MQD, the KIQ packets, the GFXHUB, the
  per-submission indirect buffer packet with the VMID), and the NGG program
  itself is built by the ACO backend in user space and put into the command
  buffer by RADV.
* So the driver needs no graphics registers of its own: RADV writes the whole
  gfx11 state into the command buffer (the NGG program registers, the GE
  state, the depth state, the draw packets), and the driver only has to put
  that buffer on the graphics ring.
* The one buffer NGG needs that the kernel does not provide, the attribute
  ring, is a buffer of the user space: RADV allocates it in the local VRAM
  and programs it itself.

What the card said (the build of 0.0.101, the boot of 2026-11-15 17:27:20,
sha256 5a04d0cbf2120077903345616364399da14e78d3401b29d1f1d5aad8671b072b,
UUID B44EC82C-01FF-3EA6-8EC2-88B3E613E7C0, the same boot as the rung above):

* RADV offered two queue families: family 0 with the flags
  GRAPHICS|COMPUTE|TRANSFER|SPARSE (0xf) and family 1 with
  COMPUTE|TRANSFER|SPARSE (0xe). The device is the RX 7600 (RADV NAVI33,
  device id 0x7480), with the 8.3 GB of the local VRAM, the 2 GB of the GTT
  and the 227 MiB of the CPU-visible VRAM as its heaps.
* The first graphics program (`mesa-bridge/test/vk_draw.c`: a triangle over the
  upper-left half of a 256x256 image) passed three times in a row. The
  pipeline compiled, the submission was taken, the fence was signalled and
  all 7140 checked pixels had the right colour (the red triangle over the
  blue half).
* The same program passed in its two other modes: the image in linear tiling
  in host-visible memory, and the same picture through `vkCmdClearColorImage`
  instead of a render pass.
* The draw ran in the address space of the connection: the graphics
  submission carries the VMID of the connection (VMID 1) in the indirect
  buffer packet, and the command buffer is checked in the tree of that VMID,
  so the tree of 0.0.88 was walked by the hardware for the first time.
* The card was not disturbed by it: the graphics queue reported no fault
  (`fault_status` 0 in `navi33-gfx-queue`), the queue stalled 0 times, and
  the only fault of the second memory hub was the one of the display side
  that was there before (0x933 at 0x5010).

A reading that was wrong, and why it was wrong. The bridge answers the query
for the graphics IP with the value of the compute IP and with no rings,
because the kext of the other card has no graphics queue. That branch is
only taken when the answer of the driver has no IP discovery version, and
the answer of this card has one (0x000b0002, GC 11.0.2, the same value as
Mesa's own table for the Navi 33), so the bridge passes the answer of the
card through and RADV sees the graphics IP of the card. The comment in the
bridge is about the other card and was read as if it were about this one.

What is still not here: the swap chain and the presentation. They need the
framebuffer kext, which is not on this machine (only the probe kext
`org.rednavi.Navi33P4` is loaded), and the display engine of this card is not
the one of the other card.

### The scene on this card (the build of 0.0.101, 2026-11-15): the depth test, the texture and the multisampling

The triangle above is the whole of the graphics path in its simplest shape:
one colour attachment, one draw, no texture, no depth, one sample per pixel.
What a Vulkan program does next is use a depth buffer, sample a texture and
draw with more than one sample per pixel. Those three had never run on this
card.

The program is `mesa-bridge/test/vk_scene_test.c`: the scene of
`vk_present.c` without the display. Three instances in three draws (a
checkerboard quad whose depth rises to the right, a gradient quad whose depth
falls to the right, and a thin slanted triangle at the right edge), a 4x
multisampled colour attachment with a resolve into a single-sample image, a
D32 depth attachment, and a 64x64 checkerboard texture that is uploaded into
the image from a staging buffer with a copy. The resolved image is copied
into a buffer of the program and checked pixel by pixel.

What the card said (the same boot as the section above):

* the depth test works. The two quads cross at the middle of the picture and
  the nearer one wins on each side of it: the checkerboard of the textured quad
  is where the depth test must keep it (1352 sampled pixels, none wrong), and
  the gradient is where the quad drawn second must win because it is nearer
  there (2888 sampled pixels, none wrong).
* the texture sampling works: the cells of the checkerboard come out of the
  sampler with the right colours.
* the multisampling works: the slanted edge of the triangle has 16 pixels that
  are partly covered, and every one of them is at one of the three levels of
  the coverage of the four samples (2 at a quarter, 6 at half, 8 at three
  quarters). A rasterisation with one sample per pixel cannot produce them.
* the same program passed a second time, and at 512x512 as well, where the
  counts are 4050, 11475 and 824 pixels checked and 210 partly covered pixels
  (72 at a quarter, 64 at half, 74 at three quarters).
* the card was not disturbed by it: no fault of the graphics queue, no stall,
  and the fault of the second memory hub is the one of the display side that
  was there before.

The upload of the texture is the one part that came through a path the bridge
had not used before: a copy from a buffer of the host into an image. The
bridge answered it without a word.

What is still missing is the same as before: the swap chain and the
presentation, which need the framebuffer kext.

### The display state of this card (0.0.104, 2026-11-15): the pipe the display is scanned out on

The graphics path of the two sections above renders into memory the program
owns. To get a picture onto the screen, the driver has to know where the
display scans out and what that picture looks like. Nothing had read the
display engine of this card: the display belongs to the driver of the system
(the RX 7600 is the main display of this machine and the system profiler says
no kext is loaded for it), and this driver is a probe.

The stage reads the twelve registers of the primary pipe and writes nothing.
It is behind `rednavi_navi33_dcn_state=<ms>`, because reading the registers of
a pipe that is not clocked can hang the machine (the reason the register list
of the display engine is only read on Linux), and the operator picks the
moment: the boot of 0.0.104 read them 45 s after the boot stage, long after
the display of the system was up.

What the card said (the boot of 0.0.104, 2026-11-15 18:16:35, sha256
64f9b2d68604990be182843c4906813fc2696a842d6bd1c66ede52ebd88e655f, UUID
F89A2C85-C626-356A-807F-A2E42673D9A8):

* the display engine of this card is DCN **3.2.1**: the version in the IP
  discovery table of the card (the block with the hardware id 271, major 3,
  minor 2, revision 1), the segment at 0x34c0 dwords in the register BAR
  (BAR5, 1 MB). The offset list of the snapshot comes from the same version.
* the pipe is live: the OTG is enabled, its clock is on, the frame counter
  went from 0x1023 to 0x1024 in 20 ms, no update is locked and no flip is
  pending.
* the picture is the plain one: 1920x1080, a pitch of 1920 pixels, the
  format 8 (XRGB8888), no swizzle, no rotation, no DCC and no TMZ. That is
  the layout the flip planner of `RedNavi/navi33_dcn321.h` accepts, and the
  planner itself was not run: it never authorizes a write.
* the surface is at the MC address **0x8000000000**, the start of the VRAM
  aperture: the driver of the system put its scanout surface at the very
  beginning of the VRAM of the card.

So the display of this machine is a 1920x1080 XRGB8888 surface in the VRAM of
the card, and this driver now knows where it is. What it does not own is that
surface: it belongs to the driver of the system, and the ledger of the VRAM of
this driver starts 202 MiB into the VRAM. The next rung has to choose between
two things, and the header says which one is safe: writing into the surface of
the system is a race with its driver, and the flip planner refuses to plan a
flip on a card that is the only display without a recovery path of its own.

The rest of the boot is the boot of 0.0.101: the bridge test passes,
`vk_dispatch` passes with 1 and 64 groups, `vk_draw` passes, the scene passes,
and the fault of the second memory hub is **zero** at the start of the boot —
the fault of the display side of 0.0.96 did not come this time, which is what
the control boot of 0.0.80 already said about it.

### The surface the display scans out (0.0.105, 2026-11-15): a picture of the program on the screen

The section above ends with a choice: write into the surface of the system, or
take the display over. This rung takes the first road, and what the card says
about it is what says how the second one has to be done.

The surface the display scans out is at the MC address 0x8000000000, the start
of the VRAM, and the driver of the system draws its picture into it. That was
read out of the card, not out of the sources: the address is in
`docs/logs/navi33/native-init-104-navi33-dcn-state.json`, and the tool
`tools/rn_peek_dump.c`, which reads the VRAM through the index and data
registers of the memory hub, dumped that surface into a picture. The picture is
the desktop of this machine: the menu bar, the terminal window, the dock. Two
dumps three seconds apart differ by 11326 of 1036800 bytes, about one percent:
the cursor and the clock move, the rest of the picture does not.

So the driver hands that surface to a program as the display surface it
already has. The geometry goes into the answer of the user client (1920x1080,
a pitch of 7680 bytes, one surface), the buffer that holds it is a range of the
PCI aperture over the same memory, and the tree of the connection maps it as
local VRAM, so the GPU writes into the memory the display reads. Not one
register of the display engine is written: the display already scans that
address out. The surface belongs to the system, which paints over it again, so
the driver only exposes it when the operator asks for it
(`rednavi_navi33_live_scanout=1`), and the state of the pipe has to be read
first (`rednavi_navi33_dcn_state=<ms>`).

The first boot of this rung (0.0.105, the build 0.0.103) found the surface and
could not hand it out: the buffer that holds it was refused, and the reason
was the gate of the other card. The code asked for `gpuLive`, the flag that
says the memory hub of the Navi 32 is up; on the Navi 33 that flag is never
set, and the gate of this card is the native path (`navi33NativeReady`), the
way `createVramBo` has used it since checkpoint 0.0.91. The refusal had no
reason of its own, only the number 12, so the driver says now which step
refused (`navi33-live-scanout`, the reason).

The second boot (0.0.106, the build 0.0.104) handed the surface out. The
program (`vk_present live`, the live mode of `mesa-bridge/test/vk_present.c`)
mapped it (1920x1080, a pitch of 7680 bytes, 8294400 bytes), imported it with
VK_EXT_external_memory_host, drew the triangle of `vk_draw` into it and let
the GPU copy it there, and read it back through the same memory. The picture
came out as it was drawn: the first row has 1919 red pixels and 1 blue one,
the diagonal of the triangle walks down the surface as the second and the
third row have 1905 red and 15 blue, and the last row has 1907 blue and 13
red. Nothing is turned upside down and nothing is in the wrong place. A red
band was on the screen while the program held the picture up, and the
animation of `vk_present spin` ran 720 frames at 60.08 fps over the desktop
of the system with 23 of 23 pixel checks right.

Two things the card said that the sources did not.

The fence of the submit is written when the command processor has retired the
command buffer, not when the copy engine has written the surface. The first
read back of the surface found the first rows of ours and the desktop
everywhere else: the copy of 8 MB was still running while the fence said the
work was done. The read back has to wait for the copy (the program waits
400 ms now).

The driver of the system paints over the picture of the program on damage, not
every frame. Three seconds of the surface changed by about one percent, so it
does not paint the whole picture every frame; and the picture of the system
came back over the middle of ours while our copy was still running, which is
why the surface held our first rows and our last rows and the desktop in
between. The system profiler says no kext is loaded for this card, so the
picture of the system is drawn by the CPU into the aperture: a program that
keeps painting wins, and a program that paints once loses the next time the
system has something to draw.

What this does not do is own the display. The surface is still the one of the
system, and the system can paint over it at any time; the cursor of the system
is drawn into it as well. The next rung takes the scanout over: the display is
then the surface of this driver, the system draws into a surface nobody reads,
and the copy of the picture of the system into the surface of the display
becomes a job of the GPU. That is a write to the display engine, on a card
that is the only display of this machine, and the flip planner of
`RedNavi/navi33_dcn321.h` still refuses to plan one without a recovery path
of its own: the planner has to learn the layout of the register of the surface
address first, and that is a read.

### The scan source of this card (0.0.106, 2026-11-15): the display scans a surface of ours

The rung before this one ended with a question: which register holds the
address the display reads the picture from? The sources answer it, and the
card confirms the answer.

In the register map of DCN 3.2.1 the address of the surface the pipe scans
out is `HUBPREQ0_DCSURF_PRIMARY_SURFACE_ADDRESS` (0x060a) and its high half
(0x060b). The dump of a Linux run in this repository
(`docs/logs/navi33/dcn_pipe_linux_hdmi_dig1_not_captured.txt`) shows what
Linux puts there: 0xe4000000 with 0x81 in the high half, which is the address
of the framebuffer of that run, and the same value in
`HUBPREQ0_DCSURF_SURFACE_EARLIEST_INUSE` (0x0624), the address the hardware
has in use. The high half of the register of this card read 0x80 with 0 in the
low half, which is the MC address 0x8000000000 in bytes; in units of sixteen
bytes it would have read 0x08. So the register holds a byte address, the way
Linux writes it, and the plan of `RedNavi/navi33_dcn321.h` follows.

The flip is the one of `hubp1_program_surface_flip_and_addr`: the flip type
is the vertical update (SURFACE_FLIP_TYPE 0, the value the pipe has), the high
half of the address is written first and the low half after it, and the
hardware latches the pair for the next vertical update. The write is done
when SURFACE_FLIP_PENDING is clear and the earliest address in use is the new
one, which is the self-check this driver uses: the address it wrote has to be
the address the hardware says it has in use.

The driver reads that address in the survey of the boot and keeps two
surfaces of its own: surface 0 is the one of the system, surfaces 1 and 2 are
the ones of this driver, the size of the live one, in the VRAM the CPU
reaches and that belongs to nobody else. `RN_UC_PRESENT` points the display
at one of them, and surface 0 gives the display back to the system. Nothing
is written unless the survey proved that the display follows this pair of
registers, and a write the hardware does not take is undone at once.

The first boot of this rung (the build 0.0.105,
`docs/logs/navi33/native-init-107-navi33-scan-takeover.json`) took the
display over. The survey said what it had to say (`known` 1: the address the
hardware had in use was the one of the system, 0x8000000000), the two
surfaces of the driver were at 0x7ea000 and 0xfd3000, and the program
(`vk_present`, the default mode of `mesa-bridge/test/vk_present.c`) drew
the triangle into surface 1 and read 40956 pixels back, all of them right.
After the request the address in use was 0x80007ea000: the display was
scanning the surface of the driver. The picture on the screen was the
triangle of the GPU, left red on the upper left half and blue on the lower
right half, and the system could not paint over it: it draws into a surface
nobody reads any more.

One thing did not work, and it was the way back. The request for surface 0,
which gives the display back to the system, went to the branch of the rung
before, which says that there is nothing to flip because the display already
scans that surface out. The count of the requests said one, not two, and the
address in use stayed ours. The workaround is the program
`tools/rn_mirror.c`: it copies the picture of the system into the surface
the display scans out, once, with the CPU, and the desktop is on the screen
again. It is a still frame, because the copy is a copy: the system keeps
drawing into the surface nobody reads, and nothing carries that picture over
again. The second boot of this rung (the build 0.0.106,
`docs/logs/navi33/native-init-107-navi33-scan-takeover-fix.json`) has the
way back: the request for surface 0 goes to the scan source, the address in
use is 0x8000000000 again (`gives` 1, `held` 0), and the desktop of the
system is live.

### The animation on our own surfaces (0.0.107, 2026-11-15): sixty frames a second the system cannot paint over

With the display scanning a surface of this driver, the system paints into a
surface nobody reads, and what a program draws into the surface the display
scans stays on the screen. The program `vk_present spin 12 60 flip` does
that: it renders the two rotating cubes into a surface of its own and asks
for the display to scan that surface out, and the next frame it does the
same with the other one, so that the display flips between the two of them
once per frame.

On the card (the build 0.0.106): 720 frames in 12.01 seconds, 59.95 fps, 720
page flips. The wait for the flip took 12.82 ms on average and 26.49 ms at
the most, which is the vertical update the hardware waits for, and no flip
was still pending after 50 ms. No frame started more than four frame times
late (the worst delay was 24.3 ms), and the 24 pixel checks were all right
with a limit of zero: the pictures of the GPU were in the surfaces, exactly
as they were drawn, and nothing of the system was in them. The count of the
requests says 723 (721 takeovers, two give-backs), and the address in use at
the end is the one of the system again.

What this is: the display of this machine is driven by the GPU now. What it
is not: the desktop of the system is not on the screen while the program
holds the display, because the picture of the system lives in the surface
nobody reads. The next rung is the copy of that picture into the surface the
display scans out, done by the GPU and done every frame: then the desktop is
alive again and the GPU paints over it.

### The desktop of the system, copied by the GPU (0.0.109, 2026-11-15): the picture on the screen stays alive

The picture of the system lives in a surface the display does not scan any
more, so the program has to carry it over. `vk_desktop` does that with the
GPU: every frame it copies the whole surface of the system into the surface
the display is not scanning, and then asks the display to scan that surface
out. The two surfaces of the driver are used in turn, so the copy always
runs into the surface the display is not reading, and the screen never shows
half a picture.

On the card: 719 frames in 12.01 seconds, 59.87 fps, the wait for the flip
15.56 ms on average and 15.97 ms at the most, no flip still pending after
50 ms. The picture of the system changed while the program ran (the checksum
before and after is a different one), and 356 of 518400 sampled pixels of
the surface of the display are not the picture of the system (0.069 %): that
is the frame the system drew after the last copy. The desktop on the screen
is alive again, and the pixels of the menu bar and of the clock move.

What this is: the pixels of the desktop reach the screen through the GPU.
What it is not: the GPU does not draw the desktop, it copies it. The system
draws the desktop with the CPU into the surface of the system, and the GPU
only moves the result. The export of that surface as a picture
(`tools/rn_peek_dump.c`, read through the user client of the probe) shows
the desktop of the system: the window of the program, the menu bar and the
dock, in the XRGB8888 the display reads (the start of the VRAM, MC
0x8000000000, 1920x1080, a pitch of 7680 bytes).

Two things that are not the fault of the driver, found while this was
measured:

* The session of macOS has no wallpaper. The domain `com.apple.desktop`
  does not exist, there is no `~/Library/Desktop Pictures`, and a
  `screencapture` of the screen shows the same plain background the
  framebuffer holds. There is no wallpaper on the screen because there is
  none in the session.
* The wait for the flip is the vertical update of the pipe: 12.8 ms without
  a copy (checkpoint 0.0.107) and 15.6 ms with it. A frame is 16.7 ms, so
  the copy and the flip together sit at the edge of the frame, and a frame
  that runs late is a frame that is dropped.

### The picture on the screen, composed by the GPU (0.0.110, 2026-11-15): the overlay and the desktop are blended by the GPU

`vk_composite` does the whole picture, and the GPU does all of it:

1. the surface of the system is copied into a canvas (a copy from a buffer
   into an image),
2. the canvas is the destination of a render pass that keeps what is in it
   (`loadOp` LOAD) and draws the square of the program over it with alpha
   (`SRC_ALPHA` over `ONE_MINUS_SRC_ALPHA`),
3. the canvas is copied into the surface the display scans out, and the
   display is asked to scan that surface out.

The square is drawn by the GPU: the vertex shader turns it, the fragment
shader gives it a colour and an alpha that falls off towards its edges, and
the blend itself is the fixed function of the GPU.

On the card: 1200 frames in 20.06 seconds, 59.82 fps, no flip refused, no
frame more than four frame times late. The wait for the copy of the picture
1.09 ms on average and 17.19 ms at the most; the wait for the flip 13.64 ms
on average and 33.86 ms at the most.

The check of the program is the interesting part. Over the square, 0 of 5705
sampled pixels are not the blend of the picture of the system and the colour
of the overlay (the limit is 2 %). The expected value is computed from the
pixel of the system, the colour of the overlay and its alpha, and every one
of the pixels is within 4 of the 8 bit value the GPU wrote: the alpha
blending is exact, and the picture of the system shows through the overlay.
Away from the square, 57 of 193495 sampled pixels are not the picture of the
system (0.03 %), which is the frame the system drew while the program ran.

What this is: the picture on the screen is composed by the GPU, out of the
picture of the system and the picture of the program. What it is not: the
desktop is still drawn by the system with the CPU. The GPU is the compositor
of the picture, not the renderer of the desktop. For the GPU to render the
desktop, the window server has to draw into a surface the GPU owns, and that
is the Metal path (`RedNaviAccel2`, `RedNaviMTL`) and not the display
path of this ladder. That kext cannot be deployed on this machine, because
the display of this machine is the only one: a kext that hangs the card
leaves a black screen and no way back but the USB copy of the EFI.

What the hardware of this card cannot do: there is no second plane. Linux
has no dcp for DCN 3.x (`drivers/gpu/drm/amd/display/dc/dcn10` has no
`dcp.c`, and the only dcp left in the tree is in `hdcp`), so the display
of this card scans one surface and nothing else. The overlay cannot be put
over the desktop by the hardware: it has to be blended into the one surface
the display reads, and that is what this rung does.

The next two rungs, in order:

* `presentNavi33` throws the flag that says whether the caller wants to
  wait for the flip away (`(void)wait;` at the top of it), so every flip
  waits for the vertical update even when the program asks not to. Honouring
  the flag gives the frame room for the copy.
* The copy of the picture of the system is the whole picture, every frame.
  The system draws on damage, and a copy that follows the damage would move
  a fraction of the bytes.

### The ribbon of the GPU in the picture of the system (0.0.111, 2026-11-15): the desktop is not copied any more

The program of checkpoint 0.0.110 composed the whole picture and the
desktop on the screen was a copy of the desktop of the system: a frame
behind, and dropped when a copy ran late. This program does not take the
display over at all. The desktop stays in the surface the display scans, the
system keeps drawing into it as it always does, and the GPU takes one band
of that surface, blends its own ribbon over it with alpha and writes the
band back. The band is 96 rows of 1080, the copy is a fraction of the
picture, there is no page flip, and the desktop on the screen is the desktop
of the system itself.

On the card: 481 frames in 8.00 seconds, 60.12 fps, no frame more than four
frame times late, the wait for the GPU 1.06 ms on average and 1.12 ms at the
most. The check of the program: the ribbon is in 8 rows of the band and 27
of its pixels are right of the window of the program (the coloured pixels of
the window itself are at its left edge and are not the ribbon), and 22962
of the sampled pixels are grey, which is the picture of the system showing
through the ribbon.

What this is: the GPU is in the picture of the desktop without taking the
display away from the system, and the desktop keeps the speed it has on its
own. What it is not: the desktop is still drawn by the system with the CPU,
and the ribbon is drawn over a band of the picture of the system: when the
system damages that band it paints over the ribbon, and the ribbon is over
it again in the next frame. The band has to be one the system paints least.
`tools/rn_watch.c` watches spots of the picture of the system through the
probe and counts how often they change: in three seconds the menu bar, the
toolbar, the file tree, the panel on the right and the dock did not change
at all, and the chat changed twice. A band in one of the quiet places
survives.

Three things this program had to learn, all of them worth writing down:

* The fence is written when the command processor retires the command
  buffer, and the copy engine may still be writing. A program that reads
  the picture right after the fence reads the picture of before the copy.
* The window the CPU has into the VRAM of the card is cached and can be a
  frame behind what the GPU has written, so the check of the picture reads
  the pixels through the user client of the probe and not through that
  window.
* GLSL leaves `smoothstep` undefined when its first edge is not smaller
  than its second one. The ribbon was not drawn at all until the edges were
  put in order.

### The two layers under the accelerator, on this card (0.0.112, 2026-11-15): the presentment primitive and the layer of the Metal plug-in

The accelerator kext is where this project is going: the window server
composes the desktop with the GPU when it finds a device that answers as an
accelerator, and the Metal plug-in is what that device is made of. Neither of
them can be deployed on this machine (its display is the only one, and a GPU
that stops takes the screen with it), so the two layers under them are what
can be checked here. Both had only ever been run on the RX 7800 XT.

**The Vulkan swapchain.** `mesa-bridge/test/vk_swapchain.c` is a plain
Vulkan 1.1 program that knows nothing about the kext: it creates a headless
surface, a `VK_KHR_swapchain` on it, acquires an image, renders two cubes
with 4x MSAA and a depth buffer into it and presents. On this card, through
the Mesa patch set that maps the headless surface onto the display of the
card, the swapchain has two images (the two surfaces of the driver that are
not the one of the system), the extent is the extent of the display, and the
present mode is FIFO.

On the card: 1201 frames in 20.01 seconds, 60.03 fps, the present waited
16.56 ms on average and 16.69 ms at the most (the vertical blank of the
pipe, so the program is paced by the display and not by itself), no frame
failed and no frame was late. The path of the old swapchain was walked too:
with the swapchain destroyed and made again every second, nine times in ten
seconds, no error and no flicker back to the desktop in between. When the
last swapchain went, the display went back to the surface of the system by
itself (`held` 0, the address in use the one of the system again).

This is the primitive the M6 plan asked for and the one the Metal plug-in
needs underneath it: a drawable is a swapchain image, and presenting it is a
page flip at the vertical blank. It had been read from the sources and run
on the other card; on this card it had never run.

**The Vulkan layer under the Metal plug-in.** `RedNaviMTL/rn_vk.c` is the
layer the plug-in uses to reach the GPU: it opens RADV by hand (no Vulkan
loader), talks to the card through the user client of the probe, and offers
buffers, images, samplers and compute pipelines. It needs neither Metal nor
the accelerator kext, so it can be run on its own. `tools/rn_mtl_selftest.c`
does that and calls the check the plug-in's own test calls: one compute
dispatch, every value checked.

On the card: the device is `AMD Radeon RX 7600 (RADV NAVI33)`, and 0 of 256
values are wrong. So the layer the Metal plug-in is made of works on this
card, on its own, without the accelerator kext.

What this is: the two foundations under the accelerator kext are sound on
this card. What it is not: nothing of the accelerator itself ran here. The
accelerator kext reads the geometry of the scanout from the provider of the
framebuffer (`fb-scanout-phys`, `fb-pitch`, `fb-height`, `fb-timing`), and on
this card the probe publishes none of those: the live surface is found from
the registers of the display engine and published as `navi33-live-scanout`
(the offset, the size, the width, the height and the pitch), and the address
of the scanout is not published at all. That is the first thing the
accelerator kext needs on this card, and it is a property of the probe and
not of the accelerator. It is also the difference between the two cards: the
RX 7800 XT drives its own framebuffer from `RedNaviFB` at a fixed place in
the VRAM it chose, while on this card the surface the display scans belongs
to the system of the day and its place in the VRAM is read, not chosen.

### The geometry of the scanout for the accelerator (0.0.113, 2026-11-15): the first thing the accelerator kext needs here

The accelerator kext reads the geometry of the scanout from the provider of the
framebuffer: `fb-scanout-phys`, `fb-pitch`, `fb-height`, `fb-width` and
`fb-timing`, the timing of the head in the layout of `struct rn_mode`. On the RX
7800 XT the driver owns the framebuffer (`RedNaviFB`) and says where it put it.
On this card the framebuffer is the one of the system (`.Display_boot`, an
`IONDRVFramebuffer`), its provider is the PCI device `GFX0`, and the surface the
display scans belongs to the system of the day: its place in the VRAM is read
from the registers of the display engine, not chosen. So the probe publishes the
geometry itself, from what it read:

* the width, the height and the pitch of the live surface (`HUBP_VIEWPORT` and
  `HUBPREQ_PITCH` of the pipe);
* the physical address of it: the base of BAR0 plus the offset of the surface in
  the VRAM (on this card the live surface is at the start of the VRAM, the offset
  0; the other card puts its surface at a fixed place of its own, 0x08000000);
* the timing of the head.

The accelerator kext looks in two places now: the provider of the framebuffer
first (the path of the other card), and the probe of the card after it, found
among the children of the PCI device (`GFX0` has `RedNaviProbe`, `AMDSupport`
and the framebuffer of the system as children).

**The timing of the head.** The timing generator of the pipe (DCN 3.2.1) holds
the totals, the blanking and the sync. The line it counts does not begin with
the picture: it begins with the sync pulse, then comes the back porch, then the
picture and then the front porch. The register of the total holds the total one
less than the real one (amdgpu reads the largest total it can program as
`OTG_H_TOTAL + 1`), the low half of the blanking is the first pixel of the front
porch and the high half is the first pixel of the picture, and the sync register
holds the start of the pulse and the first pixel after it. The picture of the pipe
is in its viewport, and the two have to be the same width.

**The pixel clock** cannot be read out of the display engine: the register that
holds it (`DENTIST_DISPCLK_CNTL`) holds a divider, and the frequency it divides
is in the clock manager. It is worked out from the refresh rate instead, and the
refresh rate is measured: the frame counter of the timing generator is read until
it moves and the clock of the kernel (`clock_get_system_nanotime`, which the
kernel exports) says how long it took. The time between two moves is the period
of a frame, whatever phase of the frame the first reading fell on, so four
periods are measured and averaged.

On the card (2026-11-15, the build 0.0.109): the geometry is published, the
width 1920, the height 1080, the pitch 7680 bytes, the physical address
0x830000000 (BAR0 of the card, the live surface is at the start of the VRAM), and
the timing of the head: 148499 kHz, 1920x1080, a front porch of 88, a sync of 44
(positive), a back porch of 148, a line of 2200, a front porch of 4 lines, a sync
of 5 lines (positive), a back porch of 36 lines and a frame of 1125 lines. The
frame period measured 16666724 ns, which is 59.99987 hertz, and the driver says
60. The check that the porch, the picture, the back porch and the sync fill the
line exactly (`timing_agrees`) is 1. This is the standard CEA-861 1920x1080 at
60 hertz, down to the pixel clock of 148.5 MHz.

Three things this rung had to learn, all of them worth writing down:

* The pixel clock was a thousand times too small in the build before this one
  (148 kHz instead of 148500 kHz): the clock of a line of 2200 pixels at 60
  hertz is 148.5 MHz and a factor of a thousand was missing.
* The two halves of the blanking are the first pixel of the front porch and the
  first pixel of the picture, not the two ends of the blanking. Reading them the
  other way gave a back porch of 2156 pixels in a line of 2200.
* The host test of the DCN snapshot asserted that twelve registers are read,
  but the snapshot reads nineteen since the checkpoint that read the state of the
  pipe, so `make test` has been failing since then.

What this is: the accelerator kext can find the scanout on this card, with the
timing of the head the window server asks for. What it is not: nothing of the
accelerator kext ran here. It cannot be deployed on this machine (its display is
the only one), so the part of it that reads these properties is checked by
reading the code, not by running it.

### The accelerator kext on this card (0.0.114, 2026-11-15): the operating system has an accelerator

Until now the accelerator kext had only ever run on the RX 7800 XT, and every
rung above ended by saying that it could not run here, because the display of
this machine is the only one and a kext that takes the display over takes the
picture with it. That was a judgement about the risk and not a property of the
kext, and this rung is the answer to it: the accelerator kext runs here, the
operating system has an accelerator, and the display was not touched.

**How it is deployed.** `RedNaviAccel2` links `IOGraphicsFamily` and
`IOAcceleratorFamily2`, and those two are not in the boot kernel collection,
so OpenCore cannot inject the kext (the same reason `RedNaviFB` is a sibling
kext). It goes into `/Library/Extensions` instead, and macOS puts it into the
auxiliary kernel collection. The three conditions that route asks for were all
met already and none of them had to be arranged: the kext signing and the
filesystem protections are off in `csr-active-config` (0x030A0000),
`amfi=0x80` and `ipc_control_port_options=0` are in the boot-args, and
`/Library/Extensions` is there. Copying the kext in and signing it ad hoc put
it into the collection at once (`kmutil load` answered "requires a reboot"),
so no approval in System Settings was needed.

**The switch that makes it safe.** `RedNaviAccel2::probe()` returns NULL when
the boot-arg `rednavi_accel2` is not there, so a kext that is installed but
not asked for does nothing at all: it never reaches `start()` and it cannot
touch the card. That boot-arg lives in the OpenCore config on the stick this
machine boots from, and that file can be written without root, so the
accelerator can be switched off from a running machine without anyone
touching the machine. The way back was prepared before the boot that tried
it: the config from before the change was kept beside it, and the steps to
put it back were written on the stick itself (`ACCEL2-RECOVERY.txt`).

**What the boot was asked for.** One boot, `rednavi_accel2=3`,
`rednavi_accel2_delay=180` and `rednavi_accel2_pipe=0`. The delay is the one
the kext has for it: the service is registered 180 seconds after the kext
starts, so the machine is up and reachable when it happens and a fault at
that point does not take the way back with it. `pipe=0` is what keeps the
display out of it: the kext does not claim the display pipe, does not publish
the display pipe capabilities and does not touch the display machine.

On the card (2026-11-15): the kext is loaded (`org.rednavi.RedNaviAccel2`,
0.0.1, in `kmutil showloaded`) and its node is registered
(`RedNaviAccel2 <class RedNaviAccel2, id 0x1000004c2, registered, matched,
active>`), so the operating system has an accelerator. The family ran to the
end: `probe on GFX0, stage 3`, `configureDevice(GFX0)`,
`populateAccelConfig`, the event machine (`family init true`), the display
machine, and the task factory (`createKernelGPUTask ... init ... -> true`),
which is the place that used to panic on the other card, and then
`family start -> true`. The personality that matched is the one of this card
(`IOPCIPrimaryMatch` 0x74801002) and nothing competes with it: the machine had
no accelerator of its own before this (`"IOAccelerator"=0` in the diagnostics
of the kernel), so nothing was displaced.

The operating system answered. The graphics control of the kext was attached to
the PCI device and the system asked it questions at once: command 0x1 five
times, 0x980 four times, 0x941 once and 0x3 once.

**Who writes the link between the framebuffer and the accelerator.** The
framebuffer of the system (`.Display_boot`, an `IONDRVFramebuffer` of
`com.apple.iokit.IONDRVSupport`) carries `IOAccelTypes` pointing at
`.../GFX0@0/RedNaviAccel2` and `IOAccelIndex` 0. The accelerator kext writes
neither (its source does not mention them), and the skeleton accelerator that
does write them is not installed on this machine: the framebuffer driver of the
system found the accelerator of its own PCI device and linked to it, the way
the drivers of Apple do. The question the M6 study left open (who writes
`IOAccelTypes`) is answered for this card, and the answer is that the link is
not ours to make.

What this is: the accelerator kext runs on the RX 7600, the operating system
has an accelerator, the framebuffer of the system is linked to it, and the
display did not change. What it is not: the desktop is not accelerated yet.
Three things are missing and each of them is a rung of its own: the Metal
plug-in is not installed (`/Library/GPUBundles` is empty), the window server
has not opened a client of the accelerator (it decides once at its own start,
and the accelerator registered long after it), and the display pipe of the
accelerator is the one of the family (whose `performTransaction` refuses), not
the one of this driver (which copies the composited picture into the scanout).

### The display pipe of the accelerator on this card (0.0.115 and 0.0.116, 2026-11-15): the window server talks to the accelerator, and CoreDisplay asserts

Checkpoint 0.0.114 left the accelerator running on this card and the operating
system talking to its graphics control. Two rungs later the window server
talks to the accelerator itself, and the answer of the link configuration
(0x921) is used. The picture on the screen is still the one the system draws
with the CPU, and the reason is now known.

**What the window server does with the accelerator.** With
`rednavi_accel2_pipe=1` the display machine of the family is armed: the
framebuffer of the system is found, the mode change is told to it,
`enableAccelerator` is called and `framebuffer_did_power_on` is told to it.
The pipe is active afterwards (`pipe+0x298` is 1, the byte the M6 table names
as the one whose zero made the family answer NotReady), the capabilities are
published (`IOAccelDisplayPipeCapabilities`, `TransactionsSupported`,
`AccelCaps` 15), and the scanout memory is built from the geometry the probe
publishes (physical 830000000, 8294400 bytes, a pitch of 7680 and a height of
1080).

The window server then opens the accelerator: 47 surface clients (type 0), 4
device clients (type 2) and 4 memory clients (type 33), all answered
successfully. Two switches of CoreDisplay were needed for that, and they are
user defaults and not boot-args: `enableWSAA` and `useIOP` in the domain
`com.apple.CoreDisplay`. The strings of CoreDisplay show that the vendor of
a framebuffer is read from the substring of its class name and that the
switches have a variant per vendor (`enableWSAA_onNVIDIA`,
`enableWSAA_onAMD`, `enableWSAA_onAPV`, `enableWSAA_onIG`, and the same
for `useIOP`); the framebuffer of the system is an `IONDRVFramebuffer`,
which matches none of them, so only the global switch can open the gate for
it.

The client of the display pipe (type 4) is the one the family refuses: it
answers `kIOReturnUnsupported` (0xe00002c7), because the family has no case
for it. The accelerator makes the client itself with the boot-arg
`rednavi_accel2_pipe_hand=1`, and then it is accepted (init, attach and
start all answer 1), and CoreDisplay asks the link configuration of the head
44 times. The answer comes from the property `fb-timing` of the probe, which
is what checkpoint 0.0.113 put there, and the timing in it is the standard
CEA-861 1920x1080 at 60 hertz.

**What CoreDisplay asserts.** With the client of the display pipe accepted and
the window server restarted while the accelerator was already registered, the
window server asserts in `CoreDisplay_CreateDisplayForCGXDisplayDevice`
(called from `CGXDisplayDriverInitialize`), ten times in a row, and the
watchdog panics the kernel after the tenth. The assert is in Apple's code and
its text was not captured (it goes to stderr, which the crash report does not
keep). The same boot without the client accepted has no crash at all, and the
order matters: the assert happens when the accelerator is ready before the
window server starts, not when it appears afterwards. In the boot that
followed the panic the window server started first and the accelerator
registered 180 seconds later, and the link configuration was asked 44 times
with no crash: the window server had already built its display device in the
unaccelerated way.

What the assert says, in the only way it can: the display is not ours. The
framebuffer of the system is an `IONDRVFramebuffer` of
`com.apple.iokit.IONDRVSupport`, and it does not answer the attribute of
the window server active state the way the framebuffer of the other card
does (`RedNaviFB` answers `kIOWindowServerActiveAttribute`, and it is the
one that carries the flag of a mode the accelerator scans out). The link
between the framebuffer and the accelerator is not ours to make either: the
framebuffer of the system carries `IOAccelTypes` pointing at
`.../GFX0@0/RedNaviAccel2` and `IOAccelIndex` 0, and the accelerator kext
writes neither, so the driver of the system found the accelerator of its own
device and linked to it.

**What this is**: the accelerator kext runs on the RX 7600, the window server
opens its clients, and the link configuration of the head is answered from the
timing of the probe. **What it is not**: the desktop is not composited by the
GPU. The window server used 197 per cent of the CPU while it drew the desktop
into the surface of the system, and Metal has no device at all (the plug-in is
not installed, so `MTLCopyAllDevices` answers zero devices; the "Metal:
Supported" of the system profiler is the property `MetalPluginName` of the
accelerator, read without looking whether the bundle exists).

Two things are missing, and both of them are rungs of the size of the ones
above: the framebuffer has to be ours (the probe takes the IOFramebuffer slot
on the PCI device with a probe score of 30000, so the framebuffer of the
system is never created, and `RedNaviFB`, which already reads the geometry
of 0.0.113 and already answers the window server active attribute, becomes
the display of index 0), and the Metal plug-in has to be installed and free of
the crash that the M6 study found in it.

### The framebuffer slot of this card, and the panic in the display machine (0.0.117, 2026-11-15)

Checkpoint 0.0.116 left two things missing: the framebuffer of the card had
to be ours, and the Metal plug-in had to be free of its crash. The first of
them is this rung.

**The slot.** IOKit gives a provider one client per match category, and the
framebuffer of the system (`IONDRVFramebuffer` of `IONDRVSupport`) takes the
`IOFramebuffer` category on the PCI device of a display controller. Two of
the personalities of `IONDRVSupport` match the node name `display` with a
probe score of 20000, and the node of this card is named `display` (the
property `IOName` on `GFX0`). The class `RedNaviFbSlot` in the probe kext
takes the same category on the same node with a probe score of 30000, so the
framebuffer of the system is never created. The class does nothing else: it
marks the PCI device with the property `rednavi-fb-slot` and asks the probe
to publish the properties of the framebuffer. The probe publishes them only
when the slot is ours and the geometry of the scanout is known (one mode,
the one the pipe is lit for), and `RedNaviFB` matches the property
`rednavi-fb-ready` and becomes the framebuffer of the card. Without the
boot-arg `rednavi_navi33_fb=1` the class does not attach at all, and the
machine is what it was.

**The first boot: a panic in the display machine.** The window server did not
come up, and the machine panicked 190 seconds into the boot. The report
(`/Library/Logs/DiagnosticReports/Kernel-2026-11-15-220213.panic`) says
`IOAccelDisplayPipe::isActive()` at pipe+0x298, called from the delayed task
of `RedNaviAccel2`, the task that registers the accelerator 180 seconds
after the boot. The cause is in the family: the display machine answers the
questions about a head through its pipe, and it does not check the pipe for
null. There was no pipe, because the family makes one when the framebuffer
of the card is opened, and the framebuffer of the card was not the one of the
system any more.

**The fix.** The accelerator looks for the pipe first. When there is none, it
finds the framebuffer of the card below the PCI device (the one of the
system is a child of the PCI device, ours is a child of the probe, which is
a child of the PCI device) and gives it to the display machine, which makes
the pipe. A machine with neither a pipe nor a framebuffer is left alone, and
every question about the head is asked only when a pipe is there.

**What is verified**: the panic and its cause (the report, and the log of the
accelerator, which stops at the line before the question that crashed), that
the fix of the accelerator keeps the machine alive (the boot of 2026-11-16
ended without a panic), that the slot of the card is taken (the property on
the PCI node, and the framebuffer of the system is not in the registry), that
the framebuffer of the card comes up and is the display (the boot of
2026-11-16 at 07:31), and that the accelerator finds it and makes the pipe
of the display with it. **What is not verified**: that the desktop is
composed by the GPU (the Metal plug-in is not installed, and the pipe of the
family refuses its transaction), and what the window server does with the
surface of the card in the long run. The state of the display is collected
from outside the kernel every second (the slot on the PCI node, what the
probe published, the framebuffers in the registry, the window server) into
`/Users/darren/rednavi-accel2-watch.log`, which survives a panic.

**The second boot: the slot was taken, and the probe published
nothing.** The machine booted from the stick on 2026-11-16 at 07:08 and did
not panic: the accelerator found neither a pipe nor a framebuffer, left the
machine alone and said so in its log ("the machine is left alone"), and no
panic report was written in that boot. The window server ran, but there was
no display: the registry held no framebuffer at all (the framebuffer of the
system was never created, and ours was never started), so the picture on the
screen stayed the one the firmware had left in the boot framebuffer, which
is the picture of the boot picker of OpenCore. The state was read from
outside the kernel: the watcher writes the slot on the PCI node, what the
probe published, the framebuffers of the registry and the window server into
`/Users/darren/rednavi-accel2-watch.log`, and that file has the boot in it.

What the log says: the slot is ours (`rednavi-fb-slot` is on the PCI node,
and the framebuffer of the system was never created), and the probe
published nothing. Two things can keep the probe from publishing: the guard
of the native bring-up and the mapping of the register BAR. The guard refuses
a card that has another client, and the class that takes the slot of the
card is exactly such a client, attached to the card at the same time as the
probe. The fix makes the guard count only a framebuffer or an accelerator of
another driver as the owner of the card, and it makes the publication
independent of the order of the attach: the probe publishes the framebuffer
of the card again once it is in the registry, and it publishes the reason
why it does not publish it (`rednavi-fb-publish-reason`).

**The third boot: the framebuffer of the card is the display.** The machine
booted from the stick on 2026-11-16 at 07:31 and the display came up. The
registry holds one framebuffer and it is ours (`AMDRedNaviFB`); the
framebuffer of the system is not in it, and the picture of the desktop is in
the surface of the card. What was measured:

* the slot is ours: the property `rednavi-fb-slot` is on the PCI node, and
  the class that takes it is in the registry with `IOMatchCategory =
  IOFramebuffer` and a probe score of 30000;
* the probe published the mode of the pipe it lit (1920x1080 at 60 hertz, a
  pitch of 7680, the physical address 0x830000000) and the reason of the
  publication is 0;
* the window server talks to the framebuffer: 26 calls (15 on the aperture, 5
  setting an attribute, 14 reading one, 7 other, 2 mode changes), and the
  pixels of the surface hold the picture of the system (a plain grey, the
  background of this session, which has no wallpaper);
* the accelerator found the framebuffer of the card and made the pipe of the
  display with it (`createDisplayPipe(AMDRedNaviFB, 0)`), and the scanout
  memory of the pipe is the surface of the card (physical 0x830000000, 8294400
  bytes, a pitch of 7680 and a height of 1080);
* the framebuffer kext says what it has to say: "the framebuffer slot of this
  card is ours, there is nothing to remove";
* the guard of the native bring-up let the probe in this time: the probe
  published the whole ladder (the code of the MES, the RLC, the IMU, the
  graphics queue, the tree of the VMIDs), so the bring-up of the card ran as
  it did in the boots before.

**What it is**: the display of this machine is the framebuffer of this driver,
and the window server draws the desktop into the surface of the card.
**What it is not**: the desktop is not composed by the GPU yet (the Metal
plug-in is not installed, and that is the next rung), and the pipe of the
accelerator is the one of the family, whose transaction refuses. The log of
the boot is in `docs/logs/navi33/117-framebuffer-slot.txt`.

### The plug-in in the window server, and the copy of the caller's memory (0.0.118, 2026-11-16)

Checkpoint 0.0.117 left the Metal plug-in to be installed and free of its
crash. The crash came first, the rest of the rung came with it.

**The crash of the window server.** On the 7800 XT the window server died
a few seconds after the first movement of the mouse: `memmove` in
`+[RedNaviMTLBuffer syncNoCopyIn:]`, called from `commitBody` (SIGSEGV
once, SIGBUS once). It was the copy of a buffer made over the memory of the
caller (`newBufferWithBytesNoCopy`) after that memory had gone. The
plug-in now copies only the memory that is still mapped (`mach_vm_region`,
and the region that answers has to contain the address: the kernel answers
with the next region for an address in a hole), and only the buffers the
command buffer itself uses. Memory that is gone is accounted, taken out of
the table of the plug-in and not given to the deallocator of the caller a
second time.

The harness reproduces it (`tools/mtl_init_harness.m`, `RN_NOCOPY_TEST`,
three cases: the memory of the caller is there, it is there but cannot be
read, it is a hole). With the plug-in of before the change the second case
takes the process down with a SIGSEGV and the stack of the window server
(`+[RedNaviMTLBuffer syncNoCopyIn:]` <- `commitBody` <- `commit`); with
the change of this checkpoint all three cases pass. The plug-in is version
0.0.3.

**What the window server found on this card.** The plug-in was installed in
`/Library/GPUBundles` on 2026-11-16, and the window server loaded it
(18:41:19 in the unified log, the subsystem `org.rednavi.metal`, with the
accelerator as the argument of `initWithAcceleratorPort:`). It got no
Metal device: `RADV not available: dlopen: dlopen(/Library/Application
Support/RedNavi/vk/libvulkan_radeon.dylib, 0x0006): tried: ... (code
signature in <11B1E298-EEDB-3E58-A863-7C66872FC4C9> ...)`. The UUID is the
LC_UUID of our own library, and that library has no signature at all.

The reason is not the signature. The sandbox of the window server
(`/System/Library/Sandbox/Profiles/com.apple.WindowServer.sb`) lets it
map executable code under `/Library/GPUBundles` only (the rule
`file-map-executable`); the shared folder can be read but not mapped. The
rule was checked with `sandbox-exec` and the same profile: with the shared
folder the device is nil (`initWithAcceleratorPort: -> 0x0`), with a copy
of the library inside the bundle it is there. The Makefile puts RADV into
`Contents/Resources/vk` of the bundle now (the plug-in already looked for
that place first) and signs it.

**What the window server still cannot do.** Every pipeline of a Metal
library goes through the AIR to SPIR-V translator (`librn_air2spirv.dylib`,
a component of its own under the LGPL), and that library is not on this
machine. A client that draws (the compositor of the window server) would
get a device whose every pipeline fails, which is a black screen instead of
the software path, so the plug-in asks whether the translator is there
before it hands out a device. The test path (`RN_METAL_COMPUTE`) hands
the SPIR-V in itself and does not need the translator.

**The window server may not run the translator.** Its sandbox allows
`process-fork` but `process-exec` only for loginwindow and LockScreen
(`com.apple.WindowServer.sb`, the rules at the end of the file), and the
translator runs llvm-dis and spirv-val as child processes. The plug-in
therefore asks whether the tools can be run at all before it hands out a
device (`rn_air_available()` runs llvm-dis once, in a child): a process
that cannot translate anything gets no device and stays on the software
path. Whether the translation can be done outside the window server (the
cache of `rn_air.c` is per user, and the window server is a user of its
own) is the next question.

**The reverter works.** The script that puts the switches of CoreDisplay
back is run by launchd as root
(`/Library/LaunchDaemons/com.rednavi.coredisplay-revert.plist`, every
five seconds) and it waits for the flag file the watchdog leaves
(`/Users/Shared/rednavi-cd-revert`). Tested on 2026-11-16 at 19:18: the
flag was there, nine seconds later the five switches were false, the flag
was gone and the log of the daemon had the line. So a window server that
keeps crashing is stopped by the machine itself and not by the watchdog
of the kernel.

**The metallib of the compositor holds nothing else.** The `default.metallib`
of QuartzCore (60 MB) is a Mach-O fat file with 13 slices: one for x86_64
with an MTLB of 161 functions in LLVM bitcode (the AIR, the one the plug-in
reads), and twelve for arm64 with the subtypes of the Apple GPUs, whose
content is a Mach-O binary (the program for the Apple GPU) and not bitcode.
There is no SPIR-V and no GLSL in it, so the AIR of the compositor has to be
translated and the translator cannot be left out. The tool that reads this
is `tools/rn_metallib_slices.py` (the header of the fat file is big-endian,
the MTLB inside it is not).

**How the translator is checked without a compiler.** The harness has the
case `RN_AIR_TEST`: it loads a metallib through the official API
(`newLibraryWithData:`, `newFunctionWithName:`,
`newComputePipelineStateWithFunction:`) and builds a pipeline from one of
its kernels. The metallib of the compositor itself is the one to use
(QuartzCore's `default.metallib`: 161 functions, 41 vertex, 102 fragment
and 18 kernel, the kernels among them `tile_downsample_1` to
`tile_downsample_8`, `compute_apl`, `rgb_to_420f`), because this
machine has no compiler for Metal (no `xcrun metal`, only the command
line tools). So the check needs no metallib of our own: a pipeline from one
of those kernels says whether the translation worked.

**The tools of the translator do not have to be big.** The release of LLVM
for macOS (19.1.7) has a `llvm-dis` that links LLVM statically (it needs
only libSystem, libz and libc++), so the 124 MB `libLLVM.dylib` of the
MacPorts build that the M6 notes mention is not needed: the binary is
4 MB and stands on its own. The validator of SPIRV-Tools has no binary in
its release either, but it builds from the source in a few minutes (CMake
4.5, clang of the command line tools, the headers of SPIRV-Headers checked
out into `external/spirv-headers`) and is 2.4 MB. Both are put into the
bundle by the Makefile (`RN_AIR_DIR`) and signed with it.

**The switches of CoreDisplay** belong in the domain of any user
(`/Library/Preferences/com.apple.CoreDisplay.plist`), because the window
server runs as `_windowserver` and does not read the domain of the console
user. The write needs the administrator password and was not made yet: the
accelerated path wants a device that can draw, and that is the next rung
(the translator).

**The order of the boot matters.** On this machine the window server starts
four seconds after the boot and the accelerator registers 180 seconds later
(`rednavi_accel2_delay=180`), so the window server builds its display
device before the accelerator is there, and the desktop stays on the
software path (the statistics of the accelerator say `surfaceCount` 0,
`context2DCount` 0, `bufferSwapCount` 0). The accelerated path needs the
accelerator to be registered when the window server starts, or the window
server to be restarted once it is.

**What is verified**: the crash of the window server and its cause (the
signature of the harness with the plug-in of before the change), that the
copy of the caller's memory is skipped now, that the window server loads the
plug-in and that the reason it has no Metal device is the sandbox of the
window server (the log, the profile of the sandbox, and the same rule under
`sandbox-exec`). **What is not verified**: that the window server draws
the desktop with the GPU (the translator is missing, and the switches of
CoreDisplay are not written), and that the framebuffer of the card is the
one CoreDisplay takes for the accelerated path (that is what the assert of
0.0.116 was about).

### The translator of the shaders of the compositor (0.0.119, 2026-11-16)

Checkpoint 0.0.118 left the plug-in without a translator, and the compositor of
the window server needs one: the metallib of QuartzCore holds AIR, and every
pipeline of it goes through the AIR to SPIR-V translator.

**The translator is a component of its own, under the LGPL.**
`/Users/Shared/rednavi-air/rn-air2spirv` has the history of NullMoth's
`translator/` directory (LGPL-3.0-or-later, the original authors kept) and
builds `librn_air2spirv.dylib`, which the plug-in loads with `dlopen` and
talks to through four functions (`RedNaviMTL/rn_air.h`). Nothing of the
translator is in this repository, and the plug-in side is written from that
interface only.

**The compositor asks for its shaders with function constants.** QuartzCore
builds its shaders from one source with them, and the values are in the
`MTLFunctionConstantValues` of the pipeline descriptor. There is no public
way to read them back, but the class has two private accessors
(`newIndexedConstantArray`, `newNamedConstantArray`), and the plug-in uses
them when the object answers them. The translator specialises the function
with the values.

**The names of the constants did not match.** The module declares a constant
under its C++ symbol name (`_Z10fc_generic`) and the compositor asks for it
by its Metal name (`fc_generic`), so every shader of the compositor failed
with `no function constant named fc_generic`. The translator compares the
symbol and the symbol without its mangling now, and the error says which
names the module declares.

**The tools of the translator run as child processes.** The sandbox of the
window server allows `process-fork` but `process-exec` only for loginwindow
and LockScreen, so a process that may not run them gets no verdict of the
validator on the module it makes: `METAL2VULKAN_NO_VALIDATE` turns the
validator off, and the Vulkan driver that runs the module still checks it.

**What is verified**: the three libraries the compositor asks for are
translated, all of them (4 functions of CoreDisplay's `default.metallib`, 37
of `SkyLightShaders.air64.metallib`, 161 of the `default.metallib` of
QuartzCore), and every module passes `spirv-val`. The fragment shader of
the compositor (`fixed_frag_lpf_cpf`) with the constants of the compositor
translates to a module of 18364 bytes with one output (Location 0) and one
sampled image. **What is not verified**: that the window server draws with
the result.

### The shared cache of the translations (0.0.120, 2026-11-16)

The window server may not run the tools of the translator, so the
translations are made by another process and read from a shared cache
(`/Users/Shared/rednavi-air-cache`, the directory 0755 and the files 0644,
because the window server runs as `_windowserver` and has to read them).

**Two caches in one directory.** The text of the functions (the bitcode of
llvm-dis) is keyed by the bitcode alone, so it survives a new translator; the
translations are keyed by the translator, the stage, the entry, the bitcode
and the constants. The key of the translator was the size and the time of
the library, and copying the same library into the bundle again changes the
time and with it every key: the window server then misses every translation
and has to make them itself, which it cannot. It is the hash of the bytes of
the library now.

**The marker of the cache says what is in it.** `ready` holds one line per
library and per kind of cache, and the plug-in hands out a device only when
the texts of the three libraries the compositor asks for are all there: a
device whose every pipeline fails draws nothing, and the compositor of the
window server asserts and dies when a pipeline is nil.

**The tools of the cache**: `tools/air_prewarm.c` puts the translations of a
library into the cache, `tools/air_ll_cache.c` the texts,
`tools/air_translate_test.c` translates one function of a metallib with the
constants given by name, and `tools/air_cache_keys.py` says which function
of a library hits the cache and which does not.

**What is verified**: 202 functions translated into the cache with no
failure, the marker holds the three libraries, and the key of a translation
does not change when the same library is copied again.

### The predicate of the destination, the crash of the compositor, and the graphics queue that does not run (0.0.121, 2026-11-16)

**The window server died twice with the plug-in installed.** The crash
reports of 2026-11-16 (20:19 and 20:31, in
`/Library/Logs/DiagnosticReports/WindowServer-2026-11-16-20*`) are an abort
in `CA::OGL::MetalContext::create_pipeline_state`: the compositor of
QuartzCore asks for a render pipeline, and when the plug-in answers none,
the compositor dies. The plug-in hands the pipeline over even when it could
not build it: its draws do nothing, but the compositor is not killed. (The
same mechanism is in the crash of 20:19, where the copy of a pipeline state
of a shader whose library was not warm yet met a nil pipeline.)

**The fragment shader of the compositor declares three destinations.**
`fixed_frag_lpf_cpf` has the arguments `dest_0`, `dest_1` and `dest_2`
with the role `air.render_target`, each of them with a predicate
(`has_dest_0` and so on). The predicate is computed in the prologue of the
shader from the constants the compositor asks with. With the values of the
compositor (`fc_generic` 0, `fc_dest_count` 0, `fc_dest_index` 0,
`fc_attachment_count` 1, `fc_framebuffer_fetch` 1, `fc_memoryless_index0`
and `fc_memoryless_index1` 0; they are in the log of the plug-in with
`RN_LOG_CONSTANTS`) all three predicates are false: **the shader reads no
colour attachment**. The formula is in the prologue of the shader, at the
lines 415 to 505 of its text.

**The translator could not tell.** It read the value of a predicate only from
a static initializer, and these are computed in the prologue. It now runs
the static initializer (it already did, to fold the fields of the
configuration struct) and uses the values it leaves in the globals of the
module: an argument whose predicate is false is left out of the shader. The
module of the fragment shader has **no input attachment at all** now (before:
three, in set 3, bindings 192 to 194, with three `OpImageFetch`), and its
only output (Location 0) is the same as before.

**The plug-in makes no input attachment.** A draw whose shader reads a
colour attachment is refused instead of run: the pass would have to read the
attachment it writes, which the driver on this card does not survive.

**The card stopped executing.** The second memory hub has a latched fault
(`MMVM_L2_PROTECTION_FAULT_STATUS` 0x10153c at 0x3e959, and the display
side fault 0x5010 before it), and the graphics queue takes no more work: its
read pointer stands at 0x400 while its write pointer went to 0x730. The
queue of the compute path still runs (`rn_test vram` writes the value it
wants into VRAM and reads it back), the graphics queue does not (`rn_test
gfx`: the fence is not reached, the result stays 0xdead0000). The fault
was cleared and the queue was reset (`rn_test fault`, `rn_test reset`),
which did not help: the compute queue belongs to the MES on this card and
the reset that drives the SDMA queue of the Navi 32 does not exist here, so
there is no way back but a boot. Which work faulted the card is not
established (the reading of the attachment it writes is the obvious
suspect, and the display side fault of 0x5010 is of the same family). The
next section rules the attachment out: with the module of 0.0.121 in place,
which reads no colour attachment at all, the draw still faults, and the
fault is in the first hub and not in the second one.

**What is verified**: the predicate of the destination is false for the
constants of the compositor (the values of the log and the formula of the
prologue); the module of the fragment shader has no input attachment after
the change; the compositor does not die when the plug-in answers a pipeline
that cannot draw; the graphics queue of this card does not run while the
compute queue does. **What is not verified**: that the desktop is composed
by the GPU. The picture is still empty, because the draw is submitted and
the fence never comes: the card needs a boot before the change can be tried
on the GPU.

### The graphics queue after a boot, and the fault of the first hub (0.0.122, 2026-11-16)

**The queue runs after a boot.** `rn_test gfx` submits a dispatch on the
graphics queue, waits for its fence and reads the result back: the fence
comes, the result is 0x600dc0de, and the run reports no failures. The queue
of the graphics path is not dead by itself; 0.0.121 read it while it was
already faulted.

**The render pass of the plug-in faults it.** In the sandbox (the bundle
copied out of the build directory, the tools of the translator made
unexecutable as the sandbox of the window server does, the gate of the
plug-in letting one process in), the compositor's draw is submitted: the
pass with its clear, the draw with the vertex and the fragment shader of
the compositor, six vertices, an indexed triangle. The fence never comes.
The plug-in waits eight seconds for it and reports `render pass failed (3)`,
once for every pass of the frame, and the picture stays empty.

**The fault is in the first hub.** `GCVM_L2_PROTECTION_FAULT_STATUS` is
0x101536, `GCVM_L2_PROTECTION_FAULT_ADDR_LO32` is 0xff868 and
`GCVM_L2_PROTECTION_FAULT_ADDR_HI32` is 0x8. The register holds the address
of a fault in pages and not in bytes (0.0.123 settles this), so the address
of the fault is 0x8ff868000, which is in no address space of the card. The
reading in bytes that was written here before, and the conclusion that the
engine reached for VRAM through the MC aperture, were both wrong.

**The buffer of the render target was never mapped.** The bridge can write
the ranges it has mapped at every submit to a directory (`RN_BRIDGE_DUMP`).
The run of the sandbox has eighteen of them: all in the low half below
0x500000, and four of them in the half of the 32-bit addresses. The render
target of the compositor, the buffer of 2.75 MB, is not among them. No
mapping was made for it and no mapping failed: the draw used an address of
VRAM that the address space of the connection does not hold.

**What is not the cause.** The loop of the attachment is gone: the module of
the fragment shader has no input attachment, the draw binds no texture at
all, and the render pass has no input attachment and no dependency of its
own. The queue does not run in the wrong address space by mistake either:
the MQD holds VMID 0, which is what Linux writes ("0x0 to indicate the ring
buffer's vmid"), and the VMID of the connection travels in the
INDIRECT_BUFFER packet of the submit, where the driver puts it. Both hubs
are bound to the tree of that VMID, and both are invalidated when it
changes.

**The queue stays dead.** The reset of the graphics queue (the reset of the
VMID of the command processor, the ME and the PFP of pipe 0, the queue out
of the MES and in again with a fresh MQD) reports success, and the queue
takes nothing: `rn_test gfxreset` fails at its first step, and the ring
stands still. The card needs a boot.

**What is verified**: the graphics queue runs after a boot; the render pass
of the plug-in faults it with the values above; the address of the fault is
0x8ff868000 and is in no address space of the card; the buffer of the render
target is not mapped in the address space of the connection; the loop of the
attachment and the wrong VMID are both ruled out; the reset does not bring
the queue back. **What is not verified**: where the address the shader read
comes from (the driver of Vulkan, the bridge or the shaders), and that the
desktop is composed by the GPU.

**The next experiment** is one variable: `RN_BRIDGE_NO_VRAM=1`, every buffer
in host memory. If the pass then completes, the device-local VRAM is what
the graphics path cannot reach and the picture comes; if it faults the same
way, the address space of the graphics queue is broken in general and the
render target is not the first thing to look at.

### The page of the fault, and the tables the driver wrote (0.0.123, 2026-11-17)

**The register holds a page, not a byte.** `rn_test vmfault` makes the
compute shader store to an address that is mapped nowhere: 0x310000, the page
0x310 of the space of the connection. The low word of
`GCVM_L2_PROTECTION_FAULT_ADDR_LO32` reads 0x310 and the high word reads 0.
The low word is therefore the page number of the address and the high word
its bits 63:32, and the address of a fault is `(hi << 32) | (lo << 12)`.
The reading in bytes that 0.0.122 wrote is wrong, and the conclusion that
went with it goes with it.

**The address of the fault is nothing.** The status word is 0x10153c: the
client is 10, "SQC (data)", the data of a shader; the mapping error is set
and the access was a read. The address is 0 when every buffer is in host
memory (`RN_BRIDGE_NO_VRAM=1`) and 0x8ff868000 when the buffers are in
VRAM. The space of a connection starts at 0x10000 and reaches
0x800000000000, so neither address is one of its own. The address is not
the same from one run to the next, which says that what the shader read was
not laid out by the driver either: in host memory it was zero, in VRAM it
was whatever the buffer held.

**The mappings are there, and the tables hold the addresses of the draw.**
The dump of the bridge has twenty-one mapped ranges of the connection: the
fence page, five command buffers, the data of the vertex and of the fragment
buffers, and the tables the driver wrote for the shaders. Two of the ranges
lie in the upper half, the 32-bit addresses, at 0xffff800000040000 and
0xffff800000041000, and their words hold 0x140160, 0x140120 and 0x140000:
the addresses of the first vertex buffer (the data at 352), of the second
one (the data at 288) and of the fragment buffer (the data at 0) of the
first draw, exactly as the plug-in logged them. The driver put the right
addresses where the shader can read them.

**What is not the cause.** Device-local VRAM: with every buffer in host
memory the pass faults the same way, so the answer to the question 0.0.122
asked is that VRAM is not what the graphics path cannot reach. The address
of the fault is not the address of a buffer of the frame either: the tables
of the shaders hold the addresses of the buffers of the draw. The fault is
not a read of the attachment: the module of the fragment shader has no input
attachment and the draw binds no texture.

**The evidence that is still missing** is the log of the bridge: what it
mapped, at which address, and which mapping failed. The run of the sandbox
of this round wrote that log to the terminal, and the pipe the command had
lost the end of it. The script of the sandbox writes everything the run
prints to a file of its own now, whole and uncut.

**What is verified**: the register of the fault holds a page; the address of
the fault is 0 in host memory and 0x8ff868000 in VRAM, and neither is an
address of the connection; the tables of the shaders hold the addresses of
the buffers of the draw; the device-local VRAM is not the cause. **What is
not verified**: where the address the shader read comes from, and that the
desktop is composed by the GPU.

**The next experiment** writes the whole log of the bridge and the command
buffers of RADV (`RADV_DEBUG=dumpibs`) to a file, and compares the
addresses in them with the ranges that are mapped. The graphics queue of
Navi 33 does not come back from a fault (0.0.122), so the run needs a boot
of its own.

### The upper half of the address space, and the page table that cannot reach it (0.0.124, 2026-11-17)

**The bridge hands out addresses of the upper half, and the page table of a
VMID walks the low bits only.** The kext publishes two ranges: the lower
half from 0x10000 to 0x800000000000 and the upper half in canonical form
from 0xffff800000000000 (DEV_INFO). The bridge put the buffers of the
shader program, of the descriptor sets and of the table of the vertex fetch
in the upper half: the ranges at 0xffff800000000000,
0xffff800000040000 and 0xffff800000041000 of the dump of this round. The
page table of a VMID of the Navi 33 is four levels of nine bits (PDB2,
PDB1, PDB0 and the page table, `navi33VmPtb` in
`RedNavi/kern_probe.cpp`), so the walk of an address looks at its low 36
bits and at nothing else. An address of the upper half is therefore walked
as the address of the lower half with the same low bits:
0xffff800000040000 and 0x40000 are one page to the graphics hub, and the
connection had a range of its own at 0x40000 (256 KB, every word of it
zero). The two alias each other, and which of them the hub reads depends on
which was mapped last.

**Linux keeps the addresses of a user VM in the low bits, for the same
reason.** `gmc_v11_0.c` asks for `amdgpu_vm_adjust_size(adev, 256 * 1024,
9, 3, 48)`: three directory levels of nine bits at most, so the user VM of
the graphics hub covers 27 to 36 bits of an address and nothing above. The
address of a shader program is in the same space: `SPI_SHADER_PGM_LO_PS`
is 0x1e and `SPI_SHADER_PGM_HI_PS` is 0x80, that is the offset 0x1e00 of
the program in the upper half (the `DMA_DATA` that copied it there names
the same offset), and the high word is the bit 47 of the address, which the
walk ignores. Everything the graphics hub of this chip reaches is reached
through the low bits.

**The command stream says the same thing.** The user data of the shader
holds the addresses of the descriptor sets, and the raw command buffer
writes them as one dword: 0x00041000 at index 429 and 0x00040000 at index
432, with the next dword the header of the next packet. The high word
(0xffff8000) is not there. That is how upstream RADV writes them
(`radv_emit_descriptors_per_stage` in `src/amd/vulkan/radv_cmd_buffer.c`
calls `radeon_emit`, which is `ac_cmdbuf_emit`, and that writes one
dword), and on Linux it is right, because there every user address is in
the low bits. On this card the address of a descriptor set is in the upper
half, so the low word alone names another page.

**The zero range is the page the descriptor set was read from.** The range
at 0x40000 of the connection holds nothing but zeros, and the descriptors
with the right addresses in them (0x140160, 0x140120 and 0x140000, the
data of the vertex buffers and of the fragment buffer at 352, 288 and 0, as
the plug-in logged them) sit in the range at 0xffff800000040000, whose low
bits are 0x40000. The shader was pointed at the first and read the second.
The fault follows: the address of the fault is in the upper half,
0x853c91000, and its low bits, 0x53c91000, are a page the connection never
mapped.

**What was not the cause.** The attribute ring of the preamble
(`SPI_ATTRIBUTE_RING_BASE` = 0x80000020, the same in every pass) is a
constant of the preamble and dead on this chip. The truncation of the
address of a descriptor set is not a bug of RADV: it writes what Linux
gives it, and on Linux the address is in the low bits. The page table of
the kext is not short of a level either: four levels of nine bits is what
Linux uses.

**What the kext still promises.** DEV_INFO publishes an upper half and
`rn_uapi.h` says that data buffers and shader code work in both halves.
Neither is true: the walk of the graphics hub reaches the low bits only.
Nothing uses the upper half once the bridge is fixed, so the promise costs
nothing for now; withdrawing it is the next checkpoint.

**The fix (0.0.124) is in the bridge.** `ac_drm_va_range_alloc` no longer
hands out an address of the upper half: every range goes into the lower
half, and the manager of the upper half is gone. The copy of the bridge in
the patch of Mesa and the standalone copy are in step.

**What is verified**: the page table of a VMID covers the low 36 bits and
Linux gives the user VM of this chip no more; the raw command buffer writes
the address of a descriptor set as one dword; the descriptors themselves
hold the addresses of the buffers of the draw; the upper half and the
range at 0x40000 are one page to the hub. **What is not verified**: that
the graphics queue runs the draw once the bridge hands out no address of
the upper half, and that the desktop is composed by the GPU. The fix is
not on the card: the driver has to be rebuilt.

**The next experiment** rebuilds `libvulkan_radeon.dylib` with the patch
of the bridge (Mesa 27.0.0-devel, git-bd830ce2ee; the sources are
reachable at gitlab.freedesktop.org now) and runs the sandbox of the
round: every range of the connection should be in the lower half, the
descriptors should be where the user data points, and the graphics queue
should not fault. The graphics queue of Navi 33 does not come back from a
fault (0.0.122), so the run needs a boot of its own.

### The high dword of the address, and the pointer the shader builds (0.0.125, 2026-11-17)

**The fix of 0.0.124 was one half of the work.** The bridge no longer
hands out an address of the upper half, but the device still answered the
query for the high dword of an address with 0xffff8000, the high dword of
the upper half the kext publishes. That value is what the shader uses.

**The shader builds the address of a buffer out of that value.** RADV
writes the address of a descriptor set into the user data as one dword,
the low word of the address (0.0.124), and the shader reads it as a 32-bit
pointer. ACO turns such a pointer into the 64-bit address of the load
with the constant `address32_hi`: `convert_pointer_to_64_bit` in
`src/amd/compiler/instruction_selection/aco_isel_helpers.cpp` makes a
64-bit vector out of the pointer and of `ctx->options->address32_hi`. The
constant comes from RADV (`compiler_info->hw.address32_hi` in
`radv_device.c`), which takes it from the driver (`ac_gpu_info.c`, the
query `address32_hi`).

So with 0xffff8000 the shader addressed the upper half whatever the
bridge did: the descriptor set at 0x41000 of the lower half was read at
0xffff8000_00041000, which is the page the walk of 0.0.124 cannot reach.
Moving the ranges down without changing that value would have left the
shader pointing at the half that does not work, and the aliasing of the
walk would have decided what it read.

**The fix (0.0.125) is in the bridge as well.** The bridge withdraws the
upper half from what it reports: `high_va_offset` and `high_va_max` of
DEV_INFO are set to zero right after the query, so the answer to
`address32_hi` is zero, and every address the shader builds from a
32-bit pointer is the address the bridge handed out. Linux answers zero
here as well: a user VM of the graphics hub of gfx11 is in the low bits,
and the checks of Mesa expect it (`ac_cmdbuf.h`: the high dword of an
address must be `address32_hi`).

**The driver was rebuilt for the first time on this machine.** Mesa
27.0.0-devel (git-bd830ce2ee) wants Python 3.10 or newer, glslang 12.2 or
newer for the shaders of the BVH, and the sources are at
gitlab.freedesktop.org. The result is `libvulkan_radeon.dylib` of 19.6 MB
in the bundle of the plug-in; the code in it is the code of the patch (the
copy in the patch and the standalone copy are in step).

**What is verified**: the shader builds the address of a 32-bit pointer
out of the constant that the driver answers; the driver answered
0xffff8000 and answers zero now; the driver is rebuilt with the patch of
the bridge and the bundle of the plug-in holds it. **What is not
verified**: that the graphics queue runs the draw, that the picture
appears and that the desktop is composed by the GPU. The graphics queue
of the round of 0.0.124 is faulted and does not come back without a boot,
so the run needs a boot of its own.

**The kext still publishes the upper half.** The bridge withdraws it from
the device it presents to Mesa, but DEV_INFO of the kext and `rn_uapi.h`
still promise the half that the walk cannot reach. That promise is
withdrawn in the kext itself in a later checkpoint.

### The addresses are in the lower half now, and the fault is somewhere else (0.0.126, 2026-11-17)

**The upper half is gone.** The run of the sandbox with the driver of
0.0.125 (Mesa 27.0.0-devel, git-bd830ce2ee, the patch of the bridge) has
31 ranges of the connection and every one of them is in the lower half.
The round of 0.0.124 had four of them in the upper half: the program of
the shader at 0xffff800000000000, the two descriptor sets at
0xffff800000040000 and 0xffff800000041000, and the table of the vertex
fetch at 0xffff800000200000 (2.8 MB). The table of the vertex fetch is
now at 0x600000, the two descriptor sets at 0x11000 and 0x12000, and the
program of the shader with them.

**The shader builds the address out of a zero.** The assembly of the
fragment shader (RADV_DEBUG=asm) copies the user data into a pair of
SGPRs and sets the second half of the pair to zero:
`s_mov_b32 %31778:s[2]` and `s_mov_b32 0`. The high dword of the
address is therefore zero, which is what the fix of 0.0.125 was for.

**The descriptors are right.** The descriptor set of the fragment shader
holds the addresses of the buffers of the plug-in: 0x180160, 0x180120
and 0x180000, which are the data of the vertex buffer at 352 and at 288
and at 0, the three offsets the plug-in logged. The draw is indexed, and
the packet `PKT3_DRAW_INDEX_2` (0x27) of the command stream names the
address of the index buffer (0x180220, high dword 0), the number of the
indexes past it (130800, the rest of the buffer in 16-bit indexes) and
the number of the indexes of the draw (6). The six indexes are in the
buffer where they should be: 0, 1, 2, 2, 3, 0.

**The fault is still there, and it is somewhere else.** The first hub
latches a fault of the graphics queue: status 0x101536, the address
0xa5061 in the low word. AMD names the two registers of the address
(`gc_11_0_3_sh_mask.h`): the low word is the page number of the
address and the high word the four bits above it, so the address of the
fault is 0xa5061000. The status says what the fault is: a mapping
error, a read, the client 10 (the data cache of the shader), the VMID
(the field is bits 20 to 23; 0.0.127 reads it as 1, this line read it
as 0).
The round of 0.0.124 had the status 0x101537 and the address
0x853c91000, whose bit 47 is set: the upper half. The new address is in
the lower half and the high word of the register is zero.

**The address is not in the address space of the connection and is not
in it either.** No range of the connection covers the page 0xa5061, and
no word of any range holds the value 0xa5061 or 0xa5061000. The
arithmetic fits a vertex attribute read with a wrong index: 0xa5061000
is 0x180000 plus 148421632 times 16, and the vertex shader reads its
attributes at the address of the buffer plus the index times the stride
(strides of 48, 12 and 16 in the assembly). But the index buffer and the
vertex buffer are both right, so what the fetch does with them is not
known yet.

**What is verified**: every range of the connection is in the lower half;
the shader builds the address of a 32-bit pointer with a high dword of
zero; the descriptors, the index buffer and the draw packet are right;
the fault is a read at 0xa5061000 and it is the same in two runs.
**What is not verified**: why the fetch reads that page, and that the
desktop is composed by the GPU. The plug-in encodes 44 draws and the
last pass fails; the picture stays empty.

**The next experiment** looks at the fetch itself: the state of the NGG
in the user data of the command stream (the words 0x002c0003,
0x00030006, 0x01bf0001 and 0x003ffffd), the vertex descriptor table the
vertex shader reads, and the way the index reaches the shader. The
comparison with the card that works (the 7800 XT) is the other way
round: the same plug-in, the same command stream, the same state.

### The fault of the first hub, read field by field, and the state of the command stream (0.0.127, 2026-11-17)

**The VMID of the fault is 1, not 0.** The status of the first hub is
0x101536, and the header of the card
(`gc_11_0_3_sh_mask.h`, `GCVM_L2_PROTECTION_FAULT_STATUS`) says what
the bits are: MORE_FAULTS is bit 0, WALKER_ERROR bits 1 to 3,
PERMISSION_FAULTS bits 4 to 7, MAPPING_ERROR bit 8, CID bits 9 to 17,
RW bit 18, ATOMIC bit 19, VMID bits 20 to 23, VF bit 24. Read that way
the status says: no further fault, a walk error of 3, permission
faults of 3, a mapping error, the client 10 (the data cache of the
shader), a read and not an atomic, the VMID 1, and no virtual
function. The round of 0.0.126 read the VMID as 0; the field is bits 20
to 23 and it says 1.

**VMID 1 is the user VMID with a page table of its own**, so the page
table of the graphics queue is in place and the fault is not "the
address is outside the space of the connection". The fault is a read of
a page that the page table of VMID 1 does not have.

**The command stream is the one of Mesa and it is right for this card.**
The bridge copies the command buffer into the address space of the
connection without touching it, so the bytes in
`/tmp/rn-s4/maps/va_26000.bin` are the bytes Mesa built. Decoded by
hand, the graphics part of the stream programs the registers of the
NGG stage exactly as Mesa's `radv_precompute_registers_pgm` picks them
for gfx11 (`AC_HW_NEXT_GEN_GEOMETRY_SHADER`): the program of the
vertex shader at the register 0x00c8, which is
`SPI_SHADER_PGM_LO_ES` (0xB320), with the value 0x108c; the resources
at 0x008a (`SPI_SHADER_PGM_RSRC1_GS`, 0xB228) and 0x008b
(`RSRC2_GS`, 0xB22C), at 0x0087 (`RSRC3_GS`, 0xB21C) and at 0x0081
(`RSRC4_GS`, 0xB204). The user data of the stage is at 0x008c to
0x008f (`SPI_SHADER_USER_DATA_GS_0` to 3, 0xB230 to 0xB23C): 0x12000
in the first draw and 0x12040 in the failing one, 0, 0x11000 and 0.
The descriptors in the set at 0x11000 are the ones of the plug-in, and
the index buffer of the failing draw is at 0x540220 in that run, inside
a range the bridge had mapped.

**The program of the shaders is there.** Mesa writes the address of a
program shifted right by 8 (`radeon_set_sh_reg(pgm_lo, va >> 8)`), so
the program of the vertex shader is at 0x108c00, the one of the fragment
shader at 0x108e00 and the one of the compute shader at 0x108f00. All
three are inside the range at 0x106000 (256 KB) that the bridge mapped
in that run. The program of the compute shader is in the same range and
the compute queue works.

**The fetch is the NGG one.** The program of the vertex shader is an
ESGS on this card (`ACO shader stage: SW (VS), HW
(NEXT_GEN_GEOMETRY_SHADER)`). It loads a descriptor with
`s_load_dwordx4` and reads with `buffer_load_dwordx4 ... idxen`: the
address of the read is the base of the descriptor plus the index times
the stride of the descriptor.

**Two things the address of the fault is not.** It is not an immediate
in the program: a byte scan of the 256 KB of the program holds no
0xa5061 and no 0xa5061000. And no descriptor of the two sets gives it
as the base plus the offset plus the index times the stride.

**The hub of the kext was compared with the kernel's.** The registers
of `rn_gfxhub_enable` are the ones of `gfxhub_v11_5_0.c` one by one,
and the page table of the user VMIDs sits where the kernel puts it:
the kext writes the base of the page table of VMID 1 at the register
`GCVM_CONTEXT1_PAGE_TABLE_BASE_ADDR_LO32` with no offset, which is
the same register as `GCVM_CONTEXT0_PAGE_TABLE_BASE_ADDR_LO32` with
the offset `ctx_addr_distance` that
`gfxhub_v11_5_0_setup_vm_pt_regs` uses for the same VMID. The hub is
therefore not the one that is obviously wrong.

**The tool now says what the address of a fault is.** The two registers
of the address hold the page number of the address, not the address.
The tool printed them as the address, so the fault at 0xa5061000 was
shown as 0x000a5061; it now prints the page number and the address it
stands for (commit `fc6d719`).

**What is verified**: the fault is a read by the data cache of the
shader under VMID 1 at the address 0xa5061000, a page that the page
table does not have; the command stream of Mesa programs the registers
of the NGG stage of gfx11 the way its own source says it does; the
program of every shader of the run is inside a mapped range; the user
data and the descriptors are right.
**What is not verified**: why the fetch reads that page, and that the
desktop is composed by the GPU. The picture stays empty.

**The next experiment** changes one thing: `RADV_DEBUG=nongg`, which
makes Mesa compile the vertex shader for the old path instead of the NGG
one, and the fetch in the program is then the one of the hardware and
not the one of the shader. If the picture comes out, the fault is in
the NGG path of this card; if the fault is the same, the fault is in
the graphics path in general. The graphics queue of the run before is
dead (there is no way to bring it back without a boot), so this needs
a boot of its own.

### The registers of the fault, the state of the round, and a switch that does nothing (0.0.128, 2026-11-17)

**The registers the fault was read from are the right ones for this
card.** The kext replaces the addresses of the GCMC and GCVM registers
of Navi 32 with the addresses of GC 11.0.0 (`nativeGcRegister` in
`RedNavi/gfx11.cpp`), because the card is GC 11.0.2 and Linux gives
Navi 33 the gfxhub of 3.0, whose header is `gc_11_0_0_offset.h`.
Every entry of that table agrees with that header:
`GCVM_L2_PROTECTION_FAULT_STATUS` 0x15c8, `ADDR_LO32` 0x15c9,
`ADDR_HI32` 0x15ca, `DEFAULT_ADDR_LO32` 0x15cb,
`DEFAULT_ADDR_HI32` 0x15cc, `GCVM_L2_CNTL` 0x15bc,
`GCVM_CONTEXT0_CNTL` 0x1688, `GCVM_CONTEXT0_PAGE_TABLE_BASE_ADDR`
0x16f3 and 0x16f4, the start and the end of the range 0x1713 and
0x1733. The fields of the status register are the same in the headers
of 11.0.0 and 11.0.3 (MORE_FAULTS bit 0, WALKER_ERROR bits 1 to 3,
PERMISSION_FAULTS bits 4 to 7, MAPPING_ERROR bit 8, CID bits 9 to 17,
RW bit 18, ATOMIC bit 19, VMID bits 20 to 23, VF bit 24), so the
reading of 0.0.127 stands. The header of 11.0.3, which the section
before used, has the fault registers four words higher (0x15cc for the
status); the header of the card is the one that counts.

**The client of the fault is the data cache of the shader.** The table
of the clients of the gfxhub of gfx11 (`gfxhub_v11_5_0.c` of the
kernel tree of the reference) names 9 "SQC (inst)" and 10 "SQC
(data)": the fault is a read of data by the shader, not a fetch of an
instruction.

**The address is in no range of the connection.** The two registers
hold the page number of the address (Linux prints `addr << 12`): the
page is 0xa5061 and the address 0xa5061000. The highest range of the
round ends at 0x8c0000, so nothing of the connection maps that page.
The range of the VMID covers it (0 to 2^48) and the page table of the
VMID covers the low 36 bits, and 0xa5061000 fits in 32 bits, so the
walk reaches a directory that has no entry for it: the walk error, the
mapping error and the permission fault of the status all say the same
thing.

**The two rounds are one observation and not two.** The round of rn-s3
(08:35) is the one that faulted; the round of rn-s4 (08:40) ran on a
queue that was already dead, so its empty picture and its empty ring
say nothing about the fault. The kext holds the first fault until it
is cleared (`rn_test fault` clears it), so both rounds show the same
values because it is one fault. Everything that was checked in the
round of rn-s4 was checked again in the round of rn-s3 and holds there
as well: the descriptors of the set at 0x11000, the vertex descriptors
(base 0x180160, stride 48, 5454 records), the programs of the shaders
inside the range at 0x106000.

**The dump of the ranges is the view of the CPU.** `dump_maps` in the
bridge writes the mapping of the buffer in the process (`b->cpu`),
not what the GPU reads. Every byte that was checked so far is
therefore the view of the CPU, and the view of the GPU was never
checked. That is where the fault may be.

**The ring of the attributes is the buffer of 2.75 MB at 0x600000.**
Mesa programs it in the preamble of the graphics queue
(`ac_emit_cp_gfx11_ge_rings` in `src/amd/common/ac_cmdbuf_cp.c`):
`SPI_ATTRIBUTE_RING_BASE` holds the address in units of 64 KB, so
the 96 of the command stream is the address 0x600000, and
`SPI_ATTRIBUTE_RING_SIZE` holds the size of the ring of one shader
engine (22 units of 64 KB, 1.375 MB; the card has two engines).
RADV asks for the buffer in VRAM with a fallback to GTT
(`RADEON_DOMAIN_VRAM`, `RADEON_FLAG_32BIT`,
`RADEON_FLAG_DISCARDABLE`), and the bridge gives host memory to a
buffer that asks for VRAM and GTT and that the CPU may map, so the
ring is in host memory. That is not the cause: the round with
everything in host memory (`RN_BRIDGE_NO_VRAM=1`) faulted the same
way.

**The number of records of the vertex descriptor is the one the
arithmetic gives.** The block the shader reaches through
`SPI_SHADER_USER_DATA_GS_0` (0x12040 in the round of rn-s4, 0x12000
in the round of rn-s3) holds the four words of the descriptor of the
vertex buffer: the address 0x180160, the stride 48, the number of
records 5454 and the format. The buffer holds 262112 bytes and the
attribute starts at 352, so (262112 - 352) / 48 + 1 = 5454.

**The switch that was going to be tried does nothing on this card.**
`RADV_DEBUG=nongg` cannot turn NGG off here:
`radv_physical_device.c` sets `use_ngg` to true for every gfx level
of 11 and more, whatever the switch says. The bisect between the NGG
path and the old vertex path cannot be made from the outside; it
would need a change in Mesa, and the path it would select is not the
one this card uses.

**The mitigation of the out of bounds access of the SMEM does not
apply.** Mesa pads a buffer with one page more when the card has the
bug of the out of bounds access of the SMEM
(`RADEON_FLAG_VM_PAD_1PAGE`), and neither of the two bugs that set
it is on this card (`has_smem_oob_access_bug` is for gfx7 and older,
`has_smem_partial_oob_access_bug` for gfx9). The shaders of the round
use no LDS at all (`SPI_SHADER_PGM_RSRC2_GS` and
`SPI_SHADER_PGM_RSRC2_PS` have LDS_SIZE 0). The page the bridge does
not map is not the cause.

**What is verified**: the fault is a read by the data cache of the
shader under VMID 1 at the address 0xa5061000, a page that no range
of the connection maps; the registers the fault was read from are the
ones of the card; the command stream programs the registers of the NGG
stage the way Mesa's own source says it does; the vertex descriptors,
the index buffer, the draw packet, the programs of the shaders and the
ring of the attributes are all right in the view of the CPU.
**What is not verified**: what the GPU reads, why the fetch reads that
page, and that the desktop is composed by the GPU. The picture stays
empty.

**The next experiment** changes the tool and not the driver: the
bridge dumps the ranges a second time after the command stream has
run (`RN_BRIDGE_DUMP_AFTER=1`), and names the buffer behind every
range. What the GPU wrote into the ring of the attributes in the draw
that faulted says whether the fetch ran at all: an empty ring means
the fetch never ran, a ring that holds the attributes means the fetch
was right and the shader went wild afterwards. The fault is read and
cleared before the round (`rn_test fault`), so the fault that is read
after the round is the one of that round and not one of an earlier
one. The graphics queue of the run before is dead (there is no way
to bring it back without a boot), so this needs a boot of its own.

### The reference is the gfxhub of gfx10, the virtual memory is the same as Linux's, and the queue of graphics is good (0.0.129, 2026-11-17)

**The file the comparison was made against is the wrong one.** Linux
gives Navi 32 the gfxhub of 3.0 and not the gfxhub of 11.5.0:
`gmc_v11_0_set_gfxhub_funcs` (`gmc_v11_0.c`) picks
`gfxhub_v3_0_funcs` for GC 11.0.0, 11.0.1, 11.0.2 and 11.0.4, and
`gfxhub_v11_5_0_funcs` only for GC 11.5.0 to 11.5.4, 11.5.6 and
11.7.0. The card is GC 11.0.2. The two files have the same table of
the clients of the hub (9 "SQC (inst)", 10 "SQC (data)", 11 "SQG"),
so the reading of the fault of 0.0.127 and of 0.0.128 stands, but the
comparison of the registers has to be made against `gfxhub_v3_0.c`.

**The virtual memory of this driver is the same as Linux's, item by
item.** Everything that decides how a page table is walked was read
from `gfxhub_v3_0.c`, `mmhub_v3_0_1.c` and `gmc_v11_0.c`, and the
driver agrees with all of it:

* `translate_further` is false on this card. Linux sets it for gfx9
  and for gfx12, and never for gfx11, so `gfxhub_v3_0_init_cache_regs`
  writes `GCVM_L2_CNTL3` with BANK_SELECT 9 and
  L2_CACHE_BIGK_FRAGMENT_SIZE 6, which is what the driver writes.
  With the flag false, Linux does not put the size of the block
  fragment into the directory of PDB1 and does not put the "translate
  further" bit into the page table of PDB0 (`gmc_v11_0_get_vm_pde`),
  and the driver puts neither.
* The size of the memory is `amdgpu_vm_adjust_size(adev, 256 * 1024,
  9, 3, 48)` for every GC 11.0.x, which gives three levels over the
  48 bits and a block size of 9. So PAGE_TABLE_DEPTH is 3 and
  PAGE_TABLE_BLOCK_SIZE is 0, which is what the driver programs.
* The range of a user VMID starts at 0 and ends at `max_pfn - 1`,
  which is 0xfffffffff: the start registers are 0 and the end
  registers are 0xffffffff and 0xf. The driver writes the same
  numbers (the start of the range 0, the end 2^48 - 1).
* The fault-enable defaults of a user VMID are RANGE, DUMMY_PAGE,
  PDE0, VALID, READ, WRITE and EXECUTE, and the retry bit is 0.
  Linux writes the same list (`gfxhub_v3_0_setup_vmid_config`), and
  the retry bit is 0 there too because `gmc_v11_0_early_init` sets
  `noretry_flags = AMDGPU_VM_NORETRY_FLAGS_TF`: a fetch of a texture
  is not retried.
* The format of a page table entry, as the comment of
  `gmc_v11_0.c` gives it: bit 0 valid, 1 system, 2 snooped, 4
  executable, 5 readable, 6 writeable, the address in bits 47 to 12.
  `rn_system_pte` and `rn_vram_pte` write exactly those bits.
* The format of a directory entry: the address of the next table in
  bits 47 to 6, the valid bit in bit 0. The driver writes the offset
  of the next table in VRAM with the valid bit, and the tables are
  4 KB apart, so the bits below 12 are zero.

The base of a local page is the offset in VRAM and not the address of
the memory controller, and that is right on this card:
`FB_OFFSET` is 0 here (the property `navi33-memory-preflight` has
`fb_offset_raw` 0), and the base of the frame buffer is
`FB_LOCATION_BASE` 0x8000, which is the MC address and not the
address of a page table entry.

**The page table is therefore not the cause of the fault.**

**The queue of graphics is good.** `rn_test gfx` submits a dispatch
to the graphics queue and waits for it. On the card of this round it
answered: the submit returned 0, the fence was reached, the result was
0x600dc0de as it should be, and the fault status of the queue was 0.
So the doorbell, the ring, the command processor and the execution of
a shader work on that queue, and the fault belongs to the graphics
pipeline of Mesa and not to the queue.

**The fault is the same when the buffers are in VRAM.** The round of
rn-s5 had everything in host memory (`RN_BRIDGE_NO_VRAM=1`). The
round of rn-s6 is the real configuration and faulted the same way:
the status of the first hub is 0x10153c, which is the client 10 (the
data cache of the shader), VMID 1, a read, WALKER_ERROR 6,
PERMISSION_FAULTS 3, MAPPING_ERROR 1, and the page of the address is
0, so the address is 0. The second hub has the status 0x933 and the
address 0x5010 under VMID 1 (it was VMID 0 in the round before).
The ring of the attributes (the buffer of 2.75 MB, bo 26) was in the
device local VRAM this time and in host memory before, and the fault
did not change: the ring is not the cause either.

**The kext sees the fault and fails the wait.** The bridge reports
`RN_UC_SYNCOBJ_WAIT` (selector 13) returning kIOReturnError, and the
program says "render pass failed (3)" after 8.4 s. The picture stays
empty.

**What the command stream of the round reads is inside the mapped
ranges.** The five packets of DMA_DATA of the last main IB (the
clears) read and write 0x106000, 0x106300, 0x108000, 0x108200 and
0x108300, all of them inside the range of bo 7 (0x106000, 256 KB).
The vertex buffer is set at 0x180220, inside bo 8 (0x180000). The set
of descriptors at 0x11000 holds the address 0x180120 with the size
0x3fee0 (the vertex buffer at the offset 288), the address 0x180000
with the size 0x40000 (the fragment buffer at the offset 0), and a
third descriptor whose address is 0x4c00, which is in no range of the
connection. The user data of the graphics stage is 0x12000 (the vertex
descriptors) and 0x11000 (the buffer descriptors); the user data of
the fragment stage is 0.

**What is verified**: that the page table, the ranges and the
registers of the hub are the ones Linux writes for this card; that the
queue of graphics runs a dispatch and a shader on it; that the fault
of the graphics pipeline is a read of data by the shader under VMID 1
at the address 0, in VRAM and in host memory alike.
**What is not verified**: what the shader reads at the address 0. The
descriptor with the address 0x4c00 is in no range of the connection,
and the user data of the fragment stage is 0; which of the two the
shader reached is not known. Nothing says yet that the fault is in the
driver and not in Mesa, and the picture stays empty.

**The next experiment takes the command stream out of Mesa.** The
tool can already replay a submission from the dump of the bridge:
`rn_test replay DIR VA:DWORDS ...` maps every `va_<hex>.bin` of the
directory at its address and submits the command buffers in the order
given. The round of rn-s5 is the one to use for it: every buffer of
that round is in host memory, so every one of them is in the dump. A
replay that does not fault leaves the queue alive, so the stream can
be taken apart packet by packet in one boot, and a replay that faults
gives the same registers as the round without Metal, without the
translator and without Mesa. The data of a round belongs in
`/Users/Shared`, not in `/tmp`: a boot empties `/tmp`, and the
round of rn-s5 is gone for that reason.

### The fault of the graphics queue is a descriptor set that is never bound (0.0.130, 2026-11-17)

**The round of rn-s7 faulted the graphics queue the same way, and
nothing of it was in VRAM.** The status of the first hub was 0x10153c
again (the client 10, the data cache of the shader, VMID 1, a read,
the page of the address 0), the second hub had 0x933 at 0x5010 under
VMID 1, and the wait of the fence failed after 8 s. The queue did not
come back from an explicit reset either (`rn_test reset gfx` returns 0
and the queue still does not run), so a fault of this kind costs a
boot. Every buffer of that round is in the dump, because the round
ran with all of them in host memory.

**What the shader reads at the address 0 is known now.** The SPIR-V
of the fragment stage of that round was taken out of the cache of the
translations (the files of the cache are our own container, "RNC1",
with the module behind the header) and read:

    %247 = OpVariable %_ptr_UniformConstant__runtimearr_230 UniformConstant
    %267 = OpAccessChain %_ptr_StorageBuffer_uint %242 %uint_0 %uint_67 %uint_0
    %268 = OpLoad %uint %267
    %269 = OpBitwiseAnd %uint %268 %uint_131071
    %270 = OpAccessChain %_ptr_UniformConstant_230 %247 %269
    %271 = OpLoad %230 %270

The variable %247 is an array of descriptors: %230 is an `OpTypeImage`
(float, 2D) and the array is a runtime array of it. The shader reads a
number out of a buffer (the element 67), keeps the lower 17 bits of it
and uses it as the index of that array. That array is the *bindless
heap* of the translator, a table of 131072 textures that the shader
can index at run time, and the load of %271 is the read of the address
0.

**The heap is in the set 2, and the set 2 is never bound.** The
translator says so itself: `reflect/mod.rs` has
`RESOURCE_DESCRIPTOR_SET` 0, `BINDLESS_HEAP_SET` 2 and
`INPUT_ATTACHMENT_SET` 3, and `passes/stage_input/mod.rs` builds
the array with `bindless_heap_var`, which decorates it with the set 2
and the binding 0 (the samplers of the heap get the binding 1 of the
same set). The plug-in builds a pipeline layout with four sets: set 0
for the resources of the vertex stage, set 1 for the resources of the
fragment stage, set 2 empty and set 3 for the colour inputs. It binds
the sets 0 and 1, and the set 3 when the pipeline has colour inputs
(`rn_vk.c`, `rn_vk_render_pass`). The set 2 is never bound, and
nothing in the plug-in can fill it.

**The register of the round says the same.** The user data of the
stage of graphics is at `SPI_SHADER_USER_DATA_GS_0` to 3 (0xB230 to
0xB23C): 0x12000 (the vertex descriptors), 0, 0x11000 (the descriptors
of the fragment stage) and 0. The fourth one is the pointer of the set
2, and it is 0 because the set was never bound. RADV writes the
pointer of a set into the shader only when the set is bound
(`radv_emit_descriptors_per_stage` in `radv_cmd_buffer.c` keeps the
mask of the sets that are dirty and valid), and the shader then reads
its descriptor at the pointer of the set plus the offset of the
binding (`load_desc_ptr` and `visit_vulkan_resource_index` in
`radv_nir_lower_descriptors.c`). Here that is 0 plus 0, which is the
address 0 of the fault.

**The reading of the descriptor with the address 0x4c00 of 0.0.129 was
wrong.** The base of an image descriptor is the address of the texture
shifted right by 8 (`ac_set_mutable_tex_desc_fields`), so 0x4c00 is
the texture at 0x4c0000, and that address is in a range of the
connection (the file `va_4c0000.bin` of the dump of the round). The
descriptor is one of a 1 x 1 image: the format is 42, the width and
the height are 0, so it is the texture of zeros that the translator
adds where a texture is absent in that variant. The slots that are
zero around it are the part of the pool of the descriptor sets that
the set of the round does not use.

**What is verified**: that the fault of the graphics queue is a read of
a descriptor by the shader at the address 0; that the descriptor is
the one of the bindless heap of the translator, in the set 2; that the
plug-in binds no set 2 and that the pointer of the set 2 in the
register of the stage is 0; that the descriptors of the fragment stage
that the plug-in writes are right (the buffer at 0x180120 with the
size 0x3fee0, the buffer at 0x180000 with the size 0x40000 and the
texture of zeros at 0x4c0000, which is in a range of the connection).
**What is not verified**: that the picture comes out when the heap is
there. The heap is a table of 131072 descriptors that the shader
indexes with a number it reads out of a buffer, and who fills that
buffer, and with which numbers, is not known: the translator expects
the plug-in to reserve the slots of the heap for the resources it
binds (`typed_dummy_slots` in `passes/mod.rs`), and the plug-in
has no such table.

**The plug-in refuses a module that reads a set it does not bind.** The
sets a module uses are read out of its SPIR-V (`rn_air_spirv_sets` in
`rn_air.c`) and the pipeline is refused when one of them is not
bound, so the draw is skipped instead of taking the queue of the card
down. The colour inputs stay allowed, because a draw that reads them
is refused already. The sets of the modules of the round of rn-s7:
the vertex modules read the set 0, the fragment modules read the set 1,
and three of the six fragment modules read the set 2 as well (the
largest one reads the set 3 as well).

**The next experiment** is the heap itself: what the translator
expects of the plug-in (`bindless_heap_var`, the dummy slots, the
`BINDLESS_HEAP_SLOTS` of 131072), what the compositor writes into
the buffer the shader reads the number from, and whether a table of a
handful of slots is enough for the numbers the compositor uses. A
table of 131072 descriptors is more than Vulkan allows in one binding
(`maxDescriptorSetSampledImages` is 4096 on this driver), so the heap
cannot be a plain array of descriptors and the translator may have to
lower it differently for this driver.


### The heap is not needed: the translator has a switch for it (0.0.131, 2026-11-17)

**The translator gives every texture its own descriptor when it is told
not to use the heap.** The switch is read from the environment:
`NVMTL_NO_BINDLESS_ALL` (`bindless_all_on` in
`src/passes/resources/buffer_addresses.rs`). With the heap off, the
texture of a fragment function becomes a plain descriptor in the set
of its stage (`ParamBinding::Image` in
`src/passes/stage_input/mod.rs`, the binding of the texture is the
number of the texture in the band of the textures, 32 and up), which is
exactly what the plug-in binds. With the heap on, the same texture
becomes an element of the heap of the set 2, and the shader reads the
slot out of the table of the translator.

**The slot of the heap is the number of the texture.** The slot comes
from `metal_texture_index` (`stage_input/mod.rs`), the same number
the plug-in uses to bind the texture, and the table of the translator
holds it at the element `TEXTURE_INDEX_BASE + slot`, that is 64 and
up (`buffer_addresses.rs`, `TEXTURE_INDEX_BASE`). The tables of the
modules of the round of rn-s7 read the elements 67 to 78, that is the
slots 3 to 14, and the textures of the fragment stage of that round
are the textures 3 to 14. The two ways of giving a texture to the
shader are the same textures, and the ordinary one is the one the
plug-in can do.

**What was measured.** The switch was set in the environment of the
sandbox and the round was run with it (the round of rn-s11, then rn-s12
with the switch made by the plug-in itself, then rn-s13 with the change
of the draws below):

* The sixteen modules of the round read the set 0 (the vertex stages),
  the set 1 (the fragment stages) and the set 3 (the colour inputs of
  one fragment module), and none of them reads the set 2.
* Every pipeline of the round was built, and no pipeline was refused.
* The status of the first hub stayed 0, the queue of graphics ran
  every buffer of the round and the fence of every one of them came
  back.
* The picture came out: the scene of the compositor (the white square,
  the orange square with the blue square in it, the red rounded
  rectangle and the green and yellow gradient) is in the file
  `out.png` of the round of rn-s13, in the right colours and in the
  right places.

**The switch is in the key of the cache.** The modules of the old
cache (with the heap in them) are not the modules of this mode, so the
key of the cache has the switch in it and the old entries are not
used. The cache of the round of rn-s12 holds the modules of the new
mode, and they are the ones the window server will find.

**The check of what a module reads is on the (set, binding) pairs
now.** `rn_air_spirv_descriptors` in `rn_air.c` reads the
descriptors of a module out of its SPIR-V: the set, the binding and
how many descriptors are at that binding. The pipeline is refused when
the plug-in binds no descriptor at that (set, binding), and when the
module reads more than one descriptor at a binding (the plug-in binds
one descriptor per binding, and an array of textures at one binding is
such a case). The table of the translator is such a case as well: the
plug-in does not bind it, so a module that reads it is refused.

**A draw that cannot be run does not take the whole frame with it.**
One draw of the compositor reads the colour attachment of its own pass
(Metal's framebuffer fetch, which the plug-in cannot do: in Vulkan
that is an input attachment of the same attachment, and the pass would
depend on itself), and that draw made the whole command buffer fail,
so the frame was lost. The draw is now skipped and the rest of the
pass is run, which is what the message of the plug-in said it did.

**What is not verified**: that the window server draws the desktop with
this plug-in (it is not installed yet); that the draw that reads the
colour attachment of its own pass can be done at all; that the fault
of the second hub (0x933 at 0x5010 under VMID 1, the read of the
console of the display) is gone (it is still there, and it has nothing
to do with the heap: it was there in the rounds that had no fault of
the first hub); and that the plug-in can hold as many textures as it
says it can (it holds sixteen per stage and reports 128).

## Display detection and mode changes on the RX 7600

With `rednavi_navi33_fb=1`, the probe surveys the primary scanout during
bring-up. `rednavi_navi33_dcn_state=<ms>` can still set an explicit delay.
The scanout's DCN registers provide the active size, pixel totals, sync
timing and pitch. The frame counter provides the frame period and the
fractional refresh rate. The active DIG route identifies the GPU's
transport as HDMI, DisplayPort, DVI or Other. This describes the signal
at the GPU. The active input selected on a monitor behind an adapter or
switch may be different. Detection runs at bring-up and tracks timing
after driver-initiated mode changes. Connect the display before boot so the
firmware can establish the initial scanout and link.

The display of this card is lit by the firmware of the machine (GOP), not by
this driver, and the display firmware (DMCUB) that the GOP started keeps
running. A live mode change therefore does not reprogram the pipe from
scratch. It starts from the registers as the GOP left them
(`PipeBaseline`) and rescales the delivery registers of the pipe
(`computeModeRegs` in `RedNavi/navi33_modeset.h`). HDMI and DVI use
DMCUB for the PHY PLL (`SET_PIXEL_CLOCK`) and the transmitter
(`DIG1_TRANSMITTER_CONTROL`).

Live refresh changes on HDMI, DVI and DisplayPort SST require
`rednavi_navi33_modeset=1` and a verified scanout timing. RedNaviFB
supplies the native mode timings and mode flags to macOS without the
timing and mode-flag bits in `rednavi_fb_exp`. When EDID and link checks
admit multiple rates for a resolution, select the display and refresh
rate in **System Settings → Displays**.

### DisplayPort SST

The DP path keeps the firmware-trained 8b/10b link and the boot
resolution. It resolves the AUX engine from the active HPD route,
checks the negotiated lane count and rate against DPCD and the source,
and reads the monitor's EDID through I²C-over-AUX. The mode list includes
alternate EDID refresh rates that fit the trained link, current DISPCLK
and scanout. It requires a running DPREFCLK DTO and an uncompressed RGB
stream at one pixel per cycle. MST, DSC, UHBR and link retraining are
outside this implementation.

On a mode change the probe blanks the DP video stream at vblank, stops
the OTG, updates the DTO phase, OTG and HUBP timing, MSA and the initial
M/N ratio, then restarts the OTG and stream. It checks the stream active
bit, the sink's lane status, underflow and the measured timing before
committing. A failed request tries to restore the previous mode. Inspect
`navi33-modeset-last` for the request and `navi33-modeset-restore` for its
restore. `navi33-dp-boot` records the boot DTO and stream registers.

On the RX 7600, use a direct DP cable and boot the updated probe and
framebuffer with `rednavi_navi33_modeset=1`. Check `navi33-modeset` for
`link_type=1`, `ready=1` and more than one mode. Run `rn_display_rate`
before switching and after selecting another rate in Displays. Verify
that both CoreGraphics and the measured scanout change while the active
resolution stays the same, then select the original rate and verify the
round trip. The DP path is host-tested and awaits this hardware check.

The stream programming follows [AMD's DCN 3.2 stream encoder in Linux](https://github.com/torvalds/linux/blob/master/drivers/gpu/drm/amd/display/dc/dio/dcn32/dcn32_dio_stream_encoder.c).

### HDMI and DVI

At bring-up the driver first detects the active route. With modesetting
enabled it then prepares the HDMI/DVI path in `navi33PrepareModeset`.

* finds the lit link encoder routed to OTG0 through a single stream
  encoder and decodes its transport, PHY, HPD selector and DIG mode;
* captures the registers of pipe 0 as the baseline: the OTG and VTG
  controls, the HUBPREQ delivery registers and `DENTIST_DISPCLK_CNTL` (the
  DISPCLK the pipe runs at, which bounds the pixel clocks a mode may
  have);
* attaches to the DMCUB the GOP started (`navi33-dmub`): the inbox1
  registers of segment 2 name the mailbox in VRAM, `resolveInbox` turns
  them into an offset, and the slot before the write pointer must still
  hold a command the firmware consumed — the proof it is the live mailbox;
* finds the DDC line of the connector from the I2C registers the GOP left
  (`pickDdcLine`) and reads the EDID through the I2C engine of the display
  (`i2cReadBlock`, one transaction per 128-byte block with one retry);
* publishes the EDID (`edid`) and builds `navi33ModeTimings` and
  `navi33FbModes`. Entry 0 is the mode on the wire. The driver adds EDID
  modes that fit the link, the DISPCLK with 1.75% headroom, and the scanout
  slots. CTA video blocks can describe ultrawide 2560×1080 and DCI 4K
  4096×2160 timings, including extended VICs 218 and 219.

HDMI Forum VSDB and SCDB both supply TMDS, SCDC and FRL capabilities.
TMDS is capped at 340 MHz by default for sinks without usable SCDC and
can reach 600 MHz when the sink advertises the bandwidth and SCDC.
`rednavi_navi33_hdmi_frl=1` opts into HDMI 2.1 FRL. FRL requires a
successful training pass and an acknowledged `FRL_START`. An FRL failure
can fall back to TMDS when the requested timing fits. A required SCDC
configuration failure reports `failed_step=16` before enabling the
transmitter for the requested mode. A user-initiated mode change then
tries the previous timing and preserves its TMDS or FRL choice.

`RedNaviFB` then lists those modes and `setDisplayMode` calls the platform
function `rednavi-set-mode` with the index of the entry; `navi33SetModeLive`
programs the mode under `modeLock`: settle a pending flip, blank the plane,
OTG off, transmitter off through the DMCUB, `SET_PIXEL_CLOCK`, the OTG
timing, the HUBPREQ/DSCL delivery registers (the surface address and the
viewport/pitch only when the size changes), OTG on, the DIG FIFO reset,
transmitter on, unblank — then it checks for OPTC underflow, a FIFO error,
a frame counter that moves, and measures the timing again and compares it
with what was asked. On failure the previous mode is programmed back; when
even that fails the guard stays armed and the phase stays invalid. Every
step writes a `trace()` breadcrumb and the outcome lands in
`navi33-modeset-last` (`ok`, `failed_step`, the HUBP and OTG registers
after, the OPTC global control, the FIFO, the underflow and frame flags,
the measured pixel clock and refresh).

Properties: `navi33-modeset` (asked, ready, reason, the decoded link —
type, DIG, HPD, DDC line, DIG mode — the TMDS and DISPCLK limits, the EDID
size, the mode count and the current index), `navi33-dmub` (the
`DmubAttach` result and the registers the resolution read), and
`navi33-modeset-last` (the last switch attempt).

The NVRAM guard `rednavi-modeset-guard` in `/options` is the same
mechanism `trace()` uses. A stage writes `armed-edid`, `armed-dp-aux` or
`armed-switch` before it touches the hardware and `idle` after. A boot that finds a value
starting with `armed` skips mode-change preparation (`reason` 6,
`Guard`). The read-only route and timing survey still runs. The
operator clears it with `sudo nvram -d rednavi-modeset-guard`.

`navi33-display` in IORegistry records the active transport, last
verified timing, mode count, active mode index and modeset reason.
The display-rate tool compares measured timing with the refresh rates
available in macOS.

```sh
make build/Release/rn_display_rate
build/Release/rn_display_rate
build/Release/rn_display_rate --settings
```

On 2026-11-29 the RX 7600 booted macOS Sequoia 15.8.2 (24H232) with
Navi33P4 0.0.122 and RedNaviFB 0.0.6. The probe detected HDMI to an
ASUS VA27EHF, read 256 bytes of EDID and published 27 modes. Displays
offered 50, 60, 75 and 100 Hz at 1920×1080. Selecting 100 Hz and then
75 Hz succeeded in both directions with no reported underflow.
CoreGraphics reported each requested rate. The scanout measured
100.045 Hz and 74.971 Hz respectively, and the display link matched
each rate. The trial ended at 75 Hz. DVI, resolution changes and
failure recovery still await hardware verification.

## What checkpoint 5 does, in order

The order is the one the project's own policy demands
(`RedNavi/navi33_gc_queue_bringup.h`): the RLC must have booted, then the
GFXHUB, then the RS64 entry points, then the GC constants, then the MES,
then owned queue memory, then the doorbell, then a GPU-produced fence.

* The GFXHUB and the MMHUB get the GART aperture and the VMID 0 page table.
  The page table is **not** cleared: the PSP runtime ring and the PMFW
  staging pages are still mapped and still owned.
* The queue memory is one retained host allocation. Its real DMA pages come
  from an `IODMACommand` and are mapped into the GART pages above the PSP
  staging pages (512 and up), then read back and compared with the PTEs the
  driver wrote. The backing is never given back: the GPU may still hold a
  translation for it.
* The doorbell is the BAR2 mapping. Without it the queue would never be woken.
* `rednavi_navi33_native_mes_step=N` (0..5) chooses how far the MES goes:
  0 only the GC, 1..4 the existing MES checkpoints, 5 the dispatch. The
  default is 0, so `rnsmu=5` stops after the GC unless the boot argument says
  otherwise.
* `rnsmu=5` has to be inside the range the probe accepts, otherwise the whole
  native path stays off and the ladder silently stops at checkpoint 4. The
  range is 1..5.

## Properties to read after a boot

    ioreg -rn RedNaviProbe -l -x

* `navi33-native-smu-version`: the SMU handshake and its blocker.
* `navi33-native-rlc`: the thirteen firmware replies, the autoload reply,
  the `DisallowGfxOff` reply, `cp_stat` and `rlc_bootload_status`.
  `blocker`: 0 ready, 1 not requested, 2 ownership, 3 SMU handshake,
  4 firmware metadata, 5 prefix, 6 staging, 7 GC register addresses,
  8 image command, 9 autoload compiled out, 10 autoload command,
  11 DisallowGfxOff command, 12 RLC not boot complete.
* `navi33-native-smu-setup`: the reply of every step of the Linux
  `smu_smc_hw_setup` sequence and the `BOOTLOAD_STATUS` trail of the wait.
* `navi33-native-compute`: the checkpoint 5 result, the policy blocker and
  the fence, the output word and the fault registers. `gfxhub_ack_ok` and
  `gfxhub_tlb_invalidated` say what the GFXHUB invalidation did.
  `rs64_pfp_lo`, `rs64_pfp_hi`, `rs64_me_lo`, `rs64_me_hi`,
  `rs64_mec_lo` and `rs64_mec_hi` are the RS64 entry points as they were
  read back from the card before the driver wrote them,
  `rs64_previously_programmed` says whether the card already held a value
  that is not the reset default, `rs64_programmed` says that the driver
  wrote them, `rs64_write_ok` that the read back after the write is the
  value that was written, and `cp_stat_after`, `cp_stat_final` and
  `cp_busy_polls` are the command processor after the GC constants were
  written and after the 50 ms watch.
* `navi33-native-gfxhub-flush`: every step of the GFXHUB invalidation
  request (semaphore, request written and read back, acknowledge before and
  after, the command processor before and after, programmed address window,
  the GFXHUB registers that were written), the halt of the command processor
  and the second request that follows it, and the MMHUB invalidation of the
  same page table for comparison. `gfxhub_flush_mode` says whether the per
  VMID request (1) or the global invalidation (0) ran, and
  `gfxhub_l2cntl2_cleared` says whether the hardware cleared the invalidation
  bits of `GCVM_L2_CNTL2`.
* `navi33-native-gfxhub-trail`: the command processor, the acknowledge and
  the semaphore of the GFXHUB invalidation, sampled every 100 ms while the
  request waited.
* `navi33-native-mes`: the MES bring-up. `mes_p0_pc` and `mes_p1_pc`
  are the program counters of the two MES pipes, `mes_p0_pc10` and
  `mes_p1_pc10` the same counters ten milliseconds later, and
  `mes_fw_ver0` and `mes_fw_ver1` the version each pipe reports, which
  is the version of the image that actually runs. `mes_init0` to
  `mes_init9` are the registers the card held before the MES was
  touched. `mes_kiq_rptr` is the read pointer of the KIQ ring and
  `mes_p0_pc_after` and `mes_p1_pc_after` the program counters of both
  pipes after the KIQ queue was registered. `mes_log0` to `mes_log15` are
  the first words of the MES event log ring, the place the firmware writes
  down what it did.
* `navi33-native-doorbell`: the doorbell steering registers as they were
  before and after the driver wrote them: the aperture enable
  (`aper_en_before`, `aper_en_after`) and the two S2A entries
  (`s2a0_before`, `s2a0_after`, `s2a3_before`, `s2a3_after`), plus the
  length of the doorbell BAR in kilobytes.
* `navi33-native-user-buffer`: the buffer the GPU computed into and what it
  left there. `gpu_va_lo` and `gpu_va_hi` are its address in the GART
  window, `page` its page in that window, `bytes` its size, `mapped` says
  whether the page is mapped and `value` is the dword the GPU wrote
  (`verified` repeats the verdict of the dispatch). A program maps the same
  buffer with the memory type `RN_UC_MEMORY_COMPUTE_OUT`.
* `navi33-gfx-queue`: the graphics queue of checkpoint 0.0.80. `block` is
  the offset of the queue's block in the workspace, `step` the step the
  sequence reached (1 the doorbell range, 2 the MQD, 3 the ADD_QUEUE frame,
  4 the queue is active, 5 the scratch register, 6 the write to memory,
  7 the fence), `add_status` the answer of the scheduler and `add_ok`
  whether it answered at all, `hqd_active_before` and `hqd_active` the
  state of the hardware queue before and after the map, `hqd_cntl`,
  `hqd_base`, `mqd_base` and `doorbell_ctl` the registers of that queue,
  `scratch`, `write_data` and `fence` the three self tests,
  `csb_dwords` the number of dwords of the clear state, `cp_stat`,
  `me_cntl` and the fault registers. `ok` is 1 when the sequence reached
  step 7.
* `navi33-gfx-queue-progress`: the step that is about to run, published
  before it runs. A boot that stops inside the stage says where it stopped.
* `navi33-gart-pool`: the pages of the GART window of the card
  (checkpoint 0.0.97): `total_pages`, `free_pages` and `used_pages`. The
  pages of a buffer that is freed go back to the pool, so the window is used
  over and over.
* `navi33-vm`: the user VM of the connections (checkpoint 0.0.88). `enabled`
  says whether the boot argument `rednavi_navi33_vm=1` was set, `ready`
  whether the pool of the table pages and the contexts of the VMIDs are
  there, `pool` the base of the pool in VRAM, `visible` the window the
  CPU reaches, `vmid_used` the bit mask of the lease of the VMIDs,
  `vmid` the VMID the last connection took, `root` the root of its tree,
  `ack_ok` whether the firmware acknowledged the invalidation of that
  tree, and `mapped` the pages the connection of that VMID has mapped now:
  the page of its fence is in it, and the count comes down again when a
  mapping is unmapped and when the connection gives its VMID back
  (checkpoint 0.0.101). `fail` says why
  the last connection did not get a VMID (1 the ladder, the pool or the
  native path is not there, 2 the pool of the VMID is empty, 3 the firmware
  did not acknowledge the invalidation of the tree) and `native_ready`
  whether the native path of the card is up. The property is published when
  the tree of the VMID is complete and again whenever a mapping is made,
  taken back or unmapped. `map_rollbacks` and `map_rollback_pages` say how many
  mappings failed and were taken back and how many pages were involved
  (checkpoint 0.0.98). `map_rollback_tables` and `map_rollback_tables_held`
  say how many table pages went back to the pool with a mapping that failed
  and how many stayed because the firmware did not acknowledge the
  invalidation of the VMID (checkpoint 0.0.100). The ledger
  publishes the range the pool is in: `navi33-vram-reservation-ledger` has
  `vm_trees_offset` and `vm_enabled` next to the fields it had before, and
  `reserved_offset` and `reserved_bytes` for the whole range the ledger
  owns (the pool of the table pages of the user VMIDs, the two probe pages
  and the page table of the GART).

* `vram-bo`: why the buffers of VRAM are refused (checkpoint 0.0.99):
  `ok` the buffers of VRAM that were made, `fail_total` the ones that were
  refused, `last_reason` why the last one was refused, `last_size` how big
  that request was (in bytes), `last_largest_mib` the largest run of free
  pages of the pool at that moment and `last_free_mib` the free pages of
  the pool. Every reason has its own counter: `fail_not_live`,
  `fail_no_slot`, `fail_bad_size`, `fail_no_aperture`, `fail_pool_full`,
  `fail_vis_pool_full`, `fail_no_descriptor` and `fail_no_mapping`. The
  property is written when a request is refused, every 64th buffer that was
  made, and when the native path comes up.
* `navi33-scan-takeover`: the scan source of the card (checkpoint 0.0.106).
  `known` says that the survey of the boot found the address of the system
  in the address the hardware has in use, which is what allows the driver to
  write that register at all. `earliest_low` and `earliest_high` are that
  address, `saved_low` and `saved_high` the address of the surface of the
  system (the one the display goes back to), and `inuse_low` and
  `inuse_high` the address the hardware has in use now. `own_count` is the
  number of surfaces the driver keeps of its own, `own1_low`, `own1_high`,
  `own2_low` and `own2_high` their offsets in VRAM, and `own_bytes` their
  size. `requests`, `takes` and `gives` count the requests, the takeovers
  and the give-backs, and `held` says that the display is on one of the
  surfaces of the driver right now. `status` is what the last request did:
  0 the display scans the surface that was asked for, 1 the flip was still
  pending, 2 the driver refused, 3 the hardware did not take the address and
  the surface of the system was given back, 4 the display was given back to
  the system.
* `navi33-modeset`: the live mode change of the card (opt-in,
  `rednavi_navi33_modeset=1`). `asked` whether the boot
  argument was set, `ready` whether the link and the monitor could be
  read, `reason` why not when they could not (0 ok, 1 not asked, 2 no
  link, 3 unsupported DP route, 4 the timing disagrees, 5 no DMCUB mailbox, 6 the
  NVRAM guard is armed, 7 no DDC line, 8 no EDID, 9 unsupported route,
  10 the previous mode could not be restored, 11 no unique DP AUX route,
  12 no supported trained DP link, 13 unsupported boot DP clock or stream), `link_type`, `dig`,
  `hpd`, `ddc_line`, `dig_mode`, `max_tmds_khz`, `dispclk_khz`,
  `edid_bytes`, `modes`, `current` and the DP AUX, rate code, lane count
  and bits per pixel.
* `navi33-dmub`: the attach to the DMCUB the GOP started — `result` the
  `DmubAttach` code (0 ok, 1 dead registers, 2 not enabled, 3 mailbox not
  ready, 4 bad ring, 5 busy, 6 no window, 7 outside VRAM, 8 no command
  history), then `cntl`, `scratch0`, the inbox base, size, write and read
  pointers, the region-4 window registers and the resolved mailbox offset.
* `navi33-modeset-last`: the last mode-change attempt — `ok`,
  `failed_step`, `hubp_before` and `hubp_after`, `otg_control`,
  `optc_global`, `fifo`, `underflow`, `frames_advancing`, the measured
  `measured_pclk_khz` and `measured_refresh`, and the `width`, `height`
  and `pclk_khz` that were asked for. DP-specific failed steps are 13
  (blank the stream), 14 (resume the stream or reset DIG FIFO) and 15
  (the sink's trained link did not survive).

`AUTOLOAD_RLC` starts hardware. It is compiled out unless the build is made
with `NAVI33_RLC_AUTOLOAD_UNSAFE=1`, and the Makefile does not track
compiler flag changes: a clean rebuild is mandatory.

## Not verified on hardware

Checkpoint 0.0.131 — the heap of the translator — ran in the
sandbox (2026-11-17, the rounds of rn-s11 to rn-s13, on the card of the
boot at 11:41): the translator has a switch (`NVMTL_NO_BINDLESS_ALL`)
that leaves every texture its own descriptor in the set of its stage
instead of putting it in the heap of the set 2, and with it the sixteen
modules of the round read the sets 0, 1 and 3 and none of them reads
the set 2. Every pipeline of the round was built, the status of the
first hub stayed 0, the queue of graphics ran every buffer and every
fence came back, and the picture of the scene of the compositor came
out in the right colours (`out.png` of the round of rn-s13). The
switch is made by the plug-in itself and it is in the key of the cache,
so the modules of the old cache are not used. A draw that cannot be run
(the one that reads the colour attachment of its own pass) is now
skipped and the rest of the pass is run; before, it took the whole
command buffer with it. What is still read from the sources rather than
measured: the framebuffer fetch itself, which the plug-in cannot do
yet; that the window server draws the desktop with this plug-in (it is
not installed); and the fault of the second hub (0x933 at 0x5010 under
VMID 1), which was there in the rounds with no fault of the first hub
and is therefore not the heap.

Checkpoint 0.0.130 — the fault of the graphics queue of the pipeline of
Mesa — was read on the card (2026-11-17, the round of rn-s7 after the boot
at 11:13): the fault is a read by the data cache of the shader under VMID 1
at the address 0, and what the shader reads there is the descriptor of the
bindless heap of the translator, which lives in the descriptor set 2. The
plug-in binds the sets 0, 1 and 3, so the pointer of the set 2 in the
register of the stage stays 0 and the shader reads its descriptor at the
address 0. The page table of that VMID is the one Linux writes for this
card item by item (three levels over the 48 bits, the same start and end of
the range, the same bits of the page table entries and of the
directories, no "translate further"), the queue of graphics runs a dispatch
and a shader on it with no fault at all, and the descriptors of the
fragment stage that the plug-in writes are right (the buffer at 0x180120
with the size 0x3fee0, the buffer at 0x180000 with the size 0x40000 and the
texture of zeros at 0x4c0000, which is in a range of the connection; the
reading of 0.0.129, that the descriptor with the address 0x4c00 was in no
range, was wrong: the base of an image descriptor is the address shifted
right by 8). The queue of graphics does not come back from that fault, not
even from an explicit reset, so a run that draws such a shader costs a
boot; the plug-in now refuses a module that reads a set it does not bind,
which has not been run on the card yet. What is still read from the sources
rather than measured: what the heap has to hold (the translator expects the
plug-in to reserve the slots of its table of 131072 descriptors for the
resources it binds) and whether the picture comes out when the heap is
there; the checkpoint 0.0.131 below answers the second question by
turning the heap off. The comparison with the card that works (the 7800 XT) has not been
made: it needs the same plug-in and the same command stream on that card.

Checkpoint 0.0.117 — the framebuffer slot of this card — ran on the card
(2026-11-16, the boot at 07:31 from the stick): the registry holds one
framebuffer and it is ours (`AMDRedNaviFB`), the framebuffer of the system
is not in it, the window server draws the desktop into the surface of the
card (26 calls on the framebuffer, and the picture of the system in its
pixels), and the accelerator found that framebuffer and made the pipe of the
display with it (the scanout memory of the pipe is the surface of the card).
The two boots before it are in the section above: the first panicked in the
display machine of the family, the second took the slot and had no framebuffer
at all, because the guard of the native bring-up refused a card that has
another client and the class that takes the slot is such a client. What is
still read from the sources and checked against the shapes of this card
rather than measured: that the desktop is composed by the GPU (the Metal
plug-in is not installed, and the pipe of the family refuses its
transaction), and what the window server does with the surface of the card in
the long run.

Checkpoint 0.0.114 — the accelerator kext on this card — ran on the card
(2026-11-15): the kext is loaded and its node is registered, the family runs
to the end, the operating system asks the graphics control of the kext, and
the display is unchanged. What is still read from the sources and checked
against the shapes of this card rather than measured: the display pipe of
this driver (the one that copies the composited picture into the scanout) as
the pipe the window server composes through, the answer of command 0x921
with the timing of the head, and the copy of a surface into the scanout. The
window server has not opened a client of the accelerator at all, because it
decides once at its own start and the accelerator registered 180 seconds
after the boot; and the Metal plug-in is not installed, so the desktop is
still composed by the system.

Checkpoint 0.0.113 — the geometry of the scanout for the accelerator — ran on
the card (2026-11-15): the probe publishes the width, the height, the pitch, the
physical address and the timing of the head, and the timing is the standard
CEA-861 1920x1080 at 60 hertz (148.5 MHz, a line of 2200 pixels, a frame of
1125 lines), with the refresh rate measured on the frame counter of the timing
generator (16666724 ns a frame, 59.99987 hertz). What is still read from the
sources and checked against the shapes of this card rather than measured: the
accelerator kext reading those properties and answering the link configuration of
the head with them (command 0x921), the scanout memory it builds out of the
physical address, and the copy of a surface into it: the accelerator kext cannot
be deployed on this machine, because its display is the only one. The pixel
clock is worked out from the measured refresh rate and the totals of the timing
generator, not read out of the display engine, which holds only the divider of
the clock and not its frequency; that it comes out at the standard 148.5 MHz is
the check that the four numbers are right.

Checkpoint 0.0.112 — the two layers under the accelerator — ran on the card
(2026-11-15): the Vulkan swapchain presents at 60.03 fps, paced by the
vertical blank of the pipe, and the layer of the Metal plug-in names the card
(`AMD Radeon RX 7600 (RADV NAVI33)`) and computes right. What is still read
from the sources and checked against the shapes of this card rather than
measured: the mailbox and immediate present modes, the damage regions, a
swapchain per window (there is one display and one owner), a mode change
while a swapchain exists, and the swapchain of the Metal plug-in itself
(the plug-in draws into its own images, not into a swapchain of this
driver). Nothing of the accelerator kext ran on this card, and the plug-in
itself did not either: it needs the accelerator kext to be found by the
window server.

Checkpoint 0.0.110 — the picture on the screen composed by the GPU — ran
on the card (2026-11-15): the picture of the system is copied into a canvas,
the overlay is drawn over that canvas with alpha and the result is copied
into the surface the display scans, and the blend of the GPU is exact (0 of
5705 sampled pixels over the overlay are not the blend the program computes).
What is still read from the sources and checked against the shapes of this
card rather than measured: the rate the display runs at (the frame counter
of the pipe is published at the boot and never read again, so the rate of
the panel is not known), the rate of the picture of the system (how much of
the choppiness of the desktop is the compositor of the system and how much
is this pipeline), and what the driver of the system does when it does a
modeset: nothing of that has happened yet, and the display of the card may
be taken back by the system at any time.

Checkpoint 0.0.106 — the scan source of the card — ran on the card
(2026-11-15): the survey named the surface of the system, the display took
the address of a surface of the driver, the picture of the GPU was on the
screen and the give-back works. What is still read from the Linux sources
and checked against the shapes of this card rather than measured: the
metadata address of the surface (the register reads zero on this card, so
the metadata was never needed), the triple buffer and the second flip
control register, and what the driver of the system does when it does a
modeset: nothing of that has happened yet, and the display of the card may
be taken back by the system at any time.

Checkpoint 0.0.88 — the user VM of the connections — was armed on the card
(the pool of the table pages and the contexts of the VMIDs are there), but no
connection took a VMID, so nothing of the tree has run. Everything about the
tree is read from the Linux sources and checked against the shapes of this
card, not measured: the page table tree of a VMID, the base of its context,
the VMID in the indirect buffer packet and the fence of a job in the address
space of that job. The
invalidation of a tree through the firmware is measured (0.0.86), but only for
a VMID whose page table is the one of the native path; a tree the driver built
itself has never been walked by the hardware.

Checkpoint 0.0.93 — the invalidation of the TLB of the MMHUB for a user
VMID — ran on the card (2026-11-15): the firmware took the request and the
second hub did not acknowledge it (`inv_sent` 1, `inv_ack_ok` 0). What
is still read from the Linux sources and checked against the shapes of this
card is the frame (the one of the GFXHUB), the absolute offsets of the
request and of the acknowledge of the MMHUB, the bits of the VMID in the
request and the acknowledge the hub gives for that VMID; whether the request
reached the register of the hub at all is what 0.0.94 reads back.

Checkpoint 0.0.94 — the pool of the table pages shared by the VMIDs — ran
on the card (2026-11-15): the bridge test passes and the stress test of
the bridge passes in every mode, so the pool of 256 pages holds the tables
of the connections at once. The invalidation of the second memory hub is
measured as well (the request in the register of the hub, the acknowledge
with the bit of the VMID, the api status of the frame).

Checkpoint 0.0.95 — the pool of CPU-visible VRAM — ran on the card
(2026-11-15): the pool is there with the two ranges the plan says (201 MiB
at 0x07ea000 and 25 MiB at 0x0e400000), the bridge takes 64 MB out of it,
the GPU writes into that buffer and the CPU reads it back through BAR0. What
is still read from the Linux sources and checked against the shapes of this
card rather than measured: the swap chain and the presentation. The graphics
path of the queue of the graphics IP has run since, on the build of 0.0.101:
a draw with NGG was measured on the card (see the section on the first
triangle below).

The memory in local VRAM is measured in part: the device-local pool hands its
buffers out and the GPU writes into them (a device-local heap of a Vulkan
program lands there), but the CPU cannot map that pool, so nothing of it has
ever been read back.

Checkpoint 0.0.96 — the protection faults of the second memory hub — ran on
the card (2026-11-15): the fault status of the hub can be cleared (0x932 at
0x5010 to zero, `fault_clears` 1) and a plain dispatch brings it back
(0x933 at 0x5010), so the fault is reproducible and the diagnosis of the
faults of the virtual memory starts from a clean slate. What is still read
from the Linux sources and checked against the shapes of this card rather
than measured: the map of the registers (the control of the fault of the hub
at 0x0688 in the 3.0.2 map and the bit that clears it, the shift of the
write-protection fault of the context, and the fact that the same register is
at 0x0708 in the 3.0.0 map of the other card) and the arithmetic of the
generated header.

What the decoding of the status says about the fault itself is read from
the Linux sources and checked against the shapes of this card, not
measured: the client that made the access is the DMA of the display engine
(CID 4 in `mmhub_client_ids_v3_0_2[]`), the access was a read in the context
of the GART window (VMID 0) and the address 0x5010 is inside the console
region of BAR0. That is the reading of a status word, not a measurement of
what the display engine did; what has not been measured is why the second
hub could not map that address, and whether the fault is provoked by the
work of the driver at all (the earlier reading that it came from the
timeline of the bridge test was an artifact of a latched fault, as the
section above says).

Checkpoint 0.0.98 — the rollback of a mapping that fails — ran on the
card (2026-11-15): the program that brings the failure about mapped seven
buffers of 64 MB of device-local VRAM and the eighth was refused in the
middle of its range; the driver took 13296 pages of entries back
(`map_rollbacks` 1, `map_rollback_pages` 13296) and the count of the pages
that are mapped stayed at the seven mappings that worked. The tables of the
range stayed in the pool of the VMID, which is what 0.0.100 changes. What
is still read from the Linux sources and checked against the shapes of this
card rather than measured: that Linux frees the page tables of a mapping
that fails (`amdgpu_vm_map_to_gpu` gives the pages of `vm_allocated_pages`
back), and that the invalidation of the TLB of the VMID has to be
acknowledged before the pages of the tree may be used by another buffer.

Checkpoint 0.0.97 — the pages of the GART window — ran on the card
(2026-11-15): the pool of the window is there (130378 pages, 130375 of them
free), the bridge test is run five times in a row, every run gets its 64 MB
of host memory and ends with `PASS`, and the pages come back every time
(`free_pages` 0x1fd47 after each of the five runs). What is still read
from the Linux sources and checked against the shapes of this card rather
than measured: that Linux hands the pages of the GTT back the same way
(`amdgpu_gtt.c` takes a page from a free list and puts it back when the
buffer is freed), and that the invalidation of the TLB of the hub before
the pages are given back is what makes it safe to hand them to another
buffer. What this changes for a program, and is measured here, is that the
address of a buffer in the window may be given to another buffer after the
first one is freed; it was never given out twice before.

Checkpoint 0.0.99 — the reasons of a refused buffer of VRAM — ran on the
card (2026-11-15): the property is there from the boot, the visible branch
makes a buffer that the CPU reads back through BAR0, a request that does
not fit in a range of the pool of visible VRAM is refused with the reason of
that pool (`fail_vis_pool_full`), the same happens with the pool of
device-local VRAM (`fail_pool_full`), and both pools are whole again when
the buffers are given back. What was not seen on the card: the reasons a
program cannot bring about here (no window, no descriptor, a mapping that
does not come, the table of the buffers full) and the reason of a size that
is not allowed, which the user client refuses before the driver sees it.

Checkpoint 0.0.100 — the tables of a failed mapping — ran on the card
(2026-11-15): the pool of the table pages has the same number of free pages
after the failed mapping as before it (25, it was 0 on the boot of 0.0.98),
the driver counted the 25 table pages it gave back (`map_rollback_tables`
25, `map_rollback_tables_held` 0), the count of the mapped pages is the
same as before (114689), and a mapping of 32 MiB after the failure works.
What is still read from the Linux sources and checked against the shapes of
this card rather than measured: that Linux frees the tables of a mapping
that fails (`amdgpu_vm_map_to_gpu` gives the pages of `vm_allocated_pages`
back). The case where the firmware does not acknowledge the invalidation was
not seen on the card (the counter of the tables that were held is zero), and
the rule that the tables may only be given back after the acknowledge is the
reading of the Linux sources, not a measurement of it.

Checkpoint 0.0.101 — the count of the mapped pages — ran on the card
(2026-11-15): the count of the property follows the mappings (1, 5121,
1025, 1, 4097, 0), it comes down when a mapping is unmapped, and it is zero
when the connection is closed with a mapping still in it. What is still read
from the Linux sources and checked against the shapes of this card rather
than measured: how Linux counts the pages a process has mapped, and whether
the page of the fence of the connection belongs in that count. The count of
this driver counts what the tree of the VMID holds, and the fence page is in
it.

The graphics queue of checkpoint 0.0.80 has run on the card: the MES mapped
it, the queue is active, the clear state went out and the three self tests
passed. A draw has run on it as well since, on the build of 0.0.101
(2026-11-15): the queue carries the command buffer, the shader and the
context of a real draw, and nothing is scanned out of it yet.

The faults of the virtual memory (`UTCL2_FAULT`) are still not explained:
four of them in 0.0.79 and eighteen in 0.0.80, with the same status and a
different address each time, in one burst minutes after the boot.

Checkpoint 4 has run on the card: the PSP accepted all thirteen images and the
autoload command, the SMU answered every step of its bring-up, and the RLC
reported `BOOTLOAD_COMPLETE`. Checkpoint 5 has run as far as the GFXHUB: the
hub was written, the queue memory was mapped into the GART and read back, the
MMHUB invalidation of that page table was acknowledged, and the doorbell was
mapped.

The GFXHUB invalidation was not acknowledged, and the measurement of
0.0.59 says why: the per VMID request of the invalidate engine takes the
translation unit of the hub and never gives it back. The command processor
was idle before the request and busy (`UTCL2IU_BUSY`) from 5 µs after it,
for as long as it was watched, and halting the ME and the PFP does not
release it. The GFXHUB register block itself answers every write, and the
global L1 TLB and L2 cache invalidation pulse does not wedge anything, so
the fault is in the per VMID path only.

0.0.60 stops sending that request on this path and uses the global
invalidation instead, and the boot confirmed it: the command processor
stayed idle through it. The global invalidation bits of
`GCVM_L2_CNTL2` are not cleared by the hardware on this chip, but the queue
memory needs no invalidation, because those pages were mapped for the first
time and were never accessed.

The boot also answered the second question, and it was the wrong answer:
the RS64 entry points were at their reset defaults, because in the PSP load
path the driver programs them and not the firmware. 0.0.61 programs them
the way Linux does, the read back after the write is the value that was
written, and the command processor stayed idle, which is the state before
the RLC and the MES have anything to run. 0.0.62 starts the MES.

Still read from the Linux sources and checked against them offline, never run
on the card: the dispatch and the GPU fence. The RS64 entry points are
programmed by 0.0.61 the way Linux programs them in the PSP load path, and
the card said they were at their reset defaults before that; the write
landed and the command processor stayed idle. 0.0.62 started the MES: both
pipes run an image the PSP loaded and each reports its own version, with
their program counters standing still afterwards. 0.0.63 registered the KIQ
queue with the doorbell Linux uses, and nothing consumed it because
nothing was submitted. Whether the scheduler takes the queue is what
0.0.64 measures: it does not, and the KIQ did not consume the packet or
the ring test that followed it, so the doorbell never arrived. 0.0.65
writes the S2A doorbell steering entries the way Linux writes them and
publishes the state of the chain that wakes the KIQ. The boot answered:
the steering entries were 0 before the write, the KIQ consumed the packet,
the scheduler queue is active and the ring test wrote 0xdeadbeef through
the ring. 0.0.66 gives the scheduler its hardware resources
(`SET_HW_RESOURCES`, `SET_HW_RESOURCES_1`); the boot answered with the
fence at 2, so both frames went through. 0.0.67 maps a legacy kernel
compute queue through the scheduler (`SET_RESOURCES`, `ADD_QUEUE`).
