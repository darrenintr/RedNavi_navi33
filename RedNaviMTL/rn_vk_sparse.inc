// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026 Helemen7 and RedNavi contributors

// Sparse Textures (VK_KHR/Core sparseBinding + sparseResidencyImage2D/3D)
// and Variable Rate Shading attachment images (VK_KHR_fragment_shading_rate).
// Included by RedNaviMTL/rn_vk.c after rn_vk_raytracing.inc.

typedef struct {
    uint32_t mip, slice, tx, ty, tz;
    uint32_t pageIdx;
    uint32_t pageCount; // >1 for mip-tail opaque bind
    uint8_t  isTail;
} rn_sparse_tile_entry;

typedef struct {
    rn_sparse_tile_entry *entries;
    uint32_t count, cap;
    uint32_t *hashSlots; // entryIndex + 1; 0 = empty, UINT32_MAX = tombstone
    uint32_t hashCap;    // power of two
    uint32_t hashUsed;   // count + tombstones
    pthread_mutex_t lock;
} rn_sparse_tile_table;

static inline uint32_t rn_sparse_tile_hash(uint8_t isTail, uint32_t mip, uint32_t slice,
                                           uint32_t tx, uint32_t ty, uint32_t tz) {
    uint64_t h = 14695981039346656037ull;
    h ^= (uint64_t)isTail; h *= 1099511628211ull;
    h ^= (uint64_t)(isTail ? 0u : mip); h *= 1099511628211ull;
    h ^= (uint64_t)slice; h *= 1099511628211ull;
    if (!isTail) {
        h ^= (uint64_t)tx; h *= 1099511628211ull;
        h ^= (uint64_t)ty; h *= 1099511628211ull;
        h ^= (uint64_t)tz; h *= 1099511628211ull;
    }
    return (uint32_t)(h ^ (h >> 32));
}

static inline int rn_sparse_entry_matches(const rn_sparse_tile_entry *e, uint8_t isTail,
                                          uint32_t mip, uint32_t slice, uint32_t tx, uint32_t ty, uint32_t tz) {
    if (e->isTail != isTail || e->slice != slice) return 0;
    if (isTail) return 1;
    return e->mip == mip && e->tx == tx && e->ty == ty && e->tz == tz;
}

static void rn_sparse_tbl_rehash(rn_sparse_tile_table *tbl, uint32_t minCap) {
    uint32_t cap = 64u;
    while (cap < minCap) cap <<= 1;
    uint32_t *slots = calloc(cap, sizeof(uint32_t));
    if (!slots) return;
    const uint32_t mask = cap - 1u;
    for (uint32_t i = 0; i < tbl->count; i++) {
        const rn_sparse_tile_entry *e = &tbl->entries[i];
        uint32_t idx = rn_sparse_tile_hash(e->isTail, e->mip, e->slice, e->tx, e->ty, e->tz) & mask;
        while (slots[idx] != 0u) idx = (idx + 1u) & mask;
        slots[idx] = i + 1u;
    }
    free(tbl->hashSlots);
    tbl->hashSlots = slots;
    tbl->hashCap = cap;
    tbl->hashUsed = tbl->count;
}

static int rn_sparse_tbl_find(const rn_sparse_tile_table *tbl, uint8_t isTail,
                              uint32_t mip, uint32_t slice, uint32_t tx, uint32_t ty, uint32_t tz) {
    if (!tbl || !tbl->count) return -1;
    if (tbl->hashSlots && tbl->hashCap) {
        const uint32_t mask = tbl->hashCap - 1u;
        uint32_t idx = rn_sparse_tile_hash(isTail, mip, slice, tx, ty, tz) & mask;
        for (uint32_t probe = 0; probe < tbl->hashCap; probe++) {
            const uint32_t v = tbl->hashSlots[idx];
            if (v == 0u) return -1;
            if (v != UINT32_MAX) {
                const uint32_t ei = v - 1u;
                if (ei < tbl->count && rn_sparse_entry_matches(&tbl->entries[ei], isTail, mip, slice, tx, ty, tz))
                    return (int)ei;
            }
            idx = (idx + 1u) & mask;
        }
        return -1;
    }
    for (uint32_t i = 0; i < tbl->count; i++) {
        if (rn_sparse_entry_matches(&tbl->entries[i], isTail, mip, slice, tx, ty, tz))
            return (int)i;
    }
    return -1;
}

static int rn_sparse_tbl_reserve(rn_sparse_tile_table *tbl, uint32_t extra) {
    if (tbl->count + extra > tbl->cap) {
        uint32_t ncap = tbl->cap ? tbl->cap * 2u : 64u;
        while (ncap < tbl->count + extra) ncap *= 2u;
        rn_sparse_tile_entry *ne = realloc(tbl->entries, ncap * sizeof(*ne));
        if (!ne) return 0;
        tbl->entries = ne;
        tbl->cap = ncap;
    }
    if (!tbl->hashSlots || (tbl->hashUsed + extra) * 2u >= tbl->hashCap) {
        uint32_t want = (tbl->count + extra) * 2u + 16u;
        rn_sparse_tbl_rehash(tbl, want);
    }
    return 1;
}

static void rn_sparse_tbl_insert(rn_sparse_tile_table *tbl, const rn_sparse_tile_entry *entry) {
    if (!rn_sparse_tbl_reserve(tbl, 1u)) return;
    const uint32_t ei = tbl->count++;
    tbl->entries[ei] = *entry;
    if (tbl->hashSlots && tbl->hashCap) {
        const uint32_t mask = tbl->hashCap - 1u;
        uint32_t idx = rn_sparse_tile_hash(entry->isTail, entry->mip, entry->slice,
                                           entry->tx, entry->ty, entry->tz) & mask;
        uint32_t firstTomb = UINT32_MAX;
        for (uint32_t probe = 0; probe < tbl->hashCap; probe++) {
            const uint32_t v = tbl->hashSlots[idx];
            if (v == 0u) {
                if (firstTomb != UINT32_MAX) {
                    tbl->hashSlots[firstTomb] = ei + 1u;
                } else {
                    tbl->hashSlots[idx] = ei + 1u;
                    tbl->hashUsed++;
                }
                return;
            }
            if (v == UINT32_MAX && firstTomb == UINT32_MAX) firstTomb = idx;
            idx = (idx + 1u) & mask;
        }
        rn_sparse_tbl_rehash(tbl, tbl->count * 2u + 16u);
    }
}

static void rn_sparse_tbl_remove_at(rn_sparse_tile_table *tbl, uint32_t ei) {
    if (!tbl || ei >= tbl->count) return;
    const rn_sparse_tile_entry dead = tbl->entries[ei];
    const uint32_t lastIdx = tbl->count - 1u;
    if (tbl->hashSlots && tbl->hashCap) {
        const uint32_t mask = tbl->hashCap - 1u;
        uint32_t idx = rn_sparse_tile_hash(dead.isTail, dead.mip, dead.slice, dead.tx, dead.ty, dead.tz) & mask;
        for (uint32_t probe = 0; probe < tbl->hashCap; probe++) {
            const uint32_t v = tbl->hashSlots[idx];
            if (v == 0u) break;
            if (v == ei + 1u) { tbl->hashSlots[idx] = UINT32_MAX; break; }
            idx = (idx + 1u) & mask;
        }
        if (ei != lastIdx) {
            const rn_sparse_tile_entry moved = tbl->entries[lastIdx];
            tbl->entries[ei] = moved;
            uint32_t midx = rn_sparse_tile_hash(moved.isTail, moved.mip, moved.slice, moved.tx, moved.ty, moved.tz) & mask;
            for (uint32_t probe = 0; probe < tbl->hashCap; probe++) {
                const uint32_t v = tbl->hashSlots[midx];
                if (v == 0u) break;
                if (v == lastIdx + 1u) { tbl->hashSlots[midx] = ei + 1u; break; }
                midx = (midx + 1u) & mask;
            }
        }
    } else if (ei != lastIdx) {
        tbl->entries[ei] = tbl->entries[lastIdx];
    }
    tbl->count--;
}

static int rn_sparse_alloc_pages(rn_vk_heap *heap, uint32_t needed, uint32_t *outFirst) {
    if (!heap || !heap->sparsePageBits || !needed || needed > heap->sparsePageCount) return 0;
    pthread_mutex_lock(&heap->lock);
    uint32_t run = 0, start = 0;
    for (uint32_t i = 0; i < heap->sparsePageCount; i++) {
        const uint64_t bit = 1ull << (i & 63u);
        if ((heap->sparsePageBits[i >> 6] & bit) == 0) {
            if (run == 0) start = i;
            run++;
            if (run == needed) {
                for (uint32_t k = 0; k < needed; k++) {
                    const uint32_t idx = start + k;
                    heap->sparsePageBits[idx >> 6] |= 1ull << (idx & 63u);
                }
                heap->sparseUsedPages += needed;
                heap->used = (uint64_t)heap->sparseUsedPages * heap->sparsePageSize;
                *outFirst = start;
                pthread_mutex_unlock(&heap->lock);
                return 1;
            }
        } else {
            run = 0;
        }
    }
    pthread_mutex_unlock(&heap->lock);
    return 0;
}

static void rn_sparse_free_pages(rn_vk_heap *heap, uint32_t first, uint32_t count) {
    if (!heap || !heap->sparsePageBits || !count) return;
    pthread_mutex_lock(&heap->lock);
    for (uint32_t k = 0; k < count; k++) {
        const uint32_t idx = first + k;
        if (idx >= heap->sparsePageCount) break;
        const uint64_t bit = 1ull << (idx & 63u);
        if (heap->sparsePageBits[idx >> 6] & bit) {
            heap->sparsePageBits[idx >> 6] &= ~bit;
            if (heap->sparseUsedPages) heap->sparseUsedPages--;
        }
    }
    heap->used = (uint64_t)heap->sparseUsedPages * heap->sparsePageSize;
    pthread_mutex_unlock(&heap->lock);
}

static void rn_sparse_image_cleanup(rn_vk_image *im) {
    if (!im || !im->sparseTable) return;
    rn_sparse_tile_table *tbl = (rn_sparse_tile_table *)im->sparseTable;
    if (im->heap) {
        for (uint32_t i = 0; i < tbl->count; i++)
            rn_sparse_free_pages(im->heap, tbl->entries[i].pageIdx, tbl->entries[i].pageCount);
    }
    free(tbl->hashSlots);
    free(tbl->entries);
    pthread_mutex_destroy(&tbl->lock);
    free(tbl);
    im->sparseTable = NULL;
}

static VkImageType rn_sparse_vk_image_type(rn_vk_image_type type) {
    if (type == RN_IMAGE_1D || type == RN_IMAGE_1D_ARRAY) return VK_IMAGE_TYPE_1D;
    if (type == RN_IMAGE_3D) return VK_IMAGE_TYPE_3D;
    return VK_IMAGE_TYPE_2D;
}

static VkImageViewType rn_sparse_vk_view_type(rn_vk_image_type type) {
    switch (type) {
    case RN_IMAGE_1D: return VK_IMAGE_VIEW_TYPE_1D;
    case RN_IMAGE_1D_ARRAY: return VK_IMAGE_VIEW_TYPE_1D_ARRAY;
    case RN_IMAGE_2D_ARRAY: return VK_IMAGE_VIEW_TYPE_2D_ARRAY;
    case RN_IMAGE_CUBE: return VK_IMAGE_VIEW_TYPE_CUBE;
    case RN_IMAGE_CUBE_ARRAY: return VK_IMAGE_VIEW_TYPE_CUBE_ARRAY;
    case RN_IMAGE_3D: return VK_IMAGE_VIEW_TYPE_3D;
    default: return VK_IMAGE_VIEW_TYPE_2D;
    }
}

void rn_vk_sparse_tile_size(rn_vk *vk, int fmt, rn_vk_image_type type, unsigned samples,
                            uint32_t *out_w, uint32_t *out_h, uint32_t *out_d, uint32_t *out_page_bytes) {
    uint32_t tw = 128, th = 128, td = 1, pageBytes = 65536;
    if (out_page_bytes && *out_page_bytes >= 65536u) pageBytes = *out_page_bytes;
    int queried = 0;
    if (vk && vk->sparseResidency && vk->GetImageSparseMemoryRequirements) {
        const VkFormat vf = vk_format(fmt);
        if (vf != VK_FORMAT_UNDEFINED) {
            const VkImageType it = rn_sparse_vk_image_type(type);
            const VkSampleCountFlagBits sc = (samples == 2 || samples == 4 || samples == 8)
                ? (VkSampleCountFlagBits)samples : VK_SAMPLE_COUNT_1_BIT;
            VkImageCreateInfo ici = {
                .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
                .flags = VK_IMAGE_CREATE_SPARSE_BINDING_BIT | VK_IMAGE_CREATE_SPARSE_RESIDENCY_BIT |
                         ((type == RN_IMAGE_CUBE || type == RN_IMAGE_CUBE_ARRAY) ? VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT : 0),
                .imageType = it, .format = vf,
                .extent = {256, it == VK_IMAGE_TYPE_1D ? 1 : 256, it == VK_IMAGE_TYPE_3D ? 64 : 1},
                .mipLevels = 1, .arrayLayers = (type == RN_IMAGE_CUBE || type == RN_IMAGE_CUBE_ARRAY) ? 6 : 1,
                .samples = sc, .tiling = VK_IMAGE_TILING_OPTIMAL,
                .usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
                .sharingMode = VK_SHARING_MODE_EXCLUSIVE, .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
            };
            VkImage tmp = VK_NULL_HANDLE;
            if (vk->CreateImage(vk->dev, &ici, NULL, &tmp) == VK_SUCCESS) {
                VkMemoryRequirements mr;
                vk->GetImageMemoryRequirements(vk->dev, tmp, &mr);
                if (mr.alignment >= 4096u && mr.alignment <= (4u << 20)) pageBytes = (uint32_t)mr.alignment;
                uint32_t nreq = 0;
                vk->GetImageSparseMemoryRequirements(vk->dev, tmp, &nreq, NULL);
                if (nreq > 0) {
                    if (nreq > 4) nreq = 4;
                    VkSparseImageMemoryRequirements sreq[4];
                    vk->GetImageSparseMemoryRequirements(vk->dev, tmp, &nreq, sreq);
                    for (uint32_t i = 0; i < nreq; i++) {
                        if (sreq[i].formatProperties.imageGranularity.width > 0) {
                            tw = sreq[i].formatProperties.imageGranularity.width;
                            th = sreq[i].formatProperties.imageGranularity.height;
                            td = sreq[i].formatProperties.imageGranularity.depth;
                            queried = 1;
                            break;
                        }
                    }
                }
                vk->DestroyImage(vk->dev, tmp, NULL);
            }
        }
    }
    if (!queried) {
        // Fallback standard Metal tile dimensions for a 64 KiB page based on pixel byte size.
        const unsigned bpp = rn_vk_format_texel_bytes(fmt) ? rn_vk_format_texel_bytes(fmt) : 4u;
        if (type == RN_IMAGE_3D) {
            if (bpp <= 1) { tw = 64; th = 32; td = 32; }
            else if (bpp <= 2) { tw = 32; th = 32; td = 32; }
            else if (bpp <= 4) { tw = 32; th = 32; td = 16; }
            else if (bpp <= 8) { tw = 32; th = 16; td = 16; }
            else { tw = 16; th = 16; td = 16; }
        } else {
            if (bpp <= 1) { tw = 256; th = 256; td = 1; }
            else if (bpp <= 2) { tw = 256; th = 128; td = 1; }
            else if (bpp <= 4) { tw = 128; th = 128; td = 1; }
            else if (bpp <= 8) { tw = 128; th = 64; td = 1; }
            else { tw = 64; th = 64; td = 1; }
        }
        if (samples >= 4) { tw = tw > 1 ? tw / 2 : 1; th = th > 1 ? th / 2 : 1; }
        else if (samples == 2) { tw = tw > 1 ? tw / 2 : 1; }
    }
    if (out_w) *out_w = tw;
    if (out_h) *out_h = th;
    if (out_d) *out_d = td;
    if (out_page_bytes) *out_page_bytes = pageBytes;
}

rn_vk_heap *rn_vk_sparse_heap_create(rn_vk *vk, uint64_t size, uint32_t page_size) {
    if (!vk || !size) return NULL;
    // Hardware sparse image blocks on RADV/GFX11 require at least 64 KiB physical page alignment.
    if (page_size < 65536u) page_size = 65536u;
    VkMemoryRequirements req;
    if (!heap_buffer_requirements(vk, 1, 0, &req)) return NULL;
    if (req.alignment > page_size && req.alignment <= (4u << 20)) page_size = (uint32_t)req.alignment;
    const int type = device_local_memory_type(vk, req.memoryTypeBits);
    if (type < 0) return NULL;
    const uint64_t alignedSize = align_up(size, page_size);
    const uint64_t pageCount64 = alignedSize / page_size;
    if (!pageCount64 || pageCount64 > (1ull << 24)) return NULL;
    rn_vk_heap *heap = calloc(1, sizeof(*heap));
    if (!heap) return NULL;
    if (pthread_mutex_init(&heap->lock, NULL)) { free(heap); return NULL; }
    atomic_init(&heap->refs, 1u);
    const uint32_t pageCount = (uint32_t)pageCount64;
    const size_t words = (pageCount + 63u) / 64u;
    heap->sparsePageBits = calloc(words, sizeof(uint64_t));
    if (!heap->sparsePageBits) { pthread_mutex_destroy(&heap->lock); free(heap); return NULL; }
    heap->sparsePageSize = page_size;
    heap->sparsePageCount = pageCount;
    heap->granularity = page_size;
    heap->type = (uint32_t)type;
    heap->deviceLocal = 1;
    heap->size = alignedSize;
    const VkMemoryAllocateInfo alloc = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
        .allocationSize = alignedSize,
        .memoryTypeIndex = (uint32_t)type,
    };
    if (allocate_memory(vk, "sparse_heap", &alloc, &heap->memory) != VK_SUCCESS) {
        free(heap->sparsePageBits);
        pthread_mutex_destroy(&heap->lock);
        free(heap);
        return NULL;
    }
    return heap;
}

rn_vk_image *rn_vk_image_create_sparse(rn_vk *vk, rn_vk_heap *heap, int fmt, rn_vk_image_type type,
                                       uint32_t w, uint32_t h, uint32_t d, uint32_t levels, uint32_t layers,
                                       uint32_t samples, uint32_t *out_first_mip_in_tail, uint64_t *out_tail_size) {
    if (!vk || !vk->sparseResidency || !heap || !w || !h || !d || !levels || !layers) return NULL;
    const VkFormat vf = vk_format(fmt);
    if (vf == VK_FORMAT_UNDEFINED) return NULL;
    const VkImageType it = rn_sparse_vk_image_type(type);
    const VkSampleCountFlagBits sc = (samples == 2 || samples == 4 || samples == 8)
        ? (VkSampleCountFlagBits)samples : VK_SAMPLE_COUNT_1_BIT;
    VkFormatProperties fp;
    vk->GetPhysicalDeviceFormatProperties(vk->pd, vf, &fp);
    VkImageUsageFlags usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    const VkImageAspectFlags asp = image_aspect(fmt);
    if (asp == VK_IMAGE_ASPECT_COLOR_BIT && (fp.optimalTilingFeatures & VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT))
        usage |= VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
    else if (asp != VK_IMAGE_ASPECT_COLOR_BIT && (fp.optimalTilingFeatures & VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT))
        usage |= VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT;
    int canStore = 0;
    if (asp == VK_IMAGE_ASPECT_COLOR_BIT && sc == VK_SAMPLE_COUNT_1_BIT &&
        (fp.optimalTilingFeatures & VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT)) {
        usage |= VK_IMAGE_USAGE_STORAGE_BIT;
        canStore = 1;
    }
    VkImageCreateInfo ici = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
        .flags = VK_IMAGE_CREATE_SPARSE_BINDING_BIT | VK_IMAGE_CREATE_SPARSE_RESIDENCY_BIT |
                 VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT |
                 ((type == RN_IMAGE_CUBE || type == RN_IMAGE_CUBE_ARRAY) ? VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT : 0),
        .imageType = it, .format = vf, .extent = {w, h, d},
        .mipLevels = levels, .arrayLayers = layers, .samples = sc,
        .tiling = VK_IMAGE_TILING_OPTIMAL, .usage = usage,
        .sharingMode = VK_SHARING_MODE_EXCLUSIVE, .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
    };
    rn_vk_image *im = calloc(1, sizeof(*im));
    if (!im) return NULL;
    if (vk->CreateImage(vk->dev, &ici, NULL, &im->img) != VK_SUCCESS) { free(im); return NULL; }
    const VkImageAspectFlags viewAsp = (asp & VK_IMAGE_ASPECT_COLOR_BIT) ? VK_IMAGE_ASPECT_COLOR_BIT :
        ((asp & VK_IMAGE_ASPECT_DEPTH_BIT) ? VK_IMAGE_ASPECT_DEPTH_BIT : VK_IMAGE_ASPECT_STENCIL_BIT);
    VkImageViewCreateInfo vci = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
        .image = im->img, .viewType = rn_sparse_vk_view_type(type), .format = vf,
        .subresourceRange = {.aspectMask = viewAsp,
            .baseMipLevel = 0, .levelCount = levels, .baseArrayLayer = 0, .layerCount = layers},
    };
    if (vk->CreateImageView(vk->dev, &vci, NULL, &im->view) != VK_SUCCESS) {
        vk->DestroyImage(vk->dev, im->img, NULL);
        free(im);
        return NULL;
    }
    uint32_t nreq = 0;
    vk->GetImageSparseMemoryRequirements(vk->dev, im->img, &nreq, NULL);
    uint32_t tw = 128, th = 128, td = 1, firstTail = levels;
    uint64_t tailOff = 0, tailSz = 0, tailStride = 0;
    uint8_t singleMipTail = 1;
    VkImageAspectFlags sparseAsp = asp;
    if (nreq > 0) {
        if (nreq > 4) nreq = 4;
        VkSparseImageMemoryRequirements sreq[4];
        vk->GetImageSparseMemoryRequirements(vk->dev, im->img, &nreq, sreq);
        for (uint32_t i = 0; i < nreq; i++) {
            if (sreq[i].formatProperties.imageGranularity.width > 0) {
                tw = sreq[i].formatProperties.imageGranularity.width;
                th = sreq[i].formatProperties.imageGranularity.height;
                td = sreq[i].formatProperties.imageGranularity.depth;
                firstTail = sreq[i].imageMipTailFirstLod;
                tailOff = sreq[i].imageMipTailOffset;
                tailSz = sreq[i].imageMipTailSize;
                tailStride = sreq[i].imageMipTailStride;
                singleMipTail = (sreq[i].formatProperties.flags & VK_SPARSE_IMAGE_FORMAT_SINGLE_MIPTAIL_BIT) ? 1u : 0u;
                if (sreq[i].formatProperties.aspectMask) sparseAsp = sreq[i].formatProperties.aspectMask;
                break;
            }
        }
    }
    rn_sparse_tile_table *tbl = calloc(1, sizeof(*tbl));
    if (!tbl || pthread_mutex_init(&tbl->lock, NULL) != 0) {
        free(tbl);
        vk->DestroyImageView(vk->dev, im->view, NULL);
        vk->DestroyImage(vk->dev, im->img, NULL);
        free(im);
        return NULL;
    }
    im->fmt = vf;
    im->format = fmt;
    im->aspect = asp;
    im->samples = sc;
    im->viewType = vci.viewType;
    im->w = w; im->h = h; im->d = d;
    im->levels = levels; im->layers = layers;
    im->texel = rn_vk_format_texel_bytes(fmt);
    im->storage = canStore;
    im->color = asp == VK_IMAGE_ASPECT_COLOR_BIT;
    im->heap = heap;
    heap_retain(heap);
    im->isSparse = 1;
    im->sparseTileW = tw; im->sparseTileH = th; im->sparseTileD = td;
    im->sparseFirstMipInTail = firstTail;
    im->sparseTailOffset = tailOff;
    im->sparseTailSize = tailSz;
    im->sparseTailStride = tailStride;
    im->sparseSingleMipTail = singleMipTail;
    im->sparseAspect = sparseAsp;
    im->sparseTable = tbl;
    if (out_first_mip_in_tail) *out_first_mip_in_tail = firstTail;
    if (out_tail_size) *out_tail_size = tailSz;
    return im;
}

static VkResult rn_sparse_submit_and_wait(rn_vk *vk, const VkBindSparseInfo *bsi) {
    if (!vk || !vk->QueueBindSparse || vk->quarantined || vk->deviceFailed) return VK_ERROR_DEVICE_LOST;
    lock_submit(vk);
    VkFence fence = fence_acquire(vk);
    VkResult r = fence ? vk->QueueBindSparse(vk->queue, 1, bsi, fence) : VK_ERROR_OUT_OF_HOST_MEMORY;
    if (r == VK_SUCCESS) {
        VkResult w = vk->WaitForFences(vk->dev, 1, &fence, VK_TRUE, submit_timeout_ns);
        if (w == VK_TIMEOUT) {
            w = vk->WaitForFences(vk->dev, 1, &fence, VK_TRUE, recovery_timeout_ns);
        }
        if (w == VK_SUCCESS) {
            fence_release(vk, fence, 1);
        } else {
            // Leave an unconfirmed fence alive under quarantine so the GPU never hits a destroyed VkFence.
            vk->deviceFailed = 1;
            if (w != VK_ERROR_DEVICE_LOST) vk->quarantined = 1;
            else fence_release(vk, fence, 0);
            r = w;
        }
    } else {
        if (r == VK_ERROR_DEVICE_LOST) vk->deviceFailed = 1;
        if (fence) fence_release(vk, fence, 0);
    }
    unlock_submit(vk);
    return r;
}

int rn_vk_sparse_bind_batch(rn_vk *vk, rn_vk_image *im, const rn_vk_sparse_region *regions, uint32_t count, int map) {
    if (!vk || !vk->QueueBindSparse || !im || !im->isSparse || !im->heap || !im->sparseTable) return 1;
    if (!regions || !count) return 0;
    rn_sparse_tile_table *tbl = (rn_sparse_tile_table *)im->sparseTable;
    rn_vk_heap *heap = im->heap;
    const uint32_t pageSz = heap->sparsePageSize ? heap->sparsePageSize : 65536u;
    const VkImageAspectFlags asp = im->sparseAspect ? im->sparseAspect : im->aspect;

    // Upper-bound total tiled and opaque mip-tail binds across all requested regions.
    uint64_t maxTiles64 = 0;
    uint32_t maxTails = 0;
    for (uint32_t r = 0; r < count; r++) {
        if (regions[r].mip >= im->levels || regions[r].slice >= im->layers) return 1;
        if (regions[r].mip >= im->sparseFirstMipInTail && im->sparseTailSize > 0) {
            maxTails++;
        } else {
            const uint64_t t = (uint64_t)regions[r].tw_cnt * regions[r].th_cnt * regions[r].td_cnt;
            if (t > 65536u || maxTiles64 > 65536u - t) return 1;
            maxTiles64 += t;
        }
    }
    const uint32_t maxTiles = (uint32_t)maxTiles64;
    if (!maxTiles && !maxTails) return 0;

    typedef struct {
        uint32_t mip, slice, tx, ty, tz, pageIdx;
    } rn_sparse_tile_rec;
    typedef struct {
        uint32_t mip, slice, pageIdx, pageCount;
    } rn_sparse_tail_rec;

    VkSparseImageMemoryBind *binds = maxTiles ? calloc(maxTiles, sizeof(*binds)) : NULL;
    rn_sparse_tile_rec *tileRecs = maxTiles ? calloc(maxTiles, sizeof(*tileRecs)) : NULL;
    VkSparseMemoryBind *tailBinds = maxTails ? calloc(maxTails, sizeof(*tailBinds)) : NULL;
    rn_sparse_tail_rec *tailRecs = maxTails ? calloc(maxTails, sizeof(*tailRecs)) : NULL;
    if ((maxTiles && (!binds || !tileRecs)) || (maxTails && (!tailBinds || !tailRecs))) {
        free(binds); free(tileRecs); free(tailBinds); free(tailRecs);
        return 1;
    }

    uint32_t nbinds = 0, ntailBinds = 0;
    int allocFailed = 0;
    pthread_mutex_lock(&tbl->lock);
    for (uint32_t r = 0; r < count && !allocFailed; r++) {
        const uint32_t mip = regions[r].mip;
        const uint32_t slice = regions[r].slice;
        if (mip >= im->sparseFirstMipInTail && im->sparseTailSize > 0) {
            const uint32_t pagesNeeded = (uint32_t)((im->sparseTailSize + pageSz - 1u) / pageSz);
            const uint32_t tailSlice = im->sparseSingleMipTail ? 0u : slice;
            int dupInBatch = 0;
            for (uint32_t k = 0; k < ntailBinds; k++) {
                if (tailRecs[k].slice == tailSlice) { dupInBatch = 1; break; }
            }
            if (dupInBatch) continue;
            const int existingIdx = rn_sparse_tbl_find(tbl, 1, mip, tailSlice, 0, 0, 0);
            const VkDeviceSize tailResOffset = im->sparseTailOffset + (VkDeviceSize)tailSlice * im->sparseTailStride;
            if (map) {
                if (existingIdx >= 0) continue;
                uint32_t allocFirst = 0;
                if (!rn_sparse_alloc_pages(heap, pagesNeeded, &allocFirst)) { allocFailed = 1; break; }
                tailRecs[ntailBinds] = (rn_sparse_tail_rec){.mip = mip, .slice = tailSlice, .pageIdx = allocFirst, .pageCount = pagesNeeded};
                tailBinds[ntailBinds++] = (VkSparseMemoryBind){
                    .resourceOffset = tailResOffset, .size = im->sparseTailSize,
                    .memory = heap->memory, .memoryOffset = (VkDeviceSize)allocFirst * pageSz, .flags = 0,
                };
            } else {
                if (existingIdx < 0) continue;
                tailRecs[ntailBinds] = (rn_sparse_tail_rec){.mip = mip, .slice = tailSlice};
                tailBinds[ntailBinds++] = (VkSparseMemoryBind){
                    .resourceOffset = tailResOffset, .size = im->sparseTailSize,
                    .memory = VK_NULL_HANDLE, .memoryOffset = 0, .flags = 0,
                };
            }
            continue;
        }
        const uint32_t tw_cnt = regions[r].tw_cnt, th_cnt = regions[r].th_cnt, td_cnt = regions[r].td_cnt;
        if (!tw_cnt || !th_cnt || !td_cnt) continue;
        const uint32_t mw = (im->w >> mip) ? (im->w >> mip) : 1u;
        const uint32_t mh = (im->h >> mip) ? (im->h >> mip) : 1u;
        const uint32_t md = (im->d >> mip) ? (im->d >> mip) : 1u;
        for (uint32_t dz = 0; dz < td_cnt && !allocFailed; dz++) {
            for (uint32_t dy = 0; dy < th_cnt && !allocFailed; dy++) {
                for (uint32_t dx = 0; dx < tw_cnt; dx++) {
                    const uint32_t cx = regions[r].tx + dx, cy = regions[r].ty + dy, cz = regions[r].tz + dz;
                    const uint32_t ox = cx * im->sparseTileW, oy = cy * im->sparseTileH, oz = cz * im->sparseTileD;
                    if (ox >= mw || oy >= mh || oz >= md) continue;
                    const uint32_t ew = (ox + im->sparseTileW <= mw) ? im->sparseTileW : (mw - ox);
                    const uint32_t eh = (oy + im->sparseTileH <= mh) ? im->sparseTileH : (mh - oy);
                    const uint32_t ed = (oz + im->sparseTileD <= md) ? im->sparseTileD : (md - oz);
                    const int found = rn_sparse_tbl_find(tbl, 0, mip, slice, cx, cy, cz);
                    if (map) {
                        if (found >= 0) continue;
                        // Avoid duplicate allocations if overlapping regions appear in the same batch.
                        int dup = 0;
                        if (count > 1) {
                            for (uint32_t k = 0; k < nbinds; k++) {
                                if (tileRecs[k].mip == mip && tileRecs[k].slice == slice &&
                                    tileRecs[k].tx == cx && tileRecs[k].ty == cy && tileRecs[k].tz == cz) {
                                    dup = 1; break;
                                }
                            }
                        }
                        if (dup) continue;
                        uint32_t pageIdx = 0;
                        if (!rn_sparse_alloc_pages(heap, 1, &pageIdx)) { allocFailed = 1; break; }
                        tileRecs[nbinds] = (rn_sparse_tile_rec){.mip = mip, .slice = slice, .tx = cx, .ty = cy, .tz = cz, .pageIdx = pageIdx};
                        binds[nbinds++] = (VkSparseImageMemoryBind){
                            .subresource = {.aspectMask = asp, .mipLevel = mip, .arrayLayer = slice},
                            .offset = {(int32_t)ox, (int32_t)oy, (int32_t)oz},
                            .extent = {ew, eh, ed},
                            .memory = heap->memory,
                            .memoryOffset = (VkDeviceSize)pageIdx * pageSz,
                            .flags = 0,
                        };
                    } else {
                        if (found < 0) continue;
                        int dup = 0;
                        if (count > 1) {
                            for (uint32_t k = 0; k < nbinds; k++) {
                                if (tileRecs[k].mip == mip && tileRecs[k].slice == slice &&
                                    tileRecs[k].tx == cx && tileRecs[k].ty == cy && tileRecs[k].tz == cz) {
                                    dup = 1; break;
                                }
                            }
                        }
                        if (dup) continue;
                        tileRecs[nbinds] = (rn_sparse_tile_rec){.mip = mip, .slice = slice, .tx = cx, .ty = cy, .tz = cz};
                        binds[nbinds++] = (VkSparseImageMemoryBind){
                            .subresource = {.aspectMask = asp, .mipLevel = mip, .arrayLayer = slice},
                            .offset = {(int32_t)ox, (int32_t)oy, (int32_t)oz},
                            .extent = {ew, eh, ed},
                            .memory = VK_NULL_HANDLE,
                            .memoryOffset = 0,
                            .flags = 0,
                        };
                    }
                }
            }
        }
    }

    VkResult vr = VK_SUCCESS;
    if (allocFailed) {
        for (uint32_t i = 0; i < nbinds; i++) rn_sparse_free_pages(heap, tileRecs[i].pageIdx, 1);
        for (uint32_t i = 0; i < ntailBinds; i++) rn_sparse_free_pages(heap, tailRecs[i].pageIdx, tailRecs[i].pageCount);
        vr = VK_ERROR_OUT_OF_DEVICE_MEMORY;
    } else if (nbinds > 0 || ntailBinds > 0) {
        VkSparseImageMemoryBindInfo imgInfo = {.image = im->img, .bindCount = nbinds, .pBinds = binds};
        VkSparseImageOpaqueMemoryBindInfo opInfo = {.image = im->img, .bindCount = ntailBinds, .pBinds = tailBinds};
        VkBindSparseInfo bsi = {
            .sType = VK_STRUCTURE_TYPE_BIND_SPARSE_INFO,
            .imageOpaqueBindCount = ntailBinds ? 1u : 0u,
            .pImageOpaqueBinds = ntailBinds ? &opInfo : NULL,
            .imageBindCount = nbinds ? 1u : 0u,
            .pImageBinds = nbinds ? &imgInfo : NULL,
        };
        if (map && !rn_sparse_tbl_reserve(tbl, nbinds + ntailBinds)) {
            for (uint32_t i = 0; i < nbinds; i++) rn_sparse_free_pages(heap, tileRecs[i].pageIdx, 1);
            for (uint32_t i = 0; i < ntailBinds; i++) rn_sparse_free_pages(heap, tailRecs[i].pageIdx, tailRecs[i].pageCount);
            vr = VK_ERROR_OUT_OF_HOST_MEMORY;
        } else {
            vr = rn_sparse_submit_and_wait(vk, &bsi);
        }
        if (vr == VK_SUCCESS) {
            if (map) {
                for (uint32_t i = 0; i < ntailBinds; i++) {
                    const rn_sparse_tile_entry e = {
                        .mip = tailRecs[i].mip, .slice = tailRecs[i].slice,
                        .pageIdx = tailRecs[i].pageIdx, .pageCount = tailRecs[i].pageCount, .isTail = 1,
                    };
                    rn_sparse_tbl_insert(tbl, &e);
                }
                for (uint32_t i = 0; i < nbinds; i++) {
                    const rn_sparse_tile_entry e = {
                        .mip = tileRecs[i].mip, .slice = tileRecs[i].slice,
                        .tx = tileRecs[i].tx, .ty = tileRecs[i].ty, .tz = tileRecs[i].tz,
                        .pageIdx = tileRecs[i].pageIdx, .pageCount = 1, .isTail = 0,
                    };
                    rn_sparse_tbl_insert(tbl, &e);
                }
            } else {
                for (uint32_t i = 0; i < ntailBinds; i++) {
                    const int ei = rn_sparse_tbl_find(tbl, 1, tailRecs[i].mip, tailRecs[i].slice, 0, 0, 0);
                    if (ei >= 0) {
                        rn_sparse_free_pages(heap, tbl->entries[ei].pageIdx, tbl->entries[ei].pageCount);
                        rn_sparse_tbl_remove_at(tbl, (uint32_t)ei);
                    }
                }
                for (uint32_t i = 0; i < nbinds; i++) {
                    const int ei = rn_sparse_tbl_find(tbl, 0, tileRecs[i].mip, tileRecs[i].slice,
                                                      tileRecs[i].tx, tileRecs[i].ty, tileRecs[i].tz);
                    if (ei >= 0) {
                        rn_sparse_free_pages(heap, tbl->entries[ei].pageIdx, tbl->entries[ei].pageCount);
                        rn_sparse_tbl_remove_at(tbl, (uint32_t)ei);
                    }
                }
            }
        } else if (map) {
            for (uint32_t i = 0; i < nbinds; i++) rn_sparse_free_pages(heap, tileRecs[i].pageIdx, 1);
            for (uint32_t i = 0; i < ntailBinds; i++) rn_sparse_free_pages(heap, tailRecs[i].pageIdx, tailRecs[i].pageCount);
        }
    }
    pthread_mutex_unlock(&tbl->lock);
    free(binds); free(tileRecs); free(tailBinds); free(tailRecs);
    return vr == VK_SUCCESS ? 0 : 1;
}

int rn_vk_sparse_bind_image(rn_vk *vk, rn_vk_image *im, uint32_t mip, uint32_t slice,
                            uint32_t tx, uint32_t ty, uint32_t tz, uint32_t tw_cnt, uint32_t th_cnt, uint32_t td_cnt, int map) {
    const rn_vk_sparse_region reg = {
        .mip = mip, .slice = slice,
        .tx = tx, .ty = ty, .tz = tz,
        .tw_cnt = tw_cnt, .th_cnt = th_cnt, .td_cnt = td_cnt,
    };
    return rn_vk_sparse_bind_batch(vk, im, &reg, 1u, map);
}

// Transfer existing physical heap pages from source tiles to destination tiles while preserving texel contents.
int rn_vk_sparse_move_image(rn_vk *vk, rn_vk_image *src, uint32_t src_mip, uint32_t src_slice,
                            uint32_t sx, uint32_t sy, uint32_t sz, rn_vk_image *dst, uint32_t dst_mip, uint32_t dst_slice,
                            uint32_t dx, uint32_t dy, uint32_t dz, uint32_t tw_cnt, uint32_t th_cnt, uint32_t td_cnt) {
    if (!vk || !vk->QueueBindSparse || !src || !dst || !src->isSparse || !dst->isSparse ||
        !src->heap || !dst->heap || !src->sparseTable || !dst->sparseTable) return 1;
    if (src_mip >= src->levels || src_slice >= src->layers || dst_mip >= dst->levels || dst_slice >= dst->layers)
        return 1;
    if (src == dst && src_mip == dst_mip && src_slice == dst_slice && sx == dx && sy == dy && sz == dz)
        return 0;
    if (src->heap != dst->heap || src_mip >= src->sparseFirstMipInTail || dst_mip >= dst->sparseFirstMipInTail) {
        // Cross-heap or mip-tail fallback: bind destination and unbind source.
        int rc1 = rn_vk_sparse_bind_image(vk, dst, dst_mip, dst_slice, dx, dy, dz, tw_cnt, th_cnt, td_cnt, 1);
        int rc2 = rn_vk_sparse_bind_image(vk, src, src_mip, src_slice, sx, sy, sz, tw_cnt, th_cnt, td_cnt, 0);
        return (rc1 || rc2) ? 1 : 0;
    }
    if (!tw_cnt || !th_cnt || !td_cnt) return 0;
    const uint64_t totalTiles64 = (uint64_t)tw_cnt * th_cnt * td_cnt;
    if (totalTiles64 > 65536u) return 1;
    const uint32_t totalTiles = (uint32_t)totalTiles64;
    rn_vk_heap *heap = src->heap;
    const uint32_t pageSz = heap->sparsePageSize ? heap->sparsePageSize : 65536u;
    rn_sparse_tile_table *stbl = (rn_sparse_tile_table *)src->sparseTable;
    rn_sparse_tile_table *dtbl = (rn_sparse_tile_table *)dst->sparseTable;

    typedef struct {
        uint32_t scx, scy, scz;
        uint32_t dcx, dcy, dcz;
        uint32_t pageIdx;
    } rn_sparse_move_item;

    rn_sparse_move_item *moves = calloc(totalTiles, sizeof(*moves));
    VkSparseImageMemoryBind *srcBinds = calloc(totalTiles * 2u, sizeof(*srcBinds));
    VkSparseImageMemoryBind *dstBinds = calloc(totalTiles, sizeof(*dstBinds));
    if (!moves || !srcBinds || !dstBinds) { free(moves); free(srcBinds); free(dstBinds); return 1; }

    // Canonical lock ordering by pointer address to avoid deadlock when src != dst.
    if (stbl == dtbl) {
        pthread_mutex_lock(&stbl->lock);
    } else if ((uintptr_t)stbl < (uintptr_t)dtbl) {
        pthread_mutex_lock(&stbl->lock);
        pthread_mutex_lock(&dtbl->lock);
    } else {
        pthread_mutex_lock(&dtbl->lock);
        pthread_mutex_lock(&stbl->lock);
    }

    const uint32_t smw = src->w >> src_mip ? src->w >> src_mip : 1u;
    const uint32_t smh = src->h >> src_mip ? src->h >> src_mip : 1u;
    const uint32_t smd = src->d >> src_mip ? src->d >> src_mip : 1u;
    const uint32_t dmw = dst->w >> dst_mip ? dst->w >> dst_mip : 1u;
    const uint32_t dmh = dst->h >> dst_mip ? dst->h >> dst_mip : 1u;
    const uint32_t dmd = dst->d >> dst_mip ? dst->d >> dst_mip : 1u;
    const VkImageAspectFlags sAsp = src->sparseAspect ? src->sparseAspect : src->aspect;
    const VkImageAspectFlags dAsp = dst->sparseAspect ? dst->sparseAspect : dst->aspect;
    uint32_t nmoved = 0;

    // Phase 1: Snapshot all mapped source tiles without mutating stbl/dtbl.
    for (uint32_t oz = 0; oz < td_cnt; oz++) {
        for (uint32_t oy = 0; oy < th_cnt; oy++) {
            for (uint32_t ox = 0; ox < tw_cnt; ox++) {
                const uint32_t scx = sx + ox, scy = sy + oy, scz = sz + oz;
                const uint32_t dcx = dx + ox, dcy = dy + oy, dcz = dz + oz;
                const uint32_t sox = scx * src->sparseTileW, soy = scy * src->sparseTileH, soz = scz * src->sparseTileD;
                const uint32_t dox = dcx * dst->sparseTileW, doy = dcy * dst->sparseTileH, doz = dcz * dst->sparseTileD;
                if (sox >= smw || soy >= smh || soz >= smd || dox >= dmw || doy >= dmh || doz >= dmd) continue;

                const int sIdx = rn_sparse_tbl_find(stbl, 0, src_mip, src_slice, scx, scy, scz);
                if (sIdx < 0) continue; // unmapped source tile -> nothing to move

                moves[nmoved++] = (rn_sparse_move_item){
                    .scx = scx, .scy = scy, .scz = scz,
                    .dcx = dcx, .dcy = dcy, .dcz = dcz,
                    .pageIdx = stbl->entries[sIdx].pageIdx,
                };
            }
        }
    }

    VkResult r = VK_SUCCESS;
    if (nmoved > 0) {
        // Pre-grow destination table before submitting so post-submit commit cannot fail.
        if (!rn_sparse_tbl_reserve(dtbl, nmoved)) {
            r = VK_ERROR_OUT_OF_HOST_MEMORY;
            goto unlock;
        }
        const int sameSubres = (src == dst && src_mip == dst_mip && src_slice == dst_slice);
        uint32_t nSrcBinds = 0, nDstBinds = 0;
        for (uint32_t k = 0; k < nmoved; k++) {
            const rn_sparse_move_item *m = &moves[k];
            // If src and dst overlap in the same subresource, skip unbinding a source tile that is also a destination tile.
            int overwrittenByDst = 0;
            if (sameSubres) {
                for (uint32_t j = 0; j < nmoved; j++) {
                    if (moves[j].dcx == m->scx && moves[j].dcy == m->scy && moves[j].dcz == m->scz) {
                        overwrittenByDst = 1;
                        break;
                    }
                }
            }
            if (!overwrittenByDst) {
                const uint32_t sox = m->scx * src->sparseTileW, soy = m->scy * src->sparseTileH, soz = m->scz * src->sparseTileD;
                const uint32_t sew = (sox + src->sparseTileW <= smw) ? src->sparseTileW : (smw - sox);
                const uint32_t seh = (soy + src->sparseTileH <= smh) ? src->sparseTileH : (smh - soy);
                const uint32_t sed = (soz + src->sparseTileD <= smd) ? src->sparseTileD : (smd - soz);
                srcBinds[nSrcBinds++] = (VkSparseImageMemoryBind){
                    .subresource = {.aspectMask = sAsp, .mipLevel = src_mip, .arrayLayer = src_slice},
                    .offset = {(int32_t)sox, (int32_t)soy, (int32_t)soz},
                    .extent = {sew, seh, sed},
                    .memory = VK_NULL_HANDLE, .memoryOffset = 0, .flags = 0,
                };
            }
            const uint32_t dox = m->dcx * dst->sparseTileW, doy = m->dcy * dst->sparseTileH, doz = m->dcz * dst->sparseTileD;
            const uint32_t dew = (dox + dst->sparseTileW <= dmw) ? dst->sparseTileW : (dmw - dox);
            const uint32_t deh = (doy + dst->sparseTileH <= dmh) ? dst->sparseTileH : (dmh - doy);
            const uint32_t ded = (doz + dst->sparseTileD <= dmd) ? dst->sparseTileD : (dmd - doz);
            VkSparseImageMemoryBind dBind = {
                .subresource = {.aspectMask = dAsp, .mipLevel = dst_mip, .arrayLayer = dst_slice},
                .offset = {(int32_t)dox, (int32_t)doy, (int32_t)doz},
                .extent = {dew, deh, ded},
                .memory = heap->memory, .memoryOffset = (VkDeviceSize)m->pageIdx * pageSz, .flags = 0,
            };
            if (src == dst) srcBinds[nSrcBinds++] = dBind;
            else dstBinds[nDstBinds++] = dBind;
        }
        VkSparseImageMemoryBindInfo imgInfos[2];
        uint32_t nInfos = 0;
        if (src == dst) {
            imgInfos[nInfos++] = (VkSparseImageMemoryBindInfo){.image = src->img, .bindCount = nSrcBinds, .pBinds = srcBinds};
        } else {
            if (nSrcBinds) imgInfos[nInfos++] = (VkSparseImageMemoryBindInfo){.image = src->img, .bindCount = nSrcBinds, .pBinds = srcBinds};
            if (nDstBinds) imgInfos[nInfos++] = (VkSparseImageMemoryBindInfo){.image = dst->img, .bindCount = nDstBinds, .pBinds = dstBinds};
        }
        VkBindSparseInfo bsi = {
            .sType = VK_STRUCTURE_TYPE_BIND_SPARSE_INFO,
            .imageBindCount = nInfos, .pImageBinds = imgInfos,
        };
        // Phase 2: Submit and wait before mutating tracking tables or freeing overwritten pages.
        r = rn_sparse_submit_and_wait(vk, &bsi);
        if (r == VK_SUCCESS) {
            // Phase 3: Detach moved source entries (preserving pages), free non-source overwritten dst entries, insert new dst entries.
            for (uint32_t k = 0; k < nmoved; k++) {
                const rn_sparse_move_item *m = &moves[k];
                const int si = rn_sparse_tbl_find(stbl, 0, src_mip, src_slice, m->scx, m->scy, m->scz);
                if (si >= 0) rn_sparse_tbl_remove_at(stbl, (uint32_t)si);
            }
            for (uint32_t k = 0; k < nmoved; k++) {
                const rn_sparse_move_item *m = &moves[k];
                const int di = rn_sparse_tbl_find(dtbl, 0, dst_mip, dst_slice, m->dcx, m->dcy, m->dcz);
                if (di >= 0) {
                    rn_sparse_free_pages(heap, dtbl->entries[di].pageIdx, dtbl->entries[di].pageCount);
                    rn_sparse_tbl_remove_at(dtbl, (uint32_t)di);
                }
            }
            for (uint32_t k = 0; k < nmoved; k++) {
                const rn_sparse_move_item *m = &moves[k];
                const rn_sparse_tile_entry e = {
                    .mip = dst_mip, .slice = dst_slice,
                    .tx = m->dcx, .ty = m->dcy, .tz = m->dcz,
                    .pageIdx = m->pageIdx, .pageCount = 1, .isTail = 0,
                };
                rn_sparse_tbl_insert(dtbl, &e);
            }
        }
    }

unlock:
    if (stbl == dtbl) {
        pthread_mutex_unlock(&stbl->lock);
    } else if ((uintptr_t)stbl < (uintptr_t)dtbl) {
        pthread_mutex_unlock(&dtbl->lock);
        pthread_mutex_unlock(&stbl->lock);
    } else {
        pthread_mutex_unlock(&stbl->lock);
        pthread_mutex_unlock(&dtbl->lock);
    }
    free(moves);
    free(srcBinds);
    free(dstBinds);
    return r == VK_SUCCESS ? 0 : 1;
}

void rn_vk_vrs_texel_size(const rn_vk *vk, uint32_t *out_w, uint32_t *out_h) {
    uint32_t w = (vk && vk->vrsTexelWidth) ? vk->vrsTexelWidth : 8u;
    uint32_t h = (vk && vk->vrsTexelHeight) ? vk->vrsTexelHeight : 8u;
    if (out_w) *out_w = w;
    if (out_h) *out_h = h;
}

static int rn_vk_format_supports_host_transfer(rn_vk *vk, VkFormat fmt);

rn_vk_image *rn_vk_vrs_image_create(rn_vk *vk, uint32_t tile_w, uint32_t tile_h, uint32_t layers, const uint8_t *rates) {
    if (!vk || vk->deviceFailed || !vk->attachmentShadingRate || !tile_w || !tile_h || !layers || !rates)
        return NULL;
    VkFormatProperties fp;
    vk->GetPhysicalDeviceFormatProperties(vk->pd, VK_FORMAT_R8_UINT, &fp);
    if (!(fp.optimalTilingFeatures & VK_FORMAT_FEATURE_FRAGMENT_SHADING_RATE_ATTACHMENT_BIT_KHR))
        return NULL;
    const size_t totalBytes = (size_t)tile_w * (size_t)tile_h * (size_t)layers;
    if (!totalBytes || totalBytes > (16u << 20)) return NULL;

    rn_vk_image *im = calloc(1, sizeof(*im));
    if (!im) return NULL;
    im->format = RN_VK_R8U;
    im->fmt = VK_FORMAT_R8_UINT;
    im->aspect = VK_IMAGE_ASPECT_COLOR_BIT;
    im->samples = VK_SAMPLE_COUNT_1_BIT;
    im->viewType = layers > 1u ? VK_IMAGE_VIEW_TYPE_2D_ARRAY : VK_IMAGE_VIEW_TYPE_2D;
    im->w = tile_w;
    im->h = tile_h;
    im->d = 1u;
    im->levels = 1u;
    im->layers = layers;
    im->texel = 1u;
    im->layout = VK_IMAGE_LAYOUT_UNDEFINED;
    im->deferReadback = 1;

    int tryHostTransfer = vk->hostImageCopy && vk->CopyMemoryToImage && vk->TransitionImageLayout &&
        rn_vk_format_supports_host_transfer(vk, VK_FORMAT_R8_UINT);
    VkImageCreateInfo ici = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
        .imageType = VK_IMAGE_TYPE_2D,
        .format = VK_FORMAT_R8_UINT,
        .extent = {tile_w, tile_h, 1u},
        .mipLevels = 1u,
        .arrayLayers = layers,
        .samples = VK_SAMPLE_COUNT_1_BIT,
        .tiling = VK_IMAGE_TILING_OPTIMAL,
        .usage = VK_IMAGE_USAGE_FRAGMENT_SHADING_RATE_ATTACHMENT_BIT_KHR | VK_IMAGE_USAGE_TRANSFER_DST_BIT |
                 (tryHostTransfer ? VK_IMAGE_USAGE_HOST_TRANSFER_BIT : 0u),
        .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
        .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
    };
    if (vk->CreateImage(vk->dev, &ici, NULL, &im->img) != VK_SUCCESS) {
        if (!tryHostTransfer) goto fail;
        tryHostTransfer = 0;
        ici.usage = VK_IMAGE_USAGE_FRAGMENT_SHADING_RATE_ATTACHMENT_BIT_KHR | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
        if (vk->CreateImage(vk->dev, &ici, NULL, &im->img) != VK_SUCCESS) goto fail;
    }
    im->hostTransfer = tryHostTransfer ? 1u : 0u;
    VkMemoryRequirements mr;
    vk->GetImageMemoryRequirements(vk->dev, im->img, &mr);
    im->allocationBytes = mr.size;
    if (!prepare_image_storage(vk, im, mr, NULL, 0)) {
        if (tryHostTransfer) {
            vk->DestroyImage(vk->dev, im->img, NULL);
            im->img = VK_NULL_HANDLE;
            im->hostTransfer = 0;
            tryHostTransfer = 0;
            ici.usage = VK_IMAGE_USAGE_FRAGMENT_SHADING_RATE_ATTACHMENT_BIT_KHR | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
            if (vk->CreateImage(vk->dev, &ici, NULL, &im->img) != VK_SUCCESS) goto fail;
            vk->GetImageMemoryRequirements(vk->dev, im->img, &mr);
            im->allocationBytes = mr.size;
            if (!prepare_image_storage(vk, im, mr, NULL, 0)) goto fail;
        } else {
            goto fail;
        }
    }
    if (im->hostTransfer) {
        VkHostImageLayoutTransitionInfo tr = {
            .sType = VK_STRUCTURE_TYPE_HOST_IMAGE_LAYOUT_TRANSITION_INFO,
            .image = im->img,
            .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED,
            .newLayout = VK_IMAGE_LAYOUT_FRAGMENT_SHADING_RATE_ATTACHMENT_OPTIMAL_KHR,
            .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, layers},
        };
        VkMemoryToImageCopy reg = {
            .sType = VK_STRUCTURE_TYPE_MEMORY_TO_IMAGE_COPY,
            .pHostPointer = rates,
            .memoryRowLength = 0,
            .memoryImageHeight = 0,
            .imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, layers},
            .imageOffset = {0, 0, 0},
            .imageExtent = {tile_w, tile_h, 1u},
        };
        VkCopyMemoryToImageInfo ci = {
            .sType = VK_STRUCTURE_TYPE_COPY_MEMORY_TO_IMAGE_INFO,
            .dstImage = im->img,
            .dstImageLayout = VK_IMAGE_LAYOUT_FRAGMENT_SHADING_RATE_ATTACHMENT_OPTIMAL_KHR,
            .regionCount = 1u,
            .pRegions = &reg,
        };
        if (vk->TransitionImageLayout(vk->dev, 1u, &tr) == VK_SUCCESS &&
            vk->CopyMemoryToImage(vk->dev, &ci) == VK_SUCCESS) {
            im->layout = VK_IMAGE_LAYOUT_FRAGMENT_SHADING_RATE_ATTACHMENT_OPTIMAL_KHR;
            im->initialized = 1;
            im->dirty = 0;
            return im;
        }
        im->hostTransfer = 0;
    }
    rn_vk_buffer *stage = rn_vk_buffer_create(vk, totalBytes);
    if (!stage) goto fail;
    memcpy(rn_vk_buffer_contents(stage), rates, totalBytes);
    atomic_store_explicit(&im->stage, stage, memory_order_release);
    im->allocationBytes += buffer_capacity(stage);
    im->dirty = 1;
    im->initialized = 0;
    return im;
fail:
    image_destroy(vk, im);
    return NULL;
}
