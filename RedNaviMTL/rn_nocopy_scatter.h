// SPDX-License-Identifier: BSD-3-Clause
// Included by compute.m after the no-copy and queue admission helpers.
// Keep many small external-host copies out of the GPU submit/fence path.
// A plan covers the ENTIRE command buffer: no fence, callback, alias, other
// binding, or dependent write may hide among the records. A stale plan is
// never carried across queuing; build it again after the ordinary preflight.
#pragma once

typedef struct {
    NSUInteger sourceLo, sourceHi, destinationLo, destinationHi;
    size_t count, bytes;
} RNImportScatter;

static BOOL rn_import_scatter_shape(NSArray *records, RNImportScatter *plan) {
    // The encoder packs at most 64 regions per RNBlit. Bound parsing and
    // staging independently of the size of either backing allocation.
    if (records.count < 2 || records.count > 32) return NO;
    RNBlit *first = records.firstObject;
    if (![first isKindOfClass:[RNBlit class]] || first->kind != 3 || !first->regionCount) return NO;
    RedNaviMTLBuffer *src = first->sb, *dst = first->db;
    if (!rn_blit_coalesce_buffer(src) || !rn_blit_coalesce_buffer(dst) ||
        !src->userZeroCopy || !dst->userZeroCopy || !src->callerBacked || !dst->callerBacked ||
        src->b == dst->b || src->dev != dst->dev ||
        !src->userVmObj || !dst->userVmObj || src->userVmObj == dst->userVmObj) return NO;

    RNImportScatter p = {.sourceLo = NSUIntegerMax};
    for (RNBlit *op in records) {
        if (![op isKindOfClass:[RNBlit class]] || op->kind != 3 || op->sb != src || op->db != dst ||
            !op->regions || !op->regionCount || op->regionCount > RN_VK_BUFFER_COPY_REGIONS) return NO;
        for (unsigned i = 0; i < op->regionCount; i++) {
            const rn_vk_buffer_copy_region r = op->regions[i];
            if (!r.size || r.size > (64u << 10) - p.bytes ||
                !rn_blit_range_fits(src, r.src_off, r.size) || !rn_blit_range_fits(dst, r.dst_off, r.size) ||
                r.dst_off < p.destinationHi) return NO;
            if (!p.count) p.destinationLo = r.dst_off;
            p.destinationHi = r.dst_off + r.size;
            p.sourceLo = MIN(p.sourceLo, r.src_off);
            p.sourceHi = MAX(p.sourceHi, r.src_off + r.size);
            p.bytes += r.size;
            p.count++;
        }
    }
    if (p.count < 128 || p.sourceHi - p.sourceLo > MIN(2 * p.bytes, 64u << 10) ||
        p.destinationHi - p.destinationLo > MIN(2 * p.bytes, 64u << 10)) return NO;
    *plan = p;
    return YES;
}

// Until the live A/B and large-transfer controls pass, leave the existing
// path unchanged unless this process requests the experiment explicitly.
static BOOL rn_import_scatter_enabled(void) {
    static dispatch_once_t once;
    static BOOL enabled;
    dispatch_once(&once, ^{
        const char *value = getenv("RN_MTL_NOCOPY_SCATTER");
        enabled = value && !strcmp(value, "1");
    });
    return enabled;
}

static BOOL rn_import_scatter_queue_safe(RedNaviMTLCommandBuffer *cb) {
    return cb->executionQueue && !cb->presents.count && !cb->legacyFrame &&
        !cb->scheduledHandlersDone && !cb->completedHandlersDone && !cb->usedResources.count &&
        !cb->residencySnapshots.count && !cb->errorOptions_ && !frameOverlapDisabled &&
        !(atomic_load_explicit(&cb->stateBits, memory_order_acquire) & 8u) &&
        !atomic_load_explicit(&g_pendingFrameCount, memory_order_acquire) &&
        !atomic_load_explicit(&g_managed_dirty, memory_order_acquire) &&
        !atomic_load_explicit(&cb->usesIndirectCommands, memory_order_relaxed);
}

static BOOL rn_import_scatter_candidate(RedNaviMTLCommandBuffer *cb, RNImportScatter *plan) {
    if (!atomic_load_explicit(&g_nocopy_active, memory_order_acquire) ||
        cb->records.count < 2 || !rn_import_scatter_enabled() || !rn_import_scatter_queue_safe(cb) ||
        rn_env_flags()->serialSurfaceCopy || !rn_import_scatter_shape(cb->records, plan)) return NO;
    RNBlit *first = cb->records.firstObject;
    return rn_vk_buffer_is_external_host(first->sb->b) && rn_vk_buffer_is_external_host(first->db->b);
}

static BOOL rn_import_scatter_mapping(RedNaviMTLBuffer *buffer, uint8_t *ptr, NSUInteger lo,
                                      NSUInteger hi, vm_prot_t access) {
    if (!ptr || rn_buf_user_gone(buffer) || rn_buf_user_ptr(buffer) != ptr) return NO;
    vm_region_submap_short_info_data_64_t info;
    return rn_plain_vm_region(ptr + lo, hi - lo, access, &info) == buffer->userVmObj &&
        info.offset == buffer->userVmOffset + (memory_object_offset_t)lo;
}

// 0 declines before any destination write, 1 completes, -1 fails without replay.
// Consume a dense source snapshot, but publish ONLY the original destination
// spans. Never memcpy into caller memory or publish the holes between spans.
static int rn_run_import_scatter(NSArray *records, const RNImportScatter *p) {
    RNBlit *first = records.firstObject;
    RedNaviMTLBuffer *src = first->sb, *dst = first->db;
    uint8_t *sp = rn_buf_user_ptr(src), *dp = rn_buf_user_ptr(dst);
    if (!rn_import_scatter_mapping(src, sp, p->sourceLo, p->sourceHi, VM_PROT_READ) ||
        !rn_import_scatter_mapping(dst, dp, p->destinationLo, p->destinationHi, VM_PROT_READ | VM_PROT_WRITE))
        return 0; // e.g. sparse hole: the ordinary path validates just its touched spans
    const size_t size = p->sourceHi - p->sourceLo;
    uint8_t *snapshot = malloc(size);
    if (!snapshot) return 0;
    const uint64_t start = rn_profile_start();
    int result = 1;
    if (!rn_copy_from_caller(snapshot, sp + p->sourceLo, size)) {
        rn_range_cache_invalidate(sp + p->sourceLo, size);
        rn_caller_transfer_failed(src, sp + p->sourceLo, size, YES);
        result = -1;
    } else if (!rn_import_scatter_mapping(src, sp, p->sourceLo, p->sourceHi, VM_PROT_READ) ||
               !rn_import_scatter_mapping(dst, dp, p->destinationLo, p->destinationHi, VM_PROT_READ | VM_PROT_WRITE)) {
        result = -1;
    } else {
        for (RNBlit *op in records) {
            for (unsigned i = 0; i < op->regionCount; i++) {
                const rn_vk_buffer_copy_region r = op->regions[i];
                if (rn_buf_user_gone(dst) || !rn_copy_user_chunks(snapshot + (r.src_off - p->sourceLo),
                                                                  dp + r.dst_off, r.size, NO)) {
                    rn_range_cache_invalidate(dp + r.dst_off, r.size);
                    rn_caller_transfer_failed(dst, dp + r.dst_off, r.size, NO);
                    result = -1;
                    break;
                }
            }
            if (result < 0) break;
        }
    }
    free(snapshot);
    rn_profile_end("nocopy", "import_scatter", start, p->bytes, result < 0 ? -1 : 0);
    return result;
}
