# AMDSupport binary trace

The read-only `tools/navi33_kc_trace.py` parses x86_64 Mach-O fileset entries, UUIDs, sections and symbol tables directly from a kernel collection. It disassembles matching text symbols with Capstone, annotates resolvable direct calls and hashes bounded code spans. It never loads the extracted code. Install Capstone in a separate Python environment and run:

```
python tools/navi33_kc_trace.py --collection /System/Library/KernelCollections/SystemKernelExtensions.kc --bundle com.apple.kext.AMDSupport --expected-uuid 268B2BB4-D479-3704-8258-05B3176BC4C8 --pattern 'getSmuClockInfo|executeBiosCommandTable|AtomBiosProxy.*Reg32|_WriteReg32_IOFB' --output /path/to/new-report.json
```

Real collection inspection on 2026-11-13 located AMDSupport at file offset 331243520. Its UUID matched `kmutil showloaded`: `268B2BB4-D479-3704-8258-05B3176BC4C8`. Cross-checking the parser's section and symbol metadata against `kmutil inspect` agreed. The expected-UUID rejection was exercised and did not create an output file.

Concrete disassembly findings (unslid addresses):

- `AtiGetSmuClockInfo_V3_1::getSmuClockInfo`, `0x13c88190`, calls `AtiVBiosHelper::executeBiosCommandTable` with table index `0x29` and a four-byte argument. This is an ATOM command path, not enough evidence to identify a particular C2PMSG register or prove invocation on Navi33.
- `AtiVBiosHelper::executeBiosCommandTable`, `0x13c763f0`, dispatches through its parser object's vtable slot `0x28`. `AtiAtomBiosParserService::executeBiosCommandTable`, `0x13c752b0`, calls `_ParseTable` at `0x13c74cc0`. The runtime parser class has not been proven.
- `_WriteReg32_IOFB`, `0x13c72ed0`, converts a register index to bytes and tail-calls a stored function pointer. `AtomBiosProxy::writeReg32`, `0x13c30270`, reaches a register service via vtable slot `0x130`; its read counterpart uses `0x148`. These indirect targets and runtime arguments remain unresolved.
- `AtiSmuInfoInterface_V2_V3_1/2/3::getSmuClockInfo` copy data from their table pointer into output fields. Those methods alone do not establish a mailbox transport.

No cross-driver mailbox lock or takeover endpoint was established by these traced methods. The next concrete reverse-engineering dependency is the runtime register-service target and the actual Navi33 VBIOS command table. No ROM file was found in the repository/Desktop/Downloads paths searched, and no VBIOS image property was exposed by the live target PCI node. No PCI ROM decoding or MMIO was attempted to obtain it.

Symbol boundaries are approximated by the next symbol (maximum 4096 bytes); stripped code, aliases, inter-kext branch stubs, chained fixups and indirect calls need further resolution. Runtime addresses require the correct slide. The report is analysis data, never permission to call an internal kernel address.

## Apple HWLibs sender follow-up

`tools/navi33_hwlibs_inventory.py` now enumerates the actual AMD HWLibs/HWServices filesets, binary UUIDs and SMU-related defined/undefined symbols in a collection. Running it on this host's System KC found 19 AMD HW bundles and zero defined symbols named `_smu_13_*`. SMUIO13 symbols are recorded but deliberately not classified as SMU13 transport. Stripped code could exist; symbol absence alone is not proof of absence.

The X6800HWLibs binary UUID is `07012A5E-6C6E-38F2-8B35-05ADDFD32F1F`. Its `_smu_11_0_7_send_message_with_parameter` begins at unslid `0x1266cbd8`; it waits on Response and calls `_smu_cgs_write_register` with response `0x29a`, parameter `0x292`, message `0x282`. No mutex call occurs in this bounded sender body. `_smu_cgs_write_register` uses the context's register bases (`+0x44`), bounds (`+0x27c`), mode (`+0x280`) and callback table (`+8`, callback slots `+0x38/+0xb8`). These are observations of this SMU11 binary, not a supported ABI for Navi33. `_smu_11_0_7_create_context` calls `_smu_sw_init`; manufacturing a partial context would bypass initialization assumptions.

`navi33_kc_trace.py --callers-of _smu_11_0_7_send_message_with_parameter` on this bundle found 53 bounded direct call/jump edges. Indirect dispatches and upstream locking are not excluded. Runtime `kmutil showloaded` showed no HWLibs/HWServices bundles, so no live context from those modules was established on the current RX 7600. There is no validated Apple SMU13 object/lock to reuse at this point. The NootRX routing technique is applicable only after the target module, ABI, context initialization and caller serialization have been established for the target ASIC. No hook or internal call was installed.

## Context and lock resolution (2026-11-13)

The inspected Apple context cannot be directly reused for Navi33. Its actual MP1 selection branch rejects 13.0.7, and bypassing that branch selects SMU11-specific firmware and power-table initialization. This conclusion is stronger than the earlier symbol inventory. It applies to the inspected binaries, not every possible macOS release.

The 53 edges belong to 29 distinct leaf functions. A full-symbol-span reverse graph, without the earlier 4096-byte truncation, connects 27 of them to constructor-installed SMU operations. The two remaining leaves, `_smu_11_0_7_get_frequency` and `_smu_11_0_7_ips_exit_bxco`, have no established upstream entry in this analysis; this does not prove they are unreachable. Concrete dispatch chains include:

```
SW_SMUM power callback +0x1c0
 -> TtlRtsPowerControl -> ipiSmuPowerControl -> IPI +0x80
 -> smu_power_control -> SMU context +0x6c0 -> SMU11 implementation

SW_SMUM DPM callback +0x1b8
 -> TtlRtsDpmControl -> ipiSmuDpmControl -> IPI +0x78
 -> smu_dpm_control -> SMU context +0x6b8 -> SMU11 implementation
```

`_TtlSetRts` at `0x1262fad8` installs the TTL callbacks. `_ipi_smu_hw_init` at `0x12642e2e` copies the returned operation pointers into the IPI wrapper. `_smu_11_0_7_create_function_pointer_list` at `0x12669050` installs the final context operations, including power `+0x6c0`, DPM `+0x6b8`, IPS `+0x6c8`, system features `+0x6e8`, event notification `+0x680`, PM log `+0x700`, overdrive `+0x6a0`, and soft tables `+0x690`.

There is a real **per-PowerPlay-object** lock: the `AtiPowerPlayServices` constructor at `0x12670950` allocates an `IOLock` into `this+8`; its destructor frees it. `notifyPPLib` (`0x126733f0`), `notifyAndQueryPPLib` (`0x12673510`), `ppDceClockVoltageRequest` (`0x12672d70`) and `ppInitialize` (`0x12671ea0`) hold it across downstream calls. The branch stubs and GOT entries were resolved against BootKC's actual `IOLockAlloc/Lock/Unlock/Free` symbols. This establishes those entry points' locking, not universal coverage of all 53 edges or a lock shared with RedNavi.

`PECI_LockPowerPlay` alone is insufficient evidence of a mutex. Apple's `fillServiceCallbacks` at `0x12674c40` zeros synchronization callbacks at `+0x208/+0x228/+0x240/+0x248`; `ppInitialize` also supplies zero PSM take/release callbacks on the inspected path. The CGS callback installer at `0x12635ac7` installs `_write_register` at `+0x38` and `_read_register` at `+0x40`. Their final operations are direct mapped-memory stores/loads without transaction locking. TTL/IPI wrappers and the sender do not independently acquire the outer PowerPlay lock.

Initialization proceeds through `_ipi_smu_create_context`, `_ipi_smu_sw_init`, `_smu_sw_init`, then operation selection. The IPI wrapper is `0xe0` bytes; the software request is `0x270` bytes and the allocated SMU context is `0x740` bytes. Initialization supplies callbacks, GPU identity, discovered register bases, register bounds and the internal operation table; the raw sender is not an independent context factory.

MP1 provenance was checked through the discovery parser: SWIP 8 maps to Apple's internal HWIP 4, which comes from raw IP-discovery HWID 1 (MP1). Raw HWID 4 (SMUIO) instead maps to internal HWIP 7. Fresh live IORegistry data reports **MP1 13.0.7 and SMUIO 13.0.8** on this RX 7600.

`_smu_get_hw_version` at `0x12667b80` consumes `major | minor << 32` and revision. Its 404-byte body, including both relative jump tables, has SHA-256 `a6f0a9d1dfe055752cc0d99e161c6737a23e16bd6f67c808bf44b4d2200a249f`. Native userspace execution of those exact bytes returned enum 6 for 11.0.7 and enum 20 (`0x14`, unknown) for the observed 13.0.7. This executed the original pure CPU selector in a child process; it did not execute a kernel entry point, initialize hardware, or simulate the selector. Reproduce with Capstone available:

```
python tools/navi33_apple_smu_selector_verify.py \
  --collection /System/Library/KernelCollections/SystemKernelExtensions.kc \
  --execute-selector --version 11.0.7 --version 13.0.7 \
  --output /path/to/new-selector-result.json
```

The verifier requires the exact reviewed bundle UUID and code hash before execution. `_smu_init_function_pointer_list` at `0x12668007` accepts bare-metal enums `{6,8,9,10}` (11.0.7/11/12/13); enum 20 reaches assertion and error 2 at `0x12668084`. X6810, X6000 and X5000 were separately inspected and reject 13.0.7 through the same selection logic.

Forcing a supported version would not create a valid SMU13 context. `_smu_11_0_7_check_fw_version` at `0x1266c97b` requires firmware interface `0x40`. The selected core allocates an SMU11 PPT of size `0x684`, installs the SMU11 clock LUT, transforms VBIOS power tables, transfers tables 0/7 and runs DC BTC. The [SMU11.0.7 command definitions](https://github.com/torvalds/linux/blob/v6.12/drivers/gpu/drm/amd/pm/swsmu/inc/pmfw_if/smu_v11_0_7_ppsmc.h) and [SMU13.0.7 definitions](https://github.com/torvalds/linux/blob/v6.12/drivers/gpu/drm/amd/pm/swsmu/inc/pmfw_if/smu_v13_0_7_ppsmc.h) also demonstrate incompatible commands: `0x22` means SetWorkloadMask versus DramLogSetDramAddrLow, and `0x30` means Mode1Reset versus SetSystemVirtualDramAddrHigh.

The public-facing `AmdPowerPlayInterfaceKey` and `AmdTtlInterfaceKey` platform functions are factories, not accessors for an existing SMU or its lock. `AmdTtlServices::initialize` at `0x1265ff70` requires register/GMM mappings and external memory callbacks, then starts TTL and MM engine initialization. Raw SMU entry points have private symbol type `0x1e`, without `N_EXT`. Installed HWServices personalities do not match `1002:7480`, and X6800 additionally needs the HWServices provider and `LoadPlugIn=Load6800`.

A fresh successful `kmutil showloaded` confirmed AMDSupport and RedNavi 0.0.53, with no AMD HWLibs/HWServices loaded. Live telemetry still reports `command_sent=0`, `psp_ready=0` and PMFW `accepted=0`. There is neither a live Apple context to borrow nor an established accepted Apple initialization path in these inspected modules. Consequently no driver hook, version spoof, mailbox lease override or hardware transaction was implemented. The existing native `rn_smu13_send` already contains the compatible basic polling/write sequence; copying Apple's sender would not supply its missing context, shared lock or SMU13 initialization.
