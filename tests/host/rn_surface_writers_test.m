// SPDX-License-Identifier: BSD-3-Clause
#import <Foundation/Foundation.h>
#include <assert.h>
#include <time.h>

@interface RedNaviMTLTexture : NSObject {
@public
    BOOL surf;
    uint32_t surfId;
    NSUInteger surfPlane;
}
@end
@implementation RedNaviMTLTexture
@end
#include "rn_surface_writers.h"
#include "rn_surface_import_alias.h"

static RedNaviMTLTexture *texture(uint32_t sid, NSUInteger plane) {
    RedNaviMTLTexture *t = [RedNaviMTLTexture new];
    t->surf = YES;
    t->surfId = sid;
    t->surfPlane = plane;
    return t;
}

static BOOL aliases(NSSet *writes, RedNaviMTLTexture *t) {
    for (RedNaviMTLTexture *w in writes)
        if (w != t && w->surfId == t->surfId && w->surfPlane == t->surfPlane) return YES;
    return NO;
}

static void compare(unsigned unique) {
    NSMutableSet *writes = [NSMutableSet new];
    NSMutableArray *textures = [NSMutableArray new];
    for (unsigned pass = 0; pass < 2; pass++)
        for (unsigned i = 0; i < unique; i++)
            [textures addObject:texture(i / 3, i % 3 == 2 ? (NSUInteger)1 << 32 : i % 3)];
    RNSurfaceWriters index = {0};
    for (RedNaviMTLTexture *w in textures) {
        assert(rn_surface_writer_access(&index, w, YES) == aliases(writes, w));
        [writes addObject:w];
        assert(rn_surface_writer_access(&index, w, YES) == aliases(writes, w));
        for (RedNaviMTLTexture *q in textures)
            assert(rn_surface_writer_access(&index, q, NO) == aliases(writes, q));
    }
}

// No aliases: exercise the entire frame admission check, including index build.
static BOOL frame_check(NSSet *writes, NSSet *reads, BOOL indexed) {
    if (indexed) {
        RNSurfaceWriters index = {0};
        for (RedNaviMTLTexture *w in writes)
            if (rn_surface_writer_access(&index, w, YES)) return YES;
        for (RedNaviMTLTexture *r in reads)
            if (rn_surface_writer_access(&index, r, NO)) return YES;
    } else {
        for (RedNaviMTLTexture *w in writes)
            if (aliases(writes, w) || aliases(reads, w)) return YES;
    }
    return NO;
}

static void benchmark(unsigned n) {
    NSMutableSet *writes = [NSMutableSet new], *reads = [NSMutableSet new];
    for (unsigned i = 0; i < n; i++) {
        [writes addObject:texture(i, 0)];
        [reads addObject:texture(i, 1)];
    }
    unsigned loops = 50000 / n;
    double us[2];
    for (unsigned mode = 0; mode < 2; mode++) {
        uint64_t start = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
        for (unsigned i = 0; i < loops; i++) @autoreleasepool {
            if (frame_check(writes, reads, mode)) abort();
        }
        us[mode] = (clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - start) / (1000.0 * loops);
    }
    printf("%3u writes + %3u reads: scan %.3f us, index %.3f us\n", n, n, us[0], us[1]);
}

static BOOL import_scan(NSOrderedSet *all, RedNaviMTLTexture *t) {
    for (RedNaviMTLTexture *w in all)
        if (w != t && w->surf && w->surfId == t->surfId) return YES;
    return NO;
}

static void import_cases(unsigned n, BOOL bench) {
    NSMutableOrderedSet *all = [NSMutableOrderedSet new];
    for (unsigned i = 0; i < n; i++) [all addObject:texture((i * 73u) % n, 0)];
    if (bench) {
        unsigned loops = 30000 / n;
        double us[2];
        for (unsigned mode = 0; mode < 2; mode++) {
            uint64_t start = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
            for (unsigned i = 0; i < loops; i++) @autoreleasepool {
                RNSurfaceImportAliases index = {0};
                for (RedNaviMTLTexture *t in all)
                    if (mode ? rn_import_has_alias(&index, all, t) : import_scan(all, t)) abort();
            }
            us[mode] = (clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - start) / (1000.0 * loops);
        }
        printf("DMA import %3u RW: scan %.3f us, adaptive %.3f us\n", n, us[0], us[1]);
    }
    [all addObject:all.firstObject];           // repeated binding, not an alias
    [all addObject:texture(0, 1)];            // different plane still aliases
    for (unsigned i = 0; i + 1 < n; i += 3) {
        [all addObject:texture(i, 0)];
        [all addObject:texture(i, 2)];
    }
    RedNaviMTLTexture *bufferBacked = texture(n - 1, 0);
    bufferBacked->surf = NO;
    [all addObject:bufferBacked];
    RNSurfaceImportAliases index = {0};
    for (unsigned pass = 0; pass < 2; pass++)
        for (RedNaviMTLTexture *t in all)
            if (t->surf) assert(rn_import_has_alias(&index, all, t) == import_scan(all, t));
}

int main(int argc, const char *argv[]) {
    @autoreleasepool {
        compare(1);
        compare(8);
        compare(RN_INLINE_SURFACE_WRITERS + 3);
        BOOL bench = argc == 2 && !strcmp(argv[1], "--bench");
        for (unsigned n = 1; n <= 256; n *= 2) import_cases(n, bench);
        if (bench)
            for (unsigned n = 1; n <= 128; n *= 2) benchmark(n);
    }
    puts("surface writer comparisons passed");
    return 0;
}
