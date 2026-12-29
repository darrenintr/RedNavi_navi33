// SPDX-License-Identifier: BSD-3-Clause
// A single-scene app. Only the main queue writes samples, including late results.
#import <UIKit/UIKit.h>
#import <QuartzCore/QuartzCore.h>
#import <Metal/Metal.h>
#import <simd/simd.h>
#include <time.h>
#include "../rn_frame_stats.h"

enum { Scroll, Metal, MaxFrames = 4096, Grid = 16, Tiles = Grid * Grid, Warmup = 2 };
typedef struct {
    double arrival, link, target, work, cpu, wait, encode, commit, completed, gpuTime;
    BOOL drawable, submitted, finished, success;
} Frame;
static Frame frames[2][MaxFrames];
static size_t counts[2];
static int draws = Tiles;

static NSDictionary *stats(double *ms, size_t n) {
    if (!n) return @{};
    double sum = 0;
    for (size_t i = 0; i < n; ++i) sum += ms[i];
    qsort(ms, n, sizeof(double), compareDouble);
    return @{@"n": @(n), @"mean": @(sum / n), @"p50": @(percentile(ms, n, 50)),
             @"p95": @(percentile(ms, n, 95)), @"p99": @(percentile(ms, n, 99)), @"max": @(ms[n - 1])};
}

static NSDictionary *summarize(int section) {
    Frame *f = frames[section];
    size_t n = counts[section];
    if (n < 2) return @{@"error": @"Insufficient samples", @"callbacks": @(n)};
    double ms[MaxFrames];
    unsigned slow = 0;
    for (size_t i = 1; i < n; ++i) {
        ms[i - 1] = (f[i].arrival - f[i - 1].arrival) * 1000;
        if (ms[i - 1] > 25) ++slow;
    }
    double elapsed = f[n - 1].arrival - f[0].arrival;
    NSMutableDictionary *result = [@{
        @"callbacks": @(n), @"elapsed_s": @(elapsed), @"callback_hz": @((n - 1) / elapsed),
        @"callback_interval_ms": stats(ms, n - 1), @"intervals_over_25ms": @(slow)
    } mutableCopy];
    for (size_t i = 1; i < n; ++i) ms[i - 1] = (f[i].link - f[i - 1].link) * 1000;
    result[@"link_interval_ms"] = stats(ms, n - 1);
    for (size_t i = 0; i < n; ++i) ms[i] = (f[i].target - f[i].arrival) * 1000;
    result[@"time_to_target_ms"] = stats(ms, n);
    for (size_t i = 0; i < n; ++i) ms[i] = f[i].cpu;
    result[@"main_thread_cpu_ms"] = stats(ms, n);
    for (size_t i = 0; i < n; ++i) ms[i] = f[i].work;
    result[@"callback_work_ms"] = stats(ms, n);
    if (section == Scroll) return result;

    size_t submitted = 0, ok = 0, finished = 0, missing = 0;
    for (size_t i = 0; i < n; ++i) {
        submitted += f[i].submitted;
        missing += !f[i].drawable;
        finished += f[i].finished;
        ok += f[i].success;
        ms[i] = f[i].wait;
    }
    [result addEntriesFromDictionary:@{
        @"draws_per_frame": @(draws), @"nil_drawables": @(missing), @"submitted": @(submitted),
        @"completed_ok": @(ok), @"command_errors": @(finished - ok), @"pending_commands": @(submitted - finished),
        @"drawable_wait_ms": stats(ms, n)
    }];
    size_t j = 0;
    for (size_t i = 0; i < n; ++i) if (f[i].submitted) ms[j++] = f[i].encode;
    result[@"encode_ms"] = stats(ms, j);
    j = 0;
    for (size_t i = 0; i < n; ++i) if (f[i].submitted) ms[j++] = f[i].commit;
    result[@"commit_ms"] = stats(ms, j);
    j = 0;
    for (size_t i = 0; i < n; ++i) if (f[i].gpuTime > 0) ms[j++] = f[i].gpuTime;
    if (j) result[@"gpu_ms"] = stats(ms, j);
    j = 0;
    for (size_t i = 0; i < n; ++i) if (f[i].success)
        ms[j++] = (f[i].completed - f[i].arrival) * 1000;
    result[@"callback_to_completion_ms"] = stats(ms, j);
    // Simulator SDKs do not expose MTLDrawable.presentedTime. GPU completion
    // does not guarantee that the simulator or the host displayed a frame.
    for (size_t i = 0; i < n; ++i) ms[i] = f[i].completed;
    if (ok == n && rn_presentation_intervals(ms, n) == n - 1) {
        NSDictionary *intervals = stats(ms, n - 1);
        result[@"completion_interval_ms"] = intervals;
        result[@"completion_hz"] = @(1000 / [intervals[@"mean"] doubleValue]);
    }
    return result;
}

static NSURL *document(NSString *name) {
    NSURL *dir = [NSFileManager.defaultManager URLsForDirectory:NSDocumentDirectory inDomains:NSUserDomainMask].firstObject;
    return [dir URLByAppendingPathComponent:name];
}

static BOOL saveJSON(NSDictionary *obj, NSString *name) {
    NSError *error = nil;
    NSData *data = [NSJSONSerialization dataWithJSONObject:obj options:NSJSONWritingPrettyPrinted | NSJSONWritingSortedKeys error:&error];
    if ([data writeToURL:document(name) options:NSDataWritingAtomic error:&error]) return YES;
    NSLog(@"Writing %@ failed, %@", name, error);
    return NO;
}

static BOOL saveFrames(void) {
    NSMutableString *csv = [NSMutableString stringWithString:
        @"section,index,arrival_s,display_link_s,work_ms,cpu_ms,drawable_wait_ms,encode_ms,commit_ms,"
        "drawable,submitted,finished,success,completed_s,gpu_ms,target_s\n"];
    for (int s = Scroll; s <= Metal; ++s) {
        for (size_t i = 0; i < counts[s]; ++i) {
            Frame f = frames[s][i];
            [csv appendFormat:@"%s,%zu,%.9f,%.9f,%.6f,%.6f,%.6f,%.6f,%.6f,%d,%d,%d,%d,%.9f,%.6f,%.9f\n",
                s == Scroll ? "scroll" : "metal", i, f.arrival, f.link, f.work, f.cpu, f.wait, f.encode, f.commit,
                f.drawable, f.submitted, f.finished, f.success, f.completed, f.gpuTime, f.target];
        }
    }
    NSError *error = nil;
    if ([csv writeToURL:document(@"frames.csv") atomically:YES encoding:NSUTF8StringEncoding error:&error]) return YES;
    NSLog(@"Writing frames.csv failed, %@", error);
    return NO;
}

@interface BenchmarkScene : UIResponder <UIWindowSceneDelegate>
@property(nonatomic, strong) UIWindow *window;
@end

@implementation BenchmarkScene {
    UIScrollView *_scroll;
    CAMetalLayer *_layer;
    id<MTLCommandQueue> _queue;
    id<MTLRenderPipelineState> _pipeline;
    id<MTLBuffer> _grid;
    CADisplayLink *_timer;
    NSMutableDictionary *_report;
    int _section;
    NSInteger _seconds;
    double _start;
    BOOL _scrollOnly;
}

- (void)scene:(UIScene *)scene willConnectToSession:(UISceneSession *)session options:(UISceneConnectionOptions *)options {
    self.window = [[UIWindow alloc] initWithWindowScene:(UIWindowScene *)scene];
    self.window.rootViewController = [UIViewController new];
    self.window.rootViewController.view.backgroundColor = UIColor.systemBackgroundColor;
    [self.window makeKeyAndVisible];
}

- (void)setupScroll:(UIView *)view {
    _scroll = [[UIScrollView alloc] initWithFrame:view.bounds];
    _scroll.contentInsetAdjustmentBehavior = UIScrollViewContentInsetAdjustmentNever;
    _scroll.userInteractionEnabled = NO;
    [view addSubview:_scroll];
    CGFloat width = view.bounds.size.width;
    for (int i = 0; i < 120; ++i) {
        UIView *row = [[UIView alloc] initWithFrame:CGRectMake(16, i * 84 + 6, width - 32, 72)];
        row.backgroundColor = UIColor.secondarySystemBackgroundColor;
        row.layer.cornerRadius = 16;
        UIView *dot = [[UIView alloc] initWithFrame:CGRectMake(14, 14, 44, 44)];
        dot.backgroundColor = [UIColor colorWithHue:(i % 19) / 19.0 saturation:0.70 brightness:0.90 alpha:1.0];
        dot.layer.cornerRadius = 22;
        [row addSubview:dot];
        UILabel *label = [[UILabel alloc] initWithFrame:CGRectMake(74, 9, width - 120, 30)];
        label.font = [UIFont boldSystemFontOfSize:18];
        label.text = [NSString stringWithFormat:@"RedNavi  %03d", i + 1];
        [row addSubview:label];
        UIView *bar = [[UIView alloc] initWithFrame:CGRectMake(74, 46, (width - 132) * (1 + i % 7) / 7, 6)];
        bar.backgroundColor = dot.backgroundColor;
        bar.layer.cornerRadius = 3;
        [row addSubview:bar];
        [_scroll addSubview:row];
    }
    _scroll.contentSize = CGSizeMake(width, 120 * 84);
}

- (NSString *)setupMetal:(UIView *)view {
    id<MTLDevice> device = MTLCreateSystemDefaultDevice();
    if (!device) return @"No Metal device";
    _report[@"metal_device"] = device.name;
    _queue = [device newCommandQueue];
    if (!_queue) return @"No Metal queue";
    NSString *source =
        @"#include <metal_stdlib>\nusing namespace metal;\n"
         "struct V { float4 p; float4 c; };\n"
         "struct Out { float4 p [[position]]; float4 c; };\n"
         "vertex Out gridVS(uint i [[vertex_id]], constant V *grid [[buffer(0)]], constant float2 &shift [[buffer(1)]]) {\n"
         "  Out o; o.p = grid[i].p; o.c = grid[i].c; o.p.xy += shift * (o.c.xy - 0.5f); return o; }\n"
         "fragment float4 gridFS(Out v [[stage_in]]) { return v.c; }\n";
    NSError *error = nil;
    id<MTLLibrary> library = [device newLibraryWithSource:source options:nil error:&error];
    if (!library) return error.localizedDescription ?: @"Shader compilation failed";
    MTLRenderPipelineDescriptor *desc = [MTLRenderPipelineDescriptor new];
    desc.vertexFunction = [library newFunctionWithName:@"gridVS"];
    desc.fragmentFunction = [library newFunctionWithName:@"gridFS"];
    if (!desc.vertexFunction || !desc.fragmentFunction) return @"Shader functions unavailable";
    desc.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
    _pipeline = [device newRenderPipelineStateWithDescriptor:desc error:&error];
    if (!_pipeline) return error.localizedDescription ?: @"Pipeline creation failed";

    typedef struct { simd_float4 pos, color; } Vertex;
    _grid = [device newBufferWithLength:6 * Tiles * sizeof(Vertex) options:MTLResourceStorageModeShared];
    if (!_grid.contents) return @"Vertex buffer unavailable";
    Vertex *vertices = _grid.contents;
    // Identical geometry, vertex stream and pixels for every batch size.
    static const unsigned corner[] = {0, 1, 2, 2, 1, 3};
    for (int i = 0; i < Tiles; ++i) {
        for (int k = 0; k < 6; ++k) {
            unsigned j = corner[k];
            float x = (i % Grid + 0.15f + 0.70f * (j % 2)) * 2 / Grid - 1;
            float y = (i / Grid + 0.15f + 0.70f * (j / 2)) * 2 / Grid - 1;
            vertices[6 * i + k] = (Vertex){
                {x, y, 0, 1}, {(i * 13 % 31) / 31.f, (i * 17 % 29) / 29.f, 0.85f, 1}
            };
        }
    }
    _layer = [CAMetalLayer layer];
    _layer.device = device;
    _layer.frame = view.bounds;
    _layer.pixelFormat = MTLPixelFormatBGRA8Unorm;
    _layer.framebufferOnly = YES;
    _layer.allowsNextDrawableTimeout = YES;
    _layer.contentsScale = self.window.windowScene.screen.scale;
    _layer.drawableSize = CGSizeMake(round(view.bounds.size.width * _layer.contentsScale),
                                     round(view.bounds.size.height * _layer.contentsScale));
    _report[@"drawable_px"] = @[@(_layer.drawableSize.width), @(_layer.drawableSize.height)];
    [view.layer addSublayer:_layer];
    return nil;
}

- (void)drawAt:(double)t sample:(Frame *)f {
    double begin = CACurrentMediaTime();
    id<CAMetalDrawable> drawable = [_layer nextDrawable];
    double acquired = CACurrentMediaTime();
    if (f) {
        f->wait = (acquired - begin) * 1000;
        f->drawable = drawable != nil;
    }
    if (!drawable) return;
    id<MTLCommandBuffer> cmd = [_queue commandBuffer];
    MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor];
    pass.colorAttachments[0].texture = drawable.texture;
    pass.colorAttachments[0].loadAction = MTLLoadActionClear;
    pass.colorAttachments[0].storeAction = MTLStoreActionStore;
    pass.colorAttachments[0].clearColor = MTLClearColorMake(0.01, 0.025, 0.05, 1);
    id<MTLRenderCommandEncoder> encoder = [cmd renderCommandEncoderWithDescriptor:pass];
    if (!encoder) return;
    simd_float2 shift = {0.04 * sin(t * 4), 0.04 * cos(t * 4)};
    [encoder setRenderPipelineState:_pipeline];
    [encoder setVertexBuffer:_grid offset:0 atIndex:0];
    [encoder setVertexBytes:&shift length:sizeof(shift) atIndex:1];
    NSUInteger batch = 6 * Tiles / draws;
    for (int i = 0; i < draws; ++i)
        [encoder drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:batch * i vertexCount:batch];
    [encoder endEncoding];
    if (f) {
        f->encode = (CACurrentMediaTime() - acquired) * 1000;
        [cmd addCompletedHandler:^(id<MTLCommandBuffer> cb) {
            double finished = CACurrentMediaTime();
            BOOL success = cb.status == MTLCommandBufferStatusCompleted;
            double gpu = 0;
            if (success && [cb respondsToSelector:@selector(GPUStartTime)] &&
                [cb respondsToSelector:@selector(GPUEndTime)] && cb.GPUStartTime > 0 && cb.GPUEndTime > cb.GPUStartTime)
                gpu = (cb.GPUEndTime - cb.GPUStartTime) * 1000;
            NSString *error = cb.error.localizedDescription;
            dispatch_async(dispatch_get_main_queue(), ^{
                f->gpuTime = gpu;
                f->finished = YES;
                f->completed = finished;
                f->success = success;
                if (error && !self->_report[@"command_error"]) self->_report[@"command_error"] = error;
            });
        }];
    }
    [cmd presentDrawable:drawable];
    double commit = CACurrentMediaTime();
    [cmd commit];
    if (f) {
        f->commit = (CACurrentMediaTime() - commit) * 1000;
        f->submitted = YES;
    }
}

// Match display-link samples to guest unified logs without assuming the host
// and simulated device use the same boot or sleep clock. Keep this off tick:.
static NSDictionary *clockAnchor(void) {
    double before = CACurrentMediaTime();
    double epoch = NSDate.date.timeIntervalSince1970;
    double after = CACurrentMediaTime();
    return @{@"epoch_s": @(epoch), @"media_s": @((before + after) * 0.5),
             @"span_s": @(after - before)};
}

- (void)finish {
    _report[@"clock_end"] = clockAnchor();
    if (counts[Metal]) _report[@"metal"] = summarize(Metal);
    _report[@"csv_written"] = @(saveFrames());
    saveJSON(_report, @"summary.json");
    NSLog(@"RNSimBench finished %@", _report[@"run_id"]);
}

- (void)begin:(int)section {
    _section = section;
    _start = 0;
    UIView *view = self.window.rootViewController.view;
    if (section == Scroll) {
        [self setupScroll:view];
    } else {
        [_scroll removeFromSuperview];
        _scroll = nil;
        NSString *error = [self setupMetal:view];
        if (error) {
            _report[@"metal"] = @{@"error": error};
            UILabel *failure = [[UILabel alloc] initWithFrame:CGRectInset(view.bounds, 24, 48)];
            failure.numberOfLines = 0;
            failure.textAlignment = NSTextAlignmentCenter;
            failure.text = [@"Metal\n" stringByAppendingString:error];
            [view addSubview:failure];
            [self finish];
            return;
        }
    }
    _timer = [CADisplayLink displayLinkWithTarget:self selector:@selector(tick:)];
    _timer.preferredFrameRateRange = CAFrameRateRangeMake(60, 60, 60);
    [_timer addToRunLoop:NSRunLoop.mainRunLoop forMode:NSRunLoopCommonModes];
}

- (void)tick:(CADisplayLink *)timer {
    double now = CACurrentMediaTime();
    uint64_t cpu = clock_gettime_nsec_np(CLOCK_THREAD_CPUTIME_ID);
    if (!_start) _start = now;
    double t = now - _start;
    size_t n = counts[_section];
    Frame *f = t < Warmup ? NULL : &frames[_section][n];
    if (_section == Scroll) {
        CGFloat range = _scroll.contentSize.height - _scroll.bounds.size.height;
        _scroll.contentOffset = CGPointMake(0, range * (0.5 - 0.5 * cos(t * M_PI / 6)));
        [_scroll layoutIfNeeded];
    } else {
        [self drawAt:t sample:f];
    }
    if (!f) return;
    f->arrival = now;
    f->link = timer.timestamp;
    f->target = timer.targetTimestamp;
    f->cpu = (clock_gettime_nsec_np(CLOCK_THREAD_CPUTIME_ID) - cpu) / 1e6;
    f->work = (CACurrentMediaTime() - now) * 1000;
    counts[_section]++;
    if (now - frames[_section][0].arrival < _seconds && n + 1 < MaxFrames) return;

    [_timer invalidate];
    _timer = nil;
    if (n + 1 == MaxFrames) _report[@"truncated"] = @YES;
    if (_section == Scroll) {
        _report[@"scroll"] = summarize(Scroll);
        saveJSON(_report, @"scroll.json");
        if (_scrollOnly) [self finish];
        else [self begin:Metal];
    } else {
        // Let completion handlers drain, without blocking the main queue.
        dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 2 * NSEC_PER_SEC), dispatch_get_main_queue(), ^{ [self finish]; });
    }
}

- (void)sceneDidBecomeActive:(UIScene *)scene {
    if (_report) return;
    NSDictionary *env = NSProcessInfo.processInfo.environment;
    int requestedDraws = [env[@"RN_BENCH_DRAWS"] intValue];
    if (requestedDraws > 0 && Tiles % requestedDraws == 0) draws = requestedDraws;
    _seconds = [env[@"RN_BENCH_SECONDS"] integerValue];
    if (_seconds < 3 || _seconds > 30) _seconds = 12;
    NSString *section = env[@"RN_BENCH_SECTION"];
    _scrollOnly = [section isEqualToString:@"scroll"];
    UIScreen *screen = self.window.windowScene.screen;
    _report = [@{
        @"clock_begin": clockAnchor(),
        @"run_id": env[@"RN_BENCH_RUN"] ?: NSUUID.UUID.UUIDString,
        @"ios_version": UIDevice.currentDevice.systemVersion,
        @"model": env[@"SIMULATOR_MODEL_IDENTIFIER"] ?: @"unknown",
        @"target_hz": @60, @"screen_max_hz": @(screen.maximumFramesPerSecond),
        @"warmup_s": @(Warmup), @"requested_s": @(_seconds),
        @"screen_px": @[@(screen.nativeBounds.size.width), @(screen.nativeBounds.size.height)]
    } mutableCopy];
    [self begin:[section isEqualToString:@"metal"] ? Metal : Scroll];
}

- (void)sceneWillResignActive:(UIScene *)scene {
    if (_timer) _report[@"interrupted"] = @YES;
}
@end

@interface AppDelegate : UIResponder <UIApplicationDelegate>
@end
@implementation AppDelegate
@end

int main(int argc, char **argv) {
    @autoreleasepool {
        return UIApplicationMain(argc, argv, nil, NSStringFromClass(AppDelegate.class));
    }
}
