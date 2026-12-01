# Architecture contracts and decisions

Proposed for [#8](https://github.com/darrenintr/RedNavi_navi33/issues/8) against baseline `bb66e41e42bcfd17f3bafa83b12e5e6a92fc82d2). [The inventory](AUDIT.md) records the current implementation and its exceptions. The contracts below guide workstream changes. Acceptance of a contract establishes a design decision, while its implementation and hardware evidence remain tracked by the owning workstream.

## Layers and dependencies

```mermaid
flowchart TD
    Metal["Metal frontend / Objective-C ABI"] --> AIR["Compiler and linker / AIR ABI"]
    Metal --> Resource["Resource model and external backing"]
    Metal --> Scheduler["Hazards and submission"]
    Scheduler --> Resource
    Scheduler --> VK["Vulkan backend"]
    Resource --> VK
    VK --> RADV["RADV winsys / ac_drm"]
    RADV --> UAPI["Versioned IOKit UAPI"]
    VideoClient["VideoToolbox client"] --> VK
    Resource --> Control["Typed sharing and display control"]
    Control --> UAPI
    UAPI --> Core["Kernel ownership, VM and queues"]
    UAPI --> Services["Display, video and SMU services"]
    Core --> IP["ASIC/IP selected operations"]
    Services --> Core
    Services --> IP
    FB["IOFramebuffer / display consumer"] --> Services
```

Upstream callers consume facts and results passed through contract types. A lower layer may notify an upper one via a completion or a small immutable diagnostic record. It does not call frontend methods from a hardware lock or decide behavior from executable, bundle or shader names. The compiler takes an immutable snapshot of accepted device features and returns SPIR-V, binding metadata and diagnostics. Its existing device-registration seam is a migration point. The scheduler takes resource-use declarations and produces ordered batches. A resource allocator hands out backing and stability information. Initialization selects ASIC/IP operations once after admission, then publishes only available services. Application labels stay in admission, session orchestration or diagnostics as tracked in the inventory.

## Interface obligations

| Caller → accountable callee | Existing seam | Ownership and failure |
| --- | --- | --- |
| Metal framework → plug-in frontend (#10, #15) | `plugin.m`, `rn_compute_install`, encoder and pipeline constructors in `compute.m` | The frontend owns selector ABI, descriptor snapshots and the public status/error. A bad or unsupported constructor returns failure with the required error. An invalid encoded operation marks its command buffer failed at the permitted reporting boundary. |
| Frontend → compiler/linker (#14) | `rn_air.h`, `rn_air.c`, `metallib.c` | The caller supplies immutable bytes, entry, constants, metadata requirements and device facts. The compiler owns results until explicit release or copy by the caller. Missing input, unsupported IR, compile diagnostics and ABI mismatch have distinct outcomes. |
| Frontend/scheduler → resource model (#11) | Roots, views and `RNFrameResources` in `compute.m`, `rn_vk_buffer_*`, `rn_vk_image_*` | A root owns backing. Views and queued work retain the root. A failed allocation/import yields no usable handle. Incomplete writes leave prior visible content or an explicit invalid state. |
| Frontend/scheduler → Vulkan backend (#12, #13, #15) | `rn_vk_render_batch_*`, transfer/compute paths and `submit_command` in `rn_vk.c` | The scheduler owns dependency and terminal notification. The backend owns the Vulkan queue, order, fence and GPU handle lifetime. Validation failure, rejected submit and unconfirmed completion terminate through different release paths. |
| Vulkan backend → RADV winsys (#13, #18) | `ac_drm_device_initialize`, `ac_drm_cs_submit_raw2` and the sync provider | The winsys owns the connection and maps Mesa jobs, handles and fence points. A submission result identifies its queue and sequence. Errno preserves invalid input, denial, not-ready, unsupported, timeout and transport error. |
| Winsys and typed control → kernel client (#17, #18) | `rn_uapi.h`, `IOAccelRedNaviClient::externalMethod`, `openBridgeUserClient` | The kernel authenticates the task/client role and owns handle tables and GPU mappings. It rejects malformed selectors, foreign/stale handles, incompatible layout and unavailable services before effects. Versioned capabilities accompany sized structures. |
| Metal surface producer → sharing or DCN control (#11, #16) | `rn_shared_surface_connection`, `RN_UC_SHARED_SURFACE`, `RN_UC_DCN_ACQUIRE/FINISH` | Producer holds the expected generation or lease until transfer completion and publishes once. Missing or stale grants cannot become visible. Return a failure or use an eligible copy path with the same ordering. |
| Framebuffer → display service (#16, #19) | `RedNaviFB/kern_fb.cpp`, probe mode and scanout entry points | Display service owns mode generation, vblank and slot reuse. A failed mode or flip leaves display ownership and the last valid state defined, or enters the established recovery path. |
| VideoToolbox → video backend and kernel VCN (#19) | `rn_vt_bridge.m`, `RedNaviVideo/rn_vk_video.c`, VCN queue selectors | Service owns decoder sessions and codec profiles and borrows its device/queue through a lifetime guarantee. Unsupported profiles or queue failure report a truthful refusal. Software fallback is chosen by the caller at a safe boundary. |
| Kernel service/core → ASIC/IP operations (#18, #19) | `asic.h`, ASIC rows, probe/IP headers, `smu13.cpp` | Kernel retains device, firmware and BO resources while operations run. An unavailable provider, wrong IP revision, failed initialization or timeout prevents readiness. An operation returns only facts it obtained safely. |

## ADR-01. Resource lifetime and allocation

**Decision.** A resource lifetime has one backing owner and explicit references for views, imports, in-flight commands and external consumers. Identity comprises allocation or surface identity plus generation. Each layer charges only the memory it owns and publishes limits from the allocator that enforces them. Host storage access, Vulkan bindings, kernel mappings and GPU access have independent lifetimes. Caller-owned no-copy memory remains held until device mapping teardown and last use. Purge, reuse and import failures invalidate the relevant generation and cached bindings. GPU-private memory requires a valid staging operation for CPU access.

**Seam and gate.** Begin at root textures, buffer no-copy callbacks and `rn_vk_image_*` in #11. Specify layout and generation once and pass it through existing copy/import paths. Accept alias/view lifetime, matching heap size and placement, fault-injected allocations, seed reuse and concurrent-close tests before replacing a path (ADA-008, 028–029, 041, 048–049).

## ADR-02. Event, fence and submission semantics

**Decision.** A recorded segment declares its resource range or subresource, read/write mode, and domain (CPU, transfer, shader or external). Dependency planning enters before backend recording. Events carry monotonically advancing values at their defined visibility boundary. Fences order the matching encoder or queue scope. Queue ordering alone cannot provide CPU visibility or transfer ownership to another client. Submit success identifies accepted work. GPU completion, external visibility and callback delivery are distinct milestones. A failed producer cannot signal successful dependent work.

**Seam and gate.** Build on the command record types, existing event/fence dependency planning, `RNFrameResources`, batch submit/retire and kernel syncobjs. [The synchronization extraction](SYNC_SEMANTICS.md) records the current invariants, conservative fallbacks and remaining gaps. Prove independent positive and negative cases for same/cross-queue waits, host-visible writes, cancellation, failed producers and callback reentry in #12 and #13 (ADA-006–007, 031, 033, 044).

## ADR-03. Presentation ownership

**Decision.** Display authority is a kernel-validated role. Direct presentation uses a grant that binds connection, slot and display generation. The producer advances `acquired → copying → ready → queued → scanning → recyclable`, with release on known failure and quarantine on uncertain GPU ownership. Publish and latch are separate. The kernel validates the grant on finish and consumes it once. A mode change invalidates old generations; slot reuse waits for both GPU and DCN release. The IOSurface mirror and direct lease expose the same producer visibility boundary. Ordinary Metal clients may render to IOSurfaces without gaining display authority.

**Seam and gate.** Start from `rn_scanout_finish`, the shared-surface generation calls, `rn_dcn_scanout.h` and framebuffer mode/flip callbacks in #16. Keep the existing compatibility edge until delayed producer, stale generation, duplicate finish, fallback, disconnect and on-card repeated-boot cases pass (ADA-005–007, 041, 043, 048, 054–055, 057).

## ADR-04. Capability reporting

**Decision.** Immutable device facts combine initialized kernel/I/O features, Vulkan features enabled on the current device, compiler-supported semantics and frontend operations. Report a feature only where its full contract and limits are implemented. Dynamic admission and service readiness are separate, explicit inputs. Retain per-generation validity for facts invalidated by a reset or provider loss. Return the documented unsupported value or operation error, with any established private SPI response typed individually.

**Seam and gate.** Consolidate query construction around the existing `rn_vk_probe_info`, compiler feature acknowledgement and `RN_UC_CAPS` in #10. Migrate a query family at a time. Require both supported and rejected workload tests with the query enabled or disabled (ADA-009, 018–020, 026, 028, 050).

## ADR-05. Errors, recovery and retirement

**Decision.** Preserve the first actionable failure and native status. Use these cross-layer meanings:

| Category | Meaning and response |
| --- | --- |
| Invalid or unsupported | Reject before submitting work where detectable. Report the argument or missing operation through the public API. |
| Permission denied or unavailable | Denial is an authority result. Unavailable covers a provider/device that has no ready service. Neither authorizes bypass. |
| Exhausted | Fail an allocation or bounded queue reservation without handing out a partial object. |
| Cancelled | Complete the host request with cancellation. Reclaim backing only when the device can no longer use it. |
| Timeout or completion unknown | Bound the wait and distinguish known failed work from unknown hardware ownership. Quarantine dependencies and suppress success signals or publication. |
| Device lost | End admission for that device generation, notify consumers, and advance to a new generation only after reset or controlled reopen certifies the old one safe. |

Use one terminal result and one completion notification per command. A successful recovery wait can prove retirement safety without retroactively reporting a failed API operation as successful. Replay is restricted to work proven unsubmitted or explicitly safe to repeat.

**Seam and gate.** Start with `resolve_fence_wait`, `rn_vk_render_batch_retire`, kernel reset/wait paths and command buffer `fail:` in #13. Carry typed errors alongside existing numeric returns first. Exercise rejects, timeout, cancelled wait, device lost, reset and repeated failures with resources retained until safe (ADA-030–031, 033, 044, 049).

## ADR-06. Versioned kernel and translator ABI

**Decision.** Fixed-width structures, size checks, reserved field rules and stable selectors define the IOKit wire format. Preserve existing layouts and meanings for compatible extensions. Negotiate additive optional selectors/capabilities and use a new version for incompatible layouts or meaning. For unknown capabilities or mismatched mandatory versions, reject the feature or connection before effects. Validate sizes/layout separately from major version where an external producer supplies reflection structures. Reproducible packaging records the kernel, Mesa patch, compiler ABI/build and plug-in identity.

**Seam and gate.** The kernel copy of `rn_uapi.h` and checks in `IOAccelRedNaviClient::externalMethod` and `ac_drm_device_initialize` are the current seam. The host lane pins published selectors and key offsets and checks that the Mesa patch contains the same wire header and bridge implementation with Mesa's GPU-info glue. The bridge mock covers exact reply size, version mismatch and fallback to the input-free INFO request. Mesa's own DRM header supplies the DRM types inside RADV. #14 validates AIR layout against artifact identity and tests wrong sizes, versions and missing optional exports (ADA-032, 038–039, 045).

## ADR-07. ASIC and service boundaries

**Decision.** Common code owns objects, authorization, work queues and lifecycle. ASIC/IP code owns register addresses, sequencing, firmware formats and family-specific constraints. Bind operations from approved device/IP discovery and verified firmware facts. Services own readiness and cancellation. Display owns mode/scanout, VCN owns codec queue state and SMU owns mailbox transactions and power policy. No cross-service register writes or shared ownership of an in-flight hardware transaction.

**Seam and gate.** Expand existing ASIC descriptors and small Navi 33 headers incrementally, then extract leaf operations from `kern_probe.cpp` in #18/#19. Preserve staged boot admission. Verify unsupported profiles, stock/opt-in build manifests and repeated RX 7600 boot/teardown before replacing bring-up paths. Treat Navi 32 as unverified until tested separately (ADA-034–035, 050, 052).

## Threading, lock order and teardown

| Domain | Contract and current anchor |
| --- | --- |
| Metal objects | Caller threads record to the owning encoder/command buffer. Commit captures immutable work and retains resources. Queue execution and retirement own state transitions. Detach callbacks before calling client code. Keep callbacks outside the command-buffer monitor, the frame condition and recording lock. Reentry can query or enqueue other work without waiting for its own notification. |
| Vulkan backend | Serialize access to externally synchronized Vulkan objects. The existing nested order is `submitLock → retireLock` in `lock_submit`, `unlock_submit` and fence accounting. Drain detached retire lists after releasing submission lock. Fence waits are bounded. A callback or IOSurface call may not wait on work that needs a lock held by its caller. |
| Bridge | Serialize changes to connection handles/VA bookkeeping. Copy request metadata or retain objects before releasing the bridge lock. Do not hold that lock over IOKit waits when competing close/release needs it. Keep notification-thread shutdown independent of locks used by requests. |
| Kernel client | Current syncobj path orders `client lock → shareLock → queueLock/boLock/navi33IrqLock`. `waitStep` drops sharing around the wait and reacquires in the same order. Fence notification registration uses `client lock → notifyLock`, the same order as closing and clearing a registration. IRQ delivery uses the notification lock. Display mode and mailbox transactions are separate serialization domains. Validate nesting where control enters mode/service locks. Avoid adding edges from IRQ or service completion back to client locks. Lock graph coverage is an open #13/#17/#19 task. |
| External buffers and scanout | Acquire only the IOSurface lock or lease for the required access; pair each grant with completion or abort. Never block waiting for a producer that requires a lock held by that consumer. Detach completion metadata and wake waiters before entering a foreign API. |

```mermaid
stateDiagram-v2
    [*] --> Recorded
    Recorded --> Validated
    Recorded --> Error
    Validated --> Accepted
    Validated --> Error
    Accepted --> GPUComplete
    Accepted --> Quarantined
    GPUComplete --> OutputVisible
    GPUComplete --> Error
    OutputVisible --> Completed
    Quarantined --> Error
    Error --> [*]
    Completed --> [*]
```

For a no-work command, successful validation can complete without submitting. `Scheduled` is a public queue milestone and does not promise an IOSurface is ready. Error delivery from quarantine does not release resources held by uncertain hardware. Quarantine backing becomes reclaimable only after a confirmed fence, reset or device isolation establishes that DMA has stopped.

Shutdown closes admission, cancels and wakes waiters, detaches notifications and waits for active work or quarantines it. It then retires presentation/shared leases, invalidates device mappings and flushes translations before releasing pages, releases hardware resources, and releases the owning connection/provider last. Repeated close and concurrent cancellation converge on one terminal cleanup. The current `clientClose` wait and PTE invalidation and the backend quarantine are useful seams. Their combined cross-layer ordering is a requirement to verify during migration.

## Reversible migration sequence

| Slice | Change boundary | Evidence and rollback point |
| --- | --- | --- |
| 1 · #9/#10 | Pin inputs and capture the current query surface. Introduce a read-only capability snapshot behind existing queries. | Compare answers, positive and negative cases. Existing query route remains available until parity. |
| 2 · #11/#12 | Extract root lifetime and segment dependency descriptions around current wrappers and backend paths. | Compare ranges, import/export and event evidence on both paths. Switch each operation at one call site. |
| 3 · #13 | Adapt batch submissions to explicit results and retirement accounting. Keep sync/async choices during measurement. | Compare terminal results, callback order and in-flight fence/BO counts under cancellation. Revert the adapter separately. |
| 4 · #14/#15 | Negotiate compiler layout and add cache/metadata checks before merging duplicated pipeline behavior. | Use bounded AIR/SPIR-V differential cases and ABI rejection. Keep the last signed, verified compiler/plug-in pair available. |
| 5 · #16/#17 | Introduce explicit display handoff and lease lifetime, then migrate VM/import and reset ownership checks. | Measure failed/stale leases and VM close/reset on-card. Retain known-good EFI and existing producer boundary until acceptance. |
| 6 · #18/#19/#20/#21/#22 | Extract ASIC/service leaf operations and policy snapshots. Retire workarounds after their ledger gates pass. | Compare artifacts and readiness, exercise repeat boots and reject unsupported inputs. Keep hardware admission and release rollback through each slice. |

Each migration has its own workstream and hardware gate where relevant. [Verification](VERIFICATION.md) records which baseline checks were run.
