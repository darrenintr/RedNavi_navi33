#include "rn_hang.h"
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

struct rn_hang {
    pthread_mutex_t lock;
    void *current;                             // the records of the command buffer that is in flight
    uint64_t counter;                          // the number the recorder gives to the command buffers
    uint64_t current_number;
    char state[RN_HANG_STATE_LINES][RN_HANG_STATE_TEXT];
    unsigned nstate;
    char digests[RN_HANG_HISTORY][RN_HANG_TEXT];
    uint64_t numbers[RN_HANG_HISTORY];
    unsigned next, count;                      // where the next digest goes, and how many there are
    char file[512];
};

rn_hang *rn_hang_create(void) {
    rn_hang *h = calloc(1, sizeof(*h));
    if (!h) return NULL;
    pthread_mutex_init(&h->lock, NULL);
    return h;
}

void rn_hang_destroy(rn_hang *h) {
    if (!h) return;
    pthread_mutex_destroy(&h->lock);
    free(h);
}

void rn_hang_set_current(rn_hang *h, void *records) {
    if (!h) return;
    pthread_mutex_lock(&h->lock);
    h->current = records;
    h->current_number = ++h->counter;
    pthread_mutex_unlock(&h->lock);
}

void rn_hang_clear_current(rn_hang *h) {
    if (!h) return;
    pthread_mutex_lock(&h->lock);
    h->current = NULL;
    pthread_mutex_unlock(&h->lock);
}

uint64_t rn_hang_current_number(const rn_hang *h) { return h ? h->current_number : 0; }

void rn_hang_clear_state(rn_hang *h) {
    if (!h) return;
    pthread_mutex_lock(&h->lock);
    h->nstate = 0;
    pthread_mutex_unlock(&h->lock);
}

void rn_hang_state(rn_hang *h, const char *name, const char *value) {
    if (!h || !name || !value) return;
    pthread_mutex_lock(&h->lock);
    if (h->nstate < RN_HANG_STATE_LINES)
        snprintf(h->state[h->nstate++], RN_HANG_STATE_TEXT, "%s = %s", name, value);
    pthread_mutex_unlock(&h->lock);
}

void rn_hang_submit(rn_hang *h, const char *digest) {
    if (!h) return;
    pthread_mutex_lock(&h->lock);
    snprintf(h->digests[h->next], RN_HANG_TEXT, "%s", digest ? digest : "");
    h->numbers[h->next] = h->counter;
    h->next = (h->next + 1) % RN_HANG_HISTORY;
    if (h->count < RN_HANG_HISTORY) h->count++;
    pthread_mutex_unlock(&h->lock);
}

const char *rn_hang_dump(rn_hang *h, const char *dir, uint64_t serial, const char *wait_path, int wait_result, int recovered,
                         rn_hang_describe_fn describe, void *ctx) {
    if (!h || !dir) return NULL;
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    char path[512];
    snprintf(path, sizeof(path), "%s/rednavi-hang-%d-%lld.log", dir, (int)getpid(), (long long)ts.tv_sec);
    FILE *f = fopen(path, "w");
    if (!f) return NULL;
    pthread_mutex_lock(&h->lock);
    fprintf(f, "rednavi hang dump\n");
    fprintf(f, "pid %d\n", (int)getpid());
    fprintf(f, "time %lld\n", (long long)ts.tv_sec);
    fprintf(f, "vulkan serial %llu\n", (unsigned long long)serial);
    fprintf(f, "recorder number %llu\n", (unsigned long long)h->current_number);
    fprintf(f, "wait %s\n", wait_path ? wait_path : "-");
    fprintf(f, "wait result %d\n", wait_result);
    fprintf(f, "recovery result %d\n", recovered);
    fprintf(f, "--- the state of the card ---\n");
    for (unsigned i = 0; i < h->nstate; i++) fprintf(f, "%s\n", h->state[i]);
    fprintf(f, "--- the command buffer in flight ---\n");
    if (describe) describe(ctx, h->current, f); else fprintf(f, "no description\n");
    fprintf(f, "--- the last submissions ---\n");
    for (unsigned i = 0; i < h->count; i++) {
        const unsigned k = (h->next + RN_HANG_HISTORY - h->count + i) % RN_HANG_HISTORY;
        fprintf(f, "%llu %s\n", (unsigned long long)h->numbers[k], h->digests[k]);
    }
    pthread_mutex_unlock(&h->lock);
    fclose(f);
    snprintf(h->file, sizeof(h->file), "%s", path);
    return h->file;
}
