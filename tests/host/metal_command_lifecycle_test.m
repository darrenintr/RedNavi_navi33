// Exercise the production Metal lifecycle and IOSurface copy helpers in a host
// process. The stub body controls queue acceptance without loading an ICD.
#import "../../RedNaviMTL/compute.m"
#include <assert.h>

void rn_log(const char *format, ...) { (void)format; }

@interface RNHostCommand : RedNaviMTLCommandBuffer {
@public
    dispatch_semaphore_t runnable, finish;
    BOOL reject;
}
@end

@implementation RNHostCommand
- (BOOL)commitBodyWithFrame:(RNFrameResources *)frame {
    assert(!frame && self->st == MTLCommandBufferStatusCommitted);
    if (runnable) dispatch_semaphore_wait(runnable, DISPATCH_TIME_FOREVER);
    if (reject) [self fail:@"mock rejected the submission"];
    else {
        [self publishScheduled];
        if (finish) dispatch_semaphore_wait(finish, DISPATCH_TIME_FOREVER);
    }
    return NO;
}
@end

static void test_callbacks(void) {
    dispatch_queue_t worker = dispatch_queue_create("test.execute", DISPATCH_QUEUE_SERIAL);
    dispatch_queue_t handlers = dispatch_queue_create("test.handlers", DISPATCH_QUEUE_SERIAL);
    RNHostCommand *command = [[RNHostCommand alloc] initWithQueue:nil device:nil executionQueue:worker handlers:handlers];
    command->runnable = dispatch_semaphore_create(0);
    command->finish = dispatch_semaphore_create(0);
    dispatch_semaphore_t scheduled = dispatch_semaphore_create(0);
    __block unsigned calls = 0;
    [command addScheduledHandler:^(id<MTLCommandBuffer> buffer) {
        assert(buffer.status == MTLCommandBufferStatusScheduled);
        calls++;
        dispatch_semaphore_signal(scheduled);
        [buffer waitUntilCompleted]; // wait on the milestone without waiting on this handler
        assert(buffer.status == MTLCommandBufferStatusCompleted);
    }];
    [command addCompletedHandler:^(id<MTLCommandBuffer> buffer) {
        [buffer waitUntilScheduled];
        [buffer waitUntilCompleted];
        assert(calls++ == 1 && buffer.status == MTLCommandBufferStatusCompleted);
    }];
    [command commit];
    [command commit];
    assert(command.status == MTLCommandBufferStatusCommitted);
    dispatch_semaphore_signal(command->runnable);
    assert(!dispatch_semaphore_wait(scheduled, dispatch_time(DISPATCH_TIME_NOW, 2 * NSEC_PER_SEC)));
    assert(command.status == MTLCommandBufferStatusScheduled);
    dispatch_semaphore_signal(command->finish);
    [command waitUntilScheduled];
    [command waitUntilCompleted];
    assert(calls == 2);

    RNHostCommand *error = [[RNHostCommand alloc] initWithQueue:nil device:nil executionQueue:worker handlers:handlers];
    error->reject = YES;
    [error addScheduledHandler:^(id<MTLCommandBuffer> buffer) { abort(); }];
    [error addCompletedHandler:^(id<MTLCommandBuffer> buffer) {
        assert(buffer.status == MTLCommandBufferStatusError && buffer.error);
        calls++;
    }];
    [error commit];
    [error waitUntilScheduled];
    [error waitUntilCompleted];
    assert(calls == 3);

    RNHostCommand *sync = [[RNHostCommand alloc] initWithQueue:nil device:nil executionQueue:nil handlers:handlers];
    [sync commit];
    assert(sync.status == MTLCommandBufferStatusCompleted);
    [sync waitUntilScheduled];
    [sync waitUntilCompleted];
}

static void test_submitted(void) {
    dispatch_queue_t worker = dispatch_queue_create("test.submitted", DISPATCH_QUEUE_SERIAL);
    RNHostCommand *command = [[RNHostCommand alloc] initWithQueue:nil device:nil executionQueue:worker handlers:worker];
    command->finish = dispatch_semaphore_create(0);
    dispatch_semaphore_t submitted = dispatch_semaphore_create(0);
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_DEFAULT, 0), ^{
        [command commitAndWaitUntilSubmitted];
        dispatch_semaphore_signal(submitted);
    });
    assert(!dispatch_semaphore_wait(submitted, dispatch_time(DISPATCH_TIME_NOW, 2 * NSEC_PER_SEC)));
    assert(command.status == MTLCommandBufferStatusScheduled);
    dispatch_semaphore_signal(command->finish);
    [command waitUntilCompleted];
    assert(command.status == MTLCommandBufferStatusCompleted);
}

static void test_reservation(void) {
    RNFrameResources *first = [RNFrameResources new];
    [first->reads addObject:@100];
    [first->writes addObject:@200];
    [first->reads addObject:@400];
    [first->stagingUploads addObject:@400];
    RNFrameResources *second = [RNFrameResources new];
    [second->reads addObject:@100];
    [second->writes addObject:@300];
    RNFrameResources *writer = [RNFrameResources new];
    [writer->writes addObject:@100];
    [writer->writes addObject:@200];
    RNFrameResources *reader = [RNFrameResources new];
    [reader->reads addObject:@200];
    RNFrameResources *staging = [RNFrameResources new];
    [staging->reads addObject:@400];

    rn_frame_enter(first);
    assert(rn_frame_available(second)); // Read sharing is allowed.
    assert(!rn_frame_available(writer) && !rn_frame_available(reader) && !rn_frame_available(staging));
    rn_frame_enter(second);
    assert(!rn_frame_available([RNFrameResources new]));
    rn_frame_leave(first);
    assert(!rn_frame_available(writer) && rn_frame_available(reader) && rn_frame_available(staging));
    rn_frame_leave(second);
    assert(rn_frame_available(writer));
    rn_frame_enter(nil);
    assert(!rn_frame_available(first));
    rn_frame_leave(nil);
}

@interface RNMockSurfaceTexture : RedNaviMTLTexture {
@public
    unsigned imports;
}
@end
@implementation RNMockSurfaceTexture
- (BOOL)syncFromSurface { imports++; return YES; }
@end

static void test_event_boundaries(void) {
    RNMockSurfaceTexture *producer = [RNMockSurfaceTexture new], *consumer = [RNMockSurfaceTexture new];
    static const uint8_t data;
    // Use a client backing for import discovery without opening Vulkan.
    producer->srcRaw = consumer->srcRaw = &data;
    RNBlit *write = [RNBlit new], *read = [RNBlit new];
    write->dt = producer;
    read->st = consumer;
    NSArray *work = @[write, [RNEventOp new], read];
    NSMutableOrderedSet *written = [NSMutableOrderedSet new];
    assert(rn_import_segment(work, 0, written));
    assert(producer->imports == 1 && consumer->imports == 0 && [written containsObject:producer]);
    assert(rn_import_segment(work, 2, written));
    assert(producer->imports == 1 && consumer->imports == 1 && !written.count);
}

static void test_iosurface_rows(void) {
    const size_t width = 3840, rows = 2160, row = width * 4, pitch = row + 64;
    NSDictionary *properties = @{
        (__bridge NSString *)kIOSurfaceWidth: @(width),
        (__bridge NSString *)kIOSurfaceHeight: @(rows),
        (__bridge NSString *)kIOSurfaceBytesPerElement: @4,
        (__bridge NSString *)kIOSurfaceBytesPerRow: @(pitch)};
    IOSurfaceRef surface = IOSurfaceCreate((__bridge CFDictionaryRef)properties);
    assert(surface && IOSurfaceGetBytesPerRow(surface) == pitch);
    uint8_t *mirror = calloc(rows, row);
    assert(mirror && IOSurfaceLock(surface, 0, NULL) == kIOReturnSuccess);
    uint8_t *pixels = IOSurfaceGetBaseAddress(surface);
    assert(pixels);
    memset(pixels, 0, rows * pitch);
    pixels[4 * pitch + row] = 0xa5;
    assert(IOSurfaceUnlock(surface, 0, NULL) == kIOReturnSuccess);
    const uint32_t seed = IOSurfaceGetSeed(surface);
    // Two dirty rows in separate worker stripes, with the seed held constant.
    pixels[4 * pitch] = 1;
    pixels[(rows - 1) * pitch + row - 1] = 2;
    assert(IOSurfaceLock(surface, kIOSurfaceLockReadOnly, NULL) == kIOReturnSuccess);
    rn_row_damage damage;
    assert(rn_copy_surface_pixels(mirror, row, pixels, pitch, row, rows, YES, "test", NO, &damage) == 2 * row);
    assert(damage.first == 4 && damage.end == rows && mirror[4 * row] == 1 && mirror[rows * row - 1] == 2);
    assert(!rn_copy_surface_pixels(mirror, row, pixels, pitch, row, rows, YES, "test", NO, &damage));
    assert(IOSurfaceUnlock(surface, kIOSurfaceLockReadOnly, NULL) == kIOReturnSuccess);
    assert(IOSurfaceGetSeed(surface) == seed);

    assert(IOSurfaceLock(surface, 0, NULL) == kIOReturnSuccess);
    mirror[4 * row] = 3;
    assert(rn_copy_surface_pixels(pixels, pitch, mirror, row, row, rows, YES, "test", YES, &damage) == row);
    assert(IOSurfaceUnlock(surface, 0, NULL) == kIOReturnSuccess);
    assert(pixels[4 * pitch] == 3 && pixels[4 * pitch + row] == 0xa5);
    free(mirror);
    CFRelease(surface);
}

static void test_texture_idle_and_surface_reads(void) {
    RedNaviMTLTexture *texture = [RedNaviMTLTexture new];
    RedNaviMTLTexture *surfaceTexture = [RedNaviMTLTexture new];
    RNFrameResources *first = [RNFrameResources new];
    [first->reads addObject:texture];
    [first->surfaceReads addObject:surfaceTexture];
    RNFrameResources *second = [RNFrameResources new];
    [second->surfaceReads addObject:surfaceTexture];

    rn_frame_enter(first);
    assert(!rn_frame_available(second));
    dispatch_semaphore_t entered = dispatch_semaphore_create(0);
    dispatch_semaphore_t done = dispatch_semaphore_create(0);
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_DEFAULT, 0), ^{
        dispatch_semaphore_signal(entered);
        rn_wait_for_texture_idle(texture);
        dispatch_semaphore_signal(done);
    });
    assert(!dispatch_semaphore_wait(entered, dispatch_time(DISPATCH_TIME_NOW, 2 * NSEC_PER_SEC)));
    assert(dispatch_semaphore_wait(done, dispatch_time(DISPATCH_TIME_NOW, 50 * NSEC_PER_MSEC)) != 0);
    rn_frame_leave(first);
    assert(!dispatch_semaphore_wait(done, dispatch_time(DISPATCH_TIME_NOW, 2 * NSEC_PER_SEC)));
    assert(rn_frame_available(second));
}

int main(void) {
    alarm(15);
    @autoreleasepool {
        assert(rn_async_frames_enabled());
        test_callbacks();
        test_submitted();
        test_reservation();
        test_texture_idle_and_surface_reads();
        test_event_boundaries();
        test_iosurface_rows();
        puts("Metal callbacks, frame conflicts, event boundaries, and 4K IOSurface damage: PASS");
    }
    return 0;
}
