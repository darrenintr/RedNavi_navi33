// SPDX-License-Identifier: BSD-3-Clause
// Development-only SimulatorKit input for the explicitly selected simulator.
#include "access.h"
#include <signal.h>
#include <time.h>

static volatile sig_atomic_t stop;
static void interrupt(int sig) { stop = sig; }

@protocol Input
- (instancetype)initWithDevice:(id)device error:(NSError **)error;
- (void)sendWithMessage:(void *)message freeWhenDone:(BOOL)release
        completionQueue:(dispatch_queue_t)queue completion:(void (^)(NSError *))completion;
@end

static Class hid;
static void *(*touch)(const CGPoint *, const CGPoint *, uint32_t, NSUInteger, NSUInteger, double, double);
static void *(*button)(uint32_t, uint32_t, uint32_t);
enum { Finger = 0x32, InternalButtons = 0x33, Home = 0, Down = 1, Up = 2, Drag = 6 };

static BOOL loadAPI(void) {
    NSString *skPath = [developer stringByAppendingPathComponent:@"Library/PrivateFrameworks/SimulatorKit.framework/SimulatorKit"];
    if (!loadCore()) return NO;
    void *sk = dlopen(skPath.fileSystemRepresentation, RTLD_NOW | RTLD_LOCAL);
    if (!sk) { fprintf(stderr, "framework load failed: %s\n", dlerror()); return NO; }
    touch = dlsym(sk,"IndigoHIDMessageForMouseNSEvent");
    button = dlsym(sk,"IndigoHIDMessageForButton");
    hid = objc_lookUpClass("SimulatorKit.SimDeviceLegacyHIDClient");
    return touch && button &&
        [hid instancesRespondToSelector:@selector(initWithDevice:error:)] &&
        [hid instancesRespondToSelector:@selector(sendWithMessage:freeWhenDone:completionQueue:completion:)];
}

static id<Input> openBench(NSUUID *key) {
    id device = booted16e(key, NULL);
    if (!device) return nil;
    NSError *error = nil;
    id<Input> client = [(id<Input>)[hid alloc] initWithDevice:device error:&error];
    if (!client) fprintf(stderr, "HID client failed: %s\n", error.localizedDescription.UTF8String ?: "unknown");
    return client;
}

static BOOL sendPacket(id<Input> client, void *packet) {
    if (!packet) { fprintf(stderr, "packet construction failed\n"); return NO; }
    if (!client) { free(packet); return YES; } // Offline check never creates a client.
    dispatch_semaphore_t done = dispatch_semaphore_create(0);
    __block NSError *failure;
    [client sendWithMessage:packet freeWhenDone:YES
            completionQueue:dispatch_get_global_queue(QOS_CLASS_USER_INITIATED,0)
            completion:^(NSError *err) {
        failure = err;
        dispatch_semaphore_signal(done);
    }];
    if (dispatch_semaphore_wait(done, dispatch_time(DISPATCH_TIME_NOW, 2*NSEC_PER_SEC))) {
        fprintf(stderr, "HID completion timeout\n"); return NO;
    }
    if (failure) { fprintf(stderr, "HID error: %s\n", failure.localizedDescription.UTF8String); return NO; }
    return YES;
}

static double nowMS(void) { return clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW) / 1e6; }
static void waitUntil(double target) {
    double left;
    while (!stop && (left = target - nowMS()) > 0) {
        struct timespec ts = {0, (long)(fmin(100, left)*1e6)};
        nanosleep(&ts,NULL);
    }
}
typedef struct { const char *name; CGPoint a, b; double ms; } Action;
enum { MaxSwipeMS = 5000, StepMS = 20 };
typedef struct {
    double due, wake, send, done;
    const char *status;
} Move;

// Only serialize after release. Avoid logging or allocating in the send loop.
static void printMoves(double start, double planned, double downDone, double upSend,
                       const Move *moves, unsigned n) {
    printf(",\"planned_ms\":%.6f,\"down_done_ms\":%.6f,\"up_send_ms\":%.6f,\"moves\":[",
           planned,downDone-start,upSend-start);
    for (unsigned i=0; i<n; ++i) {
        const Move *m=&moves[i];
        printf("%s{\"due_ms\":%.6f,\"wake_ms\":%.6f,\"status\":\"%s\"",
               i ? "," : "",m->due,m->wake-start,m->status);
        if (m->send)
            printf(",\"send_ms\":%.6f,\"done_ms\":%.6f",m->send-start,m->done-start);
        else
            printf(",\"send_ms\":null,\"done_ms\":null");
        putchar('}');
    }
    putchar(']');
}

static BOOL perform(id<Input> client, Action op) {
    BOOL home = !strcmp(op.name, "home"), swipe = !strcmp(op.name, "swipe");
    Move moves[MaxSwipeMS/StepMS];
    unsigned recorded = 0;
    double downDone = 0, upSend = 0;
    double start = nowMS(), epoch = NSDate.date.timeIntervalSince1970;
    unsigned count = 0;
    BOOL ok = YES;
    if (!strcmp(op.name, "wait")) waitUntil(start+op.ms);
    else {
        CGPoint p = op.a;
        ok = sendPacket(client, home ? button(Home,Down,InternalButtons) : touch(&p,NULL,Finger,Down,0,1,1));
        count++;
        // Indigo filters moves less than 16 ms apart. Use 20 ms absolute
        // intervals and skip stale samples instead of queueing a burst.
        unsigned steps = swipe ? (unsigned)floor(op.ms/StepMS) : 1;
        double last = nowMS();
        downDone = last;
        for (unsigned k=1; k<steps && ok && !stop; ++k) {
            double f = (double)k/steps;
            waitUntil(start+op.ms*f);
            if (stop) continue;
            double wake = nowMS();
            if (wake >= start+op.ms || nowMS()-last < 16.1) {
                moves[recorded++] = (Move){op.ms*f,wake,0,0,wake >= start+op.ms ? "late" : "spacing"};
                continue;
            }
            p = CGPointMake(op.a.x+(op.b.x-op.a.x)*f, op.a.y+(op.b.y-op.a.y)*f);
            last = nowMS();
            ok = sendPacket(client, touch(&p,NULL,Finger,Drag,0,1,1));
            moves[recorded++] = (Move){op.ms*f,wake,last,nowMS(),ok ? "sent" : "failed"};
            count++;
        }
        if (ok) waitUntil(start+op.ms);
        if (ok && !stop) p=op.b;
        if (swipe) upSend = nowMS();
        BOOL released = sendPacket(client, home ? button(Home,Up,InternalButtons) : touch(&p,NULL,Finger,Up,0,1,1));
        ok = ok && released;
        count++;
    }
    printf("{\"action\":\"%s\",\"epoch_s\":%.6f,\"actual_ms\":%.3f,\"packets\":%u,\"ok\":%s",
        op.name,epoch,nowMS()-start,count,ok&&!stop ? "true" : "false");
    if (swipe) printMoves(start,op.ms,downDone,upSend,moves,recorded);
    puts("}");
    fflush(stdout);
    return ok && !stop;
}

static BOOL number(const char *s,double min,double max,double *out) {
    char *end=NULL;
    double value = strtod(s,&end);
    if (end==s || *end || !isfinite(value) || value<min || value>max) return NO;
    *out=value; return YES;
}
static int usage(void) {
    fprintf(stderr, "sim-input --check | --udid BENCH_UUID (home | tap x y | swipe x0 y0 x1 y1 ms | wait ms)...\n"
          "Coordinates are fractions 0..1 from top left. Swipe 60..5000 ms, wait 0..30000 ms.\n");
    return 64;
}
int main(int argc,char **argv) {
 @autoreleasepool {
    BOOL dry = argc==2 && !strcmp(argv[1],"--check");
    NSUUID *key = argc>=4 && !strcmp(argv[1],"--udid") ? requestedDevice(argv[2]) : nil;
    if (!dry && !key) return usage();
    static Action ops[128];
    int n=0;
    if (dry) {
        ops[n++] = (Action){"home",{0,0},{0,0},70};
        ops[n++] = (Action){"swipe",{.8,.6},{.2,.6},240};
    } else for (int i=3;i<argc;) {
        if (n==128) return usage();
        Action *op=&ops[n++];
        op->name=argv[i++]; op->ms=70;
        if (!strcmp(op->name,"home")) continue;
        if (!strcmp(op->name,"wait")) {
            if (i>=argc || !number(argv[i++],0,30000,&op->ms)) return usage();
            continue;
        }
        BOOL swipe=!strcmp(op->name,"swipe");
        if ((!swipe && strcmp(op->name,"tap")) || argc-i<(swipe?5:2)) return usage();
        if (!number(argv[i++],0,1,&op->a.x) || !number(argv[i++],0,1,&op->a.y)) return usage();
        op->b=op->a;
        if (swipe && (!number(argv[i++],0,1,&op->b.x) || !number(argv[i++],0,1,&op->b.y) ||
                      !number(argv[i++],60,MaxSwipeMS,&op->ms))) return usage();
    }
    if (!loadAPI()) { fprintf(stderr,"Unsupported SimulatorKit API\n"); return 69; }
    signal(SIGINT,interrupt); signal(SIGTERM,interrupt);
    if (dry) {
        puts("Offline constructor check. No device lookup or packet delivery.");
        for (int i=0;i<n;i++) if (!perform(nil,ops[i])) return 70;
        return 0;
    }
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED,0), ^{
        @autoreleasepool {
            id<Input> client=openBench(key);
            if (!client) exit(69);
            for (int i=0;i<n;i++) if (stop || !perform(client,ops[i])) exit(70);
        }
        exit(0);
    });
    dispatch_main();
 }
}
