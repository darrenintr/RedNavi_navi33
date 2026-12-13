// SPDX-License-Identifier: BSD-3-Clause
// Host-only: exercise the real encoder packing, planner and VM scatter without
// an ICD. Tagged backend handles are never passed to Vulkan or destroyed.
#pragma once

static void test_imported_nocopy_scatter(void) {
    const size_t page = getpagesize(), bytes = MAX(16 * page, 65536ul);
    uint8_t *s = mmap(NULL, bytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    assert(s != MAP_FAILED);
    for (size_t i = 0; i < bytes; ++i) s[i] = (uint8_t)(i ^ (i >> 7));
    // Prevent VM coalescing of two adjacent anonymous allocations.
    assert(!mprotect(s, bytes, PROT_READ));
    uint8_t *d = mmap(NULL, bytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    assert(d != MAP_FAILED);
    memset(d, 0x39, bytes);
    uint8_t *expected = malloc(bytes);
    assert(expected);
    RedNaviMTLBuffer *src = rn_test_range_buffer(bytes, 0x8510), *dst = rn_test_range_buffer(bytes, 0x8520);
    src->userPtr = s; dst->userPtr = d;
    src->userZeroCopy = dst->userZeroCopy = YES;
    [src trackCallerStorage];
    [dst trackCallerStorage];
    assert(src->userVmObj && dst->userVmObj && src->userVmObj != dst->userVmObj);
    for (unsigned shuffle = 0; shuffle < 2; ++shuffle) @autoreleasepool {
        memset(expected, 0x39, bytes);
        memset(d, 0x39, bytes);
        RedNaviMTLCommandBuffer *cb = rn_test_command_buffer();
        id<MTLBlitCommandEncoder> blit = [cb blitCommandEncoder];
        for (unsigned i = 0; i < 1024; ++i) {
            const NSUInteger off = 144 + 32 * (shuffle ? (113 * i) % 1024 : i), out = 128 + 32 * i;
            [blit copyFromBuffer:(id)src sourceOffset:off toBuffer:(id)dst destinationOffset:out size:16];
            memcpy(expected + out, s + off, 16);
        }
        [blit endEncoding];
        RNImportScatter plan;
        assert(cb->records.count == 16 && rn_import_scatter_shape(cb->records, &plan));
        assert(plan.count == 1024 && plan.bytes == 16384);
        cb->executionQueue = dispatch_queue_create("rn.test.scatter", DISPATCH_QUEUE_SERIAL);
        assert(rn_import_scatter_queue_safe(cb));
        cb->completedHandlersDone = dispatch_group_create();
        assert(!rn_import_scatter_queue_safe(cb));
        cb->completedHandlersDone = nil;
        atomic_store(&cb->usesIndirectCommands, true);
        assert(!rn_import_scatter_queue_safe(cb));
        atomic_store(&cb->usesIndirectCommands, false);
        dispatch_sync(cb->executionQueue, ^{
            RNNoCopySegment *segment = [RNNoCopySegment begin:cb from:0];
            assert(segment && !segment->hostBlits && cb->st != MTLCommandBufferStatusError);
            assert(rn_run_import_scatter(cb->records, &plan) == 1);
            assert([segment syncIn:NO]);
        });
        assert(!memcmp(d, expected, bytes));
        memset(d, 0x39, bytes);
        memset(expected, 0x39, bytes);
        dst->userVmOffset += page;
        assert(rn_run_import_scatter(cb->records, &plan) == 0 && !memcmp(d, expected, bytes));
        dst->userVmOffset -= page;
        assert(!mprotect(d, page, PROT_READ));
        assert(rn_run_import_scatter(cb->records, &plan) == 0 && !memcmp(d, expected, bytes));
        assert(!mprotect(d, page, PROT_READ | PROT_WRITE));
        vm32_object_id_t object = dst->userVmObj;
        dst->userVmObj = src->userVmObj;
        assert(!rn_import_scatter_shape(cb->records, &plan));
        dst->userVmObj = object;
        RNBlit *last = cb->records.lastObject;
        const rn_vk_buffer_copy_region saved = last->regions[0];
        last->regions[0].dst_off = 128; // overlap across packed records
        assert(!rn_import_scatter_shape(cb->records, &plan));
        last->regions[0] = saved;
        last->regions[0].src_off = NSUIntegerMax - 7;
        assert(!rn_import_scatter_shape(cb->records, &plan));
        last->regions[0] = saved;
        [cb->records addObject:[RNComputeBarrier new]];
        assert(!rn_import_scatter_shape(cb->records, &plan));
    }
    src->b = dst->b = NULL;
    src->userPtr = dst->userPtr = NULL;
    assert(!munmap(s, bytes) && !munmap(d, bytes));
    free(expected);
    puts("Imported no-copy scatter, gaps and eligibility: PASS");
}
