// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026 Helemen7 and RedNavi contributors

// VK_EXT_graphics_pipeline_library (GPL) stage-library LRU cache and fast-linking.
// Caches PRE_RASTERIZATION_SHADERS (VS) and FRAGMENT_SHADER (FS) libraries separately so
// PSO permutations sharing a vertex or fragment shader link in microseconds without recompiling
// shader binaries. Included by RedNaviMTL/rn_vk.c after struct rn_vk_render.

#define RN_VK_GPL_CACHE_SLOTS 128u

typedef struct {
    uint64_t keyLo, keyHi;
    uint64_t lru;
    VkPipeline lib;
    VkPipelineLayout layout;
    VkDescriptorSetLayout dsl;
    VkSampler statics[RN_VK_MAX_BINDINGS];
    unsigned nstatics;
    uint32_t spirvBytes;
    uint8_t valid;
} rn_vk_gpl_entry;

struct rn_vk_gpl_cache {
    pthread_mutex_t lock;
    uint64_t tick;
    rn_vk_gpl_entry preRast[RN_VK_GPL_CACHE_SLOTS];
    rn_vk_gpl_entry frag[RN_VK_GPL_CACHE_SLOTS];
    atomic_ullong preHits, preMisses, fragHits, fragMisses, linkCount;
};

static inline void rn_gpl_hash_bytes(uint64_t *lo, uint64_t *hi, const void *data, size_t n) {
    const uint8_t *p = (const uint8_t *)data;
    uint64_t a = *lo, b = *hi;
    size_t i = 0;
    for (; i + 8u <= n; i += 8u) {
        uint64_t v = 0;
        memcpy(&v, p + i, 8u);
        a = (a ^ v) * 1099511628211ull;
        b ^= v + 0x9e3779b97f4a7c15ull + (b << 6) + (b >> 2);
    }
    if (i < n) {
        uint64_t v = 0;
        memcpy(&v, p + i, n - i);
        a = (a ^ v) * 1099511628211ull;
        b ^= v + 0x9e3779b97f4a7c15ull + (b << 6) + (b >> 2);
    }
    *lo = a;
    *hi = b;
}

static inline void rn_gpl_hash_u64(uint64_t *lo, uint64_t *hi, uint64_t v) {
    rn_gpl_hash_bytes(lo, hi, &v, sizeof(v));
}

static void rn_gpl_hash_stage_bindings(uint64_t *lo, uint64_t *hi, unsigned n, const rn_vk_binding *binds,
                                       const uint8_t *isDyn, int isPush, int useDescBuf) {
    rn_gpl_hash_u64(lo, hi, ((uint64_t)n << 32) | ((uint64_t)(isPush ? 1u : 0u) << 1) | (uint64_t)(useDescBuf ? 1u : 0u));
    for (unsigned i = 0; i < n; i++) {
        const uint32_t cnt = binds[i].count ? binds[i].count : 1u;
        const uint32_t dyn = (isDyn && isDyn[i]) ? 1u : 0u;
        const uint64_t packed = ((uint64_t)binds[i].binding << 32) | ((uint64_t)binds[i].kind << 16) |
            ((uint64_t)cnt << 1) | (uint64_t)dyn;
        rn_gpl_hash_u64(lo, hi, packed);
        if (binds[i].kind == RN_VK_STATIC_SAMPLER && binds[i].sampler) {
            const rn_vk_sampler_desc canon = canonical_sampler_desc(binds[i].sampler);
            rn_gpl_hash_bytes(lo, hi, &canon, sizeof(canon));
        }
    }
}

static void rn_gpl_entry_destroy(rn_vk *vk, rn_vk_gpl_entry *e) {
    if (!vk || !e || !e->valid) return;
    if (!vk->quarantined) {
        if (e->lib) vk->DestroyPipeline(vk->dev, e->lib, NULL);
        if (e->layout) vk->DestroyPipelineLayout(vk->dev, e->layout, NULL);
        if (e->dsl) vk->DestroyDescriptorSetLayout(vk->dev, e->dsl, NULL);
        for (unsigned i = 0; i < e->nstatics; i++) {
            if (e->statics[i]) vk->DestroySampler(vk->dev, e->statics[i], NULL);
        }
    }
    memset(e, 0, sizeof(*e));
}

static rn_vk_gpl_cache *rn_vk_gpl_ensure(rn_vk *vk) {
    if (!vk || !vk->gpl) return NULL;
    rn_vk_gpl_cache *c = __atomic_load_n(&vk->gplCache, __ATOMIC_ACQUIRE);
    if (c) return c;
    rn_vk_gpl_cache *nc = calloc(1, sizeof(*nc));
    if (!nc) return NULL;
    if (pthread_mutex_init(&nc->lock, NULL) != 0) {
        free(nc);
        return NULL;
    }
    rn_vk_gpl_cache *expected = NULL;
    if (!__atomic_compare_exchange_n(&vk->gplCache, &expected, nc, 0, __ATOMIC_RELEASE, __ATOMIC_ACQUIRE)) {
        pthread_mutex_destroy(&nc->lock);
        free(nc);
        return expected;
    }
    return nc;
}

static void rn_vk_gpl_cleanup(rn_vk *vk) {
    if (!vk) return;
    rn_vk_gpl_cache *c = __atomic_exchange_n(&vk->gplCache, NULL, __ATOMIC_ACQ_REL);
    if (!c) return;
    pthread_mutex_lock(&c->lock);
    for (unsigned i = 0; i < RN_VK_GPL_CACHE_SLOTS; i++) {
        rn_gpl_entry_destroy(vk, &c->preRast[i]);
        rn_gpl_entry_destroy(vk, &c->frag[i]);
    }
    pthread_mutex_unlock(&c->lock);
    pthread_mutex_destroy(&c->lock);
    free(c);
}

static int rn_vk_gpl_eligible(const rn_vk *vk, const rn_vk_render *r, const rn_vk_render_desc *d) {
    if (!vk || !vk->gpl || !vk->gplFastLinking || !r || !d) return 0;
    if (!r->useDynamicRendering || r->isMesh || r->isTess || r->unifiedSet0) return 0;
    if (!r->vs || !r->fs || !d->vs_bytes || !d->fs_bytes) return 0;
    if (r->n_in || r->usesHeap || r->hasColorLocationMap) return 0;
    if (r->customSampleLocations || r->hasShadingRate) return 0;
    return 1;
}

static int fmt_has_depth(VkFormat f);
static int fmt_has_stencil(VkFormat f);
static int make_layout(rn_vk *vk, unsigned n, const rn_vk_binding *binds, VkShaderStageFlags stage, unsigned *kinds, unsigned *bn, unsigned *counts, VkSampler *statics,
                       uint8_t *isDyn, uint8_t *dynCountOut, uint8_t *dynArgIdx, uint8_t *dynIsUbo, uint32_t *remDynStorage, uint32_t *remDynUniform,
                       int isPush, int useDescBuf, uint32_t count[7], VkDescriptorSetLayout *out);

static VkPipeline rn_vk_gpl_get_or_create_pre_rast(rn_vk *vk, const rn_vk_render *r, const rn_vk_render_desc *d,
                                                   const VkPipelineShaderStageCreateInfo *vsStage,
                                                   const VkPipelineViewportStateCreateInfo *vp,
                                                   const VkPipelineRasterizationStateCreateInfo *rs) {
    rn_vk_gpl_cache *cache = rn_vk_gpl_ensure(vk);
    if (!cache) return VK_NULL_HANDLE;

    uint64_t keyLo = 14695981039346656037ull, keyHi = 0x517cc1b727220a95ull;
    rn_gpl_hash_u64(&keyLo, &keyHi, (uint64_t)d->vs_bytes);
    rn_gpl_hash_bytes(&keyLo, &keyHi, d->vs, d->vs_bytes);
    rn_gpl_hash_u64(&keyLo, &keyHi, ((uint64_t)d->vs_required_subgroup_size << 32) |
        ((uint64_t)r->pushBytes << 16) | (uint64_t)r->pushStages);
    rn_gpl_hash_u64(&keyLo, &keyHi, (uint64_t)r->set0Stages);
    rn_gpl_hash_stage_bindings(&keyLo, &keyHi, d->nvbind, d->vbinds, r->isDyn[0], r->pushDescStage == 0, r->useDescBuf);
    const uint64_t rasterBits =
        ((uint64_t)(rs->depthClampEnable ? 1u : 0u) << 0) |
        ((uint64_t)(rs->rasterizerDiscardEnable ? 1u : 0u) << 1) |
        ((uint64_t)(rs->polygonMode & 3u) << 2) |
        ((uint64_t)(rs->cullMode & 3u) << 4) |
        ((uint64_t)(rs->frontFace & 1u) << 6) |
        ((uint64_t)(rs->depthBiasEnable ? 1u : 0u) << 7) |
        ((uint64_t)(d->provoking_last && vk->provokingVertexLast ? 1u : 0u) << 8) |
        ((uint64_t)(r->multiViewport ? 1u : 0u) << 9) |
        ((uint64_t)(r->dynamicState ? 1u : 0u) << 10) |
        ((uint64_t)(r->dynamicDepthClamp ? 1u : 0u) << 11) |
        ((uint64_t)(r->dynamicPolygonMode ? 1u : 0u) << 12) |
        ((uint64_t)(r->dynamicProvokingVertex ? 1u : 0u) << 13);
    rn_gpl_hash_u64(&keyLo, &keyHi, rasterBits);

    pthread_mutex_lock(&cache->lock);
    for (unsigned i = 0; i < RN_VK_GPL_CACHE_SLOTS; i++) {
        rn_vk_gpl_entry *e = &cache->preRast[i];
        if (e->valid && e->keyLo == keyLo && e->keyHi == keyHi && e->spirvBytes == (uint32_t)d->vs_bytes) {
            e->lru = ++cache->tick;
            VkPipeline hit = e->lib;
            pthread_mutex_unlock(&cache->lock);
            atomic_fetch_add_explicit(&cache->preHits, 1, memory_order_relaxed);
            return hit;
        }
    }
    pthread_mutex_unlock(&cache->lock);
    atomic_fetch_add_explicit(&cache->preMisses, 1, memory_order_relaxed);

    // Build an independent set-0 layout + pipeline layout owned by the cached library.
    unsigned tmpKinds[RN_VK_MAX_BINDINGS], tmpBinds[RN_VK_MAX_BINDINGS], tmpCounts[RN_VK_MAX_BINDINGS];
    VkSampler tmpStatics[RN_VK_MAX_BINDINGS] = {0};
    uint8_t tmpDyn[RN_VK_MAX_BINDINGS] = {0};
    uint32_t tmpCount[7] = {0};
    uint32_t remS = vk->maxDynStorage, remU = vk->maxDynUniform;
    VkDescriptorSetLayout dsl = VK_NULL_HANDLE;
    VkPipelineLayout pl = VK_NULL_HANDLE;
    VkPipeline lib = VK_NULL_HANDLE;
    const int isPush0 = r->pushDescStage == 0;
    if (!make_layout(vk, d->nvbind, d->vbinds, r->set0Stages, tmpKinds, tmpBinds, tmpCounts, tmpStatics,
            r->useDescBuf ? NULL : tmpDyn, NULL, NULL, NULL,
            (isPush0 || r->useDescBuf) ? NULL : &remS, (isPush0 || r->useDescBuf) ? NULL : &remU,
            isPush0, r->useDescBuf, tmpCount, &dsl))
        goto fail;
    VkPushConstantRange gpcr = {.stageFlags = r->pushStages, .offset = 0, .size = r->pushBytes};
    VkPipelineLayoutCreateInfo plci = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
        .flags = VK_PIPELINE_LAYOUT_CREATE_INDEPENDENT_SETS_BIT_EXT,
        .setLayoutCount = 1u,
        .pSetLayouts = &dsl,
        .pushConstantRangeCount = r->pushBytes ? 1u : 0u,
        .pPushConstantRanges = r->pushBytes ? &gpcr : NULL,
    };
    if (vk->CreatePipelineLayout(vk->dev, &plci, NULL, &pl) != VK_SUCCESS) goto fail;

    VkDynamicState dyn[16];
    uint32_t ndyn = 0;
    if (r->multiViewport) {
        dyn[ndyn++] = VK_DYNAMIC_STATE_VIEWPORT_WITH_COUNT_EXT;
        dyn[ndyn++] = VK_DYNAMIC_STATE_SCISSOR_WITH_COUNT_EXT;
    } else {
        dyn[ndyn++] = VK_DYNAMIC_STATE_VIEWPORT;
        dyn[ndyn++] = VK_DYNAMIC_STATE_SCISSOR;
    }
    dyn[ndyn++] = VK_DYNAMIC_STATE_DEPTH_BIAS;
    if (r->dynamicState) {
        dyn[ndyn++] = VK_DYNAMIC_STATE_CULL_MODE_EXT;
        dyn[ndyn++] = VK_DYNAMIC_STATE_FRONT_FACE_EXT;
        if (r->dynamicDepthClamp) dyn[ndyn++] = VK_DYNAMIC_STATE_DEPTH_CLAMP_ENABLE_EXT;
        if (r->dynamicPolygonMode) dyn[ndyn++] = VK_DYNAMIC_STATE_POLYGON_MODE_EXT;
        if (r->dynamicProvokingVertex) dyn[ndyn++] = VK_DYNAMIC_STATE_PROVOKING_VERTEX_MODE_EXT;
    }
    VkPipelineDynamicStateCreateInfo ds = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO,
        .dynamicStateCount = ndyn, .pDynamicStates = dyn,
    };
    VkGraphicsPipelineLibraryCreateInfoEXT gplInfo = {
        .sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_LIBRARY_CREATE_INFO_EXT,
        .flags = VK_GRAPHICS_PIPELINE_LIBRARY_PRE_RASTERIZATION_SHADERS_BIT_EXT,
    };
    VkGraphicsPipelineCreateInfo gp = {
        .sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO,
        .pNext = &gplInfo,
        .flags = VK_PIPELINE_CREATE_LIBRARY_BIT_KHR |
            (r->useDescBuf ? VK_PIPELINE_CREATE_DESCRIPTOR_BUFFER_BIT_EXT : 0u),
        .stageCount = 1u, .pStages = vsStage,
        .pViewportState = vp, .pRasterizationState = rs, .pDynamicState = &ds,
        .layout = pl,
    };
    if (vk->CreateGraphicsPipelines(vk->dev, pipeline_cache_for(vk), 1, &gp, NULL, &lib) != VK_SUCCESS)
        goto fail;

    pthread_mutex_lock(&cache->lock);
    unsigned victim = 0;
    uint64_t bestLru = UINT64_MAX;
    for (unsigned i = 0; i < RN_VK_GPL_CACHE_SLOTS; i++) {
        rn_vk_gpl_entry *e = &cache->preRast[i];
        if (e->valid && e->keyLo == keyLo && e->keyHi == keyHi && e->spirvBytes == (uint32_t)d->vs_bytes) {
            e->lru = ++cache->tick;
            VkPipeline existing = e->lib;
            pthread_mutex_unlock(&cache->lock);
            vk->DestroyPipeline(vk->dev, lib, NULL);
            vk->DestroyPipelineLayout(vk->dev, pl, NULL);
            vk->DestroyDescriptorSetLayout(vk->dev, dsl, NULL);
            for (unsigned s = 0; s < d->nvbind; s++) if (tmpStatics[s]) vk->DestroySampler(vk->dev, tmpStatics[s], NULL);
            return existing;
        }
        if (!e->valid) { victim = i; bestLru = 0; break; }
        if (e->lru < bestLru) { bestLru = e->lru; victim = i; }
    }
    rn_gpl_entry_destroy(vk, &cache->preRast[victim]);
    rn_vk_gpl_entry *slot = &cache->preRast[victim];
    slot->keyLo = keyLo;
    slot->keyHi = keyHi;
    slot->lru = ++cache->tick;
    slot->lib = lib;
    slot->layout = pl;
    slot->dsl = dsl;
    slot->nstatics = d->nvbind;
    for (unsigned s = 0; s < d->nvbind; s++) slot->statics[s] = tmpStatics[s];
    slot->spirvBytes = (uint32_t)d->vs_bytes;
    slot->valid = 1;
    pthread_mutex_unlock(&cache->lock);
    return lib;

fail:
    if (lib) vk->DestroyPipeline(vk->dev, lib, NULL);
    if (pl) vk->DestroyPipelineLayout(vk->dev, pl, NULL);
    if (dsl) vk->DestroyDescriptorSetLayout(vk->dev, dsl, NULL);
    for (unsigned s = 0; s < d->nvbind; s++) if (tmpStatics[s]) vk->DestroySampler(vk->dev, tmpStatics[s], NULL);
    return VK_NULL_HANDLE;
}

static VkPipeline rn_vk_gpl_get_or_create_frag(rn_vk *vk, const rn_vk_render *r, const rn_vk_render_desc *d,
                                               const VkPipelineShaderStageCreateInfo *fsStage,
                                               const VkPipelineMultisampleStateCreateInfo *ms,
                                               const VkPipelineDepthStencilStateCreateInfo *zs) {
    rn_vk_gpl_cache *cache = rn_vk_gpl_ensure(vk);
    if (!cache) return VK_NULL_HANDLE;

    const VkFormat depthFmt = fmt_has_depth(r->depthFormat) ? r->depthFormat : VK_FORMAT_UNDEFINED;
    const VkFormat stencilFmt = fmt_has_stencil(r->depthFormat) ? r->depthFormat : VK_FORMAT_UNDEFINED;
    uint64_t keyLo = 14695981039346656037ull, keyHi = 0x2545f4914f6cdd1dull;
    rn_gpl_hash_u64(&keyLo, &keyHi, (uint64_t)d->fs_bytes);
    rn_gpl_hash_bytes(&keyLo, &keyHi, d->fs, d->fs_bytes);
    rn_gpl_hash_u64(&keyLo, &keyHi, ((uint64_t)d->fs_required_subgroup_size << 32) |
        ((uint64_t)r->pushBytes << 16) | (uint64_t)r->pushStages);
    rn_gpl_hash_stage_bindings(&keyLo, &keyHi, d->nfbind, d->fbinds, r->isDyn[1], r->pushDescStage == 1, r->useDescBuf);
    rn_gpl_hash_u64(&keyLo, &keyHi, ((uint64_t)depthFmt << 32) | (uint64_t)stencilFmt);
    const uint64_t msBits = ((uint64_t)ms->rasterizationSamples << 16) |
        ((uint64_t)(ms->alphaToCoverageEnable ? 1u : 0u) << 0) |
        ((uint64_t)(ms->alphaToOneEnable ? 1u : 0u) << 1) |
        ((uint64_t)(r->dynamicState ? 1u : 0u) << 2) |
        ((uint64_t)(r->dynamicDepthBounds ? 1u : 0u) << 3) |
        ((uint64_t)(r->depthBoundsTest ? 1u : 0u) << 4);
    rn_gpl_hash_u64(&keyLo, &keyHi, msBits);
    if (r->depthFormat != VK_FORMAT_UNDEFINED && zs) {
        rn_gpl_hash_u64(&keyLo, &keyHi,
            ((uint64_t)(zs->depthTestEnable ? 1u : 0u) << 0) |
            ((uint64_t)(zs->depthWriteEnable ? 1u : 0u) << 1) |
            ((uint64_t)(zs->depthCompareOp & 7u) << 2) |
            ((uint64_t)(zs->depthBoundsTestEnable ? 1u : 0u) << 5) |
            ((uint64_t)(zs->stencilTestEnable ? 1u : 0u) << 6));
        rn_gpl_hash_bytes(&keyLo, &keyHi, &zs->front, sizeof(zs->front));
        rn_gpl_hash_bytes(&keyLo, &keyHi, &zs->back, sizeof(zs->back));
    }

    pthread_mutex_lock(&cache->lock);
    for (unsigned i = 0; i < RN_VK_GPL_CACHE_SLOTS; i++) {
        rn_vk_gpl_entry *e = &cache->frag[i];
        if (e->valid && e->keyLo == keyLo && e->keyHi == keyHi && e->spirvBytes == (uint32_t)d->fs_bytes) {
            e->lru = ++cache->tick;
            VkPipeline hit = e->lib;
            pthread_mutex_unlock(&cache->lock);
            atomic_fetch_add_explicit(&cache->fragHits, 1, memory_order_relaxed);
            return hit;
        }
    }
    pthread_mutex_unlock(&cache->lock);
    atomic_fetch_add_explicit(&cache->fragMisses, 1, memory_order_relaxed);

    unsigned tmpKinds[RN_VK_MAX_BINDINGS], tmpBinds[RN_VK_MAX_BINDINGS], tmpCounts[RN_VK_MAX_BINDINGS];
    VkSampler tmpStatics[RN_VK_MAX_BINDINGS] = {0};
    uint8_t tmpDyn[RN_VK_MAX_BINDINGS] = {0};
    uint32_t tmpCount[7] = {0};
    uint32_t remS = vk->maxDynStorage, remU = vk->maxDynUniform;
    VkDescriptorSetLayout dsl = VK_NULL_HANDLE;
    VkPipelineLayout pl = VK_NULL_HANDLE;
    VkPipeline lib = VK_NULL_HANDLE;
    const int isPush1 = r->pushDescStage == 1;
    if (!make_layout(vk, d->nfbind, d->fbinds, VK_SHADER_STAGE_FRAGMENT_BIT, tmpKinds, tmpBinds, tmpCounts, tmpStatics,
            r->useDescBuf ? NULL : tmpDyn, NULL, NULL, NULL,
            (isPush1 || r->useDescBuf) ? NULL : &remS, (isPush1 || r->useDescBuf) ? NULL : &remU,
            isPush1, r->useDescBuf, tmpCount, &dsl))
        goto fail;
    VkDescriptorSetLayout sets2[2] = {VK_NULL_HANDLE, dsl};
    VkPushConstantRange gpcr = {.stageFlags = r->pushStages, .offset = 0, .size = r->pushBytes};
    VkPipelineLayoutCreateInfo plci = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
        .flags = VK_PIPELINE_LAYOUT_CREATE_INDEPENDENT_SETS_BIT_EXT,
        .setLayoutCount = 2u,
        .pSetLayouts = sets2,
        .pushConstantRangeCount = r->pushBytes ? 1u : 0u,
        .pPushConstantRanges = r->pushBytes ? &gpcr : NULL,
    };
    if (vk->CreatePipelineLayout(vk->dev, &plci, NULL, &pl) != VK_SUCCESS) goto fail;

    VkDynamicState dyn[16];
    uint32_t ndyn = 0;
    dyn[ndyn++] = VK_DYNAMIC_STATE_STENCIL_REFERENCE;
    if (r->dynamicState && r->depthFormat != VK_FORMAT_UNDEFINED) {
        dyn[ndyn++] = VK_DYNAMIC_STATE_DEPTH_TEST_ENABLE_EXT;
        dyn[ndyn++] = VK_DYNAMIC_STATE_DEPTH_WRITE_ENABLE_EXT;
        dyn[ndyn++] = VK_DYNAMIC_STATE_DEPTH_COMPARE_OP_EXT;
        if (r->dynamicDepthBounds) {
            dyn[ndyn++] = VK_DYNAMIC_STATE_DEPTH_BOUNDS_TEST_ENABLE_EXT;
            dyn[ndyn++] = VK_DYNAMIC_STATE_DEPTH_BOUNDS;
        }
        dyn[ndyn++] = VK_DYNAMIC_STATE_STENCIL_TEST_ENABLE_EXT;
        dyn[ndyn++] = VK_DYNAMIC_STATE_STENCIL_OP_EXT;
        dyn[ndyn++] = VK_DYNAMIC_STATE_STENCIL_COMPARE_MASK;
        dyn[ndyn++] = VK_DYNAMIC_STATE_STENCIL_WRITE_MASK;
    }
    if (r->depthBoundsTest) dyn[ndyn++] = VK_DYNAMIC_STATE_DEPTH_BOUNDS;
    VkPipelineDynamicStateCreateInfo ds = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO,
        .dynamicStateCount = ndyn, .pDynamicStates = dyn,
    };
    VkPipelineRenderingCreateInfo prci = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO,
        .depthAttachmentFormat = depthFmt,
        .stencilAttachmentFormat = stencilFmt,
    };
    VkGraphicsPipelineLibraryCreateInfoEXT gplInfo = {
        .sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_LIBRARY_CREATE_INFO_EXT,
        .pNext = &prci,
        .flags = VK_GRAPHICS_PIPELINE_LIBRARY_FRAGMENT_SHADER_BIT_EXT,
    };
    VkGraphicsPipelineCreateInfo gp = {
        .sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO,
        .pNext = &gplInfo,
        .flags = VK_PIPELINE_CREATE_LIBRARY_BIT_KHR |
            (r->useDescBuf ? VK_PIPELINE_CREATE_DESCRIPTOR_BUFFER_BIT_EXT : 0u),
        .stageCount = 1u, .pStages = fsStage,
        .pMultisampleState = ms,
        .pDepthStencilState = r->depthFormat != VK_FORMAT_UNDEFINED ? zs : NULL,
        .pDynamicState = &ds,
        .layout = pl,
    };
    if (vk->CreateGraphicsPipelines(vk->dev, pipeline_cache_for(vk), 1, &gp, NULL, &lib) != VK_SUCCESS)
        goto fail;

    pthread_mutex_lock(&cache->lock);
    unsigned victim = 0;
    uint64_t bestLru = UINT64_MAX;
    for (unsigned i = 0; i < RN_VK_GPL_CACHE_SLOTS; i++) {
        rn_vk_gpl_entry *e = &cache->frag[i];
        if (e->valid && e->keyLo == keyLo && e->keyHi == keyHi && e->spirvBytes == (uint32_t)d->fs_bytes) {
            e->lru = ++cache->tick;
            VkPipeline existing = e->lib;
            pthread_mutex_unlock(&cache->lock);
            vk->DestroyPipeline(vk->dev, lib, NULL);
            vk->DestroyPipelineLayout(vk->dev, pl, NULL);
            vk->DestroyDescriptorSetLayout(vk->dev, dsl, NULL);
            for (unsigned s = 0; s < d->nfbind; s++) if (tmpStatics[s]) vk->DestroySampler(vk->dev, tmpStatics[s], NULL);
            return existing;
        }
        if (!e->valid) { victim = i; bestLru = 0; break; }
        if (e->lru < bestLru) { bestLru = e->lru; victim = i; }
    }
    rn_gpl_entry_destroy(vk, &cache->frag[victim]);
    rn_vk_gpl_entry *slot = &cache->frag[victim];
    slot->keyLo = keyLo;
    slot->keyHi = keyHi;
    slot->lru = ++cache->tick;
    slot->lib = lib;
    slot->layout = pl;
    slot->dsl = dsl;
    slot->nstatics = d->nfbind;
    for (unsigned s = 0; s < d->nfbind; s++) slot->statics[s] = tmpStatics[s];
    slot->spirvBytes = (uint32_t)d->fs_bytes;
    slot->valid = 1;
    pthread_mutex_unlock(&cache->lock);
    return lib;

fail:
    if (lib) vk->DestroyPipeline(vk->dev, lib, NULL);
    if (pl) vk->DestroyPipelineLayout(vk->dev, pl, NULL);
    if (dsl) vk->DestroyDescriptorSetLayout(vk->dev, dsl, NULL);
    for (unsigned s = 0; s < d->nfbind; s++) if (tmpStatics[s]) vk->DestroySampler(vk->dev, tmpStatics[s], NULL);
    return VK_NULL_HANDLE;
}

static int rn_vk_gpl_link_pipeline(rn_vk *vk, rn_vk_render *r, const rn_vk_render_desc *d,
                                   const VkPipelineShaderStageCreateInfo *vsStage,
                                   const VkPipelineShaderStageCreateInfo *fsStage,
                                   const VkPipelineVertexInputStateCreateInfo *vi,
                                   const VkPipelineInputAssemblyStateCreateInfo *ia,
                                   const VkPipelineViewportStateCreateInfo *vp,
                                   const VkPipelineRasterizationStateCreateInfo *rs,
                                   const VkPipelineMultisampleStateCreateInfo *ms,
                                   const VkPipelineDepthStencilStateCreateInfo *zs,
                                   const VkPipelineColorBlendStateCreateInfo *cb,
                                   const VkPipelineRenderingCreateInfo *prci) {
    if (!rn_vk_gpl_eligible(vk, r, d)) return 0;
    VkPipeline preLib = rn_vk_gpl_get_or_create_pre_rast(vk, r, d, vsStage, vp, rs);
    if (!preLib) return 0;
    VkPipeline fragLib = rn_vk_gpl_get_or_create_frag(vk, r, d, fsStage, ms, zs);
    if (!fragLib) return 0;

    // Build lightweight transient VERTEX_INPUT_INTERFACE and FRAGMENT_OUTPUT_INTERFACE libraries
    // (zero shader compilation) and link all 4 standard GPL subsets per Vulkan spec VUID-06608.
    VkDynamicState viDyn[4];
    uint32_t nViDyn = 0;
    if (r->dynamicVstride) viDyn[nViDyn++] = VK_DYNAMIC_STATE_VERTEX_INPUT_BINDING_STRIDE_EXT;
    if (r->dynamicState) {
        viDyn[nViDyn++] = VK_DYNAMIC_STATE_PRIMITIVE_TOPOLOGY_EXT;
        if (r->dynamicPrimRestart) viDyn[nViDyn++] = VK_DYNAMIC_STATE_PRIMITIVE_RESTART_ENABLE_EXT;
    }
    VkPipelineDynamicStateCreateInfo viDs = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO,
        .dynamicStateCount = nViDyn, .pDynamicStates = nViDyn ? viDyn : NULL,
    };
    VkGraphicsPipelineLibraryCreateInfoEXT viGplInfo = {
        .sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_LIBRARY_CREATE_INFO_EXT,
        .flags = VK_GRAPHICS_PIPELINE_LIBRARY_VERTEX_INPUT_INTERFACE_BIT_EXT,
    };
    VkGraphicsPipelineCreateInfo viGp = {
        .sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO,
        .pNext = &viGplInfo,
        .flags = VK_PIPELINE_CREATE_LIBRARY_BIT_KHR |
            (r->useDescBuf ? VK_PIPELINE_CREATE_DESCRIPTOR_BUFFER_BIT_EXT : 0u),
        .pVertexInputState = vi,
        .pInputAssemblyState = ia,
        .pDynamicState = nViDyn ? &viDs : NULL,
    };
    VkPipeline viLib = VK_NULL_HANDLE;
    if (vk->CreateGraphicsPipelines(vk->dev, pipeline_cache_for(vk), 1, &viGp, NULL, &viLib) != VK_SUCCESS)
        return 0;

    VkDynamicState foDyn[1] = {VK_DYNAMIC_STATE_BLEND_CONSTANTS};
    VkPipelineDynamicStateCreateInfo foDs = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO,
        .dynamicStateCount = 1u, .pDynamicStates = foDyn,
    };
    VkPipelineRenderingCreateInfo foPrci = *prci;
    VkGraphicsPipelineLibraryCreateInfoEXT foGplInfo = {
        .sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_LIBRARY_CREATE_INFO_EXT,
        .pNext = &foPrci,
        .flags = VK_GRAPHICS_PIPELINE_LIBRARY_FRAGMENT_OUTPUT_INTERFACE_BIT_EXT,
    };
    VkGraphicsPipelineCreateInfo foGp = {
        .sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO,
        .pNext = &foGplInfo,
        .flags = VK_PIPELINE_CREATE_LIBRARY_BIT_KHR |
            (r->useDescBuf ? VK_PIPELINE_CREATE_DESCRIPTOR_BUFFER_BIT_EXT : 0u),
        .pMultisampleState = ms,
        .pColorBlendState = cb,
        .pDynamicState = &foDs,
    };
    VkPipeline foLib = VK_NULL_HANDLE;
    if (vk->CreateGraphicsPipelines(vk->dev, pipeline_cache_for(vk), 1, &foGp, NULL, &foLib) != VK_SUCCESS) {
        vk->DestroyPipeline(vk->dev, viLib, NULL);
        return 0;
    }

    VkPipeline libs[4] = {viLib, preLib, fragLib, foLib};
    VkPipelineLibraryCreateInfoKHR libCI = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_LIBRARY_CREATE_INFO_KHR,
        .libraryCount = 4u,
        .pLibraries = libs,
    };
    VkGraphicsPipelineCreateInfo linkGp = {
        .sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO,
        .pNext = &libCI,
        .flags = r->useDescBuf ? VK_PIPELINE_CREATE_DESCRIPTOR_BUFFER_BIT_EXT : 0u,
        .layout = r->pl,
    };
    const VkResult res = vk->CreateGraphicsPipelines(vk->dev, pipeline_cache_for(vk), 1, &linkGp, NULL, &r->pipe);
    vk->DestroyPipeline(vk->dev, foLib, NULL);
    vk->DestroyPipeline(vk->dev, viLib, NULL);
    if (res != VK_SUCCESS)
        return 0;
    rn_vk_gpl_cache *cache = __atomic_load_n(&vk->gplCache, __ATOMIC_ACQUIRE);
    if (cache) atomic_fetch_add_explicit(&cache->linkCount, 1, memory_order_relaxed);
    return 1;
}
