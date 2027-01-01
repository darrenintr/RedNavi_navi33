// SPDX-License-Identifier: BSD-3-Clause
// Linux packet-only benchmark. Feed ffprobe's size,pos,flags CSV for a
// 120-packet MP4 on stdin. The FIFO and replay list model the VT boundary.
// Build twice against rn_vk_video.c from the baseline and the working tree.
#include "rn_packet_fixture.h"
#include <semaphore.h>
#include <stdatomic.h>
#include <sys/resource.h>

enum { INPUTS = 120, COUNT = INPUTS * 500, DEPTH = 16 };
typedef struct {
    uint8_t *data;
    size_t size;
    bool key;
} Input;
typedef struct {
    uint64_t start;
#ifdef RN_PACKET_BASELINE
    uint8_t *bytes;
#else
    rn_vk_video_packet_t *packet;
#endif
} Job;

static Input inputs[INPUTS];
static Job queue[DEPTH], history[INPUTS];
static sem_t slots, ready;
static atomic_uint queued;
static unsigned peak, retained, released, growths;
static uint64_t depth_sum, enqueue[COUNT], completion[COUNT];
static PacketReceiver receiver;

static uint64_t now(clockid_t id) {
    struct timespec ts;
    assert(!clock_gettime(id, &ts));
    return (uint64_t)ts.tv_sec * 1000000000 + ts.tv_nsec;
}

static void release_token(void *token) {
    assert(token == &receiver);
    ++released;
}

static void forget_history(void) {
    while (retained) {
#ifdef RN_PACKET_BASELINE
        free(history[--retained].bytes);
#else
        rn_vk_video_packet_release(&device, history[--retained].packet);
#endif
    }
}

static void *consume(void *unused) {
    (void)unused;
    rn_vk_video_session_t *s = new_session(&receiver);
    for (int i = 0; i < COUNT; ++i) {
        assert(!sem_wait(&ready));
        Job job = queue[i % DEPTH];
        atomic_fetch_sub(&queued, 1);
        sem_post(&slots);
        Input src = inputs[i % INPUTS];
        if (src.key) forget_history();
#ifdef RN_PACKET_BASELINE
        // The previous VT history was a separate NSData copy on the worker.
        uint8_t *borrowed = job.bytes;
        job.bytes = malloc(src.size);
        assert(job.bytes);
        memcpy(job.bytes, borrowed, src.size);
        size_t capacity = s->pkt_cap;
        int rc = rn_vk_video_decode_submit_timed(s, borrowed, src.size, src.key, i, i - 2,
                                                  &receiver, release_token, NULL, NULL);
        growths += capacity != s->pkt_cap;
#else
        int rc = rn_vk_video_decode_submit_packet(s, job.packet, src.key, i, i - 2,
                                                   &receiver, release_token, NULL, NULL);
        assert(receiver.held->data == job.packet->data);
#endif
        assert(!rc && receiver.held->pts == i && receiver.held->size == (int)src.size);
        assert(retained < INPUTS);
        history[retained++] = job;
        completion[i] = now(CLOCK_MONOTONIC) - job.start;
        if (i < INPUTS) assert(!memcmp(receiver.held->data, src.data, src.size));
    }
    forget_history();
    rn_vk_video_session_destroy(s);
    return NULL;
}

static int compare(const void *a, const void *b) {
    uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;
    return (x > y) - (x < y);
}

static void percentiles(const char *label, uint64_t *samples) {
    qsort(samples, COUNT, sizeof(*samples), compare);
    printf(" %s_ns=%lu/%lu/%lu", label, samples[COUNT / 2 - 1],
           samples[COUNT * 95 / 100 - 1], samples[COUNT * 99 / 100 - 1]);
}

static unsigned rss_kib(void) {
    FILE *f = fopen("/proc/self/statm", "r");
    unsigned pages;
    assert(f && fscanf(f, "%*u%u", &pages) == 1);
    fclose(f);
    return pages * (unsigned)sysconf(_SC_PAGESIZE) / 1024;
}

int main(int argc, char **argv) {
    assert(argc == 2);
    FILE *f = fopen(argv[1], "rb");
    assert(f);
    for (int i = 0; i < INPUTS; ++i) {
        long offset;
        char flags[16];
        Input *in = &inputs[i];
        assert(scanf("%zu,%ld,%15s", &in->size, &offset, flags) == 3);
        assert(in->size && in->size <= 1024 * 1024 && !fseek(f, offset, SEEK_SET));
        in->data = malloc(in->size);
        assert(in->data && fread(in->data, 1, in->size, f) == in->size);
        in->key = flags[0] == 'K';
    }
    fclose(f);
    assert(inputs[0].key);
    assert(!sem_init(&slots, 0, DEPTH) && !sem_init(&ready, 0, 0));
    pthread_t worker;
    uint64_t rss = 0;
    uint64_t start = now(CLOCK_MONOTONIC), cpu = now(CLOCK_PROCESS_CPUTIME_ID);
    assert(!pthread_create(&worker, NULL, consume, NULL));
    for (int i = 0; i < COUNT; ++i) {
        assert(!sem_wait(&slots)); // exclude harness backpressure from submission latency
        Input src = inputs[i % INPUTS];
        Job *job = &queue[i % DEPTH];
        uint64_t begin = now(CLOCK_MONOTONIC);
        job->start = begin;
#ifdef RN_PACKET_BASELINE
        job->bytes = src.data; // immutable corpus keeps old borrowed bytes valid
#else
        uint8_t *data;
        assert(!rn_vk_video_packet_alloc(&device, src.size, &job->packet, &data));
        memcpy(data, src.data, src.size);
#endif
        unsigned depth = atomic_fetch_add(&queued, 1) + 1;
        sem_post(&ready);
        enqueue[i] = now(CLOCK_MONOTONIC) - begin;
        depth_sum += depth;
        if (peak < depth) peak = depth;
        if (i && i % (COUNT / 10) == 0) rss += rss_kib();
    }
    assert(!pthread_join(worker, NULL));
    uint64_t wall = now(CLOCK_MONOTONIC) - start;
    cpu = now(CLOCK_PROCESS_CPUTIME_ID) - cpu;
    struct rusage usage;
    assert(!getrusage(RUSAGE_SELF, &usage));
    assert(released == COUNT && receiver.sends == COUNT && queued == 0);
    printf("%s packets_s=%.0f cpu_pct=%.1f peak_KiB=%ld steady_KiB=%lu depth=%.2f/%u",
           argv[1], COUNT * 1e9 / wall, cpu * 100.0 / wall, usage.ru_maxrss, rss / 9,
           (double)depth_sum / COUNT, peak);
    percentiles("enqueue", enqueue);
    percentiles("completion", completion);
    printf(" packets=%u ff_copies=%u scratch_growths=%u\n", released, receiver.copies, growths);
    for (int i = 0; i < INPUTS; ++i) free(inputs[i].data);
    sem_destroy(&slots);
    sem_destroy(&ready);
    return 0;
}
