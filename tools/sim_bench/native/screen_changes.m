// SPDX-License-Identifier: BSD-3-Clause
// Observe only the dedicated 16e LCD. Compare one transient grid digest
// per observed seed. Never retain or emit pixels, images, or digests.
#include "access.h"
#include <os/lock.h>
#include <time.h>
#include <math.h>

static const unsigned capacity = 32768;
typedef struct { uint64_t times[32768]; unsigned n; } Series;
static Series damage, changes, fingerprints, repeats;
static os_unfair_lock guard = OS_UNFAIR_LOCK_INIT;
static uint64_t stamp(void) { return clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW); }
static double ms(uint64_t t) { return (double)t / 1e6; }
static BOOL push(Series *s, uint64_t t) {
    if (s->n >= capacity) return NO;
    s->times[s->n++]=t;
    return YES;
}

// The run loop can wake promptly, then block checking the device or surface.
// Track actual seed read intervals separately. Keep only holes larger than
// half a nominal 60 Hz frame (rounded down), with room for the final overrun.
enum { MaxSeconds=120, GapMS=8, MaxGaps=MaxSeconds*1000/GapMS+1 };
typedef struct {
    uint64_t last, peak;
    unsigned n;
    struct { uint64_t begin, end; } gaps[MaxGaps];
} PollTimes;
static PollTimes wakes, reads;
static void recordPoll(PollTimes *p, uint64_t t) {
    uint64_t delta=t-p->last;
    if(delta>p->peak)p->peak=delta;
    if(delta>GapMS*NSEC_PER_MSEC && p->n<MaxGaps) {
        p->gaps[p->n].begin=p->last;
        p->gaps[p->n++].end=t;
    }
    p->last=t;
}
static NSArray *pollGaps(const PollTimes *p, uint64_t start) {
    NSMutableArray *out=[NSMutableArray arrayWithCapacity:p->n];
    for(unsigned i=0;i<p->n;i++){
        [out addObject:@[@(ms(p->gaps[i].begin-start)),@(ms(p->gaps[i].end-start))]];
    }
    return out;
}
static BOOL checkPollTimes(void) {
    uint64_t start=123456789;
    wakes.last=start;
    recordPoll(&wakes,start+GapMS*NSEC_PER_MSEC);
    recordPoll(&wakes,start+(GapMS+32)*NSEC_PER_MSEC);
    recordPoll(&wakes,start+(GapMS+33)*NSEC_PER_MSEC);
    recordPoll(&wakes,start+(GapMS+42)*NSEC_PER_MSEC);
    NSArray *expected=@[@[@(GapMS),@(GapMS+32)],@[@(GapMS+33),@(GapMS+42)]];
    return wakes.peak==32*NSEC_PER_MSEC && [pollGaps(&wakes,start) isEqual:expected];
}

enum { Side=40 };
typedef struct {
    size_t offsets[Side*Side], bpp;
    uint64_t hash, probes, totalNS, maxNS;
    unsigned samples, busy, unstable, skipped;
} Grid;
static BOOL layout(Grid *g, IOSurfaceRef surface) {
    const size_t stride=IOSurfaceGetBytesPerRow(surface);
    const size_t bpp=IOSurfaceGetBytesPerElement(surface);
    if(IOSurfaceGetPlaneCount(surface) || IOSurfaceGetWidth(surface)!=Width ||
       IOSurfaceGetHeight(surface)!=Height || (bpp!=4 && bpp!=8) ||
       stride<Width*bpp || stride>IOSurfaceGetAllocSize(surface)/Height) return NO;
    g->bpp=bpp;
    for(size_t y=0;y<Side;y++)for(size_t x=0;x<Side;x++){
        size_t row=((2*y+1)*Height)/(2*Side), col=((2*x+1)*Width)/(2*Side);
        g->offsets[y*Side+x]=row*stride+col*bpp;
    }
    return YES;
}
static BOOL sample(Grid *g, IOSurfaceRef surface, uint32_t seed, uint64_t when) {
    const IOSurfaceLockOptions flags=kIOSurfaceLockReadOnly|kIOSurfaceLockAvoidSync;
    uint32_t before=0, after=0;
    g->probes++;
    if(IOSurfaceLock(surface,flags,&before)!=KERN_SUCCESS){g->busy++;return NO;}
    const uint8_t *base=IOSurfaceGetBaseAddress(surface);
    uint64_t h=UINT64_C(14695981039346656037);
    if(base && before==seed){
        for(size_t i=0;i<Side*Side;i++){
            const uint8_t *p=base+g->offsets[i];
            uint64_t v=0;
            if(g->bpp==4)memcpy(&v,p,4);else memcpy(&v,p,8);
            h=(h^v)*UINT64_C(1099511628211);
        }
    }
    if(IOSurfaceUnlock(surface,flags,&after)!=KERN_SUCCESS || !base ||
       before!=seed || after!=seed){g->unstable++;return NO;}
    if(g->samples)push(h!=g->hash ? &fingerprints : &repeats,when);
    g->hash=h;
    g->samples++;
    return YES;
}

static NSDictionary *stats(Series *s,uint64_t start){
    NSMutableArray *points=[NSMutableArray array], *gaps=[NSMutableArray array];
    unsigned slow=0;
    for(unsigned i=0;i<s->n;i++){
        [points addObject:@(ms(s->times[i]-start))];
        if(i){ double dt=ms(s->times[i]-s->times[i-1]); [gaps addObject:@(dt)]; slow += dt>25; }
    }
    [gaps sortUsingSelector:@selector(compare:)];
    id (^pct)(double)=^id(double p){ return gaps.count ? gaps[(NSUInteger)ceil(gaps.count*p)-1] : NSNull.null; };
    return @{@"n":@(s->n),@"events_ms":points,@"over_25ms":@(slow),@"p50_ms":pct(.5),@"p95_ms":pct(.95),
             @"p99_ms":pct(.99),@"max_ms":pct(1)};
}

int main(int argc,char **argv){@autoreleasepool{
    if(argc==2 && !strcmp(argv[1],"--check")){
        if(!loadCore())return 2;
        if(!checkPollTimes()){fprintf(stderr,"Offline polling check failed\n");return 2;}
        puts("Offline CoreSimulator API check passed. No device lookup or LCD access.");
        return 0;
    }
    NSUUID *key=argc==4 && !strcmp(argv[1],"--udid") ? requestedDevice(argv[2]) : nil;
    char *end=NULL;
    double seconds=key ? strtod(argv[3],&end) : 0;
    if(!key || *end || !(seconds>=.5 && seconds<=MaxSeconds)){
        fprintf(stderr,"usage: screen_changes --check | --udid BENCH_UUID seconds (0.5 to 120)\n");
        return 2;
    }
    if(!loadCore())return 2;
    id lcd=nil;
    __attribute__((objc_precise_lifetime)) id device=booted16e(key,&lcd);
    if(!device)return 2;
    if(![lcd respondsToSelector:@selector(registerCallbackWithUUID:damageRectanglesCallback:)] ||
       ![lcd respondsToSelector:@selector(unregisterDamageRectanglesCallbackWithUUID:)]){
        fprintf(stderr,"Unsupported simulator damage callback API\n");return 2;
    }
    id surface=[lcd framebufferSurface];
    if(!matchesLCD(surface)){fprintf(stderr,"Lost LCD\n");return 2;}
    IOSurfaceRef ref=(__bridge IOSurfaceRef)surface;
    Grid grid={0};
    if(!layout(&grid,ref)){fprintf(stderr,"Unsupported dedicated LCD layout\n");return 2;}
    uint32_t seed=IOSurfaceGetSeed(ref);
    uint64_t polls=0, start=stamp();
    reads.last=start;
    double epoch=[NSDate date].timeIntervalSince1970;
    __block BOOL running=YES;
    NSUUID *token=NSUUID.UUID;
    [lcd registerCallbackWithUUID:token damageRectanglesCallback:^(NSArray *unused){ (void)unused;
        os_unfair_lock_lock(&guard);
        if(running)push(&damage,stamp());
        os_unfair_lock_unlock(&guard);
    }];
    wakes.last=stamp();
    uint64_t nextCheck=wakes.last+250000000, stop=start+(uint64_t)(seconds*1e9);
    unsigned swaps=0, attemptsLeft=2;
    BOOL lost=NO;
    fprintf(stderr,"READY %.6f\n",epoch);fflush(stderr);
    while(wakes.last<stop){@autoreleasepool{
        [[NSRunLoop currentRunLoop] runUntilDate:[NSDate dateWithTimeIntervalSinceNow:.001]];
        uint64_t t=stamp(); polls++;
        recordPoll(&wakes,t);
        BOOL swapped=NO;
        if(t>=nextCheck){
            id fresh=[lcd framebufferSurface];
            if(!matchesLCD(fresh) || !targetMatches(device,key)){lost=YES;break;}
            if(IOSurfaceGetID((__bridge IOSurfaceRef)fresh)!=IOSurfaceGetID((__bridge IOSurfaceRef)surface)){
                surface=fresh; ref=(__bridge IOSurfaceRef)surface; swaps++;
                if(!layout(&grid,ref)){lost=YES;break;}
                swapped=YES;
            }
            nextCheck=t+250000000;
        }
        uint32_t now=IOSurfaceGetSeed(ref);
        recordPoll(&reads,stamp());
        if(swapped || now!=seed){
            if(attemptsLeft)grid.skipped++;
            seed=now;push(&changes,reads.last);attemptsLeft=2;
        }
        if(attemptsLeft){
            uint64_t began=stamp();
            if(sample(&grid,ref,seed,began))attemptsLeft=0;
            else if(!--attemptsLeft)grid.skipped++;
            uint64_t cost=stamp()-began;
            grid.totalNS+=cost;
            if(cost>grid.maxNS)grid.maxNS=cost;
        }
    }}
    os_unfair_lock_lock(&guard);running=NO;os_unfair_lock_unlock(&guard);
    [lcd unregisterDamageRectanglesCallbackWithUUID:token];
    if(attemptsLeft)grid.skipped++;
    const BOOL valid=changes.n<capacity && damage.n<capacity && fingerprints.n<capacity && repeats.n<capacity &&
        reads.n<MaxGaps && wakes.n<MaxGaps;
    NSDictionary *result=@{@"start_epoch_s":@(epoch),@"duration_ms":@(ms(wakes.last-start)),@"polls":@(polls),
        @"max_poll_ms":@(ms(wakes.peak)),@"surface_swaps":@(swaps),@"truncated":@((BOOL)!valid),
        @"poll_gap_threshold_ms":@(GapMS),@"poll_gaps_ms":pollGaps(&wakes,start),
        @"max_seed_poll_ms":@(ms(reads.peak)),@"seed_poll_gaps_ms":pollGaps(&reads,start),
        @"damage":stats(&damage,start),@"seed":stats(&changes,start),
        @"fingerprint":stats(&fingerprints,start),@"duplicates":stats(&repeats,start),
        @"grid":@{@"side":@(Side),@"samples":@(grid.samples),@"attempts":@(grid.probes),
            @"busy":@(grid.busy),@"unstable":@(grid.unstable),@"skipped":@(grid.skipped),
            @"lost_lcd":@(lost),@"total_ms":@(ms(grid.totalNS)),@"max_ms":@(ms(grid.maxNS))}};
    NSData *data=[NSJSONSerialization dataWithJSONObject:result options:NSJSONWritingSortedKeys error:nil];
    if(!data)return 2;fwrite(data.bytes,1,data.length,stdout);putchar('\n');
    return valid && grid.samples && !lost?0:2;
}}
