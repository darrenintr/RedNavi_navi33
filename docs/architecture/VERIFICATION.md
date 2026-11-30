# Audit and architecture verification

Source baseline `bb66e41e42bcfd17f3bafa83b12e5e6a92fc82d2`, reviewed on 2026-11-30. The change publishes source inventory and design contracts. The build inputs and production driver are identical to the baseline. The tests below concern the baseline behavior and the accuracy of these documents.

| Check | Result | Level |
| --- | --- | --- |
| Review the named policy, capability, translation, scheduling, display, VM and lifecycle branches at the pinned baseline | Matched all 60 ledger entries to the source location and recorded dispositions and follow-up gates. | E0 |
| Compare packaged allowlist with compiled fallback | The two sets contain the same 27 names. `simctl` still has the separately recorded runtime exception. | E0 |
| Compare kernel UAPI and standalone bridge with the equivalent full-file additions in the Mesa patch | Mesa bridge C has 19 additions for its Mesa glue. The v15 header omits newer SMU additions and still describes older VM behavior. | E0 |
| `python3 -m json.tool docs/architecture/debt-ledger.json`, local link and ledger checks, `git diff --check` | JSON parses. Source anchors, required fields, IDs, local links and whitespace checked. | E0 |
| `make test` with the compiler setup below | Passed on Linux x86-64 with GCC 14.2.0. Ran 92 host binaries and 30 Python unittest invocations with 232 cases, plus the separate static VM gate. The discovery tests emitted file-close warnings and passed. | E1 |
| `make -C mesa-bridge check-host` | Blocked in this Linux environment. The target requires IOKit, CoreFoundation and macOS compiler flags. | Pending |
| GitHub `build` workflow on PR #24 | Linux host suite and macOS Debug/Release kext jobs passed. [Workflow run](https://github.com/darrenintr/RedNavi_navi33/actions/runs/46352885534) | E1 |
| GitHub `Navi33 M6 Integration` on PR #24 | Standard host tests passed. The Linux sanitizer compile needs `mach/mach_time.h` from macOS. The macOS Metal bundle build failed with the pinned Vulkan 1.3.296 headers, which lack the VP9 decode and shader FMA declarations used by the code. The workflow and affected code match the pinned baseline. See ADA-059 and ADA-060. [Workflow run](https://github.com/darrenintr/RedNavi_navi33/actions/runs/46352885531) | E1 |
| `make test-metal-software-vulkan`, Metal preflight, display, mixed clients and repeated boots | Unrun here. Historical measurements and artifact IDs used in the risk review are in [the audit](AUDIT.md#highest-risk-evidence-review). | Pending |

The default host command expects `clang++`, which was unavailable. GCC also needs the system header before the compatibility macros, ignores Clang pragmas, and recognizes Clang's anonymous-struct extensions as pedantic warnings. One recipe hard-codes the compiler name. The following invocation uses GCC for that line as well, through a temporary alias:

```sh
compiler_dir=$(mktemp -d)
ln -s "$(command -v g++)" "$compiler_dir/clang++"
PATH="$compiler_dir:$PATH" make test \
    'HOST_CXX=g++ -include stdlib.h -Wno-unknown-pragmas -Wno-error=pedantic'
```

## Source checks

The ledger's `baseline` names the tree to query. For coupling and identity scans, search the production driver, compatibility, bridge and script trees plus the root Makefile. A direct include/import counts once per source declaration. Identity API mentions include declarations. Read the matching functions and their callers to determine whether a value changes semantics, selects a policy, or only labels diagnostics.

```sh
git grep -nE 'getprogname|proc_selfname|proc_name|proc_pidpath|mainBundle|IOUserClient::clientHasPrivilege' \
    bb66e41 -- RedNaviMTL RedNavi RedNaviAccel RedNaviAccel2 RedNaviFB RedNaviVideo mesa-bridge/src scripts Makefile
git grep -nE 'WindowServer|SimMetalHost|SimRenderServer|simctl|CoreSimulator|WebKit' \
    bb66e41 -- RedNaviMTL RedNaviAccel2 RedNaviFB mesa-bridge/src scripts Makefile
git grep -nE 'getenv\("RN_|PE_parse_boot_argn\("rednavi_|/Users/Shared/rednavi-' \
    bb66e41 -- RedNaviMTL RedNavi RedNaviAccel2 RedNaviFB mesa-bridge/src scripts Makefile
wc -l RedNaviMTL/{compute.m,rn_vk.c,rn_air.c,plugin.m,rn_vt_bridge.m} \
    RedNavi/kern_probe.cpp mesa-bridge/src/ac_apple_iokit.c
```

For Mesa comparison, extract added lines from each full-file addition under `src/amd/common/apple/` in the [patch](../../mesa-bridge/patches/0001-radv-darwin-iokit.patch) and compare with the local source at the baseline. [The patch refresher](../../mesa-bridge/refresh_patch.py) documents the expected C glue.

## Acceptance gaps

The inventory covers the checked-in driver and bridge at the pinned revision. The separate translator source, private Apple SPI implementations and any local packaging state are outside the scan. Before a later workstream retires a behavior from the ledger, attach its corresponding fault, differential or hardware results. In particular, a host pass cannot settle real GPU close/reset, display-lease retirement, IOSurface visibility or codec conformance. Each implementation workstream owns those gates. The remaining acceptance step for these documents is maintainer review of the inventory and ADRs.
