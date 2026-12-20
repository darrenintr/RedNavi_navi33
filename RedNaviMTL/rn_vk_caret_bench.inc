// SPDX-License-Identifier: BSD-3-Clause
// Desktop diagnostic build only. Poll and write on a worker, never on the
// display's recording thread. No environment-supplied path or offscreen gate.
static atomic_bool caret_polling;
static atomic_ullong caret_check_after, caret_until;
static pthread_mutex_t caret_lock = PTHREAD_MUTEX_INITIALIZER;
static char *caret_buffer;
static size_t caret_used;
static int caret_fd = -1;
enum { CARET_BUFFER_BYTES = 1024 * 1024 };

static int caret_marker_valid(const struct stat *st, time_t now) {
    return S_ISREG(st->st_mode) && st->st_uid == 0 && st->st_nlink == 1 &&
           !(st->st_mode & 022) && !st->st_size && now >= st->st_mtime &&
           difftime(now, st->st_mtime) <= 5;
}

static void caret_finish(void *unused) {
    (void)unused;
    pthread_mutex_lock(&caret_lock);
    atomic_store(&caret_until, 0);
    char *data = caret_buffer;
    size_t bytes = caret_used;
    caret_buffer = NULL;
    int fd = caret_fd;
    caret_fd = -1;
    pthread_mutex_unlock(&caret_lock);
    for (size_t pos = 0; pos < bytes;) {
        ssize_t n = write(fd, data + pos, bytes - pos);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) break;
        pos += (size_t)n;
    }
    close(fd);
    free(data);
    // Leave polling latched: only one bounded capture per process lifetime.
}

static void caret_poll(void *unused) {
    (void)unused;
    struct stat st;
    if (!lstat("/Users/Shared/rednavi-caret-arm", &st) && caret_marker_valid(&st, time(NULL)) &&
        rn_caret_display_authorized()) {
        char path[128];
        snprintf(path, sizeof(path), "/private/var/tmp/rednavi-caret-%d-%" PRIu64 ".trace", getpid(), rn_profile_now());
        char *buf = malloc(CARET_BUFFER_BYTES);
        if (buf) {
            int fd = open(path, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW, 0600);
            if (fd >= 0) {
                pthread_mutex_lock(&caret_lock);
                caret_buffer = buf;
                caret_fd = fd;
                atomic_store(&caret_until, rn_profile_now() + 4ull * NSEC_PER_SEC);
                pthread_mutex_unlock(&caret_lock);
                dispatch_after_f(dispatch_time(DISPATCH_TIME_NOW, 4ll * NSEC_PER_SEC),
                                 dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), NULL, caret_finish);
                return;
            }
            free(buf);
        }
    }
    atomic_store(&caret_polling, 0);
}

static int caret_active(void) {
    const uint64_t until = atomic_load(&caret_until);
    return until && rn_profile_now() < until && atomic_load(&caret_lines) < CARET_MAX_LINES;
}

static int caret_bench_ready(const rn_vk_target *targets, unsigned nt, int feedback) {
    // The broad filter exhausted 4096 lines in 272 ms. Keep the compositor's
    // retained field (with or without its margins), even if no snapshot was
    // possible. Match the attachment dimensions independently of damage.
    if (!feedback || nt != 1 || targets[0].clear || targets[0].load_dont_care ||
        !targets[0].image || !rn_caret_display_authorized()) return 0;
    const rn_vk_image *im = targets[0].image;
    if (!(im->base ? im->base : im)->surfId ||
        !((im->w == 720 && im->h == 136) || (im->w == 640 && im->h == 56))) return 0;
    if (caret_active()) return 1;
    if (atomic_load(&caret_polling)) return 0;
    uint64_t now = rn_profile_now();
    if (now >= atomic_load(&caret_check_after) && !atomic_exchange(&caret_polling, 1)) {
        atomic_store(&caret_check_after, now + 250ull * NSEC_PER_MSEC);
        dispatch_async_f(dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), NULL, caret_poll);
    }
    return 0;
}

static void caret_append(unsigned pass, const char *line, int length) {
    if (!caret_active()) return;
    pthread_mutex_lock(&caret_lock);
    if (caret_buffer && caret_active()) {
        unsigned count = atomic_load(&caret_lines);
        size_t left = CARET_BUFFER_BYTES - caret_used;
        const int truncate = count + 1 == CARET_MAX_LINES || length < 0 || length >= 512 || left < 576;
        int n = snprintf(caret_buffer + caret_used, left, "pass=%u %s\n", pass, truncate ? "truncated" : line);
        if (n > 0 && (size_t)n < left) caret_used += (size_t)n;
        count = truncate || n <= 0 || (size_t)n >= left ? CARET_MAX_LINES : count + 1;
        atomic_store(&caret_lines, count);
    }
    pthread_mutex_unlock(&caret_lock);
}
