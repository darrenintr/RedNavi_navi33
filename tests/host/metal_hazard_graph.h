// SPDX-License-Identifier: BSD-3-Clause
#pragma once

#import <Metal/Metal.h>
#include <stdio.h>
#include <string.h>

static uint32_t rn_test_hazard_random(uint32_t *state) {
    uint32_t value = *state;
    value ^= value << 13;
    value ^= value >> 17;
    value ^= value << 5;
    return *state = value;
}

// The same Metal operations run against SwiftShader and the offscreen RX 7600
// bundle. Every dependency between conflicting accesses is explicit.
static int rn_test_hazard_graph(id<MTLCommandQueue> (^makeQueue)(void),
                                id<MTLEvent> (^makeEvent)(void),
                                id<MTLBuffer> (^makeBuffer)(NSUInteger, MTLResourceOptions)) {
    enum { rounds = 32, laneBytes = 128, bytes = 2 * laneBytes, guard = 4 };
    const uint32_t seed = 0x7600a061;
    uint32_t random = seed;
    id<MTLCommandQueue> queues[3];
    id<MTLEvent> events[3];
    for (unsigned i = 0; i < 3; i++) {
        queues[i] = makeQueue();
        events[i] = makeEvent();
        if (!queues[i] || !events[i]) return 1;
    }
    MTLResourceOptions options = MTLResourceStorageModeShared | MTLResourceHazardTrackingModeUntracked;
    id<MTLBuffer> scratch = makeBuffer(bytes, options), output = makeBuffer(bytes, options);
    if (!scratch.contents || !output.contents) return 1;

    for (uint64_t round = 1; round <= rounds; round++) {
        @autoreleasepool {
            uint8_t expectedScratch[bytes], expectedOutput[bytes];
            memset(scratch.contents, 0xa5, bytes);
            memset(output.contents, 0x5a, bytes);
            memset(expectedScratch, 0xa5, bytes);
            memset(expectedOutput, 0x5a, bytes);

            id<MTLCommandBuffer> producer[2];
            NSRange source[2], destination[2];
            for (unsigned i = 0; i < 2; i++) {
                NSUInteger offset = i * laneBytes + guard + 4 * (rn_test_hazard_random(&random) % 8);
                NSUInteger size = 4 * (1 + rn_test_hazard_random(&random) % 16);
                uint8_t value = rn_test_hazard_random(&random) & 0x7f;
                source[i] = NSMakeRange(offset, size);
                destination[i] = NSMakeRange(i * laneBytes + laneBytes - guard - size, size);
                producer[i] = [queues[i] commandBuffer];
                id<MTLBlitCommandEncoder> fill = [producer[i] blitCommandEncoder];
                [fill fillBuffer:scratch range:source[i] value:value];
                [fill endEncoding];
                [producer[i] encodeSignalEvent:events[i] value:round];
                memset(expectedScratch + offset, value, size);
            }

            unsigned selected = rn_test_hazard_random(&random) % 2;
            BOOL fanIn = round % 2 == 0;
            id<MTLCommandBuffer> reader = [queues[2] commandBuffer];
            for (unsigned i = 0; i < 2; i++) {
                if (fanIn || i == selected) [reader encodeWaitForEvent:events[i] value:round];
            }
            id<MTLBlitCommandEncoder> copy = [reader blitCommandEncoder];
            for (unsigned i = 0; i < 2; i++) {
                if (fanIn || i == selected) {
                    [copy copyFromBuffer:scratch sourceOffset:source[i].location toBuffer:output
                        destinationOffset:destination[i].location size:source[i].length];
                    memcpy(expectedOutput + destination[i].location, expectedScratch + source[i].location, source[i].length);
                }
            }
            [copy endEncoding];
            [reader encodeSignalEvent:events[2] value:round];

            // The second writer overlaps the data the reader must preserve in
            // output. It belongs to a producer queue so the wait crosses queues.
            id<MTLCommandBuffer> overwrite = [queues[1 - selected] commandBuffer];
            [overwrite encodeWaitForEvent:events[2] value:round];
            id<MTLBlitCommandEncoder> fill = [overwrite blitCommandEncoder];
            NSRange trailingWord = NSMakeRange(NSMaxRange(source[selected]) - 4, 4);
            [fill fillBuffer:scratch range:trailingWord value:0xe7];
            [fill endEncoding];
            memset(expectedScratch + trailingWord.location, 0xe7, trailingWord.length);

            // A late-producer round commits the reader first. Other rounds
            // give the producer queues a chance to reach Vulkan first.
            unsigned first = rn_test_hazard_random(&random) % 2;
            if (round % 4 < 2) [reader commit];
            [producer[first] commit];
            [producer[1 - first] commit];
            if (round % 4 >= 2) [reader commit];
            [overwrite commit];

            id<MTLCommandBuffer> commands[] = {producer[0], producer[1], reader, overwrite};
            for (unsigned i = 0; i < 4; i++) [commands[i] waitUntilCompleted];
            for (unsigned i = 0; i < 4; i++) {
                if (commands[i].status == MTLCommandBufferStatusCompleted) continue;
                fprintf(stderr, "hazard-graph: seed %08x round %llu command %u status %ld: %s\n",
                    seed, round, i, (long)commands[i].status, commands[i].error.localizedDescription.UTF8String ?: "unknown error");
                return 1;
            }

            const uint8_t *actualScratch = scratch.contents, *actualOutput = output.contents;
            for (unsigned i = 0; i < bytes; i++) {
                if (actualScratch[i] == expectedScratch[i] && actualOutput[i] == expectedOutput[i]) continue;
                fprintf(stderr, "hazard-graph: seed %08x round %llu byte %u: scratch %02x/%02x output %02x/%02x (got/want)\n",
                    seed, round, i, actualScratch[i], expectedScratch[i], actualOutput[i], expectedOutput[i]);
                return 1;
            }
        }
    }
    printf("hazard-graph: %u rounds, seed %08x, exact transfers and guard bytes over three queues\n", rounds, seed);
    return 0;
}
