# Navi 33 virtual VM multiplexing

<!-- rn-card-note -->
> **Which card this file is about.** This file is about the **RX 7600**
> (Navi 33, `1002:7480`, GC 11.0.2). Its page-table-pool placement, memory
> hubs and firmware-invalidated TLB path do not apply to the RX 7800 XT
> (Navi 32, GC 11.0.3).

Status: the host model is implemented and covered by `navi33_vm_mux_test`.
The kernel integration and live-boot harness are documented in the following
sections as they land; the live harness was not rerun during this integration.

## Why multiplexing exists

The hardware has VMIDs 1 to 7 for user work. The Metal plug-in, however, can
be enumerated by many more processes than that. Giving every connection a
hardware VMID at `IOServiceOpen` makes process enumeration consume a scarce
execution resource even when the process never creates a queue or submits
work.

Navi 33 therefore separates two objects:

- a **virtual VM slot** (1 to 64): the connection's own four-level page-table
  tree, mapping accounting and buffer visibility; and
- a **hardware VMID** (1 to 7): the execution context number carried by a
  command submission.

A bare open owns neither. The virtual VM is created lazily when the first
mapping needs it. A hardware VMID is bound even later, when work is submitted.

## Host-visible invariants

`RedNavi/navi33_vm.h` keeps the policy in a small host-testable model:

- slot allocation is deterministic and bounded at 64;
- a new slot starts with no hardware VMID;
- a bound slot that submits again keeps its VMID and refreshes its LRU use;
- a free untainted hardware VMID is used before eviction is considered;
- eviction chooses the least recently used owner whose compute, graphics and
  VCN fences are idle;
- if every owner is busy, the submitter waits instead of evicting live work;
- a hardware VMID whose firmware invalidation or hub acknowledgement fails is
  tainted and never handed out again;
- release of a bound slot returns both the virtual slot and the hardware VMID.

The shared page-table pool is likewise virtual-slot based. Routine mappings
keep a reserve of table pages so one large mapping cannot starve a newly
created VM of its initial root and fence tables. Leaf-entry accounting lets an
unmapping return an empty leaf table only after the invalidate that makes its
stale translation unreachable.

`tests/host/navi33_vm_mux_test.cpp` covers slot reuse, peak counts, first
bind, LRU eviction, busy-owner skipping, all-busy waiting, taint exclusion,
pool reserves and mapping counters. It runs in `make test` and performs no
GPU I/O.

## Kernel integration

`IOServiceOpen` now registers a control or compute client without allocating a
VMID. A non-control Navi 33 connection creates its virtual VM only when the
first buffer mapping or fence-page mapping needs one. Creation allocates the
slot and zeroes only its PDB2 root in the VRAM table pool; it does not touch a
hardware VMID.

`RN_UC_SUBMIT` binds the slot before the indirect buffer is written. Binding
reprograms the hardware context through the firmware-backed Navi 33
invalidation path, invalidates the cached graphics-context state for that
VMID, and only then commits the mux ownership. If all hardware VMIDs are held
by busy clients, submission waits for the existing hang timeout and returns
`kIOReturnBusy` rather than evicting live work. A failed bind taints that
hardware VMID instead of putting it back into circulation.

Unmapping and close follow the same ownership order: table entries are
removed, a bound VMID is invalidated before empty leaves are recycled, and a
hardware VMID that cannot be invalidated is tainted while its table pages are
held. Imported host buffers whose stale translations cannot be proven gone are
quarantined instead of being reused.

The user-visible ABI is explicit: `rn_uc_info.vmid` is the currently bound
hardware VMID, or zero before first submission and while the virtual VM is
evicted. Control connections have no VM, fence page or compute VA interfaces.
The `navi33-vm` registry property publishes the hardware-VMID mask, virtual
slot counts, bind/eviction/wait/busy-failure counters, taint mask, page-pool
state and rollback accounting. `navi33-mmhub-vm` continues to publish the hub
fault and invalidation evidence for the most recently used binding.

Queue resets no longer assume VMIDs 1 to 7 are the client table. The probe
keeps a bounded registry of up to 64 open compute clients, so reset fencing,
shared-syncobj owner lookup and close teardown cover every client independent
of which hardware VMID it currently holds.

## Live-boot verification harness

`tools/native_boot/navi33_uc_lazy_vmid_test.c` is the RX 7600 hardware test.
It is intentionally not part of host `make test`: it opens real user-client
connections, allocates real VM memory and submits real compute shaders.

Phase 1 opens 16 bare connections and requires all of the following to stay
at zero: hardware VMIDs in use, VRAM page-table pages allocated by those
connections, and GART fence pages. It also checks that `RN_UC_INFO` reports
no virtual VM (`vmid == 0`, `vm_pages == 0`, `fence_va == 0`) for bare compute
clients while control clients still report invalid capabilities.

Phase 2 opens 12 active connections, more than the seven hardware VMIDs.
Each connection creates and maps a buffer object, confirms that mapping alone
leaves `info.vmid` zero, and submits a unique shader marker concurrently in
two rounds. The test checks shader output, expects eviction and/or wait
activity to be recorded, requires zero MMHUB/GFX translation faults, and
verifies clean teardown of all virtual slots.

Build and run it only on a boot where the Navi 33 probe is active:

```sh
clang -O1 -Wall -Wextra -Werror -mmacosx-version-min=12 \
  -framework IOKit -framework CoreFoundation \
  tools/native_boot/navi33_uc_lazy_vmid_test.c \
  -o build/navi33_uc_lazy_vmid_test
build/navi33_uc_lazy_vmid_test
```

The harness can fault or hang a machine if the kernel integration is wrong.
Treat it as a hardware experiment, keep SSH access and a kext-free rescue
EFI available, and record the resulting `navi33-vm`/`navi33-mmhub-vm`
properties before claiming verification. It was compiled into the final tree
but **was not run during this documentation/integration pass**.
