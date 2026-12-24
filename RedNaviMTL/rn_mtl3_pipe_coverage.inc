// SPDX-License-Identifier: BSD-3-Clause
// Diagnostic only. Measure the union of possible color writes in this command
// buffer, NOT differences from the last host generation. Never feed these
// bounds or caller labels into export, scheduling, or lease decisions.
enum { RN_COV_RECTS = 16, RN_COV_RECORDS = 64, RN_COV_DRAWS = 256, RN_COV_BINDINGS = 1024 };
typedef struct { uint32_t x, y, right, bottom; } RNCovRect;
typedef struct { RNCovRect rect[RN_COV_RECTS]; unsigned n; } RNCovSet;

// Keep y order for merging intervals within each vertical slab. Repeated
// scissor states and contained draws do not consume additional slots.
static BOOL rn_cov_add(RNCovSet *s, RNCovRect r) {
    if (r.x >= r.right || r.y >= r.bottom) return YES;
    for (unsigned i = 0; i < s->n; i++) {
        RNCovRect a = s->rect[i];
        if (a.x <= r.x && a.y <= r.y && a.right >= r.right && a.bottom >= r.bottom) return YES;
    }
    if (s->n == RN_COV_RECTS) return NO;
    unsigned j = s->n++;
    while (j && s->rect[j-1].y > r.y) { s->rect[j] = s->rect[j-1]; j--; }
    s->rect[j] = r;
    return YES;
}

static uint64_t rn_cov_area(const RNCovSet *s) {
    uint64_t area = 0;
    for (uint32_t x = 0; x < UINT32_MAX;) {
        uint32_t next = UINT32_MAX, bottom = 0, height = 0;
        for (unsigned i = 0; i < s->n; i++) {
            RNCovRect r = s->rect[i];
            if (r.x > x) next = MIN(next, r.x);
            else if (r.right > x) {
                next = MIN(next, r.right);
                if (r.bottom > bottom) {
                    height += r.bottom - MAX(bottom, r.y);
                    bottom = r.bottom;
                }
            }
        }
        area += (uint64_t)(next - x) * height;
        x = next;
    }
    return area;
}

typedef enum {
    RN_COV_UNKNOWN, RN_COV_EMPTY, RN_COV_5, RN_COV_10, RN_COV_25, RN_COV_50,
    RN_COV_75, RN_COV_OVER75, RN_COV_FULL, RN_COV_BUCKETS
} RNCovBucket;
static const char *const rn_cov_bucket_names[] = {
    "unknown", "empty", "le5", "le10", "le25", "le50", "le75", "lt100", "full"
};
typedef enum {
    RN_COV_CLEAR, RN_COV_PART_CLEAR, RN_COV_DONT_CARE, RN_COV_UNSCISSORED, RN_COV_MULTI_PASS,
    RN_COV_ALIAS, RN_COV_RESOLVE, RN_COV_BLIT, RN_COV_COMPUTE, RN_COV_STORAGE,
    RN_COV_UNSUPPORTED, RN_COV_LIMIT, RN_COV_FLAGS
} RNCovFlag;
static const char *const rn_cov_flag_names[] = {
    "clear", "part_clear", "dontcare", "no_scissor", "multi_pass", "alias", "resolve",
    "blit", "compute", "storage", "unsupported", "limit"
};
typedef struct { uint64_t pixels, bound; BOOL flag[RN_COV_FLAGS]; } RNCovSample;
typedef struct {
    uint64_t total, host, hostPartial, hostPixels, hostBound;
    uint64_t buckets[RN_COV_BUCKETS], flags[RN_COV_FLAGS];
} RNCovTotals;
static os_unfair_lock rn_cov_lock = OS_UNFAIR_LOCK_INIT;
static RNCovTotals rn_cov_totals;

static BOOL rn_cov_matches(RedNaviMTLTexture *t, RedNaviMTLTexture *target) {
    while (t && t->parent) t = t->parent;
    return t && (t == target || (target->surfId && t->surfId == target->surfId));
}

// Inspect all passes, including earlier ones and shader side effects. No
// viewport/geometry inference: a missing scissor covers the entire render area.
// Report unsupported commands conservatively even when they might be unrelated.
static RNCovBucket rn_cov_measure(RedNaviMTLCommandBuffer *cb, RedNaviMTLTexture *target, RNCovSample *out) {
    RNCovSet set = {0};
    *out = (RNCovSample){0};
    BOOL *flag = out->flag;
    if (!target->w || !target->h || target->w > UINT32_MAX || target->h > UINT32_MAX) {
        flag[RN_COV_UNSUPPORTED] = YES;
        return RN_COV_UNKNOWN;
    }
    const uint32_t w = (uint32_t)target->w, h = (uint32_t)target->h;
    out->bound = out->pixels = (uint64_t)w * h;
    if (cb->records.count > RN_COV_RECORDS) { flag[RN_COV_LIMIT] = YES; return RN_COV_UNKNOWN; }
    if (cb->usedWriteTextures.count) flag[RN_COV_STORAGE] = YES;
    unsigned passes = 0, draws = 0, bindings = 0;
    for (id rec in cb->records) {
        if ([rec isKindOfClass:[RNBlit class]]) { flag[RN_COV_BLIT] = YES; continue; }
        if ([rec isKindOfClass:[RNDispatch class]]) { flag[RN_COV_COMPUTE] = YES; continue; }
        if (![rec isKindOfClass:[RNRenderPass class]]) { flag[RN_COV_UNSUPPORTED] = YES; continue; }
        RNRenderPass *p = rec;
        BOOL writes = NO;
        const uint32_t aw = p->areaW ?: w, ah = p->areaH ?: h;
        if (p->hasICBDraws || p->vrsRateMap || rn_cov_matches(p->depthTexture, target) ||
            rn_cov_matches(p->depthResolveTexture, target) || rn_cov_matches(p->splitDepthTex, target) ||
            rn_cov_matches(p->splitStencilTex, target)) flag[RN_COV_UNSUPPORTED] = YES;
        for (unsigned i = 0; i < p->nt; i++) {
            if (rn_cov_matches(p->resolve[i], target)) flag[RN_COV_RESOLVE] = YES;
            if (!rn_cov_matches(p->tex[i], target)) continue;
            if (p->tex[i] != target) { flag[RN_COV_ALIAS] = YES; continue; }
            if (!p->store[i] || writes || aw > w || ah > h) flag[RN_COV_UNSUPPORTED] = YES;
            writes = YES;
            if (p->dontCare[i]) flag[RN_COV_DONT_CARE] = YES;
            if (p->clear[i]) {
                flag[aw == w && ah == h ? RN_COV_CLEAR : RN_COV_PART_CLEAR] = YES;
                if (!rn_cov_add(&set, (RNCovRect){0,0,aw,ah})) flag[RN_COV_LIMIT] = YES;
            }
        }
        if (writes && ++passes > 1) flag[RN_COV_MULTI_PASS] = YES;
        if (p->drawCount > RN_COV_DRAWS - draws) { flag[RN_COV_LIMIT] = YES; break; }
        draws += p->drawCount;
        for (unsigned i = 0; i < p->drawCount; i++) {
            const RNDraw *d = &p->draws[i];
            RedNaviMTLRenderPipelineState *pipeline = d->pso;
            if (!pipeline || d->icb || d->isMesh || d->isTess || pipeline->isMesh || pipeline->isTess ||
                d->nscissors > 1 || d->nviewports > 1) { flag[RN_COV_UNSUPPORTED] = YES; continue; }
            if (pipeline->usesHeap) flag[RN_COV_STORAGE] = YES; // bindless writes cannot be excluded
            for (unsigned stage = 0; stage < 2; stage++) {
                if (pipeline->n[stage] > RN_COV_BINDINGS - bindings) {
                    flag[RN_COV_LIMIT] = YES;
                    return RN_COV_UNKNOWN;
                }
                bindings += pipeline->n[stage];
                for (unsigned j = 0; j < pipeline->n[stage]; j++)
                    if ((pipeline->kind[stage][j] & 0xff) == RN_VK_STORAGE_IMAGE) flag[RN_COV_STORAGE] = YES;
            }
            if (!writes) continue;
            RNCovRect r = {0,0,aw,ah};
            if (!d->hasScissor) flag[RN_COV_UNSCISSORED] = YES;
            else {
                const uint32_t *sc = d->scissor;
                if (sc[0] >= aw || sc[1] >= ah) continue;
                r = (RNCovRect){sc[0], sc[1], sc[0]+MIN(sc[2],aw-sc[0]), sc[1]+MIN(sc[3],ah-sc[1])};
            }
            if (!rn_cov_add(&set, r)) flag[RN_COV_LIMIT] = YES;
        }
    }
    if (!passes && !flag[RN_COV_ALIAS] && !flag[RN_COV_RESOLVE]) flag[RN_COV_UNSUPPORTED] = YES;
    if (flag[RN_COV_DONT_CARE] || flag[RN_COV_ALIAS] || flag[RN_COV_RESOLVE] || flag[RN_COV_BLIT] ||
        flag[RN_COV_COMPUTE] || flag[RN_COV_STORAGE] || flag[RN_COV_UNSUPPORTED] || flag[RN_COV_LIMIT]) return RN_COV_UNKNOWN;
    out->bound = rn_cov_area(&set);
    if (!out->bound) return RN_COV_EMPTY;
    if (out->bound == out->pixels) return RN_COV_FULL;
    const unsigned thresholds[] = {5,10,25,50,75};
    for (unsigned i = 0; i < sizeof(thresholds)/sizeof(*thresholds); i++)
        if ((__uint128_t)out->bound * 100 <= (__uint128_t)out->pixels * thresholds[i]) return (RNCovBucket)(RN_COV_5+i);
    return RN_COV_OVER75;
}

static void rn_diag_note_coverage(RedNaviMTLCommandBuffer *cb, RedNaviMTLTexture *target, BOOL host) {
    RNCovSample sample;
    const RNCovBucket bucket = rn_cov_measure(cb, target, &sample);
    os_unfair_lock_lock(&rn_cov_lock);
    RNCovTotals *t = &rn_cov_totals;
    t->total++;
    t->buckets[bucket]++;
    for (unsigned i = 0; i < RN_COV_FLAGS; i++) t->flags[i] += !!sample.flag[i];
    if (host) {
        t->host++;
        t->hostPartial += bucket >= RN_COV_5 && bucket < RN_COV_FULL;
        t->hostPixels += sample.pixels;
        // Even an empty raster bound is not evidence that skipping export is safe.
        t->hostBound += bucket == RN_COV_EMPTY ? sample.pixels : sample.bound;
    }
    os_unfair_lock_unlock(&rn_cov_lock);
}

static RNCovTotals rn_cov_snapshot(void) {
    os_unfair_lock_lock(&rn_cov_lock);
    RNCovTotals t = rn_cov_totals;
    os_unfair_lock_unlock(&rn_cov_lock);
    return t;
}

static size_t rn_cov_format(const RNCovTotals *t, char *line, size_t cap) {
    size_t n = rn_diag_append(line, cap, 0, "display_pipe total=%llu host=%llu host_partial=%llu host_pixels=%llu host_bound=%llu",
        (unsigned long long)t->total, (unsigned long long)t->host, (unsigned long long)t->hostPartial,
        (unsigned long long)t->hostPixels, (unsigned long long)t->hostBound);
    for (unsigned i = 0; i < RN_COV_BUCKETS; i++)
        n = rn_diag_append(line, cap, n, " %s=%llu", rn_cov_bucket_names[i], (unsigned long long)t->buckets[i]);
    for (unsigned i = 0; i < RN_COV_FLAGS; i++)
        n = rn_diag_append(line, cap, n, " %s=%llu", rn_cov_flag_names[i], (unsigned long long)t->flags[i]);
    return n;
}

static void rn_diag_report_coverage(BOOL echo) {
    const RNCovTotals t = rn_cov_snapshot();
    if (!t.total) return;
    char line[1000];
    rn_cov_format(&t, line, sizeof(line));
    os_log(OS_LOG_DEFAULT, "RedNavi coverage %{public}s", line);
    if (echo) fprintf(stderr, "RedNavi coverage %s\n", line);
}
