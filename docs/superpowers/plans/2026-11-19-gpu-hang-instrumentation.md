# The GPU hang: the recorder, the capability switch and the seed audit Implementation Plan

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:subagent-driven-development (recommended) or superpowers:executing-plans to implement this plan task-by-task. Steps use checkbox (`- [ ]`) syntax for tracking.

**Goal:** Make the next hang of the graphics queue write down what it was doing and what the card said about it, so that the repair is a decision and not a guess; and make the capability answers of the plug-in changeable from the outside, so that a suspect can be tested on a running desktop without a rebuild.

**Architecture:** The recorder is a new plain C module, `RedNaviMTL/rn_hang.c`, that the host can test. The Vulkan layer tells it, through a callback, that the GPU has stopped; the Metal layer fills it in with the description of the command buffer that was in flight and with the state of the card read out of the IORegistry of the probe. The capability switch is a second plain C module, `RedNaviMTL/rn_caps.c`, that reads three files under `/Users/Shared` and answers the capability questions of the plug-in out of them. The seed audit is a pair of counters in the import path that say whether the seed of an IOSurface moves when its content moves, which is the question that decides whether the comparison of every surface of every frame can be skipped.

**Tech Stack:** C for the two new modules and their host tests, Objective-C for the plug-in, C for the Vulkan layer, the IORegistry of the probe for the state of the card.

## Global Constraints

- Code, comments, docs and commit messages are in English, plain prose.
- Licence is BSD-3-Clause. Do not copy code from projects with other or restrictive licences.
- Nothing outside `RedNaviMTL/` changes, and `RN_UAPI_VERSION` stays 15: the bridge of the card speaks it and the kext and the bridge have to match exactly.
- No allocation on the path of a frame. The recorder keeps its memory from the start and only writes into it.
- The window server writes to `/private/tmp`, `/private/var/tmp` and `/Library/Logs/WindowServer` and nowhere else; the dump goes to `/private/tmp`.
- The window server has no environment of its own, so every switch is a file under `/Users/Shared`, the way `/Users/Shared/rednavi-off` and `/Users/Shared/rednavi-dcn-direct` already are.
- The Makefile fails the build on an unresolved `_g[A-Z]` symbol; run `nm -u` on the binary after every change that removes code.
- Do not commit vendor firmware, the VBIOS, raw EDIDs or anything generated from them.
- The GPU is the only display device on this machine. A hang is recovered through the USB EFI, so every trial needs SSH on and a USB copy of the EFI without the kexts.

---

### Task 1: The recorder

The recorder keeps what the plug-in was doing when the GPU stopped and writes it into a file. It is plain C without Objective-C and without IOKit, so that the host can test it. The state of the card is read by the caller and handed over as text; the description of the command buffer is written by the caller through a callback, because the records of a command buffer live in Objective-C objects.

**Files:**
- Create: `RedNaviMTL/rn_hang.h`
- Create: `RedNaviMTL/rn_hang.c`
- Create: `tests/host/metal_hang_test.c`
- Modify: `Makefile` (the target `test-metal-hang`, next to the other metal tests)

**Interfaces:**
- Consumes: nothing.
- Produces:
  - `rn_hang *rn_hang_create(void)` and `void rn_hang_destroy(rn_hang *h)`.
  - `void rn_hang_set_current(rn_hang *h, void *records)`, `void rn_hang_clear_current(rn_hang *h)`: the command buffer that is in flight. The records are alive while the commit waits for the GPU, so the description of the command buffer that hung can be written at the moment the wait gives up. The records are the `NSMutableArray` of the command buffer (`RedNaviMTLCommandBuffer.records`).
  - `uint64_t rn_hang_current_number(const rn_hang *h)`: the number the recorder gave to the command buffer that is in flight.
  - `void rn_hang_state(rn_hang *h, const char *name, const char *value)`: one line of the state of the card.
  - `void rn_hang_clear_state(rn_hang *h)`: forgets the lines of the state, so that a second hang in the same process does not keep the lines of the first one.
  - `void rn_hang_submit(rn_hang *h, const char *digest)`: the digest of a submission that was made. The last `RN_HANG_HISTORY` of them are kept.
  - `const char *rn_hang_dump(rn_hang *h, const char *dir, uint64_t serial, const char *wait_path, int wait_result, int recovered, rn_hang_describe_fn describe, void *ctx)`: writes the file and returns its name, or NULL when the file could not be written.
  - `typedef void (*rn_hang_describe_fn)(void *ctx, void *records, FILE *out)`.

- [ ] **Step 1: Write the failing test**

`tests/host/metal_hang_test.c`:

```c
// The recorder of the hang: the digests of the submissions, the state of the card and the file that is written when the GPU stops.
#include "../../RedNaviMTL/rn_hang.c"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static int described;
static void describe(void *ctx, void *records, FILE *out) {
    (void)ctx;
    described++;
    fprintf(out, "records %s\n", records ? "here" : "none");
}

static char *slurp(const char *path) {
    FILE *f = fopen(path, "r");
    if (!f) return NULL;
    static char text[65536];
    const size_t n = fread(text, 1, sizeof(text) - 1, f);
    text[n] = 0;
    fclose(f);
    return text;
}

int main(void) {
    char dir[] = "/tmp/rn_hang_test_XXXXXX";
    assert(mkdtemp(dir));

    rn_hang *h = rn_hang_create();
    assert(h);

    // The state of the card is kept, line by line.
    rn_hang_state(h, "navi33-mmhub-vm.gfx_fault_status", "0x0");
    rn_hang_state(h, "navi33-mmhub-vm.gfx_fault_addr_lo", "0x1d");
    assert(rn_hang_current_number(h) == 0);

    // The submissions are kept, and the oldest is dropped when the ring is full.
    for (unsigned i = 0; i < RN_HANG_HISTORY + 5; i++) {
        rn_hang_set_current(h, (void *)(uintptr_t)(i + 1));
        char digest[64];
        snprintf(digest, sizeof(digest), "digest %u", i);
        rn_hang_submit(h, digest);
        rn_hang_clear_current(h);
    }

    // The dump writes the header, the state, the description of the command buffer in flight and the digests.
    rn_hang_set_current(h, (void *)(uintptr_t)0x1234);
    described = 0;
    const char *file = rn_hang_dump(h, dir, 4242, "render", -4, -4, describe, NULL);
    assert(file);
    assert(described == 1);
    assert(strstr(file, "rednavi-hang-") != NULL);

    const char *text = slurp(file);
    assert(text);
    assert(strstr(text, "vulkan serial 4242"));
    assert(strstr(text, "wait render"));
    assert(strstr(text, "wait result -4"));
    assert(strstr(text, "navi33-mmhub-vm.gfx_fault_status = 0x0"));
    assert(strstr(text, "records here"));
    // The oldest digest that is kept is the one of the fifth submission; the newest is the last.
    assert(strstr(text, "digest 5"));
    assert(strstr(text, "digest 68"));
    assert(!strstr(text, "digest 4\n"));

    // A directory that does not exist gives no file.
    rn_hang *h2 = rn_hang_create();
    assert(h2);
    assert(rn_hang_dump(h2, "/nonexistent-directory-for-the-test", 1, "render", -4, -4, describe, NULL) == NULL);

    rn_hang_destroy(h);
    rn_hang_destroy(h2);
    printf("metal_hang_test: PASS\n");
    return 0;
}
```

- [ ] **Step 2: Run the test to verify it fails**

Run: `make test-metal-hang`
Expected: the build fails with `'../../RedNaviMTL/rn_hang.c' file not found`.

- [ ] **Step 3: Write the header**

`RedNaviMTL/rn_hang.h`:

```c
// What the plug-in was doing when the GPU stopped, and what the card said about it.
//
// Plain C, without Objective-C and without IOKit, so that the host can test it. The state of the card is read by the caller and handed over
// as text; the description of the command buffer is written by the caller through a callback, because the records of a command buffer live in
// Objective-C objects.
#ifndef REDNAVI_RN_HANG_H
#define REDNAVI_RN_HANG_H

#include <stdint.h>
#include <stdio.h>

#define RN_HANG_HISTORY 64            // the submissions whose digest is kept
#define RN_HANG_TEXT 512              // the length of one digest
#define RN_HANG_STATE_LINES 64        // the lines of the state of the card
#define RN_HANG_STATE_TEXT 256        // the length of one line of the state

// The description of the command buffer that is in flight. The caller writes it into the file of the dump.
typedef void (*rn_hang_describe_fn)(void *ctx, void *records, FILE *out);

typedef struct rn_hang rn_hang;

rn_hang *rn_hang_create(void);
void rn_hang_destroy(rn_hang *h);

// The command buffer that is in flight. Its records are alive while the commit waits for the GPU, so that the description of the command
// buffer that hung can be written at the moment the wait gives up.
void rn_hang_set_current(rn_hang *h, void *records);
void rn_hang_clear_current(rn_hang *h);
uint64_t rn_hang_current_number(const rn_hang *h);

// Forgets the lines of the state of the card, so that a second hang in the same process does not keep the lines of the first one.
void rn_hang_clear_state(rn_hang *h);

// One line of the state of the card, read by the caller out of the IORegistry of the probe.
void rn_hang_state(rn_hang *h, const char *name, const char *value);

// The digest of a submission that was made. The last RN_HANG_HISTORY of them are kept, with the number the recorder gave them.
void rn_hang_submit(rn_hang *h, const char *digest);

// The dump: the header, the state of the card, the description of the command buffer in flight and the digests of the last submissions, in a
// file under `dir`. The name of the file is returned, or NULL when the file could not be written.
const char *rn_hang_dump(rn_hang *h, const char *dir, uint64_t serial, const char *wait_path, int wait_result, int recovered,
                         rn_hang_describe_fn describe, void *ctx);

#endif
```

- [ ] **Step 4: Write the implementation**

`RedNaviMTL/rn_hang.c`:

```c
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
```

- [ ] **Step 5: Add the target to the Makefile**

Next to `test-metal-command-lifecycle` in the `Makefile`:

```make
build/metal_hang_test: tests/host/metal_hang_test.c RedNaviMTL/rn_hang.c RedNaviMTL/rn_hang.h
	@mkdir -p build
	$(CC) $(CPPFLAGS) $(CFLAGS) -Wall -Wextra $< -pthread -o $@

.PHONY: test-metal-hang
test-metal-hang: build/metal_hang_test
	./build/metal_hang_test
```

- [ ] **Step 6: Run the test to verify it passes**

Run: `make test-metal-hang`
Expected: `metal_hang_test: PASS`.

- [ ] **Step 7: Commit**

```bash
git add RedNaviMTL/rn_hang.h RedNaviMTL/rn_hang.c tests/host/metal_hang_test.c Makefile
git commit -m "Add the recorder of a hang of the graphics queue"
```

---

### Task 2: The file that a hang writes

The Vulkan layer learns that the GPU has stopped in one place: `resolve_fence_wait`, when the first wait of eight seconds and the recovery wait of one second have both failed. The recorder has to run there, before `vk->deviceFailed` is set, because after it the plug-in answers everything with "RADV is not available" and the reason is gone.

The description of the command buffer comes from the Metal side: the records of a command buffer are alive while the commit waits for the GPU, so the commit that hung is described by the records that are still on the stack.

**Files:**
- Modify: `RedNaviMTL/rn_vk.h` (the type of the reporter and the setter)
- Modify: `RedNaviMTL/rn_vk.c` (the call in `resolve_fence_wait`)
- Modify: `RedNaviMTL/compute.m` (the recorder, the description, the state of the card, the commit wrapper)

**Interfaces:**
- Consumes: the recorder of Task 1 (`rn_hang_create`, `rn_hang_set_current`, `rn_hang_clear_current`, `rn_hang_state`, `rn_hang_submit`, `rn_hang_dump`).
- Produces:
  - `typedef void (*rn_vk_hang_reporter)(void *ctx, const char *path, uint64_t serial, int wait_result, int recovered);`
  - `void rn_vk_set_hang_reporter(rn_vk_hang_reporter reporter, void *ctx);`

- [ ] **Step 1: Add the reporter to the Vulkan layer**

In `RedNaviMTL/rn_vk.h`, next to the other setters:

```c
// Called when the plug-in gives up waiting for the GPU: the caller writes down what the command buffer was doing and what the card said.
typedef void (*rn_vk_hang_reporter)(void *ctx, const char *path, uint64_t serial, int wait_result, int recovered);
void rn_vk_set_hang_reporter(rn_vk_hang_reporter reporter, void *ctx);
```

In `RedNaviMTL/rn_vk.c`, above `resolve_fence_wait`:

```c
static rn_vk_hang_reporter g_hang_reporter;
static void *g_hang_ctx;

void rn_vk_set_hang_reporter(rn_vk_hang_reporter reporter, void *ctx) {
    g_hang_reporter = reporter;
    g_hang_ctx = ctx;
}
```

And in `resolve_fence_wait`, where `vk->deviceFailed = 1` is set:

```c
        if (!*executed) {
            // The GPU has stopped. The caller writes down what the command buffer was doing and what the card says about it, before the
            // device is marked as failed: after that the plug-in answers everything with "RADV is not available" and the reason is gone.
            if (g_hang_reporter) g_hang_reporter(g_hang_ctx, path, serial, (int)wait, (int)recovered);
            vk->deviceFailed = 1;
```

- [ ] **Step 2: Write the description of a command buffer**

In `RedNaviMTL/compute.m`, next to the trace block that already walks the records (the block that answers to `/Users/Shared/rednavi-trace`). The records are the `NSMutableArray` `RedNaviMTLCommandBuffer.records`, and the pipeline names are the `NSString` array `RedNaviMTLRenderPipelineState.names`:

```objc
// The description of a command buffer for the file that is written when the GPU stops: the passes, their targets and the draws.
static void rn_describe_records(void *ctx, void *records, FILE *out) {
    (void)ctx;
    NSMutableArray *recs = (__bridge NSMutableArray *)records;
    if (!recs) { fprintf(out, "no records\n"); return; }
    for (id rec in recs) {
        if ([rec isKindOfClass:[RNRenderPass class]]) {
            RNRenderPass *rp = rec;
            fprintf(out, "pass with %u draws\n", (unsigned)rp->draws.count);
            for (unsigned i = 0; i < rp->nt; i++) {
                RedNaviMTLTexture *t = rp->tex[i];
                fprintf(out, "  target %u: %lux%lu format %lu%s\n", i, (unsigned long)t->w, (unsigned long)t->h,
                        (unsigned long)t->pf, t->surf ? " (IOSurface)" : "");
            }
            for (RNDraw *dw in rp->draws)
                fprintf(out, "  draw: %s / %s, %u vertices x %u instances\n",
                        dw->pso && dw->pso->names[0] ? [dw->pso->names[0] UTF8String] : "-",
                        dw->pso && dw->pso->names[1] ? [dw->pso->names[1] UTF8String] : "-",
                        dw->vertexCount, dw->instanceCount);
        } else if ([rec isKindOfClass:[RNBlit class]]) fprintf(out, "blit\n");
        else if ([rec isKindOfClass:[RNDispatch class]]) fprintf(out, "compute dispatch\n");
    }
}

// The digest of a command buffer: the names of the pipelines it draws with. It is kept for the last submissions, so that the file of a hang
// shows what the command buffers around it did.
static void rn_digest_records(id records, char *out, size_t len) {
    out[0] = 0;
    size_t used = 0;
    for (id rec in records) {
        if (![rec isKindOfClass:[RNRenderPass class]]) continue;
        RNRenderPass *rp = rec;
        for (RNDraw *dw in rp->draws) {
            const char *v = dw->pso && dw->pso->names[0] ? [dw->pso->names[0] UTF8String] : "-";
            const char *f = dw->pso && dw->pso->names[1] ? [dw->pso->names[1] UTF8String] : "-";
            const int n = snprintf(out + used, len - used, "%s%s/%s", used ? " " : "", v, f);
            if (n < 0 || (size_t)n >= len - used) { out[len - 1] = 0; return; }
            used += (size_t)n;
        }
    }
}
```

- [ ] **Step 3: Write the state of the card**

In `RedNaviMTL/compute.m`, next to the description:

```objc
// The state of the card, read out of the IORegistry of the probe: the latches of the hub, of the graphics queue and the counters of the
// driver. The probe publishes them as dictionaries of numbers, and they die with the machine, so they are read at the moment the wait gives up.
static void rn_hang_read_state(rn_hang *h) {
    io_service_t probe = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("RedNaviProbe"));
    if (!probe) { rn_hang_state(h, "probe", "not found"); return; }
    static const char *const props[] = {"navi33-mmhub-vm", "navi33-gfx-queue", "navi33-queue-stall", "navi33-vm"};
    for (unsigned i = 0; i < sizeof(props) / sizeof(props[0]); i++) {
        CFTypeRef value = IORegistryEntryCreateCFProperty(probe, CFSTR(props[i]), kCFAllocatorDefault, 0);
        if (!value) { rn_hang_state(h, props[i], "not published"); continue; }
        if (CFGetTypeID(value) == CFDictionaryGetTypeID()) {
            const CFIndex count = CFDictionaryGetCount((CFDictionaryRef)value);
            const void *keys[64], *values[64];
            CFDictionaryGetKeysAndValues((CFDictionaryRef)value, keys, values);
            for (CFIndex k = 0; k < count && k < 64; k++) {
                char name[96], text[96], line[192];
                if (!CFStringGetCString((CFStringRef)keys[k], name, sizeof(name), kCFStringEncodingUTF8)) continue;
                int64_t number = 0;
                if (CFNumberGetValue((CFNumberRef)values[k], kCFNumberSInt64Type, &number))
                    snprintf(text, sizeof(text), "0x%llx", (unsigned long long)number);
                else
                    snprintf(text, sizeof(text), "?");
                snprintf(line, sizeof(line), "%s.%s", props[i], name);
                rn_hang_state(h, line, text);
            }
        } else {
            char text[96];
            CFStringGetCString((CFStringRef)value, text, sizeof(text), kCFStringEncodingUTF8);
            rn_hang_state(h, props[i], text);
        }
        CFRelease(value);
    }
    IOObjectRelease(probe);
}
```

- [ ] **Step 4: Wire the recorder into the plug-in**

In `RedNaviMTL/compute.m`, at the top of the file, next to the other file scope state:

```objc
static rn_hang *g_hang;                            // the recorder of a hang, one per process
```

And the reporter, next to `rn_hang_read_state`:

```objc
// What the plug-in does when the GPU stops: it writes down what the command buffer was doing and what the card said about it.
static void rn_hang_report(void *ctx, const char *path, uint64_t serial, int wait_result, int recovered) {
    (void)ctx;
    if (!g_hang) return;
    rn_hang_clear_state(g_hang);
    rn_hang_read_state(g_hang);
    const char *file = rn_hang_dump(g_hang, "/private/tmp", serial, path, wait_result, recovered, rn_describe_records, NULL);
    rn_log("the GPU stopped: %s", file ? file : "the file could not be written");
}
```

In `rn_compute_install`, where the device class is set up, add:

```objc
    if (!g_hang) {
        g_hang = rn_hang_create();
        rn_vk_set_hang_reporter(rn_hang_report, NULL);
    }
```

- [ ] **Step 5: Keep the command buffer that is in flight**

In `RedNaviMTL/compute.m`, rename the body of the commit and wrap it, so that the recorder is cleared on every path out of the commit:

```objc
- (BOOL)commitBodyWithFrame:(NSSet *)frame {
    // The recorder holds the records of the command buffer that is in flight: they are alive while the commit waits for the GPU, so the
    // description of the command buffer that hung can be written at the moment the wait gives up.
    rn_hang_set_current(g_hang, (__bridge void *)self->records);
    const BOOL ok = [self rn_commit_body:frame];
    char digest[RN_HANG_TEXT];
    rn_digest_records(self->records, digest, sizeof(digest));
    rn_hang_submit(g_hang, digest);
    rn_hang_clear_current(g_hang);
    return ok;
}

- (BOOL)rn_commit_body:(NSSet *)frame {
```

The body of the old method follows unchanged.

- [ ] **Step 6: Build and check the symbol table**

Run: `make && nm -u build/Release/RedNaviMTLDriver.bundle/Contents/MacOS/RedNaviMTLDriver | grep ' _g[A-Z]'`
Expected: the build succeeds and the grep prints nothing.

If the bundle is not built by `make` alone, run `make build/Release/RedNaviMTLDriver.bundle` and check `nm -u` on the binary of the bundle.

- [ ] **Step 7: Run the existing tests**

Run: `make test && make test-metal-pipeline && make test-metal-descriptor-pool && make test-metal-command-lifecycle && make test-metal-hang`
Expected: all of them pass.

- [ ] **Step 8: Commit**

```bash
git add RedNaviMTL/rn_vk.h RedNaviMTL/rn_vk.c RedNaviMTL/compute.m
git commit -m "Write down what the GPU was doing when it stopped"
```

---

### Task 3: The capability switch

The plug-in answers a long list of capability questions, and CoreAnimation reads the answers to decide which code path it takes. The plug-in claims the Apple 1 and 2 families, the common families 1 to 3 and Metal 3, and it answers yes to a list of features that were never audited against the feature tables of Apple. A feature that is claimed and not implemented is a path that CoreAnimation takes and the plug-in does not handle.

So the answers have to be changeable from the outside, without a rebuild and without a reboot. Three files under `/Users/Shared` hold the change:

* `/Users/Shared/rednavi-caps-off` — one capability name per line; every name in it is answered no.
* `/Users/Shared/rednavi-caps-on` — one capability name per line; every name in it is answered yes.
* `/Users/Shared/rednavi-caps-family` — a single number: the only family the plug-in claims, in the numbers `supportsFamily:` uses (`2001` is Mac1, `2002` is Mac2, `3001` to `3003` are the common families, `5001` is Metal 3).

**Files:**
- Create: `RedNaviMTL/rn_caps.h`
- Create: `RedNaviMTL/rn_caps.c`
- Create: `tests/host/metal_caps_test.c`
- Modify: `RedNaviMTL/compute.m` (the answers come out of the table)
- Modify: `Makefile` (the target `test-metal-caps`)

**Interfaces:**
- Consumes: nothing.
- Produces:
  - `void rn_caps_read(rn_caps *c, const char *dir)`: reads the three files under `dir`.
  - `int rn_caps_answer(const rn_caps *c, const char *name, int value)`: the answer for one capability.
  - `int rn_caps_family(const rn_caps *c, long family)`: whether the family is claimed.

- [ ] **Step 1: Write the failing test**

`tests/host/metal_caps_test.c`:

```c
// The switch of the capability answers: the three files under /Users/Shared and what they do to the answers.
#include "../../RedNaviMTL/rn_caps.c"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static void write_file(const char *path, const char *text) {
    FILE *f = fopen(path, "w");
    assert(f);
    fputs(text, f);
    fclose(f);
}

int main(void) {
    char dir[] = "/tmp/rn_caps_test_XXXXXX";
    assert(mkdtemp(dir));

    rn_caps caps;
    // Without the files the answers are the ones of the plug-in.
    rn_caps_read(&caps, dir);
    assert(rn_caps_answer(&caps, "supportsPullModelInterpolation", 1) == 1);
    assert(rn_caps_answer(&caps, "supportsMemorylessRenderTargets", 0) == 0);
    assert(rn_caps_family(&caps, 5001) == 1);

    char path[512];
    snprintf(path, sizeof(path), "%s/rednavi-caps-off", dir);
    write_file(path, "# a comment\nsupportsPullModelInterpolation\nsupportsTextureOutOfBoundsReads\n");
    snprintf(path, sizeof(path), "%s/rednavi-caps-on", dir);
    write_file(path, "supportsMemorylessRenderTargets\n");
    snprintf(path, sizeof(path), "%s/rednavi-caps-family", dir);
    write_file(path, "2001\n");

    rn_caps_read(&caps, dir);
    assert(rn_caps_answer(&caps, "supportsPullModelInterpolation", 1) == 0);
    assert(rn_caps_answer(&caps, "supportsTextureOutOfBoundsReads", 1) == 0);
    assert(rn_caps_answer(&caps, "supportsMemorylessRenderTargets", 0) == 1);
    assert(rn_caps_answer(&caps, "supportsSomethingElse", 1) == 1);
    assert(rn_caps_family(&caps, 5001) == 0);
    assert(rn_caps_family(&caps, 2001) == 1);

    printf("metal_caps_test: PASS\n");
    return 0;
}
```

- [ ] **Step 2: Run the test to verify it fails**

Run: `make test-metal-caps`
Expected: the build fails with `'../../RedNaviMTL/rn_caps.c' file not found`.

- [ ] **Step 3: Write the header**

`RedNaviMTL/rn_caps.h`:

```c
// The answers the plug-in gives about itself, and what the files under /Users/Shared may change about them.
//
// The window server has no environment of its own, so a switch that has to work on a running desktop is a file. Three of them are read:
// rednavi-caps-off (the names that are answered no), rednavi-caps-on (the names that are answered yes) and rednavi-caps-family (the only
// family the plug-in claims).
#ifndef REDNAVI_RN_CAPS_H
#define REDNAVI_RN_CAPS_H

#define RN_CAPS_NAMES 64
#define RN_CAPS_NAME 64

typedef struct {
    char name[RN_CAPS_NAME];
    int value;
} rn_caps_entry;

typedef struct {
    rn_caps_entry off[RN_CAPS_NAMES];
    unsigned noff;
    rn_caps_entry on[RN_CAPS_NAMES];
    unsigned non;
    long family;                     // 0: every family the plug-in supports
} rn_caps;

// Reads the three files under `dir`. A file that is not there changes nothing.
void rn_caps_read(rn_caps *c, const char *dir);

// The answer for one capability: the one of the files when they name it, the one of the plug-in otherwise.
int rn_caps_answer(const rn_caps *c, const char *name, int value);

// Whether the family is claimed: every one of them when no family is named, only the named one otherwise.
int rn_caps_family(const rn_caps *c, long family);

#endif
```

- [ ] **Step 4: Write the implementation**

`RedNaviMTL/rn_caps.c`:

```c
#include "rn_caps.h"
#include <stdio.h>
#include <string.h>

static void read_names(rn_caps_entry *out, unsigned *n, const char *path) {
    FILE *f = fopen(path, "r");
    if (!f) return;
    char line[128];
    while (fgets(line, sizeof(line), f) && *n < RN_CAPS_NAMES) {
        char *p = line;
        while (*p == ' ' || *p == '\t') p++;
        char *end = p + strlen(p);
        while (end > p && (end[-1] == '\n' || end[-1] == '\r' || end[-1] == ' ' || end[-1] == '\t')) end--;
        *end = 0;
        if (!*p || *p == '#') continue;
        snprintf(out[*n].name, RN_CAPS_NAME, "%s", p);
        out[*n].value = 0;
        (*n)++;
    }
    fclose(f);
}

void rn_caps_read(rn_caps *c, const char *dir) {
    if (!c || !dir) return;
    memset(c, 0, sizeof(*c));
    char path[512];
    snprintf(path, sizeof(path), "%s/rednavi-caps-off", dir);
    read_names(c->off, &c->noff, path);
    snprintf(path, sizeof(path), "%s/rednavi-caps-on", dir);
    read_names(c->on, &c->non, path);
    snprintf(path, sizeof(path), "%s/rednavi-caps-family", dir);
    FILE *f = fopen(path, "r");
    if (f) {
        long value = 0;
        if (fscanf(f, "%ld", &value) == 1) c->family = value;
        fclose(f);
    }
    for (unsigned i = 0; i < c->non; i++) c->on[i].value = 1;
}

int rn_caps_answer(const rn_caps *c, const char *name, int value) {
    if (!c || !name) return value;
    for (unsigned i = 0; i < c->non; i++) if (!strcmp(c->on[i].name, name)) return c->on[i].value;
    for (unsigned i = 0; i < c->noff; i++) if (!strcmp(c->off[i].name, name)) return c->off[i].value;
    return value;
}

int rn_caps_family(const rn_caps *c, long family) {
    if (!c || !c->family) return 1;
    return family == c->family;
}
```

- [ ] **Step 5: Add the target to the Makefile**

```make
build/metal_caps_test: tests/host/metal_caps_test.c RedNaviMTL/rn_caps.c RedNaviMTL/rn_caps.h
	@mkdir -p build
	$(CC) $(CPPFLAGS) $(CFLAGS) -Wall -Wextra $< -o $@

.PHONY: test-metal-caps
test-metal-caps: build/metal_caps_test
	./build/metal_caps_test
```

- [ ] **Step 6: Run the test to verify it passes**

Run: `make test-metal-caps`
Expected: `metal_caps_test: PASS`.

- [ ] **Step 7: Make the answers of the plug-in come out of the table**

In `RedNaviMTL/compute.m`, at the top of the file:

```objc
#include "rn_caps.h"
#include "rn_hang.h"
static rn_caps g_caps;                              // what the files under /Users/Shared change about the answers
static uint64_t g_caps_checked;                     // when the files were checked the last time
static uint64_t g_caps_interval;                    // how long a check takes
```

And next to the recorder:

```objc
// The files are read again at most once a second, so that a change takes effect on a running desktop without a rebuild.
static void rn_caps_maybe_reload(void) {
    static mach_timebase_info_data_t tb;
    static dispatch_once_t once;
    dispatch_once(&once, ^{ mach_timebase_info(&tb); });
    if (!g_caps_interval) g_caps_interval = 1000000000ull * tb.numer / tb.denom;
    const uint64_t now = mach_absolute_time();
    if (g_caps_checked && now - g_caps_checked < g_caps_interval) return;
    g_caps_checked = now;
    rn_caps_read(&g_caps, "/Users/Shared");
}
```

The answers of `supportsFamily:` become:

```objc
            const BOOL yes = rn_caps_family(&g_caps, family) &&
                (family == 2001 || family == 2002 || (family >= 3001 && family <= 3003) || family == 5001);
```

And the answers of the table of capabilities become:

```objc
                const BOOL v = rn_caps_answer(&g_caps, nm, caps[i].value);
```

The call of `rn_caps_maybe_reload()` goes into the commit body, at the start of `rn_commit_body:`, so that it runs about sixty times a second:

```objc
    rn_caps_maybe_reload();
```

- [ ] **Step 8: Build and run the tests**

Run: `make && make test && make test-metal-pipeline && make test-metal-descriptor-pool && make test-metal-command-lifecycle && make test-metal-hang && make test-metal-caps`
Expected: all of them pass.

- [ ] **Step 9: Commit**

```bash
git add RedNaviMTL/rn_caps.h RedNaviMTL/rn_caps.c RedNaviMTL/compute.m tests/host/metal_caps_test.c Makefile
git commit -m "Let the capability answers of the plug-in be changed from the outside"
```

---

### Task 4: The seed audit

The comparison of every surface of every frame is the largest cost of the plug-in: 104.4 GB in the measurement of 65 seconds, against 6.4 GB of copy. Almost nothing changes, so the win is in skipping comparisons, not in making them cheaper.

The comparison is the authority on purpose, because a writer has been seen changing the pixels of an IOSurface without advancing its seed. The question that decides whether the seed can be trusted is therefore a question of measurement: **does the seed move when the content moves?** The audit counts it.

In `syncFromSurface` the seed of the surface is read when the surface is locked, and the seed of the last sync is kept in `surfSeed`. The audit counts three cases:

* the seed moved and the content changed: the comparison was needed and the seed was enough;
* the seed moved and the content did not: the comparison was needed and the seed was enough;
* **the seed did not move and the content changed: the writer changed the pixels without advancing the seed, and the seed cannot be trusted for it.**

The third case is the one that decides. If it does not happen, the comparison can be skipped for every surface whose seed did not move.

**Files:**
- Modify: `RedNaviMTL/compute.m` (the counters, the audit in the import path, the line of the commit)

**Interfaces:**
- Consumes: nothing.
- Produces: the line of the commit grows by one field: `seed audit: N comparisons, M with the seed moved, K with the content changed and the seed still`.

- [ ] **Step 1: Add the counters**

In `RedNaviMTL/compute.m`, next to the other file scope counters:

```objc
static _Atomic long g_audit_compared, g_audit_seed_moved, g_audit_changed_wo_seed;   // the audit of the seed of the surfaces
```

- [ ] **Step 2: Count the cases in the import path**

In `syncFromSurface`, the block that compares the surface against its host copy becomes:

```objc
    rn_row_damage damage;
    const BOOL track = compare && rn_surface_damage_enabled();
    const size_t copied = readable ? rn_copy_surface_pixels(dst, row, src, pitch, row, h, compare, path, NO, track ? &damage : NULL) : 0;
    if (readable && copied) {
        if (track) rn_vk_surface_host_wrote_rows(img, (uint32_t)damage.first, (uint32_t)damage.end);
        else rn_vk_image_host_wrote(img);
    }
    // The audit of the seed: does the seed of the surface move when its content moves? The seed is what decides whether the comparison of a
    // surface can be skipped, and it is not trusted today because a writer was seen changing the pixels without advancing it.
    if (compare) {
        atomic_fetch_add(&g_audit_compared, 1);
        if (seed != surfSeed) atomic_fetch_add(&g_audit_seed_moved, 1);
        else if (copied) atomic_fetch_add(&g_audit_changed_wo_seed, 1);
    }
    surfSeed = seed;
```

The `seed` is read when the surface is locked, above this block, and `surfSeed` still holds the seed of the last sync at this point: the assignment `surfSeed = seed;` comes after the block and must stay there.

- [ ] **Step 3: Print the counters in the line of the commit**

In `rn_commit_stats`, the counters are read with `atomic_exchange` and printed at the end of the line:

```objc
    const long audit_compared = atomic_exchange(&g_audit_compared, 0);
    const long audit_moved = atomic_exchange(&g_audit_seed_moved, 0);
    const long audit_wo_seed = atomic_exchange(&g_audit_changed_wo_seed, 0);
```

and the line grows by:

```objc
"; seed audit: %ld comparisons, %ld with the seed moved, %ld with the content changed and the seed still"
```

with the three numbers after the existing fields.

- [ ] **Step 4: Build and run the tests**

Run: `make && make test && make test-metal-pipeline && make test-metal-descriptor-pool && make test-metal-command-lifecycle && make test-metal-hang && make test-metal-caps`
Expected: all of them pass.

- [ ] **Step 5: Commit**

```bash
git add RedNaviMTL/compute.m
git commit -m "Measure whether the seed of an IOSurface moves when its content moves"
```

---

### Task 5: The trial

The recorder is worth nothing until a hang is caught with it. The trial costs one restart of the window server, which ends the session of the agent: the agent comes back when the user logs in again.

**Files:**
- Modify: `docs/M6_ACCEL_HANDOFF.md` (what the trial found)

**Interfaces:**
- Consumes: the plug-in of Tasks 1 to 4.
- Produces: the file of the hang, or the knowledge that there was no hang.

- [ ] **Step 1: Build and stage the bundle**

```
make build/Release/RedNaviMTLDriver.bundle
sudo sh scripts/rn_stage_mtl_bundle.sh build/Release/RedNaviMTLDriver.bundle
```

Expected: the bundle is installed and signed. The translator of the bundle has to be the paired build, the one the Makefile checks; the cache of the translations has to be filled for it, the way `tools/air_prewarm` does it for the three libraries of the compositor.

- [ ] **Step 2: Arm the desktop of the card**

```
sudo rm -f /Users/Shared/rednavi-off
sudo sh scripts/rn_gpu_desktop.sh boot on
```

Expected: `boot status` says that the daemon is armed.

- [ ] **Step 3: Start the window server again**

```
sudo killall -9 WindowServer
```

The session of the agent ends here. The user logs in again.

- [ ] **Step 4: Use the desktop**

The user uses the desktop the way it is used, and tries the minimise animation and the application launcher as well. Nothing else is needed: the hang of 2026-11-19 happened on its own, with nothing on the screen but the wallpaper.

- [ ] **Step 5: Read what the hang wrote**

When the hang comes, the agent runs:

```
ls -lt /private/tmp/rednavi-hang-*.log
```

and reads the file. The state of the card is still there, because the machine did not reboot:

```
ioreg -rn RedNaviProbe -l -x | grep -E 'navi33-(mmhub-vm|gfx-queue|queue-stall|vm)'
```

The file answers the three questions of the design:

* did the hub report a fault (`gfx_fault_status`, `gfx_fault_addr_lo`)? A fault with an address is a shader that read something it should not have read; no fault with a queue that does not move is a wait that never ends.
* which draw was the last one (the description of the command buffer in flight)?
* which surface was it writing (the targets of the pass)?

- [ ] **Step 6: Write down what was found**

`docs/M6_ACCEL_HANDOFF.md` gets a section at the top with the date, the file of the hang and what it says. The statement of the cause is only made when the file supports it; until then the section says what was observed and what is still open.

- [ ] **Step 7: Commit**

```bash
git add docs/M6_ACCEL_HANDOFF.md
git commit -m "Record what the recorder caught when the graphics queue stopped"
```

---

## What this plan does not do

The repair of the hang, the skip of the comparison for the surfaces whose seed did not move, and the rest of the work for sixty a second are decided by what the recorder finds. They are a later plan, and the design of that plan is written when the file of the hang has been read.

The measurement of the trace of 2026-11-19 says that merging the comparison and the copy into one pass is not worth it: the comparison moved 104.4 GB and the copy 6.4 GB, so a pass that copied every row to save a second read of six percent of the rows would cost more than it saves. The win is in not comparing.
