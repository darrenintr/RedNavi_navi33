// SPDX-License-Identifier: BSD-3-Clause
// Exercise the desktop sink without opening a GPU, touching any shared files,
// or requiring a display role. Run the queued callbacks on a simulated clock.
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define NSEC_PER_MSEC 1000000ull
#define NSEC_PER_SEC 1000000000ull
#define DISPATCH_TIME_NOW 0
#define QOS_CLASS_UTILITY 1
#define dispatch_get_global_queue(q, flags) (q)
#define dispatch_time(now, delta) (delta)
static void (*queued)(void *), (*timer)(void *);
static void dispatch_async_f(int q, void *ctx, void (*fn)(void *)) {
    assert(q == QOS_CLASS_UTILITY && !ctx && !queued);
    queued = fn;
}
static void dispatch_after_f(uint64_t delay, int q, void *ctx, void (*fn)(void *)) {
    assert(q == QOS_CLASS_UTILITY && !ctx && !timer && delay == 4 * NSEC_PER_SEC);
    timer = fn;
}
static void run_poll(void) {
    assert(queued);
    void (*fn)(void *) = queued;
    queued = NULL;
    fn(NULL);
}
static int allowed, armed, sink = -1;
static uint64_t now = NSEC_PER_SEC;
static int rn_caret_display_authorized(void) { return allowed; }
static uint64_t rn_profile_now(void) { return now; }
static int marker(const char *name, struct stat *st) {
    assert(!strcmp(name, "/Users/Shared/rednavi-caret-arm"));
    *st = (struct stat){.st_mode = S_IFREG | 0600, .st_nlink = 1};
    st->st_mtime = time(NULL);
    return armed ? 0 : -1;
}
static int create_sink(const char *path, int flags, int mode) {
    assert(!strncmp(path, "/private/var/tmp/rednavi-caret-", strlen("/private/var/tmp/rednavi-caret-")));
    assert(flags == (O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW) && mode == 0600);
    assert(sink >= 0);
    return dup(sink);
}
typedef struct rn_vk_image { unsigned w, h, surfId; struct rn_vk_image *base; } rn_vk_image;
typedef struct { rn_vk_image *image; int clear, load_dont_care; } rn_vk_target;
static atomic_uint caret_lines;
enum { CARET_MAX_LINES = 4096 };
#define lstat marker
#define open create_sink
#include "../../RedNaviMTL/rn_vk_caret_bench.inc"
#undef open
#undef lstat

int main(void) {
    struct stat st = {.st_mode = S_IFREG | 0600, .st_nlink = 1};
    st.st_mtime = 50;
    assert(caret_marker_valid(&st, 55) && !caret_marker_valid(&st, 56) && !caret_marker_valid(&st, 49));
    st.st_uid = 501; assert(!caret_marker_valid(&st, 50)); st.st_uid = 0;
    st.st_nlink = 2; assert(!caret_marker_valid(&st, 50)); st.st_nlink = 1;
    st.st_size = 1; assert(!caret_marker_valid(&st, 50)); st.st_size = 0;
    st.st_mode = S_IFREG | 0666; assert(!caret_marker_valid(&st, 50));
    st.st_mode = S_IFLNK | 0600; assert(!caret_marker_valid(&st, 50));

    rn_vk_image field = {720, 136, 1, NULL}, desktop = {1920, 1080, 2, NULL};
    rn_vk_image small = {640, 56, 3, NULL}, view = {640, 56, 0, &small};
    rn_vk_target target = {.image = &field}, other = {.image = &desktop}, cropped = {.image = &view};
    assert(!caret_bench_ready(&target, 1, 1) && !queued);
    allowed = 1;
    assert(!caret_bench_ready(&other, 1, 1) && !queued);
    assert(!caret_bench_ready(&target, 1, 0) && !queued);
    target.clear = 1; assert(!caret_bench_ready(&target, 1, 1) && !queued); target.clear = 0;
    target.load_dont_care = 1; assert(!caret_bench_ready(&target, 1, 1) && !queued); target.load_dont_care = 0;
    field.surfId = 0; assert(!caret_bench_ready(&target, 1, 1) && !queued); field.surfId = 1;
    assert(!caret_bench_ready(&target, 1, 1)); run_poll();
    assert(!timer && !caret_bench_ready(&target, 1, 1) && !queued);
    now += NSEC_PER_SEC;
    FILE *f = tmpfile(); assert(f); sink = fileno(f);
    armed = 1;
    assert(!caret_bench_ready(&target, 1, 1)); run_poll();
    assert(timer && caret_bench_ready(&target, 1, 1) && caret_bench_ready(&cropped, 1, 1));
    assert(!caret_bench_ready(&other, 1, 1) && !caret_bench_ready(&target, 1, 0));
    caret_append(7, "begin", 5);
    assert(lseek(sink, 0, SEEK_END) == 0); // worker has not flushed yet
    char long_line[512]; memset(long_line, 'a', sizeof(long_line) - 1); long_line[511] = 0;
    for (unsigned i = 0; i < CARET_MAX_LINES; i++) caret_append(7, long_line, 511);
    assert(caret_used < CARET_BUFFER_BYTES && !caret_active());
    assert(!memcmp(caret_buffer + caret_used - strlen("pass=7 truncated\n"), "pass=7 truncated\n", strlen("pass=7 truncated\n")));
    const size_t used = caret_used;
    atomic_store(&caret_lines, 1); // exercise the independent time limit
    now += 4 * NSEC_PER_SEC;
    caret_append(8, "late", 4);
    assert(!caret_active() && caret_used == used);
    timer(NULL);
    assert(lseek(sink, 0, SEEK_END) == (off_t)used && !caret_buffer && caret_fd == -1);
    assert(!caret_bench_ready(&target, 1, 1) && !queued);
    fclose(f);
    puts("Caret bench: role, geometry, marker, deadline, buffered one-shot output and byte cap: PASS");
    return 0;
}
