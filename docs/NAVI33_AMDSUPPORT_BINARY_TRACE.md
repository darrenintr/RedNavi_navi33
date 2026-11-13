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
