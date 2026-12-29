// SPDX-License-Identifier: BSD-3-Clause
// x86_64 macOS 26 AppleGVA vendor ABI. See docs/logs/navi33/applegva-2026-12-29.md
// for the compatibility references, isolation boundary and qualification limits.
// Only the two AVD entry points are exported. There is no VT registration here.
#include "rn_gva_vcn.h"
#include "rn_gva_bitstream.h"
#include "rn_gva_identity.h"
#include <CoreVideo/CVPixelBuffer.h>
#include <dlfcn.h>
#include <limits.h>
#include <os/log.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if !defined(__x86_64__)
#error AppleGVA vendor ABI is only implemented for x86_64
#endif

enum { ok = 0, unsupported = 1, bad_format = 3, rejected = 5, no_memory = 7 };
enum { process = 2, encode = 0x20, analyze = 0x40, interactive = 0x80, avc = 0x800, hevc = 0x1000 };
enum { max_contexts = 16, max_pools = 8, max_buffers = 32, max_commands = 32,
       max_pool_bytes = 64 << 20, max_driver_bytes = 256 << 20 };
typedef uint64_t word;
typedef word (*entry)(word, word, word);
typedef struct { void *driver; entry functions[16]; } dispatch;
typedef struct { uint32_t count, reserved; void *items; } list;
typedef struct { uint32_t code, flags; } format;
typedef struct {
    uint32_t id;
    char name[132];
    word budget;
    uint32_t reserved[2];
} engine;
typedef struct {
    uint32_t operation, flags;
    word variant;
    uint32_t engine, reserved;
    word read_rate, write_rate;
    uint32_t inputs;
    format input[64];
    uint32_t outputs;
    format output[64];
    void *next;
} feature;
typedef struct { list engines, features; } capabilities;
typedef struct {
    uint32_t renderer, reserved;
    capabilities *caps;
    word version;
    uint32_t flags;
    char name[16];
} identity;
typedef struct {
    uint32_t operation, flags;
    word variant;
    uint32_t engine, reserved, rate, pad, width, height;
    format input, output;
    void *next;
} function;
typedef struct { list requests; void **results; } contexts;
typedef struct { contexts *batch; capabilities *caps; } init;
typedef struct {
    uint32_t operation, flags;
    word variant, reserved;
    void *handle, *params, *extra, *output;
} command;
typedef struct { void *token; uint32_t flags, detail, status, error; } query;
typedef struct { uint32_t key, flags; void *data; } parameter;
_Static_assert(sizeof(dispatch) == 0x88 && sizeof(identity) == 0x30 && sizeof(engine) == 0x98, "AVD identity");
_Static_assert(sizeof(feature) == 0x438 && offsetof(feature, outputs) == 0x22c, "AVD capability");
_Static_assert(sizeof(function) == 0x40 && sizeof(command) == 0x38 && sizeof(query) == 0x18, "AVD records");

// Variable records belong to AppleGVA, with unaligned fields in some variants.
// Never retain these records, IOSurfaces or output pointers past the call.
static uint32_t u32(const void *base, size_t offset) {
    uint32_t n;
    memcpy(&n, (const uint8_t *)base + offset, sizeof(n));
    return n;
}
static void *ptr(const void *base, size_t offset) {
    void *p;
    memcpy(&p, (const uint8_t *)base + offset, sizeof(p));
    return p;
}
static void store32(void *base, size_t offset, uint32_t value) {
    memcpy((uint8_t *)base + offset, &value, sizeof(value));
}
static bool valid_list(const list *l, uint32_t limit) {
    return l && l->count && l->count <= limit && l->items;
}

enum { pixels_per_second = 4096u * 2160u * 60u };
static engine engines[] = { {4, "Navi 33 VCN", pixels_per_second, {0}} };
static feature features[] = {
#define VCN_FEATURE(sub) { .operation = encode, .variant = sub, .engine = 4, \
    .read_rate = pixels_per_second, .write_rate = pixels_per_second, \
    .inputs = 1, .input = {{'NV12', 1}}, .outputs = 1, .output = {{'rawb', 1}} }
    VCN_FEATURE(avc), VCN_FEATURE(analyze), VCN_FEATURE(interactive),
    // The interactive encoder queries the conversion stage separately.
    // It is fused into the encode, not a standalone pixel transfer service.
    {.operation = process, .variant = avc, .engine = 4, .read_rate = pixels_per_second,
     .write_rate = pixels_per_second, .inputs = 2, .input = {{'BGRA', 1}, {'2vuy', 1}},
     .outputs = 2, .output = {{'NV12', 1}, {'rawb', 1}}},
#if defined(RN_GVA_TEST_HEVC)
    VCN_FEATURE(hevc),
#endif
#undef VCN_FEATURE
};
static capabilities caps = {
    {sizeof(engines)/sizeof(*engines), 0, engines}, {sizeof(features)/sizeof(*features), 0, features}
};
static bool supported(uint32_t op, word sub) {
    for (unsigned i = 0; i < caps.features.count; ++i)
        if (features[i].operation == op && features[i].variant == sub) return true;
    return false;
}

typedef struct {
    void *data[max_buffers];
    uint32_t count, bytes;
} pool;
typedef struct {
    uint32_t operation;
    word variant;
    uint32_t width, height;
    int64_t frame;
    rn_gva_vcn *encoder;
    bool failed;
} stream;
typedef struct driver {
    struct driver *next;
    pool bits[max_pools], pixels[max_pools];
    size_t allocated;
    stream *streams[max_contexts];
    uint8_t *scratch;
    size_t scratch_size;
    uint64_t next_token;
    uint64_t tokens[1024];
    pthread_mutex_t mutex;
} driver;

// Lock order is the live handle list then a single driver. Deletion first
// detaches the handle, then waits for the last synchronous operation to finish.
static pthread_mutex_t handles = PTHREAD_MUTEX_INITIALIZER;
static driver *live;
static driver *acquire(word handle) {
    pthread_mutex_lock(&handles);
    driver *d = live;
    while (d && (word)d != handle) d = d->next;
    if (d) pthread_mutex_lock(&d->mutex);
    pthread_mutex_unlock(&handles);
    return d;
}
static void close_stream(stream *s) {
    if (!s) return;
    rn_gva_vcn_close(s->encoder);
    free(s);
}
static void release_pool(driver *d, pool *p) {
    for (unsigned i = 0; i < p->count; ++i) free(p->data[i]);
    d->allocated -= (size_t)p->count * p->bytes;
    memset(p, 0, sizeof(*p));
}
static word open_driver(word result, word b, word c) {
    (void)b; (void)c;
    if (!result) return rejected;
    *(void **)result = NULL;
    driver *d = calloc(1, sizeof(*d));
    if (!d || pthread_mutex_init(&d->mutex, NULL)) { free(d); return no_memory; }
    pthread_mutex_lock(&handles);
    d->next = live;
    live = d;
    pthread_mutex_unlock(&handles);
    *(void **)result = d;
    return ok;
}
static word close_driver(word handle, word b, word c) {
    (void)b; (void)c;
    pthread_mutex_lock(&handles);
    driver **link = &live;
    while (*link && (word)*link != handle) link = &(*link)->next;
    driver *d = *link;
    if (d) *link = d->next;
    pthread_mutex_unlock(&handles);
    if (!d) return rejected;
    pthread_mutex_lock(&d->mutex);
    for (unsigned i = 0; i < max_contexts; ++i) close_stream(d->streams[i]);
    for (unsigned i = 0; i < max_pools; ++i) {
        release_pool(d, d->bits + i);
        release_pool(d, d->pixels + i);
    }
    free(d->scratch);
    pthread_mutex_unlock(&d->mutex);
    pthread_mutex_destroy(&d->mutex);
    free(d);
    return ok;
}
static word create_streams(driver *d, init *request) {
    contexts *batch = request ? request->batch : NULL;
    if (!batch || !valid_list(&batch->requests, max_contexts) || !batch->results) return rejected;
    function **f = batch->requests.items;
    unsigned slots[max_contexts], found = 0, n = batch->requests.count;
    for (unsigned i = 0; i < max_contexts && found < n; ++i)
        if (!d->streams[i]) slots[found++] = i;
    if (found != n) return no_memory;
    for (unsigned i = 0; i < n; ++i) {
        if (!f[i] || !supported(f[i]->operation, f[i]->variant)) return unsupported;
        if (f[i]->width > 4096 || f[i]->height > 4096) return bad_format;
    }
    for (unsigned i = 0; i < n; ++i) {
        stream *s = calloc(1, sizeof(*s));
        if (!s) {
            while (i) {
                unsigned slot = slots[--i];
                close_stream(d->streams[slot]);
                d->streams[slot] = NULL;
            }
            return no_memory;
        }
        s->operation = f[i]->operation;
        s->variant = f[i]->variant;
        d->streams[slots[i]] = s;
    }
    for (unsigned i = 0; i < n; ++i) batch->results[i] = d->streams[slots[i]];
    request->caps = &caps;
    return ok;
}
static int stream_slot(driver *d, void *handle) {
    if (handle)
        for (int i = 0; i < max_contexts; ++i)
            if (d->streams[i] == handle) return i;
    return -1;
}
static word delete_streams(driver *d, list *l) {
    if (!valid_list(l, max_contexts)) return rejected;
    uint32_t mask = 0;
    for (unsigned i = 0; i < l->count; ++i) {
        int slot = stream_slot(d, ((void **)l->items)[i]);
        if (slot < 0 || (mask & (1u << slot))) return rejected;
        mask |= 1u << slot;
    }
    for (unsigned i = 0; i < max_contexts; ++i) {
        if (!(mask & (1u << i))) continue;
        close_stream(d->streams[i]);
        d->streams[i] = NULL;
    }
    return ok;
}

static uint32_t pool_slot(word id, bool pixels) {
    if (!pixels) return id < max_pools ? (uint32_t)id : max_pools;
    switch (id) {
        case 0x0e: return 0;
        case 0x10: return 1;
        case 0x1b: return 2;
        default: return max_pools;
    }
}
static word allocate_pool(driver *d, void *record, bool pixels) {
    if (!record) return rejected;
    uint32_t id = pool_slot(u32(record, 0), pixels), count = u32(record, pixels ? 0x10 : 0x14);
    size_t size = u32(record, 8);
    void *results = ptr(record, 0x18);
    if (pixels) {
        if (u32(record, 0) == 0x10 && count > 4) return rejected;
        size *= u32(record, 0xc);
    }
    if (!count || count > max_buffers || !size || !results || id >= max_pools ||
        size > max_pool_bytes / count || size * count > max_driver_bytes - d->allocated) return rejected;
    pool *p = (pixels ? d->pixels : d->bits) + id;
    if (p->count) return rejected;
    void **dest[max_buffers];
    for (unsigned i = 0; i < count; ++i) {
        dest[i] = pixels ? ptr(results, i * 0x38 + 0x30) : (void **)results + i;
        if (!dest[i]) return rejected;
    }
    p->bytes = (uint32_t)size;
    for (unsigned i = 0; i < count; ++i) {
        if (posix_memalign(&p->data[i], 4096, size)) {
            release_pool(d, p);
            return no_memory;
        }
        memset(p->data[i], 0, size);
        d->allocated += size;
        ++p->count;
    }
    for (unsigned i = 0; i < count; ++i) memcpy(dest[i], &p->data[i], sizeof(void *));
    return ok;
}

static word bitstream_info(void *req) {
    if (!req || u32(req, 0) != encode || !supported(encode, u32(req, 4))) return unsupported;
    for (unsigned i = 0; i < 6; ++i) store32(req, 0x1c + 4*i, 8);
    return ok;
}
static word pixel_info(void *req) {
    if (!req) return rejected;
    if (u32(req, 0x18) != 'NV12' && u32(req, 0x18) != '420v' && u32(req, 0x18) != '420f') return bad_format;
    uint32_t w = u32(req, 0x10), h = u32(req, 0x14);
    if (!w || !h || w > 4096 || h > 4096 || ((w | h) & 1) || u32(req, 0x20) != 2)
        return bad_format;
    uint32_t *width = ptr(req, 0x28), *height = ptr(req, 0x30);
    uint32_t *stride = ptr(req, 0x38), *align = ptr(req, 0x40);
    if (!width || !height || !stride || !align) return rejected;
    width[0] = w;
    width[1] = w / 2;
    height[0] = h;
    height[1] = h / 2;
    stride[0] = stride[1] = (w + 63u) & ~63u;
    align[0] = align[1] = 64;
    return ok;
}
static word parameters(list *l) {
    if (!valid_list(l, 64)) return rejected;
    parameter *p = l->items;
    for (unsigned i = 0; i < l->count; ++i) {
        void *data = p[i].data;
        if (p[i].key == 14) {
            p[i].data = &caps;
        } else if (!data) return rejected;
        else if (p[i].key == 9) {
            if (!supported(u32(data, 0), u32(data, 4))) return unsupported;
            store32(data, 12, pixels_per_second);
        } else if (p[i].key == 12 || p[i].key == 13) {
            store32(data, 0, pixels_per_second / 0x5a000 * 0x5a000);
        } else return unsupported;
    }
    return ok;
}

// Decode only the three tested 8-bit picture layouts. Each output belongs
// to a specific driver pool, never an arbitrary compressed-data address.
typedef struct {
    IOSurfaceRef image;
    uint32_t pool_id, index, start, capacity, qp, fps_num, fps_den;
    bool idr;
    void *length, *params;
} picture;

static word parse_picture(driver *d, const command *cmd, picture *p) {
    void *r = cmd->params;
    if (!r) return rejected;
    *p = (picture){.params = r, .fps_num = 60, .fps_den = 1};
    if (cmd->variant == hevc) {
        // 8-bit HEVC command ABI tested in isolation. The AMD plugin's
        // equivalent record is unqualified, so it has no IORegistry key.
        uint32_t type = u32(r, 0x33c);
        if (type > 21) return unsupported;
        p->idr = type >= 16;
        p->image = ptr(r, 0x10);
        p->qp = u32(r, 0x3d8);
        store32(r, 0x3a0, 0);
        store32(r, 0x3a8, 0);
    } else {
        bool fast = cmd->variant == interactive;
        void *nal = ptr(r, fast ? 0x470 : 0x310);
        void *pps = ptr(r, fast ? 0x460 : 0x2f8);
        p->length = ptr(r, fast ? 0x488 : 0x330);
        if (!nal || !pps || !p->length || !u32(r, fast ? 0x468 : 0x308)) return rejected;
        uint32_t type = u32(nal, 12);
        if (type != 1 && type != 5) return unsupported;
        p->idr = type == 5;
        p->pool_id = u32(r, fast ? 0x20 : 0);
        p->index = u32(r, fast ? 0x24 : 4);
        p->image = ptr(r, fast ? 0x40 : 0x20);
        if (fast) {
            store32(p->length, 0, 0);
            int64_t qp = 26LL + (int32_t)u32(pps, 0xa0) + (int32_t)u32(r, 0xdf4);
            p->qp = qp < 1 ? 1 : qp > 51 ? 51 : (uint32_t)qp;
        } else {
            p->capacity = u32(r, 8);
            p->start = u32(r, 12);
            store32(r, 0x10, p->start);
            store32(p->length, 0x3c, 0);
            store32(p->length, 0x6c, 0);
            void *rate = ptr(r, 0x328);
            if (!rate || u32(rate, 0) != 0 || !p->capacity) return rejected;
            p->qp = u32(rate, 0x10);
            uint32_t num = u32(rate, 0x24), den = u32(rate, 0x28);
            if (num && den && num <= 240ull * den) {
                p->fps_num = num;
                p->fps_den = den;
            }
        }
    }
    if (p->pool_id >= max_pools || p->qp > 51 || !p->image) return rejected;
    pool *out = d->bits + p->pool_id;
    if (!p->capacity) p->capacity = out->bytes;
    if (p->capacity > out->bytes || p->index >= out->count || p->start >= p->capacity)
        return rejected;
    if (!p->qp) p->qp = 1;
    if (CFGetTypeID(p->image) != IOSurfaceGetTypeID()) return bad_format;
    switch (IOSurfaceGetPixelFormat(p->image)) {
        case kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange:
        case kCVPixelFormatType_420YpCbCr8BiPlanarFullRange:
        case kCVPixelFormatType_32BGRA:
        case kCVPixelFormatType_422YpCbCr8: return ok;
        default: return bad_format;
    }
}

static word begin_stream(stream *s, const picture *p) {
    size_t w = IOSurfaceGetWidth(p->image), h = IOSurfaceGetHeight(p->image);
    if (w < 64 || h < 64 || w > 4096 || h > 4096 || ((w | h) & 1)) return bad_format;
    if (s->encoder) return w == s->width && h == s->height ? ok : bad_format;
    if (!p->idr) return rejected;
    Dl_info info = {0};
    char dir[PATH_MAX];
    if (!dladdr((void *)&begin_stream, &info) || !info.dli_fname ||
        info.dli_fname[0] != '/' || strlcpy(dir, info.dli_fname, sizeof(dir)) >= sizeof(dir))
        return rejected;
    char *suffix = strrchr(dir, '/');
    if (!suffix) return rejected;
    *suffix = 0;
    suffix = strrchr(dir, '/');
    if (!suffix || strcmp(suffix, "/MacOS")) return rejected;
    *suffix = 0;
    if (strlcat(dir, "/Resources/vk", sizeof(dir)) >= sizeof(dir)) return rejected;
    rn_vk_venc_codec_t codec = s->variant == hevc ? RN_VENC_HEVC : RN_VENC_H264;
    int rc = rn_gva_vcn_open_codec(&s->encoder, dir, codec, (uint32_t)w, (uint32_t)h,
                                    p->fps_num, p->fps_den, p->qp);
    if (rc) {
        os_log_error(OS_LOG_DEFAULT, "RedNavi VA VCN stream open failed %d", rc);
        return rejected;
    }
    s->width = (uint32_t)w;
    s->height = (uint32_t)h;
    return ok;
}

static word encode_one(driver *d, stream *s, const command *cmd) {
    if (s->failed) return rejected;
    // VCN handles analysis and encode together when the final input arrives.
    if (cmd->variant == analyze) return ok;
    picture p;
    word status = parse_picture(d, cmd, &p);
    if (status) return status;
    if (p.capacity > d->scratch_size) {
        void *buffer = realloc(d->scratch, p.capacity);
        if (!buffer) return no_memory;
        d->scratch = buffer;
        d->scratch_size = p.capacity;
    }
    status = begin_stream(s, &p);
    if (status) return status;
    if (rn_gva_vcn_set_qp(s->encoder, p.qp)) return unsupported;
    rn_vk_venc_frame_out_t packet = {.bitstream = d->scratch, .bitstream_cap = p.capacity};
    int rc = rn_gva_vcn_encode(s->encoder, p.image, s->frame, p.idr, &packet);
    uint8_t *dst = d->bits[p.pool_id].data[p.index];
    uint32_t end, bits;
    if (rc || rn_gva_write_access_unit(dst, p.capacity, p.start, packet.bitstream,
                                       packet.bitstream_size, &end, &bits)) {
        // A frame may have advanced the VCN references. Do not emit a
        // dependent P frame after losing any part of the access unit.
        s->failed = true;
        return rejected;
    }
    switch (cmd->variant) {
    case avc:
        store32(p.params, 0x10, end);
        store32(p.length, 0x3c, bits);
        store32(p.length, 0x6c, bits);
        break;
    case interactive:
        store32(p.length, 0, bits / 8);
        break;
    case hevc:
        store32(p.params, 0x3a8, end);
        break;
    }
    ++s->frame;
    return ok;
}

// Work is synchronous so a successful token is always queryable as done.
// Do not retain a service-owned result location after schedule returns.
static word schedule(driver *d, list *requests, list *results) {
    if (!valid_list(requests, max_commands) || !valid_list(results, max_commands) ||
        requests->count != results->count) return rejected;
    command **cmd = requests->items;
    void **out = results->items;
    // Only a single reference-changing operation is transactional. Allow
    // analysis in the same batch, but reject a second picture before VCN.
    unsigned pictures = 0;
    for (unsigned i = 0; i < requests->count; ++i) {
        if (!cmd[i] || cmd[i]->operation != encode || stream_slot(d, cmd[i]->handle) < 0)
            return rejected;
        stream *s = cmd[i]->handle;
        if (s->operation != encode || s->variant != cmd[i]->variant ||
            !supported(encode, s->variant)) return unsupported;
        if (s->variant != analyze && ++pictures > 1) return rejected;
    }
    for (unsigned i = 0; i < requests->count; ++i) {
        word rc = encode_one(d, cmd[i]->handle, cmd[i]);
        if (rc) return rc;
    }
    for (unsigned i = 0; i < requests->count; ++i) {
        uint64_t *token = &d->tokens[d->next_token % 1024];
        *token = ++d->next_token;
        out[i] = token;
    }
    return ok;
}
static word query_status(driver *d, list *l) {
    if (!valid_list(l, 1024)) return rejected;
    query *q = l->items;
    for (unsigned i = 0; i < l->count; ++i) {
        uintptr_t offset = (uintptr_t)q[i].token - (uintptr_t)d->tokens;
        if (offset >= sizeof(d->tokens) || offset % sizeof(uint64_t) ||
            !d->tokens[offset / sizeof(uint64_t)]) return rejected;
    }
    for (unsigned i = 0; i < l->count; ++i) {
        q[i].status = 1;
        q[i].error = 0;
    }
    return ok;
}
static word call(unsigned slot, word handle, word arg, word second) {
    void *p = (void *)arg;
    switch (slot) {
        case 4: return bitstream_info(p);
        case 7: return pixel_info(p);
        case 12: case 13: case 14: return ok; // no optional encode controls
        case 15: return parameters(p);
    }
    driver *d = acquire(handle);
    if (!d) return rejected;
    word rc = rejected;
    switch (slot) {
        case 2: rc = create_streams(d, p); break;
        case 3: rc = delete_streams(d, p); break;
        case 5: case 8: rc = allocate_pool(d, p, slot == 8); break;
        case 6: case 9: {
            uint32_t id = pool_slot(arg, slot == 9);
            if (id < max_pools) {
                release_pool(d, (slot == 9 ? d->pixels : d->bits) + id);
                rc = ok;
            }
            break;
        }
        case 10: rc = schedule(d, p, (list *)second); break;
        case 11: rc = query_status(d, p); break;
    }
    pthread_mutex_unlock(&d->mutex);
    return rc;
}
#define SLOT(i) static word slot##i(word d, word a, word b) { return call(i, d, a, b); }
SLOT(2) SLOT(3) SLOT(4) SLOT(5) SLOT(6) SLOT(7) SLOT(8)
SLOT(9) SLOT(10) SLOT(11) SLOT(12) SLOT(13) SLOT(14) SLOT(15)
#undef SLOT
static uint64_t marker;
static dispatch api = {
    &marker, {open_driver, close_driver, slot2, slot3, slot4, slot5, slot6, slot7,
              slot8, slot9, slot10, slot11, slot12, slot13, slot14, slot15}
};

__attribute__((visibility("default")))
int AVD_CreateAVDAccelerator(void **table, const void *params, void *description) {
    if (!table || !params || !description || getenv("RN_VIDEO_DISABLE")) return rejected;
    identity info = {.renderer = RN_GVA_RENDERER, .caps = &caps, .version = 1, .name = RN_GVA_NAME};
    memcpy(description, &info, sizeof(info));
    *table = &api;
    os_log(OS_LOG_DEFAULT, "RedNavi VA vendor interface opened, renderer 0x%x", RN_GVA_RENDERER);
    return ok;
}

__attribute__((visibility("default")))
int AVD_DestroyAVDAccelerator(void *table) {
    return table == &api ? ok : rejected;
}
