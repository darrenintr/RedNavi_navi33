// SPDX-License-Identifier: BSD-3-Clause
// One writer at a time: preparation -> recording -> optional retirement.
// The original SPI caller reads only after acquiring the completion bit.
// A writeback is a successful host publication, not a unique surface ID.
enum { RN_COMP_OTHER, RN_COMP_FRAME, RN_COMP_CLIENT, RN_COMP_PATHS, RN_COMP_BINS = 4 };
// Exclusive CPU wall intervals, except vkPass (a subset of render). Byte
// counts describe successful logical publications, excluding row padding.
typedef struct {
    uint64_t setup, prewarm, begin, render, vkPass, scanout, loop, retire;
    uint64_t handoff, complete, tail, excess;
    uint64_t hostBytes, readbackBytes, passes, draws;
} RNCompositeDetail;

// A cut is charged to the preceding batch only when a subsequent primary
// wait actually occurs. A trailing signal or an empty batch is not a split.
enum { RN_CUT_OTHER, RN_CUT_ALIAS, RN_CUT_EVENT, RN_CUT_FENCE, RN_CUT_ICB,
       RN_CUT_LIMIT, RN_CUT_FALLBACK, RN_CUT_COUNT };
typedef struct {
    uint64_t cuts[RN_CUT_COUNT], midHost, midReadback;
    uint64_t first, later, firstTime, laterTime, scan, lock, lockedCopy;
    // Attempts; bytes are active pixels, not bus traffic. Immediate DMA is
    // nested in imports; deferred encoding is nested in the records loop.
    uint64_t immediate, immediateCopies, immediateBytes, immediateTime;
    uint64_t blockedRW, noDefer, vram, immediateFallback;
    rn_vk_batch_timing dma;
    uint64_t deferred, deferredCopies, deferredBytes, deferredEncode, deferredFallback;
} RNCompositeFlow;

typedef struct {
    RNCompositeDetail detail;
    RNCompositeFlow flow;
    unsigned lastCut;
    uint64_t boundary, accounted;
    uint64_t start, preBody, imports, encode, publish, deferredAt, deferred;
    rn_vk_batch_timing batch;
    uint64_t clientSync;
    uint32_t host, readback, clientReads;
    uint8_t path;
} RNCompositeSample;

typedef struct {
    uint64_t calls, wait, preBody, imports, encode, submit, fence, deferred, publish;
    uint64_t host, readback, waits, over5, over10, clientSync, clientReads;
    RNCompositeDetail detail;
    RNCompositeFlow flow;
    uint64_t splitCalls, splitSlow, dmaCalls, dmaSlow, bothCalls, bothSlow;
} RNCompositeBin;
typedef struct {
    RNCompositeBin bin[RN_COMP_PATHS][RN_COMP_BINS];
    uint64_t duplicate, early, failed;
} RNCompositeTotals;
static RNCompositeTotals rn_comp_totals;
static os_unfair_lock rn_comp_lock = OS_UNFAIR_LOCK_INIT;

static inline uint64_t rn_comp_now(void) { return clock_gettime_nsec_np(CLOCK_UPTIME_RAW); }
static inline uint64_t rn_comp_begin(const RNCompositeSample *s) { return s->start ? rn_comp_now() : 0; }
static inline void rn_comp_end(uint64_t *sum, uint64_t start) {
    if (start) *sum += rn_comp_now() - start;
}
// The outer phases span nested imports, render batches and publications.
// Subtract only their increments since the preceding boundary. Never subtract
// an absolute Vulkan timestamp from a Metal timestamp. Preserve discrepancies
// (clock quantization, overlap) instead of wrapping or silently discarding them.
static inline uint64_t rn_comp_exclusive(RNCompositeDetail *d, uint64_t span, uint64_t nested) {
    if (span >= nested) return span - nested;
    d->excess += nested - span;
    return 0;
}
static inline void rn_comp_boundary(RNCompositeSample *s, uint64_t *phase) {
    if (!s->start) return;
    const uint64_t elapsed = rn_comp_now() - s->start;
    const RNCompositeDetail *d = &s->detail;
    const uint64_t nested = s->preBody + s->imports + s->encode + s->publish + s->deferred +
        s->batch.submit_ns + s->batch.fence_ns + d->prewarm + d->begin + d->render + d->scanout + d->retire;
    *phase = rn_comp_exclusive(&s->detail, elapsed - s->boundary, nested - s->accounted);
    s->boundary = elapsed;
    s->accounted = nested;
}
// A synchronous finish contains both submit and wait. An asynchronous retire
// contains only wait. Count cleanup for each batch, including split commands.
typedef struct { uint64_t start, nested, waits; } RNCompositeBatchSpan;
static inline RNCompositeBatchSpan rn_comp_batch_begin(const RNCompositeSample *s) {
    return (RNCompositeBatchSpan){rn_comp_begin(s), s->batch.submit_ns + s->batch.fence_ns, s->batch.waits};
}
static inline void rn_comp_batch_end(RNCompositeSample *s, RNCompositeBatchSpan span) {
    if (!span.start) return;
    if (s->batch.waits > span.waits) {
        if (span.waits) ++s->flow.cuts[s->lastCut];
        s->lastCut = RN_CUT_OTHER;
    }
    const uint64_t elapsed = rn_comp_now() - span.start;
    const uint64_t nested = s->batch.submit_ns + s->batch.fence_ns - span.nested;
    // Sub-tick differences are reconciled at the enclosing phase boundary.
    if (elapsed > nested) s->detail.retire += elapsed - nested;
}
static inline void rn_comp_retiring(RNCompositeSample *s) {
    if (s->deferredAt) s->deferred = rn_comp_now() - s->deferredAt;
}
static inline void rn_comp_import_end(RNCompositeSample *s, uint64_t begin, BOOL later, BOOL skipped) {
    if (!begin) return;
    const uint64_t elapsed = rn_comp_now() - begin;
    s->imports += elapsed;
    if (later) {
        ++s->flow.later;
        s->flow.laterTime += elapsed;
    } else {
        s->flow.first += !skipped;
        s->flow.firstTime += elapsed; // preserve the original no-surface guard interval
    }
}

// Keep independent DMA waits out of the primary render timing accumulator.
typedef enum { RN_DMA_VRAM, RN_DMA_RW, RN_DMA_NO_DEFER } RNCompositeDMAReason;
static int rn_comp_immediate_copy(rn_vk *vk, const rn_vk_host_copy *copies, unsigned count, size_t bytes,
                                  RNCompositeFlow *flow, RNCompositeDMAReason reason) {
    if (!flow) return rn_vk_surfaces_copy_from_host(vk, copies, count);
    const uint64_t start = rn_comp_now();
    const int result = rn_vk_surfaces_copy_from_host_timed(vk, copies, count, &flow->dma);
    rn_comp_end(&flow->immediateTime, start);
    ++flow->immediate;
    flow->immediateCopies += count;
    flow->immediateBytes += bytes;
    // Exclusive reasons: an ineligible first record could not defer even without a RW lock.
    if (reason == RN_DMA_VRAM) ++flow->vram;
    else if (reason == RN_DMA_NO_DEFER) ++flow->noDefer;
    else ++flow->blockedRW;
    if (!result) ++flow->immediateFallback;
    return result;
}

static void rn_comp_add_flow(RNCompositeBin *b, const RNCompositeSample *s, BOOL slow) {
    const RNCompositeFlow *f = &s->flow;
    const BOOL split = s->batch.waits > 1, dma = f->dma.waits != 0;
    b->splitCalls += split;
    b->splitSlow += split && slow;
    b->dmaCalls += dma;
    b->dmaSlow += dma && slow;
    b->bothCalls += split && dma;
    b->bothSlow += split && dma && slow;
    for (unsigned i = 0; i < RN_CUT_COUNT; ++i) b->flow.cuts[i] += f->cuts[i];
#define RN_FLOW_ADD(k) b->flow.k += f->k
    RN_FLOW_ADD(midHost); RN_FLOW_ADD(midReadback);
    RN_FLOW_ADD(first); RN_FLOW_ADD(later); RN_FLOW_ADD(firstTime); RN_FLOW_ADD(laterTime);
    RN_FLOW_ADD(scan); RN_FLOW_ADD(lock); RN_FLOW_ADD(lockedCopy);
    RN_FLOW_ADD(immediate); RN_FLOW_ADD(immediateCopies); RN_FLOW_ADD(immediateBytes); RN_FLOW_ADD(immediateTime);
    RN_FLOW_ADD(blockedRW); RN_FLOW_ADD(noDefer); RN_FLOW_ADD(vram); RN_FLOW_ADD(immediateFallback);
    RN_FLOW_ADD(dma.waits); RN_FLOW_ADD(dma.submit_ns); RN_FLOW_ADD(dma.fence_ns);
    RN_FLOW_ADD(deferred); RN_FLOW_ADD(deferredCopies); RN_FLOW_ADD(deferredBytes);
    RN_FLOW_ADD(deferredEncode); RN_FLOW_ADD(deferredFallback);
#undef RN_FLOW_ADD
}
static void rn_comp_note(const RNCompositeSample *s, BOOL first, BOOL done, BOOL failed, uint64_t elapsed) {
    os_unfair_lock_lock(&rn_comp_lock);
    if (!first) ++rn_comp_totals.duplicate;
    else if (!done) ++rn_comp_totals.early;
    else if (failed) ++rn_comp_totals.failed;
    else {
        const uint64_t outputs = (uint64_t)s->host + s->readback;
        RNCompositeBin *b = &rn_comp_totals.bin[s->path][MIN(outputs, RN_COMP_BINS - 1u)];
        ++b->calls;
        b->wait += elapsed;
        b->preBody += s->preBody;
        b->imports += s->imports;
        b->clientSync += s->clientSync;
        b->clientReads += s->clientReads;
        b->encode += s->encode;
        b->submit += s->batch.submit_ns;
        b->fence += s->batch.fence_ns;
        b->waits += s->batch.waits;
        b->deferred += s->deferred;
        b->publish += s->publish;
        b->host += s->host;
        b->readback += s->readback;
        b->over5 += elapsed >= 5000000;
        b->over10 += elapsed >= 10000000;
        rn_comp_add_flow(b, s, elapsed >= 10000000);
        RNCompositeDetail *d = &b->detail;
        d->setup += s->detail.setup;
        d->prewarm += s->detail.prewarm;
        d->begin += s->detail.begin;
        d->render += s->detail.render;
        d->vkPass += s->detail.vkPass;
        d->scanout += s->detail.scanout;
        d->loop += s->detail.loop;
        d->retire += s->detail.retire;
        d->handoff += s->detail.handoff;
        d->complete += s->detail.complete;
        d->excess += s->detail.excess;
        // The caller may sample elapsed just before observing completion.
        d->tail += rn_comp_exclusive(d, elapsed, s->boundary);
        d->hostBytes += s->detail.hostBytes;
        d->readbackBytes += s->detail.readbackBytes;
        d->passes += s->detail.passes;
        d->draws += s->detail.draws;
    }
    os_unfair_lock_unlock(&rn_comp_lock);
}
static RNCompositeTotals rn_comp_snapshot(void) {
    os_unfair_lock_lock(&rn_comp_lock);
    RNCompositeTotals t = rn_comp_totals;
    os_unfair_lock_unlock(&rn_comp_lock);
    return t;
}
static const char *const rn_comp_paths[] = {"other", "frame", "client_memory_texture"};
static const char *const rn_comp_bins[] = {"0", "1", "2", "3plus"};
static size_t rn_comp_format_detail(char *line, size_t cap, unsigned path, unsigned bin, const RNCompositeBin *b) {
    const RNCompositeDetail *d = &b->detail;
    return rn_diag_append(line, cap, 0, "path=%s outputs=%s calls=%llu setup_ns=%llu prewarm_ns=%llu begin_ns=%llu"
        " render_ns=%llu vk_pass_ns=%llu scanout_ns=%llu loop_ns=%llu retire_ns=%llu handoff_ns=%llu"
        " complete_ns=%llu tail_ns=%llu excess_ns=%llu host_bytes=%llu readback_bytes=%llu passes=%llu draws=%llu",
        rn_comp_paths[path], rn_comp_bins[bin], b->calls, d->setup, d->prewarm, d->begin, d->render, d->vkPass,
        d->scanout, d->loop, d->retire, d->handoff, d->complete, d->tail, d->excess, d->hostBytes,
        d->readbackBytes, d->passes, d->draws);
}
static size_t rn_comp_format(char *line, size_t cap, unsigned path, unsigned bin, const RNCompositeBin *b) {
    return rn_diag_append(line, cap, 0, "path=%s outputs=%s calls=%llu wait_ns=%llu pre_body_ns=%llu import_ns=%llu"
        " encode_ns=%llu submit_ns=%llu fence_ns=%llu defer_ns=%llu publish_ns=%llu host=%llu readback=%llu"
        " waits=%llu client_reads=%llu client_sync_ns=%llu ge5ms=%llu ge10ms=%llu", rn_comp_paths[path], rn_comp_bins[bin], b->calls, b->wait, b->preBody, b->imports,
        b->encode, b->submit, b->fence, b->deferred, b->publish, b->host, b->readback, b->waits,
        b->clientReads, b->clientSync, b->over5, b->over10);
}
static size_t rn_comp_format_split(char *line, size_t cap, unsigned path, unsigned bin, const RNCompositeBin *b) {
    const RNCompositeFlow *f = &b->flow;
    return rn_diag_append(line, cap, 0, "path=%s outputs=%s calls=%llu split_calls=%llu split_ge10ms=%llu"
        " dma_calls=%llu dma_ge10ms=%llu both_calls=%llu both_ge10ms=%llu"
        " alias=%llu event=%llu fence=%llu icb=%llu limit=%llu fallback=%llu other=%llu"
        " mid_host=%llu mid_readback=%llu first=%llu later=%llu first_ns=%llu later_ns=%llu",
        rn_comp_paths[path], rn_comp_bins[bin], b->calls, b->splitCalls, b->splitSlow,
        b->dmaCalls, b->dmaSlow, b->bothCalls, b->bothSlow, f->cuts[RN_CUT_ALIAS], f->cuts[RN_CUT_EVENT],
        f->cuts[RN_CUT_FENCE], f->cuts[RN_CUT_ICB], f->cuts[RN_CUT_LIMIT], f->cuts[RN_CUT_FALLBACK],
        f->cuts[RN_CUT_OTHER], f->midHost, f->midReadback, f->first, f->later, f->firstTime, f->laterTime);
}
static size_t rn_comp_format_dma(char *line, size_t cap, unsigned path, unsigned bin, const RNCompositeBin *b) {
    const RNCompositeFlow *f = &b->flow;
    return rn_diag_append(line, cap, 0, "path=%s outputs=%s calls=%llu scan_ns=%llu lock_ns=%llu locked_copy_ns=%llu"
        " immediate=%llu imm_copies=%llu imm_bytes=%llu imm_ns=%llu rw=%llu no_defer=%llu vram=%llu imm_fallback=%llu"
        " dma_waits=%llu dma_submit_ns=%llu dma_fence_ns=%llu deferred=%llu def_copies=%llu def_bytes=%llu"
        " def_encode_ns=%llu def_fallback=%llu", rn_comp_paths[path], rn_comp_bins[bin], b->calls,
        f->scan, f->lock, f->lockedCopy, f->immediate, f->immediateCopies, f->immediateBytes, f->immediateTime,
        f->blockedRW, f->noDefer, f->vram, f->immediateFallback, f->dma.waits, f->dma.submit_ns, f->dma.fence_ns,
        f->deferred, f->deferredCopies, f->deferredBytes, f->deferredEncode, f->deferredFallback);
}
static void rn_diag_report_composite(BOOL echo) {
    const RNCompositeTotals t = rn_comp_snapshot();
    char line[768];
    uint64_t grouped = 0;
    for (unsigned p = 0; p < RN_COMP_PATHS; ++p) for (unsigned i = 0; i < RN_COMP_BINS; ++i) {
        const RNCompositeBin *b = &t.bin[p][i];
        if (!b->calls) continue;
        grouped += b->calls;
        rn_comp_format(line, sizeof(line), p, i, b);
        os_log(OS_LOG_DEFAULT, "RedNavi composite %{public}s", line);
        if (echo) fprintf(stderr, "RedNavi composite %s\n", line);
        rn_comp_format_detail(line, sizeof(line), p, i, b);
        os_log(OS_LOG_DEFAULT, "RedNavi composite detail %{public}s", line);
        if (echo) fprintf(stderr, "RedNavi composite detail %s\n", line);
        rn_comp_format_split(line, sizeof(line), p, i, b);
        os_log(OS_LOG_DEFAULT, "RedNavi composite split %{public}s", line);
        if (echo) fprintf(stderr, "RedNavi composite split %s\n", line);
        rn_comp_format_dma(line, sizeof(line), p, i, b);
        os_log(OS_LOG_DEFAULT, "RedNavi composite dma %{public}s", line);
        if (echo) fprintf(stderr, "RedNavi composite dma %s\n", line);
    }
    if (!grouped && !t.duplicate && !t.early && !t.failed) return;
    rn_diag_append(line, sizeof(line), 0, "totals grouped=%llu duplicate=%llu early=%llu failed=%llu",
                   grouped, t.duplicate, t.early, t.failed);
    os_log(OS_LOG_DEFAULT, "RedNavi composite %{public}s", line);
    if (echo) fprintf(stderr, "RedNavi composite %s\n", line);
}
