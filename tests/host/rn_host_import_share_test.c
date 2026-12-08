// SPDX-License-Identifier: BSD-3-Clause
#include "rn_host_import_share.h"
#include <assert.h>
#include <stdio.h>

int main(void) {
    // 1. Planar span selection: Y and UV both pick mapped_allocation so they share one USERPTR BO.
    const size_t max_bytes = 256u << 20;
    const size_t alloc_1080p = 3133440u; // page-aligned NV12 1080p allocation
    const size_t y_bytes = 2076672u;
    const size_t uv_tail_bytes = 3112960u;
    assert(rn_host_import_choose_bytes(1, y_bytes, alloc_1080p, max_bytes) == alloc_1080p);
    assert(rn_host_import_choose_bytes(1, uv_tail_bytes, alloc_1080p, max_bytes) == alloc_1080p);
    // Non-planar keeps exact plane_bytes.
    assert(rn_host_import_choose_bytes(0, y_bytes, alloc_1080p, max_bytes) == y_bytes);
    // Fallback when mapped_allocation exceeds max_import_bytes but plane_bytes fits.
    assert(rn_host_import_choose_bytes(1, y_bytes, alloc_1080p, 2500000u) == y_bytes);
    // Invalid bounds return 0.
    assert(rn_host_import_choose_bytes(1, 0, alloc_1080p, max_bytes) == 0);
    assert(rn_host_import_choose_bytes(1, alloc_1080p + 4096u, alloc_1080p, max_bytes) == 0);
    assert(rn_host_import_choose_bytes(0, y_bytes, alloc_1080p, y_bytes - 4096u) == 0);

    // 2. Shared read-only host-import refcount table and unique cache-byte accounting.
    rn_host_import_table tbl;
    rn_host_import_table_init(&tbl);
    int fake_buf_a = 1, fake_buf_b = 2, fake_buf_race = 3;
    const uintptr_t addr_a = 0x100000000ull;
    const uintptr_t addr_b = 0x200000000ull;

    // Plane 0 miss -> insert (refs=1).
    assert(rn_host_import_table_acquire(&tbl, 42u, addr_a, alloc_1080p) == NULL);
    void *existing = NULL;
    assert(rn_host_import_table_insert(&tbl, 42u, addr_a, alloc_1080p, &fake_buf_a, &existing) == 1);
    assert(existing == NULL && tbl.active == 1u);

    // Plane 1 acquire hits the same handle (refs=2), even with a smaller requested span.
    assert(rn_host_import_table_acquire(&tbl, 42u, addr_a, alloc_1080p) == &fake_buf_a);
    assert(rn_host_import_table_acquire(&tbl, 42u, addr_a, y_bytes) == &fake_buf_a);

    // Distinct surf_id or address never collides.
    assert(rn_host_import_table_acquire(&tbl, 43u, addr_a, alloc_1080p) == NULL);
    assert(rn_host_import_table_acquire(&tbl, 42u, addr_b, alloc_1080p) == NULL);

    // Concurrent race insert returns 0 + existing handle (refs=4).
    assert(rn_host_import_table_insert(&tbl, 42u, addr_a, alloc_1080p, &fake_buf_race, &existing) == 0);
    assert(existing == &fake_buf_a);

    // Cache enter/leave charges the shared BO exactly once across both planes.
    size_t cached_bytes = 0;
    cached_bytes += rn_host_import_table_cache_enter(&tbl, &fake_buf_a, alloc_1080p);
    assert(cached_bytes == alloc_1080p);
    cached_bytes += rn_host_import_table_cache_enter(&tbl, &fake_buf_a, alloc_1080p);
    assert(cached_bytes == alloc_1080p); // Plane 1 does not double-count!

    // Detaching Plane 0 from cache keeps cached_bytes until Plane 1 leaves too.
    cached_bytes -= rn_host_import_table_cache_leave(&tbl, &fake_buf_a, alloc_1080p);
    assert(cached_bytes == alloc_1080p);
    cached_bytes -= rn_host_import_table_cache_leave(&tbl, &fake_buf_a, alloc_1080p);
    assert(cached_bytes == 0);

    // Releasing first 3 refs keeps handle alive; 4th ref frees slot and signals destroy.
    int tracked = 0;
    assert(rn_host_import_table_release(&tbl, &fake_buf_a, &tracked) == 0 && tracked == 1);
    assert(rn_host_import_table_release(&tbl, &fake_buf_a, &tracked) == 0 && tracked == 1);
    assert(rn_host_import_table_release(&tbl, &fake_buf_a, &tracked) == 0 && tracked == 1);
    assert(rn_host_import_table_release(&tbl, &fake_buf_a, &tracked) == 1 && tracked == 1);
    assert(tbl.active == 0u);

    // Untracked handle release destroys immediately and reports tracked=0.
    assert(rn_host_import_table_release(&tbl, &fake_buf_b, &tracked) == 1 && tracked == 0);
    assert(rn_host_import_table_cache_enter(&tbl, &fake_buf_b, 8192u) == 8192u);
    assert(rn_host_import_table_cache_leave(&tbl, &fake_buf_b, 8192u) == 8192u);

    // Table-full graceful degradation + cache_clear.
    int fillers[RN_HOST_IMPORT_TABLE_CAP + 1];
    for (uint32_t i = 0; i < RN_HOST_IMPORT_TABLE_CAP; i++) {
        assert(rn_host_import_table_insert(&tbl, i + 100u, addr_a + (uintptr_t)i * 4096u, 4096u, &fillers[i], NULL) == 1);
        assert(rn_host_import_table_cache_enter(&tbl, &fillers[i], 4096u) == 4096u);
    }
    assert(tbl.active == RN_HOST_IMPORT_TABLE_CAP);
    assert(rn_host_import_table_insert(&tbl, 99999u, addr_b, 4096u, &fillers[RN_HOST_IMPORT_TABLE_CAP], NULL) == -1);
    rn_host_import_table_cache_clear(&tbl);
    assert(rn_host_import_table_cache_leave(&tbl, &fillers[0], 4096u) == 0u);
    for (uint32_t i = 0; i < RN_HOST_IMPORT_TABLE_CAP; i++) {
        assert(rn_host_import_table_release(&tbl, &fillers[i], NULL) == 1);
    }
    assert(tbl.active == 0u);

    // 3. Bounce-buffer sub-allocation batching for multi-plane/multi-video uploads.
    const size_t bounce_cap = 64u << 20;
    size_t cursor = 0;
    rn_bounce_alloc ba = {0, 0};
    // Plane 0 (Y: 2073600) + Plane 1 (UV: 1036800) pipeline without flushing between them.
    assert(rn_bounce_suballoc(&cursor, 2073600u, bounce_cap, &ba) == 1);
    assert(ba.offset == 0 && ba.needs_flush_before == 0);
    assert(rn_bounce_suballoc(&cursor, 1036800u, bounce_cap, &ba) == 1);
    assert(ba.offset == rn_bounce_align_up(2073600u, RN_BOUNCE_OFFSET_ALIGN));
    assert((ba.offset & (RN_BOUNCE_OFFSET_ALIGN - 1u)) == 0);
    assert(ba.needs_flush_before == 0);
    // A copy exceeding remaining bounce space requests a flush and wraps cleanly to 0.
    assert(rn_bounce_suballoc(&cursor, 62u << 20, bounce_cap, &ba) == 1);
    assert(ba.offset == 0 && ba.needs_flush_before == 1 && cursor == (62u << 20));
    // Oversized or zero-byte copies are rejected.
    assert(rn_bounce_suballoc(&cursor, bounce_cap + 1u, bounce_cap, &ba) == 0);
    assert(rn_bounce_suballoc(&cursor, 0u, bounce_cap, &ba) == 0);

    printf("rn_host_import_share_test: PASS\n");
    return 0;
}
