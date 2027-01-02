// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026 Helemen7 and RedNavi contributors

// The user client interface of RedNaviProbe, shared by the kext and user space programs (tools/rn_test.c, later the Mesa backend).
// Every method takes and returns one struct through IOConnectCallStructMethod; the sizes are checked exactly, so a layout change
// means a new RN_UAPI_VERSION. Plain C, fixed-width types only. The method set mirrors the DRM_AMDGPU_* commands RADV uses
// (docs/M5_PLAN.md), so that a backend for Mesa's ac_drm_* layer maps one to one.
#ifndef REDNAVI_RN_UAPI_H
#define REDNAVI_RN_UAPI_H

#include <stdint.h>

#include "rn_drm_uapi.h"

#define RN_UAPI_VERSION 15

enum {
    RN_UC_INFO = 0,        // optional rn_uc_info_request, out rn_uc_info
    RN_UC_BO_CREATE = 1,   // in rn_uc_bo_create, out rn_uc_bo_info
    RN_UC_BO_FREE = 2,     // in rn_uc_bo_free
    RN_UC_SUBMIT = 3,      // in rn_uc_submit, out rn_uc_submit_result
    RN_UC_BO_WAIT = 4,     // in rn_uc_bo_wait, out rn_uc_bo_wait_result
    RN_UC_DIAG = 5,        // in rn_uc_diag_req, out rn_uc_diag
    RN_UC_WAIT_SEQ = 6,    // in rn_uc_wait_seq, out rn_uc_wait_seq_result
    RN_UC_VA_MAP = 7,      // in rn_uc_va_map
    RN_UC_VA_UNMAP = 8,    // in rn_uc_va_unmap
    RN_UC_QUEUE_RESET = 9, // out rn_uc_reset_result
    RN_UC_INFO_QUERY = 10, // in struct drm_amdgpu_info (return_pointer unused), out: the answer, as many bytes as the caller asks for in return_size
    RN_UC_SYNCOBJ_CREATE = 11,   // in rn_uc_syncobj_create, out rn_uc_syncobj_create_result
    RN_UC_SYNCOBJ_DESTROY = 12,  // in rn_uc_syncobj_destroy
    RN_UC_SYNCOBJ_WAIT = 13,     // in rn_uc_syncobj_wait, out rn_uc_syncobj_wait_result
    RN_UC_SYNCOBJ_RESET = 14,    // in rn_uc_syncobj_array
    RN_UC_SYNCOBJ_SIGNAL = 15,   // in rn_uc_syncobj_array (points: 0 signals the binary state, a point signals the timeline up to it)
    RN_UC_SYNCOBJ_QUERY = 16,    // in rn_uc_syncobj_array, out rn_uc_syncobj_array (points filled)
    RN_UC_SYNCOBJ_TRANSFER = 17, // in rn_uc_syncobj_transfer
    RN_UC_PRESENT = 19,          // in rn_uc_present, out rn_uc_present_result: show a display surface (page flip)
    RN_UC_VRAM_PEEK = 18,        // in rn_uc_vram_peek, out rn_uc_vram_peek_result (debugging: reads VRAM through the index/data registers, any offset)
    RN_UC_FB_OVERRIDE = 20,      // in: n x 24 bytes (kind, selector, result, unused, value), 0 to 16 entries: the answers RedNaviFB gives to framebuffer attributes (experiments; an empty input clears them)
    RN_UC_NATIVE_COMPUTE = 21,   // in rn_uc_native_compute, out rn_uc_native_compute_result: the driver runs the native compute into a buffer of this connection
    RN_UC_COMPUTE_CAPS = 22,     // out rn_uc_compute_caps: what a program needs to build a compute command buffer for this card
    RN_UC_IRQ_STATE = 23,        // out rn_uc_irq_state: the interrupt the driver owns for the compute queue
    RN_UC_DCN_ACQUIRE = 24,      // reserve an off-screen VRAM scanout slot for a known display IOSurface
    RN_UC_DCN_FINISH = 25,       // publish a GPU-complete scanout slot or release a failed transfer
    RN_UC_BO_IMPORT_HOST = 26,   // optional: pin a read-only range of the connection owner's task (or import a shared VRAM surface token)
    RN_UC_DCN_LAB = 27,          // optional: a batch of display-engine register and mailbox operations (rednavi_dcn_lab, administrators only)
    RN_UC_SHARED_SURFACE = 28,   // cross-process GPU-to-GPU IOSurface VRAM backing reserve/publish/query
    RN_UC_BO_USERPTR = 29,       // in rn_uc_bo_userptr, out rn_uc_bo_info: a buffer over a page-aligned range of the caller's own memory (an IOSurface's), wired for the buffer's life
    RN_UC_CAPS = 30,             // out rn_uc_caps: which of the optional interfaces below this kext has switched on
    RN_UC_BO_EXPORT = 31,        // in rn_uc_bo_export, out rn_uc_share_token
    RN_UC_BO_IMPORT = 32,        // in rn_uc_share_token, out rn_uc_bo_import_result
    RN_UC_SYNCOBJ_EXPORT = 33,   // in rn_uc_syncobj_destroy (handle), out rn_uc_share_token
    RN_UC_SYNCOBJ_IMPORT = 34,   // in rn_uc_share_token, out rn_uc_syncobj_create_result
    RN_UC_SYNCOBJ_EXPORT_FENCE = 35, // in rn_uc_syncobj_fence_export, out rn_uc_fence_ref
    RN_UC_SYNCOBJ_IMPORT_FENCE = 36, // in rn_uc_syncobj_fence_import
    RN_UC_SMU_TELEMETRY = 37,        // optional in rn_uc_smu_telemetry_req, out rn_uc_smu_telemetry (read-only SMU 13.0.7 telemetry)
    RN_UC_SMU_DPM_SET = 38,          // admin-only: in rn_uc_smu_dpm_set_req, out rn_uc_smu_dpm_set_resp (live GFXCLK soft range)
    RN_UC_RESIDENCY = 39, // optional hot handles and per-connection residency counters
    RN_UC_COUNT
};

// Connection open `type` passed to IOServiceOpen: RN_UC_TYPE_CONTROL opens a lightweight control/metadata
// connection (DCN direct scanout leases, shared IOSurface metadata) without consuming a hardware VMID or GART fence page.
#define RN_UC_TYPE_CONTROL 1u
// Connection open `type` passed to IOServiceOpen on RedNaviAccel2 (subclass of IOAccelerator) so sandboxed
// processes whose MACF policy allows (iokit-connection "IOAccelerator") can open RedNavi's user client.
#define RN_UC_TYPE_ACCEL_BRIDGE  0x524e0000u
#define RN_UC_TYPE_ACCEL_CONTROL 0x524e0001u

// A buffer is mapped into the caller with IOConnectMapMemory64(connection, handle, ...): the memory type is the handle.
// On Navi 33 one memory type is not a handle: RN_UC_MEMORY_COMPUTE_OUT is the buffer the native path computed into, the one the
// GPU wrote its result to. Its first dword holds what the GPU wrote (0x600dc0de after the native dispatch); a program that maps it
// and reads that dword has the GPU's own result in its own address space.
//
// Every non-control connection gets its own 48-bit GPU virtual address space (four levels of page table as in Linux): on Navi 33, virtual VM slots
// (up to 64) are created lazily on first RN_UC_VA_MAP and multiplexed onto the 7 hardware VMIDs (1..7) dynamically at RN_UC_SUBMIT; on Navi 32, a
// hardware VMID (1..7) is bound directly. rn_uc_info.vmid reports the currently bound hardware VMID (0 before first submit or while evicted on Navi 33).
// Command buffers are addressed in this VA space: a buffer is put there with RN_UC_VA_MAP at an address the caller picks, from the lower half
// [vm_va_start, vm_va_start + vm_va_bytes) or from the upper half, which is given in canonical form (bits 63:47 all set: 0xffff800000000000 and up, as
// DEV_INFO's high_va_offset and high_va_max say) and never crosses the hole between the halves. Only what is mapped is reachable by the GPU for this
// connection's command buffers. A command buffer (the IB of a submit) must lie in the lower half: submitting one from the upper half is refused
// (kIOReturnUnsupported). Data buffers and shader code work in both halves. Mapping is read, write and execute. The gpu_va that RN_UC_BO_CREATE returns is the
// buffer's address in the kernel's own window and is not valid in a connection's address space.

#define RN_INFO_SCANOUT_THIRD_SLOT 1u
struct rn_uc_info_request { uint32_t flags; };

struct rn_uc_info {
    uint32_t version;          // RN_UAPI_VERSION
    uint32_t doorbell_mapped;  // 1 when the compute queue can take submits
    uint64_t gart_base;        // GPU address of the window the buffers live in
    uint64_t gart_bytes;       // size of the window (addresses are never reused, see docs/COMPAT.md)
    uint64_t max_bo_bytes;
    uint32_t bo_count;         // buffers of this connection
    uint32_t bo_limit;         // buffers one connection can hold
    uint64_t vm_va_start;      // the lowest address of the lower half that can be mapped; the half ends at vm_va_start + vm_va_bytes = 2^47
    uint64_t vm_va_bytes;
    uint32_t vmid;
    uint32_t va_map_limit;     // mappings one connection can hold
    uint64_t vram_bytes;       // device-local VRAM the allocator hands out (the pool the GPU alone reaches), and what is left of it
    uint64_t vram_free;
    uint64_t vram_vis_bytes;   // VRAM the CPU reaches through the PCI aperture (RN_BO_VRAM_VISIBLE), and what is left of it
    uint64_t vram_vis_free;
    uint32_t gfx_queue;        // 1 when the graphics queue is mapped and RN_SUBMIT_GFX works
    uint32_t fb_width;         // the display scanout (RN_BO_SCANOUT): size in pixels, row pitch in bytes; 0 when RedNaviFB has no surface
    uint32_t fb_height;
    uint32_t fb_pitch;
    uint32_t fb_surfaces;      // display surfaces that fit in the current mode, including surface 0
};

// RN_UC_CAPS: which of the optional interfaces this kext has switched on. A
// bit says the kext has the interface (and its boot-arg set); the selector a
// bit names can still refuse a call, e.g. control connections cannot use
// compute VA/syncobj interfaces. 0 when nothing optional is on.
#define RN_CAP_GPU_CLOCK 1u   // RN_UC_INFO_QUERY answers AMDGPU_INFO_TIMESTAMP
#define RN_CAP_PRT 2u         // RN_UC_VA_MAP takes RN_VA_MAP_PRT / _REPLACE / _CLEAR
#define RN_CAP_SHARE 4u       // RN_UC_BO_EXPORT/IMPORT and RN_UC_SYNCOBJ_EXPORT/IMPORT/EXPORT_FENCE/IMPORT_FENCE
#define RN_CAP_SMU_TELEMETRY 8u // RN_UC_SMU_TELEMETRY reads live SMU 13.0.7 metrics/PPTable/OverDrive telemetry
#define RN_CAP_SMU_DPM_SET 16u  // RN_UC_SMU_DPM_SET adjusts GFXCLK soft min/max range (admin-only)
#define RN_CAP_DISPLAY_ROLE 32u // caller holds kernel-verified display-scanout lease authority
#define RN_CAP_DISPLAY_ROLE_ENFORCED 64u // kernel enforces RN_CAP_DISPLAY_ROLE on RN_UC_DCN_ACQUIRE/FINISH
#define RN_CAP_SHARED_SURFACE 128u // RN_UC_SHARED_SURFACE v2 (backing-proof verified cross-process VRAM sharing)
#define RN_CAP_DCN_ASYNC_FENCE 256u // RN_UC_DCN_FINISH accepts RN_DCN_FINISH_PENDING_GPU (EOP-armed async flip)
#define RN_CAP_VA_MTYPE_UC 512u    // RN_UC_VA_MAP honors RN_VA_MAP_MTYPE_UC (default host GTT is MTYPE_NC)
#define RN_CAP_COMPUTE_CHAIN 1024u // RN_UC_SUBMIT accepts ib_count 1..RN_UC_SUBMIT_MAX_IB on compute queue
#define RN_CAP_RESIDENCY 32768u // private, GPU-only, movable VRAM and RN_UC_RESIDENCY
#define RN_CAP_SDMA 2048u          // RN_UC_SUBMIT accepts RN_SUBMIT_SDMA on SDMA 6.0.2 ring 0 (opt-in via rednavi_navi33_sdma_user=1)

struct rn_uc_caps {
    uint32_t caps;            // bitmask of RN_CAP_*
    uint32_t pad;
    uint64_t reserved[3];
};

// Where a buffer lives. 0: wired host memory (the GTT domain), CPU cached, mapped by the GPU as system memory. RN_BO_VRAM: device-local VRAM, only the GPU reaches it
// (no CPU mapping, RN_UC_BO_WAIT is refused, the contents are not cleared). RN_BO_VRAM_VISIBLE: VRAM inside the PCI aperture, mapped write-combined into the caller,
// cleared on allocation; that pool is small (see vram_vis_bytes). A VRAM buffer is physically contiguous.
#define RN_BO_VRAM 1u
#define RN_BO_VRAM_VISIBLE 2u
// RN_BO_SCANOUT: not an allocation but the surface the display scans out (XRGB8888, linear, fb_pitch bytes per row, fb_height rows; docs/COMPAT.md). Any number of connections may
// hold one; the size asked for is ignored and the buffer is as large as the surface. The GPU writes it like any VRAM buffer and the CPU maps it write-combined. Freeing it frees nothing.
#define RN_BO_SCANOUT 3u
// With RN_BO_SCANOUT, rn_uc_bo_create.pad is the surface number: 0 is the desktop's surface, the one the display scans out after a mode change and that WindowServer draws into;
// 1 and 2 are further surfaces of the same size, for a program that presents on its own (rn_uc_info.fb_surfaces says how many exist in the current mode, 1 to 3). RN_UC_PRESENT
// makes the display scan out one of them; when the connection that did so closes, the display goes back to surface 0.
// On the Navi 33 without RedNaviFB (rednavi_navi33_live_scanout=1), surface 0 is the surface the system draws into and the display scans out, and surfaces 1 and 2 are the
// driver's own: asking for one of them points the display at it, so that what a program renders into it is on the screen.

#define RN_PRESENT_FRAME_DONE 0xFFFF0001u   // rn_uc_present.surface: not a flip. The caller rendered the desktop into display surface 0 itself; the accelerator's next display transaction does not copy its surface
#define RN_PRESENT_WAIT 1u     // return when the display uses the new surface (the next vertical blank), not before
#define RN_PRESENT_CHECK 2u    // also say whether the display still has the surface a second later (the system may take it back)

// The memory type of the buffer the Navi 33 native path computes into. It is
// not a handle of the connection: the driver owns it and every connection may
// map it.
#define RN_UC_MEMORY_COMPUTE_OUT 0x8000u
// Read-only mapping of this connection's 4 KB fence page (dword 0 compute, dword 2 graphics, dword 4 VCN, dword 6 SDMA).
#define RN_UC_MEMORY_FENCE_PAGE  0x8001u
// Notification port type for IOConnectSetNotificationPort: wakes on GPU EOP / queue completion.
#define RN_UC_NOTIFY_FENCE       0u

struct rn_uc_present {
    uint32_t surface;          // display surface number (rn_uc_bo_create.pad of the RN_BO_SCANOUT buffer)
    uint32_t flags;            // RN_PRESENT_*
};

// rn_uc_present_result.status
#define RN_PRESENT_OK 0u           // the display scans the surface that was asked for
#define RN_PRESENT_PENDING 1u      // the flip was still pending when the wait gave up (50 ms)
#define RN_PRESENT_REFUSED 2u      // the driver refused: the scan source of the card is not known, or the surface does not exist
#define RN_PRESENT_FAILED 3u       // the address was written but the hardware did not take it; the system's surface was given back
#define RN_PRESENT_RESTORED 4u     // the display was given back to the system's surface

struct rn_uc_present_result {
    uint32_t status;           // RN_PRESENT_*: 0 ok; 1 the flip was still pending when the wait gave up (50 ms);
                               // 2 refused; 3 the display did not take the surface; 4 the display was given back to the system
    uint32_t pad;
};

struct rn_uc_dcn_acquire {
    uint32_t iosurface_id, width, height, reserved;
};
// Optional second exact input size for RN_UC_DCN_ACQUIRE. Only the verified
// compositor may offer private linear VRAM targets from its own GPU VM.
// The returned surface numbers 4..6 (4..9 with the extended request) are opaque leases, never BO handles.
// They are not valid RN_UC_PRESENT or RN_BO_SCANOUT indices.
#define RN_CAP_DCN_TARGETS 4096u
#define RN_CAP_DCN_HOST_TARGETS 8192u // accepts the coherent variant on the control connection
#define RN_CAP_DCN_WIDE_TARGETS 16384u // coherent 72-byte input, six private destinations
#define RN_CAP_DCN_DAMAGE 65536u // optional extended six-slot ACQUIRE response
#define RN_DCN_TARGET_COUNT 6u
#define RN_DCN_TARGET_HOST_VALID 1u   // targets.reserved: READY always has a complete host image
#define RN_DCN_TARGET_BGRA8 0x42475241u
#define RN_DCN_TARGET_FIRST 4u
struct rn_uc_dcn_targets {
    uint32_t iosurface_id, width, height, pitch;
    uint32_t format, reserved;
    uint64_t gpu_va[3];
};
struct rn_uc_dcn_wide_targets {
    struct rn_uc_dcn_targets base;
    uint64_t extra_va[3];
};
struct rn_uc_dcn_lease {
    uint64_t token;
    uint32_t surface, reserved;
};
// Only requested by a negotiated coherent six-slot client. A nonzero
// reference is a read lease on another slot in the same pool until FINISH.
// No physical address or host memory crosses this interface.
struct rn_uc_dcn_comparison {
    struct rn_uc_dcn_lease lease;
    uint32_t reference, pad;
};
// Only for a READY with a read lease. reserved is 0 (unknown or large)
// or 1 + the exact changed BGRA word count after the display filter.
#define RN_DCN_DAMAGE_LIMIT 1024u
// rn_uc_dcn_finish.ready values
#define RN_DCN_FINISH_ABORT       0u   // release failed transfer without presenting
#define RN_DCN_FINISH_READY       1u   // GPU copy is already complete; presentable immediately
#define RN_DCN_FINISH_PENDING_GPU 2u   // GPU copy submitted to GFX ring; kernel arms flip on caller's GFX fence EOP
struct rn_uc_dcn_finish {
    uint64_t token;
    uint32_t surface, seed, ready, reserved;
};

// RN_BO_MOVABLE is a creation modifier for RN_BO_VRAM. The returned flags
// stay RN_BO_VRAM and gpu_va is zero. Use only client VA mappings, never an
// MC offset. System backing remains GPU-only, including after export.
#define RN_BO_MOVABLE 4u
#define RN_RESIDENCY_MAX 128u
#define RN_RESIDENCY_SET_LIMIT 1u // optional private working-set target, zero restores automatic
struct rn_uc_residency {
    uint32_t count, flags;
    uint64_t limit_bytes;
    uint32_t handles[RN_RESIDENCY_MAX]; // advisory, most recently used
};
struct rn_uc_residency_result {
    uint64_t local_bytes, system_bytes, bytes_moved, evictions, promotions, limit_bytes;
};

struct rn_uc_bo_create {
    uint64_t size;             // bytes, rounded up to 4 KB
    uint32_t flags;            // 0, RN_BO_VRAM (optionally | RN_BO_MOVABLE), RN_BO_VRAM_VISIBLE or RN_BO_SCANOUT
    uint32_t pad;
};

// RN_UC_BO_USERPTR: `addr` and `size` are 4 KB aligned and lie in the caller's address space. The buffer lives in host memory (flags 0 in the answer, no CPU mapping is made: the caller has it already),
// and is mapped with RN_UC_VA_MAP like any other. Freeing it unwires the memory; the memory itself stays the caller's.
struct rn_uc_bo_userptr {
    uint64_t addr;
    uint64_t size;
    uint32_t flags;            // 0
    uint32_t pad;
};

struct rn_uc_bo_info {
    uint32_t handle;           // 1 and up, local to the connection
    uint32_t flags;            // the placement the buffer got (0, RN_BO_VRAM or RN_BO_VRAM_VISIBLE)
    uint64_t gpu_va;
    uint64_t size;
};

// Reads up to 64 dwords of VRAM at a byte offset, by the register index/data pair (slow, for checking what a GPU write left in a device-local buffer). A VRAM buffer's gpu_va
// (rn_uc_bo_info) is its offset in VRAM.
struct rn_uc_vram_peek { uint64_t offset; uint32_t count; uint32_t pad; };
struct rn_uc_vram_peek_result { uint32_t v[64]; };

struct rn_uc_bo_free {
    uint32_t handle;
    uint32_t pad;
};

struct rn_uc_bo_import_host { uint64_t address; uint64_t size; }; // page-aligned, out rn_uc_bo_info

// Cross-connection buffer sharing (RN_CAP_SHARE, boot-arg rednavi_share=1): a
// connection exports one of its buffers and another imports it by the token,
// which then names a handle of the importing connection like RN_UC_BO_IMPORT_HOST
// does. The token is valid while any connection holds the buffer; it does not
// keep the buffer alive by itself — when the last connection frees its handle
// the buffer is destroyed and the token stops working.
struct rn_uc_share_token { uint64_t lo, hi; };

// struct amdgpu_bo_metadata as libdrm has it, plus `valid`: the kernel's own
// bookkeeping of a buffer (tiling, domains, metadata), carried across the
// export/import so the importer sees what the exporter saw.
struct rn_uc_bo_metadata {
    uint64_t flags;
    uint64_t tiling_info;
    uint32_t size_metadata;
    uint32_t valid;
    uint32_t umd_metadata[64];
};

// RN_UC_BO_EXPORT flags: take the metadata of the request as the export's
#define RN_BO_EXPORT_SET_META 1u

struct rn_uc_bo_export {
    uint32_t handle;          // a buffer of this connection
    uint32_t flags;           // 0 or RN_BO_EXPORT_SET_META
    struct rn_uc_bo_metadata meta;
};

struct rn_uc_bo_import_result {
    struct rn_uc_bo_info bo;  // the new handle of this connection
    struct rn_uc_bo_metadata meta;
};

// Asks the driver to run its own compute into a buffer of this connection: the
// GPU writes the magic 0x600dc0de into the first dword of the buffer and a
// fence behind it, and the driver waits for that fence. On Navi 33 this is the
// queue the native path mapped at boot, so the buffer of a program goes
// through exactly what the boot-time buffer went through.
struct rn_uc_native_compute {
    uint32_t handle;            // a buffer of this connection
    uint32_t pad;
};

// What a program needs to build a compute command buffer for this card: the
// addresses the SET_SH_REG packets name. The driver publishes the ones it
// uses, so a program never has to know the register map of the chip.
struct rn_uc_compute_caps {
    uint32_t pgm_lo;             // the shader program address
    uint32_t pgm_rsrc1;          // its resources (two registers)
    uint32_t pgm_rsrc3;
    uint32_t start_x;            // the workgroup the dispatch starts at (three registers)
    uint32_t num_workgroups_x;   // how many workgroups (three registers)
    uint32_t resource_limits;    // the limits and the thread management (six registers)
    uint32_t gc_base;            // the base of the GC segment
};

struct rn_uc_native_compute_result {
    uint32_t status;            // 0 ok; 1 the native path is not up; 2 the buffer is not one of this card's; 3 the dispatch did not finish
    uint32_t value;             // what the GPU wrote into the buffer
    uint32_t value_before;      // what the buffer held before the dispatch
    uint32_t fence;             // the fence the GPU wrote
    uint32_t submit_rc;         // 0 when the queue took the work
    uint32_t polls;             // how many times the fence was read while waiting
    uint64_t gpu_va;            // where the GPU wrote it
};

// Every connection has one context with one fence: each submit gets the next sequence number (1, 2, 3, ...) and the GPU writes it to a
// kernel-owned dword when the IB has finished, so a sequence number is done when the fence has reached it. Sequence numbers are 32 bits and
// compared modulo 2^32; a submit that is refused (ring full, bad address) does not use one.
struct rn_uc_va_map {
    uint32_t handle;
    uint32_t flags;            // 0, or RN_VA_MAP_* (only with the rednavi_navi33_prt boot-arg on a connection with a VMID)
    uint64_t va;               // 4 KB aligned, inside the window, not overlapping another mapping
    uint64_t offset;           // into the buffer, 4 KB aligned
    uint64_t size;             // 4 KB aligned, offset + size within the buffer
};

// rn_uc_va_map.flags beyond 0 (RN_CAP_PRT in rn_uc_caps):
//   RN_VA_MAP_PRT     handle 0, offset 0: an unbacked range; the GPU reads zero from it and its writes are dropped (Linux AMDGPU_VM_PAGE_PRT)
//   RN_VA_MAP_REPLACE whatever is mapped inside [va, va+size) is removed first (mappings that straddle the range are trimmed or split), then this mapping is made
//   RN_VA_MAP_CLEAR   handle 0, offset 0, alone: only the removal
// Valid combinations are PRT, REPLACE, PRT|REPLACE and CLEAR.
#define RN_VA_MAP_PRT      1u
#define RN_VA_MAP_REPLACE  2u
#define RN_VA_MAP_CLEAR    4u
#define RN_VA_MAP_MTYPE_UC 8u      // map host/GTT BO pages uncached (AMDGPU_VM_MTYPE_UC) instead of default MTYPE_NC

struct rn_uc_va_unmap {
    uint64_t va;               // exactly the va and size of one mapping
    uint64_t size;
};

// Synchronisation objects, after DRM's (drm_syncobj_*), per connection: a handle names an object of this connection. One object has a binary state
// (point 0: signaled or not) and a timeline (points above 0, a 64-bit value that only grows). Work that signals an object does it when its fence is done:
// `rn_uc_sync_ref` is drm_amdgpu_cs_chunk_syncobj (handle, flags, point) and goes in a submit as a wait before the IB or a signal after it.
// Arrays are inline, up to RN_UC_SYNC_MAX entries, where DRM passes a pointer.
#define RN_UC_SYNC_MAX 16
#define RN_UC_SYNCOBJ_CREATE_SIGNALED 1u                 // DRM_SYNCOBJ_CREATE_SIGNALED
#define RN_UC_SYNCOBJ_WAIT_ALL 1u                        // DRM_SYNCOBJ_WAIT_FLAGS_WAIT_ALL
#define RN_UC_SYNCOBJ_WAIT_FOR_SUBMIT 2u                 // DRM_SYNCOBJ_WAIT_FLAGS_WAIT_FOR_SUBMIT: wait for work to be attached first
#define RN_UC_SYNCOBJ_WAIT_AVAILABLE 4u                  // DRM_SYNCOBJ_WAIT_FLAGS_WAIT_AVAILABLE: work attached is enough, it need not be done

struct rn_uc_syncobj_create { uint32_t flags; uint32_t pad; };
struct rn_uc_syncobj_create_result { uint32_t handle; uint32_t pad; };
struct rn_uc_syncobj_destroy { uint32_t handle; uint32_t pad; };

struct rn_uc_syncobj_wait {
    int64_t timeout_nsec;      // relative, at most 10 s, 0 only looks
    uint32_t count;            // handles
    uint32_t flags;            // RN_UC_SYNCOBJ_WAIT_*
    uint32_t handles[RN_UC_SYNC_MAX];
    uint64_t points[RN_UC_SYNC_MAX];   // 0: the binary state
};
struct rn_uc_syncobj_wait_result { uint32_t first_signaled; uint32_t pad; };

struct rn_uc_syncobj_array {
    uint32_t count;
    uint32_t flags;
    uint32_t handles[RN_UC_SYNC_MAX];
    uint64_t points[RN_UC_SYNC_MAX];
};

struct rn_uc_syncobj_transfer {
    uint32_t src_handle, dst_handle;
    uint64_t src_point, dst_point;
    uint32_t flags, pad;
};

// Cross-connection syncobj sharing and fence references (RN_CAP_SHARE,
// boot-arg rednavi_share=1): a syncobj can be exported to a token another
// connection imports, so that work submitted by either connection signals and
// waits on the same object. The fence selectors are the sync-file stand-in:
// RN_UC_SYNCOBJ_EXPORT_FENCE turns a point of an object into a reference to
// the work behind it (owner connection + sequence number), and
// RN_UC_SYNCOBJ_IMPORT_FENCE makes another object wait on that work. A forged
// reference can only make the importer wait on another connection's progress
// or see "done" — it cannot make work run.

// rn_uc_fence_ref.state
#define RN_FENCE_SIGNALED 0u
#define RN_FENCE_PENDING 1u

struct rn_uc_fence_ref {
    uint32_t owner;           // the ownerTag of the connection the sequence number belongs to
    uint32_t seq;             // that connection's fence sequence
    uint32_t state;           // RN_FENCE_*
    uint32_t pad;
};

struct rn_uc_syncobj_fence_export {
    uint32_t handle;
    uint32_t flags;           // 0
    uint64_t point;           // 0: the binary state; above 0: the timeline at that point
};

struct rn_uc_syncobj_fence_import {
    uint32_t handle;
    uint32_t pad;
    struct rn_uc_fence_ref fence;
};

struct drm_amdgpu_cs_chunk_syncobj_ref {                  // drm_amdgpu_cs_chunk_syncobj, field for field
    uint32_t handle;
    uint32_t flags;
    uint64_t point;
};
typedef struct drm_amdgpu_cs_chunk_syncobj_ref rn_uc_sync_ref;

#define RN_UC_SUBMIT_SYNC_MAX 8
// rn_uc_submit.flags:
//   0              compute queue (bits 31:30 == 00, fence at dword 0)
//   RN_SUBMIT_GFX  graphics queue (bits 31:30 == 10 / 0x80000000, fence at dword 2)
//   RN_SUBMIT_VCN  VCN 4.0 unified video queue (bits 31:30 == 11 / 0xc0000000, fence at dword 4; opt-in via rednavi_navi33_vcn=1)
//   RN_SUBMIT_SDMA SDMA 6.0.2 transfer queue (bits 31:30 == 01 / 0x40000000, fence at dword 6; opt-in via rednavi_navi33_sdma_user=1)
// Work on different queues is not ordered: wait for the sequence number (or a syncobj it signals) before depending on it.
#define RN_SUBMIT_GFX  1u
#define RN_SUBMIT_VCN  2u
#define RN_SUBMIT_SDMA 4u

// The IBs of one job. On Linux the preamble and the command stream are one job: amdgpu_sched_run_job writes every IB of the chain into the
// ring under one lock, so that nothing of another client can come between them. Here they are one job too: one frame, one CONTEXT_CONTROL
// and one INDIRECT_BUFFER packet per IB of the chain. Sent one by one, another client's job could come between the preamble and the command
// stream, and the command stream then ran under the context of the other client: the ring carries a CONTEXT_CONTROL per job, and its load
// flags are only set when the VMID changed since the last job, so the context of the first job was gone. The frame came out empty.
#define RN_UC_SUBMIT_MAX_IB 4

// On Navi 33 map CPU-rewritten host IBs (including chains) with
// RN_VA_MAP_MTYPE_UC after checking RN_CAP_VA_MTYPE_UC. A completed fence
// permits reuse but does not make a cached command fetch see new CPU writes.
// Ordinary payload mappings can keep their default memory type.
struct rn_uc_submit {
    uint64_t ib_va;            // inside one mapping of this connection
    uint32_t ib_dwords;
    uint32_t flags;            // 0
    uint32_t in_count;         // syncobjs to wait for before the IB runs (the CPU waits before the packets go to the ring, at most 10 s)
    uint32_t out_count;        // syncobjs the IB signals when it is done (at their point)
    rn_uc_sync_ref in[RN_UC_SUBMIT_SYNC_MAX];
    rn_uc_sync_ref out[RN_UC_SUBMIT_SYNC_MAX];
    uint64_t chain_va[RN_UC_SUBMIT_MAX_IB - 1];    // the rest of the chain, after the first IB
    uint32_t chain_dwords[RN_UC_SUBMIT_MAX_IB - 1];
    uint32_t ib_count;         // how many IBs the job has: 1 (only ib_va) to RN_UC_SUBMIT_MAX_IB
    uint32_t pad;
};

struct rn_uc_submit_result {
    uint32_t seq;
    uint32_t pad;
};

struct rn_uc_wait_seq {
    uint32_t seq;              // a sequence number a submit returned (a later one is refused)
    uint32_t timeout_ms;       // 0: only look (a fence status query); at most 10000
};

// A shader that hangs or faults can leave the compute queue stuck. When a wait for a sequence number ran for rednavi_hang_ms (boot-arg, default 8000) without
// the fence moving, the kernel resets the queue (as Linux resets a hung kernel compute queue through the MES): everything in the ring and running is
// dropped, the fences of all connections jump to their last submitted number so that nobody waits for good, and the numbers that did not complete are
// reported as lost to the connection that owned them (RN_UC_SEQ_LOST, from wait_seq). The queue is usable again afterwards. RN_UC_QUEUE_RESET asks for
// the same reset right away, for a client that has its own watchdog.
#define RN_UC_SEQ_DONE 0
#define RN_UC_SEQ_LOST 1
struct rn_uc_wait_seq_result {
    uint32_t reached;
    uint32_t signaled;         // the fence value now: every sequence number up to it is done
    uint32_t status;           // RN_UC_SEQ_DONE, or RN_UC_SEQ_LOST: reached because the queue was reset, the work did not (all) run
    uint32_t served_by_irq;    // 1 when the hardware interrupt of the queue ended the wait (the driver owns that interrupt)
};

// RN_UC_RESET_UNSUPPORTED: this card has no reset for this queue. On Navi 33 the compute queue belongs to the MES and the reset that drives the
// Navi 32 SDMA queue does not exist on the card, so the request is refused and nothing is touched. The work that was queued is reported as lost
// by RN_UC_WAIT_SEQ instead (RN_UC_SEQ_LOST).
#define RN_UC_RESET_UNSUPPORTED 0xfeu
struct rn_uc_reset_result {
    uint32_t status;           // 0: the queue was reset and mapped again; RN_UC_RESET_UNSUPPORTED: this card has no reset for it; otherwise the step that failed (see rn_compute_queue_reset in gfx11.cpp)
    uint32_t resets;           // resets since boot
    uint32_t lost_from;        // this connection's sequence numbers lost in the reset, from..to; none when lost_from > lost_to
    uint32_t lost_to;
};

// The interrupt the driver owns for the compute queue on Navi 33. The card
// raises the end-of-pipe interrupt of the compute pipe when the queue has
// finished a job. The driver owns that interrupt (the ring of the interrupt
// handler in the GART window, the interrupt enabled in the pipe, an
// interrupt source attached to the card), and the wait for a fence ends on
// it. Without the owner the wait reads the fence word, as it always did.
struct rn_uc_irq_state {
    uint32_t owner_up;        // 1 when the driver owns the interrupt of the compute queue
    uint32_t msi;             // 1 when it is delivered as a message-signalled interrupt
    uint32_t interrupts;      // the interrupts the platform delivered
    uint32_t eop;             // the end-of-pipe interrupts among them
    uint32_t ring_entries;    // the entries the card wrote into the ring, whoever read them
    uint32_t last_client;     // the client of the last entry (0x14: GRBM_CP)
    uint32_t last_src;        // the source of the last entry (181: CP_EOP_INTERRUPT)
    uint32_t last_ring_id;
    uint32_t last_data0;      // the doorbell offset the interrupt carries
    uint32_t waits_by_irq;    // the waits the interrupt served
    uint32_t waits_total;     // the waits altogether
    uint32_t ih_rb_cntl;      // the ring control register of the interrupt handler
    uint32_t me_int_cntl;     // CP_ME1_PIPE0_INT_CNTL
};

struct rn_uc_bo_wait {
    uint32_t handle;
    uint32_t offset;           // byte offset of a dword
    uint32_t value;            // wait until the dword equals it
    uint32_t timeout_ms;       // at most 10000
};

struct rn_uc_bo_wait_result {
    uint32_t reached;
    uint32_t pad;
};

#define RN_UC_DIAG_CLEAR_FAULT 1u   // after reading, clear the latched GCVM_L2_PROTECTION_FAULT_STATUS (it keeps the first fault until then)
struct rn_uc_diag_req {
    uint32_t flags;
    uint32_t pad;
};

struct rn_uc_diag {
    uint32_t hqd_rptr, hqd_wptr, hqd_active, cp_stat;
    uint32_t fault_status, fault_addr_lo, fault_addr_hi, ring_wptr;
    uint32_t sdma0_version, grbm_status, rlc_gpm_stat;
    uint32_t hqd_doorbell_control, cp_pq_status, doorbell_range_lower, doorbell_range_upper, doorbell_aper_en;
    uint32_t pq_base, pq_control, mqd_base;
    uint32_t ring_rptr_word, ring_wptr_word, driver_wptr, ring_full_waits;
    uint32_t seq_submitted, seq_signaled;     // this connection's context
    uint32_t flush_failures, flush_last_ack;  // TLB flushes (engine 17) whose acknowledge never came, and the last acknowledge register read
    uint32_t queue_resets, gfx_queue_resets;  // resets of the compute and of the graphics queue since boot (all connections)
    uint32_t gfx_rptr, gfx_wptr;              // the graphics ring's read pointer word and the dwords written to it (modulo 2^32)
};

// The laboratory switch of the display engine (checkpoint 0.0.118): one call runs a batch of register reads and
// writes, waits and delays, reads and writes of the DMCUB mailbox in VRAM, and a retime of the head. It exists so
// that a mode set can be prototyped from user space without a kext change for every experiment. It is off unless
// the boot-arg rednavi_dcn_lab names a level (1: registers, 2: plus arbitrary VRAM writes below the last 256 bytes
// of VRAM), and every call needs an administrator whatever rednavi_uc_anyone says. Reading the registers of a
// display block that is not clocked can hang the machine.
#define RN_DCN_LAB_MAX 128
#define RN_DCN_LAB_READ 0u        // v = the register
#define RN_DCN_LAB_WRITE 1u       // mask 0xffffffff: plain write of value, v = value. Otherwise read, write (old & ~mask) | (value & mask), v = old. mask 0 is refused
#define RN_DCN_LAB_WAIT 2u        // poll until (register & mask) == (value & mask), at most timeout_us (1 to 500000); v = the last value read. A timeout stops the batch (status 1)
#define RN_DCN_LAB_DELAY 3u       // value = microseconds, at most 100000
#define RN_DCN_LAB_VRAM_READ 4u   // v = the dword of VRAM at byte offset (hi << 32) | reg
#define RN_DCN_LAB_VRAM_WRITE 5u  // value to the dword of VRAM at byte offset (hi << 32) | reg; only inside the mailbox window of the DMCUB
#define RN_DCN_LAB_RETIME 6u      // measure the timing of pipe 0 again and publish it; v = the new frame period in ns (low 32 bits). A failure stops the batch (status 2)
struct rn_uc_dcn_lab_op {
    uint32_t op;
    uint32_t reg;          // READ/WRITE/WAIT: (segment << 16) | offset in dwords; segment is 1 or 2 (the base index of the display engine in the discovery table), offset below 0x4000. VRAM_*: low half of the byte offset
    uint32_t value;
    uint32_t mask;
    uint32_t timeout_us;   // WAIT only, else 0
    uint32_t hi;           // VRAM_* only: high half of the byte offset, else 0
};
struct rn_uc_dcn_lab_result {
    uint32_t done;         // how many operations completed
    uint32_t status;       // 0: all done. 1: a WAIT timed out. 2: RETIME failed. The operation at index `done` is the one that failed
    uint32_t v[RN_DCN_LAB_MAX];
};

// Cross-process GPU-to-GPU IOSurface VRAM sharing.
// A page-aligned synthetic host-import token (bit 62 set, above user canonical VA 1<<47)
// lets RADV import the shared device-local VRAM BO through VK_EXT_external_memory_host -> RN_UC_BO_IMPORT_HOST
// without modifying or rebuilding the Mesa RADV ICD.
#define RN_SHARED_SURFACE_HOST_TAG (1ull << 62)
// Hardened v2 per-connection grant token (bits 62 and 61 set, 4 KB aligned).
// Issued by RN_UC_SHARED_SURFACE v2 only after verifying the caller task's live
// IOSurface backing page mapping; RN_UC_BO_IMPORT_HOST accepts a grant token
// strictly on the connection that earned it.
#define RN_SHARED_SURFACE_GRANT_TAG ((1ull << 62) | (1ull << 61))
static inline uint64_t rn_shared_surface_token(uint32_t iosurface_id, uint32_t plane) {
    return RN_SHARED_SURFACE_HOST_TAG | ((uint64_t)(plane & 0xffu) << 44) | ((uint64_t)iosurface_id << 12);
}

enum {
    RN_SHARED_SURF_QUERY   = 0u,
    RN_SHARED_SURF_RESERVE = 1u,
    RN_SHARED_SURF_PUBLISH = 2u,
    RN_SHARED_SURF_RELEASE = 3u,
};

// rn_uc_shared_surface_resp_v2.flags
#define RN_SHARED_SURF_FLAG_CONSUMER_ACTIVE 1u // a distinct verified connection has queried this published surface

// Legacy lab-only request/response (32/16 bytes, gated on rednavi_surface_share_lab=1 + admin).
struct rn_uc_shared_surface_req {
    uint32_t op;
    uint32_t iosurface_id;
    uint32_t plane;
    uint32_t format;
    uint32_t width;
    uint32_t height;
    uint32_t bytes;
    uint32_t iosurface_seed;
};

struct rn_uc_shared_surface_resp {
    uint32_t status;
    uint32_t bo_bytes;
    uint64_t generation;
};

// Hardened v2 request/response on RN_UC_SHARED_SURFACE (48/32 bytes, dispatched by exact size).
// Caller supplies the live userland IOSurface base address and page-rounded allocation size
// in its own task so the kernel can resolve physical backing page frames to prove possession
// across standard non-admin clients and WindowServer.
struct rn_uc_shared_surface_req_v2 {
    uint32_t op;
    uint32_t iosurface_id;
    uint32_t plane;
    uint32_t format;
    uint32_t width;
    uint32_t height;
    uint32_t bytes;
    uint32_t iosurface_seed;
    uint64_t backing_addr;
    uint64_t backing_bytes;
};

struct rn_uc_shared_surface_resp_v2 {
    uint32_t status;
    uint32_t bo_bytes;
    uint64_t generation;
    uint64_t import_token;
    uint32_t flags;
    uint32_t pad;
};

// Read-only SMU 13.0.7 telemetry snapshot (RN_UC_SMU_TELEMETRY).
// Valid on Navi 33 once PMFW setup has completed; allowed on RN_UC_TYPE_CONTROL.
#define RN_SMU_TELEMETRY_REFRESH_TABLES 1u

#define RN_SMU_TEL_METRICS     1u
#define RN_SMU_TEL_PPTABLE     2u
#define RN_SMU_TEL_OVERDRIVE   4u
#define RN_SMU_TEL_IF_VER_OK   8u
#define RN_SMU_TEL_QUARANTINED 16u
#define RN_SMU_TEL_DPM         32u

struct rn_uc_smu_telemetry_req {
    uint32_t flags;           // 0 or RN_SMU_TELEMETRY_REFRESH_TABLES
    uint32_t pad;
};

struct rn_uc_smu_telemetry {
    uint32_t valid_mask;      // bitmask of RN_SMU_TEL_*
    int32_t  metrics_rc;
    int32_t  pptable_rc;
    int32_t  overdrive_rc;

    uint32_t smu_version;
    uint32_t driver_if_version;
    uint32_t running_features_lo;
    uint32_t running_features_hi;
    uint32_t metrics_counter;
    uint32_t throttler_mask;

    // Current clocks (MHz)
    uint32_t curr_gfxclk_mhz;
    uint32_t curr_socclk_mhz;
    uint32_t curr_uclk_mhz;
    uint32_t curr_fclk_mhz;
    uint32_t curr_vclk0_mhz;
    uint32_t curr_dclk0_mhz;

    // Average clocks (MHz)
    uint16_t avg_gfxclk_target_mhz;
    uint16_t avg_gfxclk_pre_ds_mhz;
    uint16_t avg_gfxclk_post_ds_mhz;
    uint16_t avg_uclk_pre_ds_mhz;
    uint16_t avg_uclk_post_ds_mhz;
    uint16_t avg_fclk_pre_ds_mhz;

    // Activity (%), power (W), and voltage (mV)
    uint16_t gfx_activity_pct;
    uint16_t uclk_activity_pct;
    uint16_t vcn0_activity_pct;
    uint16_t vcn1_activity_pct;
    uint16_t avg_socket_power_w;
    uint16_t avg_board_power_w;
    uint16_t avg_vddgfx_mv;
    uint16_t avg_vddsoc_mv;
    uint16_t avg_vmemp_mv;

    // Temperatures (degrees C)
    uint16_t temp_edge_c;
    uint16_t temp_hotspot_c;
    uint16_t temp_mem_c;
    uint16_t temp_vrgfx_c;
    uint16_t temp_vrsoc_c;
    uint16_t temp_vrmem0_c;
    uint16_t temp_vrmem1_c;
    uint16_t temp_fan_intake_c;

    // Fan & PCIe
    uint16_t avg_fan_rpm;
    uint8_t  avg_fan_pwm_pct;
    uint8_t  pcie_rate;
    uint8_t  pcie_width;
    uint8_t  pad0;

    // ComboPPTable / SkuTable thermal & fan baseline
    uint32_t pp_sku_version;
    uint16_t pp_format_id;
    uint16_t pp_table_size;
    uint16_t pp_sw_shutdown_temp_c;
    uint16_t pp_ppt_limit_ac_w;
    uint16_t pp_temp_limit_edge_c;
    uint16_t pp_temp_limit_hotspot_c;
    uint16_t pp_temp_limit_mem_c;
    uint16_t pp_hw_ctf_limit_c;
    uint16_t pp_fan_stop_temp_edge_c;
    uint16_t pp_fan_start_temp_edge_c;
    uint16_t pp_fan_stop_temp_hotspot_c;
    uint16_t pp_fan_start_temp_hotspot_c;
    uint16_t pp_fan_pwm_min;
    uint16_t pp_fan_max_rpm;
    uint16_t pp_acoustic_target_rpm;
    uint16_t pp_acoustic_limit_rpm;
    uint16_t pp_fan_target_temp_edge_c;
    uint16_t pp_fan_target_temp_hotspot_c;
    uint8_t  pp_format_rev;
    uint8_t  pp_table_rev;
    uint8_t  pp_fan_zero_rpm_en;
    uint8_t  pad1;

    // OverDriveTable fan baseline (read-only)
    uint32_t od_feature_mask;
    uint8_t  od_fan_pwm_points[6];
    uint8_t  od_fan_temp_points[6];
    uint16_t od_fan_min_pwm;
    uint16_t od_acoustic_target_rpm;
    uint16_t od_acoustic_limit_rpm;
    uint16_t od_fan_target_temp_c;
    uint8_t  od_fan_zero_rpm_en;
    uint8_t  od_fan_zero_rpm_stop_temp_c;
    uint8_t  od_fan_mode;
    uint8_t  od_max_op_temp_c;

    // Cached DPM min/max clock ranges (MHz) and active GFXCLK soft cap
    uint16_t dpm_gfx_min_mhz, dpm_gfx_max_mhz;
    uint16_t dpm_soc_min_mhz, dpm_soc_max_mhz;
    uint16_t dpm_uclk_min_mhz, dpm_uclk_max_mhz;
    uint16_t dpm_fclk_min_mhz, dpm_fclk_max_mhz;
    uint8_t  dpm_gfx_count, dpm_soc_count, dpm_uclk_count, dpm_fclk_count;
    uint16_t active_gfxclk_soft_min_mhz, active_gfxclk_soft_max_mhz;
    uint8_t  gov_enabled;          // 1 when dynamic GFXCLK governor is active
    uint8_t  gov_tier;             // current governor tier index
    uint8_t  gov_busy_pct;         // last measured GPU busy duty cycle (0..100%)
    uint8_t  gov_pad;
    uint16_t gov_target_mhz;       // current governor target GFXCLK soft max (MHz)
    uint16_t gov_transitions;      // total governor frequency transitions
};

// Admin-only live GFXCLK soft min/max, governor, and PPT power limit control (RN_UC_SMU_DPM_SET).
// 0 for min_mhz or max_mhz restores the hardware DPM min/max or keeps existing governor range.
// With RN_SMU_DPM_SET_PPT_LIMIT, min_mhz carries the requested PPT power cap in Watts;
// resp.soft_min_rc returns the raw SMU errno (0 on success) and resp.soft_max_rc returns
// the raw PMFW mailbox response (PPSMC_Result_*).
#define RN_SMU_DPM_SET_GFX_RANGE   1u
#define RN_SMU_DPM_SET_GOV_ENABLE  2u
#define RN_SMU_DPM_SET_GOV_DISABLE 3u
#define RN_SMU_DPM_SET_PPT_LIMIT   4u

// Additive RN_UC_INFO_QUERY query ID for per-client GPU reset status (AMDGPU_CTX_OP_QUERY_STATE2).
// Returns struct rn_uc_reset_state (16 bytes) without altering RN_UAPI_VERSION 15 struct sizes.
#define RN_INFO_QUERY_RESET_STATE  0x524E0001u
struct rn_uc_reset_state {
    uint32_t flags;      // 0 none, 1 guilty, 2 innocent, 3 unknown
    uint32_t guilty;     // cumulative guilty resets for this connection
    uint32_t innocent;   // cumulative innocent resets for this connection
    uint32_t vram_lost;  // global device reset/vram-lost generation counter
};

struct rn_uc_smu_dpm_set_req {
    uint32_t flags;           // RN_SMU_DPM_SET_GFX_RANGE
    uint32_t min_mhz;         // 0 = hardware DPM min
    uint32_t max_mhz;         // 0 = hardware DPM max
    uint32_t pad;
};

struct rn_uc_smu_dpm_set_resp {
    int32_t  soft_min_rc;
    int32_t  soft_max_rc;
    uint32_t applied_min_mhz;
    uint32_t applied_max_mhz;
    uint32_t hw_min_mhz;
    uint32_t hw_max_mhz;
    uint32_t quarantined;
    uint32_t pad;
};

#endif
