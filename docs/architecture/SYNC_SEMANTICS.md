# Synchronization and resource-hazard semantics

Workstream [#12](https://github.com/darrenintr/RedNavi_navi33/issues/12) (ADA-06). This note is the extracted contract of the implementation as it exists now, not a claim that every acceptance gate of #12 is already met. E0 means source inspection. E1 means the host/mock checks named at the end. No claim here is hardware evidence.

## Milestones

A command buffer has separate milestones:

1. **Recorded**: encoders append immutable operation records. Fences and events are records in the same order domain; render-encoder waits are conservatively placed before their pass and render-encoder updates after it.
2. **Accepted/scheduled**: the backend accepted a submission, or a CPU-only segment reached the equivalent point. Scheduled does not mean the GPU finished, that host memory is visible, or that an IOSurface may be shown.
3. **GPU complete**: the submission fence retired successfully. Retirement is the point at which trailing events/fences are published for the asynchronous frame path.
4. **Host visible**: CPU-readable backing has been written back or was already coherent. Host visibility is not implied by queue acceptance.
5. **Externally visible**: an IOSurface/shared-VRAM generation, scanout lease or present handoff has been published. This is a separate boundary owned with #16.
6. **Terminal notification**: completion handlers run after the terminal state is known. A failed producer must not publish a successful dependency.

The implementation currently has one Vulkan queue. Ordering on that queue is therefore a necessary ordering input, but it is not by itself a CPU-visibility or cross-process visibility contract.

## Events and fences

- `MTLSharedEvent` is a monotonic timeline. CPU writes through `signaledValue` advance the value or have no effect; they never move it backwards. GPU-originated publication uses the same monotonic rule. Shared events use a shared-memory first word plus a generation wake word; opening an exported object attaches to the same value.
- Shared-event listeners are removed and called once when the observed timeline reaches their value, including `UINT64_MAX`. For an exported event, the worker rechecks the listener list on each peer publication so a newer registration at a lower value can complete first. A bounded polling interval also observes older peers that write the value without a wake. Pending notifications stay registered for the lifetime of the event. Listener callbacks are outside the listener lock.
- A device-local event or fence is eligible for the GPU-submit pairing fast path only in the narrow shape extracted in `rn_frame_resources`: leading wait records, then work, then trailing signal records. Mid-stream waits, leading signals, trailing waits, counters and unknown records disable that path and use the synchronous/host-wait path.
- Event dependency matching is timeline-based (`signal value >= wait value`) on the same device-local event and device. A cross-process/shared event is not treated as device-only merely because it has the same value.
- Every `MTLFence` update owns a distinct ticket. A wait captured for an earlier update is not satisfied by a later update of the same fence. Fences of another device have no ticket and fail closed.
- The host fallback waits are bounded (10 s for the Metal event/fence record). Vulkan fence waits use an 8 s primary wait plus a 1 s recovery wait before timeout/device-loss handling. A timeout is not success.

## Hazard tracking and frame overlap

The frame-ring planner tracks root-resource accesses in `RNFrameResources` before async overlap is allowed:

- Texture views resolve to their root. IOSurface-backed textures also carry the surface ID so different texture objects over one surface still conflict.
- Read/read sharing is allowed. Buffer-to-buffer copies and buffer fills carry exact half-open byte ranges when the backing has no pending implicit whole-buffer zero fill; an overlapping read/write, write/read or write/write range blocks overlap, while disjoint ranges may overlap. Device-local or otherwise uninitialized backing, invalid ranges and every other buffer use are whole-object conservative, and any read/write, write/read or write/write intersection on another root or surface ID blocks overlap.
- Staging uploads and surface reads are separate hazard inputs. A later import or host-visible read must not overwrite the source an in-flight frame still uses.
- Heap-backed resources keep their heap in the hazard input. Frames that use the same heap may overlap while placements are independent; a heap marked as possibly aliasing conservatively conflicts across the heap. Any heap use disqualifies the narrower GPU-predecessor exception because that exception is limited to directly owned device-local buffer/image backing.
- CPU backing, non-zero-copy user memory, textures over client memory, unknown records, overlapping copies, split depth/stencil and operations the scanner cannot classify disable overlap rather than guessing.
- The ring is bounded by `RN_VK_FRAME_SLOTS`; synchronous users and waiters drain pending frames before more synchronous work enters.

Outside exact buffer copy/fill extents this remains object-granularity tracking. It does **not** yet model buffer/texture-copy footprints, shader byte ranges, mip/slice subresource ranges, aspects or render-stage masks. Those are explicit acceptance gaps of #12, not semantics that may be assumed from the current implementation.

## GPU dependency pairing

When a trailing signal of an already accepted producer matches a leading wait of a consumer, the consumer records the producer in `gpuPredecessors` instead of blocking the host. The consumer may overlap host-side recording only while the resource sets otherwise permit it. Its Vulkan batch begins with a broad memory barrier covering earlier writes and host writes. The matching signal is published only after the producer's retirement result is known.

Device-local, single-sample 2D color arrays and same-format views can use this path for Vulkan-encodable blits. The backing image still owns the scheduling reservation. Vulkan validates and resolves each view's mip and slice. A host mirror disqualifies the GPU wait. The `texture-dependency` case checks a nested mip/slice view copied into a different view of the same array, both cross-queue submission orders, all four subresources, row padding and guard bytes. SwiftShader also checks admission before and after creating a host mirror.

A producer failure is propagated through `gpuFailed`: a dependent frame cannot report successful dependency completion. Unconfirmed completion follows the quarantine path; the command and resources are retained rather than reclaimed while hardware ownership is unknown.

The same-command-buffer optimization recognizes only the exact signal/wait/immediate buffer-consumer pattern in `rn_gpu_wait_pair`. It uses the single Vulkan queue order plus a broad barrier. It is not a general dependency graph.

## CPU, GPU and cross-process visibility

- Host texture access (`getBytes`/`replaceRegion` and related CPU paths) waits for committed users of the root texture, with a bounded two-second wait to avoid a permanent lock inversion. This is a correctness workaround, not the final hazard model.
- No-copy/client memory is synchronized in before use and out after completion for the buffers the command actually references.
- IOSurface inputs are read-locked while host memory is imported or copied. The shared-VRAM generation, surface seed and mirror agree before the backing is advertised. If publication fails, the writer clears its old generation and restores the CPU mirror before signaling the dependency. If writeback also fails, the command reports an error. The `shared-publish-failure` software-Vulkan case verifies exact IOSurface pixels, untouched row padding and invalidated GPU authority after a refused publication (ADA-055).
- Cross-process shared events currently wake waiters through the shared-memory event word. There is no cross-process GPU fence handle or queue-ownership transfer yet.

## Barriers and workarounds that remain contractual

| Feature and boundary | Current barrier | Evidence and scope |
| --- | --- | --- |
| Buffer/image transfer and host import/export | Host or earlier device writes become visible to transfer reads. Transfer writes become visible to subsequent device access or host reads, depending on the destination. | Portable Vulkan ordering in `rn_vk.c`. Host visibility also requires successful retirement and any staged writeback. |
| Device-local event or fence on the shared Vulkan queue | `rn_vk_render_batch_resource_barrier` covers prior device and host writes to subsequent device accesses and host reads. The synchronous fence-update path submits the same barrier separately when a batch cannot absorb it. | Seeded transfers exercise the same-queue Vulkan dependency paths on SwiftShader and RX 7600. They cover the current barrier, whose minimum required scope remains open. |
| Framebuffer fetch | By-region color attachment and input attachment dependencies order reads and writes across draws. | Applicable when an input attachment participates in framebuffer fetch. The software-Vulkan lane includes exact per-pixel fetch checks. |
| Draw input between draws of a pass | `RN_VK_DRAWSYNC` orders vertex input execution. | Source records a reproduction on RX 7800 XT with RADV. Root cause and wider ASIC scope remain open. |
| Color writes before a blended draw | `RN_VK_BLENDSYNC` inserts a by-region color-output write-to-read/write barrier where an ordered-color or feedback barrier does not already cover it. | Source records rectangular corruption on RX 7600 with the Darwin RADV bridge, removed by this barrier. The root cause and applicability to other ASICs remain open. |

The draw workarounds remain enabled under their existing runtime conditions while the ASIC scope is investigated.

## Known deviations retained for later slices

- WindowServer remains synchronous by default and `commitAndWaitUntilSubmitted` waits for completion there because SkyLight can hand the composed surface to CoreDisplay immediately. This process-name selection is ADA-006/007 and remains a deviation until the display-visibility lease of #16 exists.
- Object-granularity hazards outside exact buffer copies/fills can serialize independent disjoint ranges. This is conservative but can create avoidable host waits.
- Vulkan layout transitions are mostly collapsed through the driver's general layout strategy; queue-family ownership transfer is absent because there is one queue and no cross-process queue object.
- Cancellation, device loss and quarantine are distinguished in parts of the backend, but not yet in one typed cross-layer result.
- Randomized texture dependencies and exact-pixel checks, heap aliasing under concurrent GPU access, and cross-process IOSurface generations and direct host imports still need software-Vulkan or RX 7600 evidence as applicable.

## Seeded GPU dependency graph (E2 and E3)

The `hazard-graph` case runs 32 rounds with seed `0x7600a061` in `make test-metal-software-vulkan` and `make test-metal-desktop`. Two queue producers write disjoint extents of one untracked shared buffer. A third queue waits for one or both producers and copies the selected extents. A producer queue then waits for the reader and overwrites part of the data already copied. A CPU reference checks every byte of both buffers, including untouched guards. The case varies offsets, lengths, producer order and whether the reader commits before its producers. All conflicting accesses have explicit event dependencies.

## Shared-buffer handoff and partial failure (E3)

The `shared-buffer-handoff` offscreen preflight maps the same file into two Metal clients and opens an archived shared event in the consumer. The consumer commits a wait before the producer submits a GPU fill and copy. Eight rounds compare all staged shared-buffer bytes and the consumer's guards. A ninth round submits a valid segment and then rejects an out-of-range fill in a later segment. The peer receives the first segment's exact result, retains the guard bytes and never observes the rejected segment's success value. This case forces the staged route with `RN_MTL_NOCOPY_HOST_IMPORT=0`.

The `resource-heaps` case also fills and reads back a private heap buffer, waits for its completion, then makes the allocation aliasable. A replacement at the same heap offset runs on a different queue and returns a different exact pattern with both guard words intact. This follows [Metal's heap reuse contract](https://developer.apple.com/documentation/metal/mtlresource/makealiasable%28%29), which requires the first stage to finish before reusing the allocation.

## Host checks covering this extraction (E1)

`make test-metal-command-lifecycle` exercises the command-buffer state machine, frame hazard matrix, exact and conservative buffer-range conflicts, heap alias admission, event boundaries, shared-event listener delivery, monotonic CPU/shared timeline writes, per-update fence tickets, event/fence dependency matching, producer-failure propagation, parallel-encoder fence placement and queued presentation ordering. Its cross-process case gates each peer publication on receipt of the previous callback, checking a late lower threshold, a peer write without a wake, `UINT64_MAX` and exactly-once delivery. `RN_MTL_EVENT_ADDRESS_WAIT=0 make test-metal-command-lifecycle` also exercises the polling fallback.
