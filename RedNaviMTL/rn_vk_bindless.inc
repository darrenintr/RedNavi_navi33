// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026 Helemen7 and RedNavi contributors
//
// Device-global Set 2 bindless descriptor heap, handle/sampler/function-table
// directories, resident BDA root table, and push-field packing for Metal
// Argument Buffers Tier 2 and graphics/compute runtime push constants.

#define RN_HEAP_BINDING_COUNT     71u
#define RN_HEAP_TEX_ID_BASE       0x00010000ull
#define RN_HEAP_SMP_ID_BASE       0x00020000ull
#define RN_HEAP_FT_ID_BASE        0x00030000ull
#define RN_HEAP_MAX_RESIDENT_BUFS 8192u
#define RN_HEAP_RESIDENT_RING     16u
#define RN_HEAP_HEADER_RING       2048u
#define RN_HEAP_HEADER_STRIDE     40u  /* 40 * 32 = 1280 bytes (256-byte aligned) */
#define RN_IDENTITY_ARG_RING_BYTES (4u * 1024u * 1024u)

typedef struct {
    rn_vk_sampler_desc desc;
    uint32_t arrayKind;
    uint32_t slot;
    VkSampler sampler;
} rn_heap_static_sampler;

typedef struct {
    uint32_t slot;
    uint64_t afterSerial;
} rn_heap_free_slot;

typedef struct {
    uint64_t id;
    uint32_t element;
    uint32_t flags;
} rn_heap_table_entry;

typedef struct {
    uint64_t host;
    uint64_t guest;
    uint64_t size;
    uint64_t bind_offset;
} rn_heap_root_entry;

typedef struct {
    VkImage img;
    VkDeviceMemory mem;
    VkImageView views[4];
    unsigned nviews;
} rn_heap_neutral_img;

struct rn_vk_bindless {
    pthread_mutex_t lock;
    int ready;
    int failed;
    int identityMode;
    rn_air_identity_constants idConsts;
    VkDescriptorSetLayout dsl;
    VkDescriptorSetLayout emptyDsl;
    VkDescriptorSetLayout secondPlaneDsl;
    VkDescriptorPool pool;
    VkDescriptorSet set;
    VkDescriptorSet secondPlaneSet;
    uint32_t imageCap;
    uint32_t samplerCap;
    uint32_t funcTableCap;
    uint32_t nextImageSlot;
    uint32_t nextSamplerSlot;
    uint32_t nextFuncTableSlot;
    rn_heap_free_slot *freeImageSlots;
    uint32_t freeImageCount, freeImageCap;
    rn_heap_free_slot *freeSamplerSlots;
    uint32_t freeSamplerCount, freeSamplerCap;
    rn_heap_free_slot *freeFuncTableSlots;
    uint32_t freeFuncTableCount, freeFuncTableCap;
    rn_heap_static_sampler *staticSamplers;
    uint32_t staticSamplerCount, staticSamplerCap;

    rn_vk_buffer *handleTableBuf;
    rn_vk_buffer *samplerTableBuf;
    rn_vk_buffer *funcTableDirBuf;
    rn_vk_buffer *rootTableBuf;
    rn_vk_buffer *argTableBuf;
    uint32_t argTableCursor;
    rn_vk_buffer *sinkBuf;
    rn_vk_buffer *execStatusBuf;
    rn_vk_buffer *neutralBuf;
    VkBufferView neutralTexelViews[3];
    VkSampler neutralSamplers[2];
    rn_heap_neutral_img neutralImgs[14];
    unsigned neutralImgCount;
    int neutralNeedsTransition;

    /* Tracked live addressable buffers for the sorted resident set. */
    rn_vk_buffer **resBufs;
    rn_heap_root_entry *resScratch;
    uint32_t resCount, resCap, resCoalescedCount;
    uint32_t resSnapIdx, resSnapCursor;
    int resDirty;
    uint32_t headerCursor;

    /* Live registered bindless images (for automatic staging flush before usesHeap commands). */
    rn_vk_image **dirtyImgs;
    uint32_t dirtyImgCount, dirtyImgCap;
};

static int rn_heap_fmt_numeric_type(VkFormat fmt) {
    switch (fmt) {
    case VK_FORMAT_R8_UINT:
    case VK_FORMAT_R8G8_UINT:
    case VK_FORMAT_R8G8B8A8_UINT:
    case VK_FORMAT_R16_UINT:
    case VK_FORMAT_R16G16_UINT:
    case VK_FORMAT_R16G16B16A16_UINT:
    case VK_FORMAT_R32_UINT:
    case VK_FORMAT_R32G32_UINT:
    case VK_FORMAT_R32G32B32A32_UINT:
    case VK_FORMAT_A2B10G10R10_UINT_PACK32:
    case VK_FORMAT_S8_UINT:
        return 1; /* Uint */
    case VK_FORMAT_R8_SINT:
    case VK_FORMAT_R8G8_SINT:
    case VK_FORMAT_R8G8B8A8_SINT:
    case VK_FORMAT_R16_SINT:
    case VK_FORMAT_R16G16_SINT:
    case VK_FORMAT_R16G16B16A16_SINT:
    case VK_FORMAT_R32_SINT:
    case VK_FORMAT_R32G32_SINT:
    case VK_FORMAT_R32G32B32A32_SINT:
        return 2; /* Sint */
    default:
        return 0; /* Float / normalized / depth */
    }
}

static int rn_heap_shape_index(VkImageViewType vt, VkSampleCountFlagBits samples) {
    const int ms = samples > VK_SAMPLE_COUNT_1_BIT;
    switch (vt) {
    case VK_IMAGE_VIEW_TYPE_1D: return 0;
    case VK_IMAGE_VIEW_TYPE_1D_ARRAY: return 1;
    case VK_IMAGE_VIEW_TYPE_2D: return ms ? 4 : 2;
    case VK_IMAGE_VIEW_TYPE_2D_ARRAY: return ms ? 5 : 3;
    case VK_IMAGE_VIEW_TYPE_3D: return 6;
    case VK_IMAGE_VIEW_TYPE_CUBE: return 7;
    case VK_IMAGE_VIEW_TYPE_CUBE_ARRAY: return 8;
    default: return 2;
    }
}

static int rn_heap_depth_shape_index(VkImageViewType vt, VkSampleCountFlagBits samples) {
    const int ms = samples > VK_SAMPLE_COUNT_1_BIT;
    switch (vt) {
    case VK_IMAGE_VIEW_TYPE_2D: return ms ? 2 : 0;
    case VK_IMAGE_VIEW_TYPE_2D_ARRAY: return ms ? 3 : 1;
    case VK_IMAGE_VIEW_TYPE_CUBE: return 4;
    case VK_IMAGE_VIEW_TYPE_CUBE_ARRAY: return 5;
    default: return -1;
    }
}

static rn_vk_buffer *rn_heap_alloc_table_buf(rn_vk *vk, size_t bytes, int needBda) {
    rn_vk_buffer *b = calloc(1, sizeof(*b));
    if (!b) return NULL;
    b->size = bytes;
    b->noCache = 1;
    b->noRootTrack = 1;
    VkBufferCreateInfo info = buffer_info(bytes);
    info.usage |= VK_BUFFER_USAGE_UNIFORM_TEXEL_BUFFER_BIT | VK_BUFFER_USAGE_STORAGE_TEXEL_BUFFER_BIT;
    if (needBda && vk->bufferDeviceAddress)
        info.usage |= VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT;
    if (vk->CreateBuffer(vk->dev, &info, NULL, &b->buf) != VK_SUCCESS) goto fail;
    VkMemoryRequirements req;
    vk->GetBufferMemoryRequirements(vk->dev, b->buf, &req);
    const int type = host_memory_type(vk, req.memoryTypeBits);
    if (type < 0) goto fail;
    const VkMemoryAllocateFlagsInfo flags = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO,
        .flags = (needBda && vk->bufferDeviceAddress) ? VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT : 0,
    };
    const VkMemoryAllocateInfo ai = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
        .pNext = (needBda && vk->bufferDeviceAddress) ? &flags : NULL,
        .allocationSize = req.size,
        .memoryTypeIndex = (uint32_t)type,
    };
    if (allocate_memory(vk, "bindless_table", &ai, &b->mem) != VK_SUCCESS) goto fail;
    if (vk->BindBufferMemory(vk->dev, b->buf, b->mem, 0) != VK_SUCCESS) goto fail;
    if (needBda && vk->bufferDeviceAddress && !set_buffer_address(vk, b)) goto fail;
    if (map_memory(vk, "bindless_table", b->mem, req.size, &b->map) != VK_SUCCESS) goto fail;
    memset(b->map, 0, bytes);
    return b;
fail:
    rn_vk_buffer_destroy(vk, b);
    return NULL;
}

static int rn_heap_make_neutral_image(rn_vk *vk, rn_heap_neutral_img *out, VkImageType imgType,
                                      VkFormat fmt, uint32_t layers, VkSampleCountFlagBits samples,
                                      VkImageCreateFlags flags, VkImageUsageFlags usage,
                                      VkImageAspectFlags aspect, const VkImageViewType *vtypes,
                                      const uint32_t *vlayers, unsigned nv) {
    memset(out, 0, sizeof(*out));
    const VkImageCreateInfo ici = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
        .flags = flags,
        .imageType = imgType,
        .format = fmt,
        .extent = {1, 1, 1},
        .mipLevels = 1,
        .arrayLayers = layers,
        .samples = samples,
        .tiling = VK_IMAGE_TILING_OPTIMAL,
        .usage = usage,
        .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
        .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
    };
    if (vk->CreateImage(vk->dev, &ici, NULL, &out->img) != VK_SUCCESS) return 0;
    VkMemoryRequirements req;
    vk->GetImageMemoryRequirements(vk->dev, out->img, &req);
    int type = device_local_memory_type(vk, req.memoryTypeBits);
    if (type < 0) type = host_memory_type(vk, req.memoryTypeBits);
    if (type < 0) return 0;
    const VkMemoryAllocateInfo ai = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
        .allocationSize = req.size,
        .memoryTypeIndex = (uint32_t)type,
    };
    if (allocate_memory(vk, "bindless_neutral_img", &ai, &out->mem) != VK_SUCCESS) return 0;
    if (vk->BindImageMemory(vk->dev, out->img, out->mem, 0) != VK_SUCCESS) return 0;
    for (unsigned i = 0; i < nv && i < 4; i++) {
        const VkImageViewCreateInfo vi = {
            .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
            .image = out->img,
            .viewType = vtypes[i],
            .format = fmt,
            .subresourceRange = {aspect, 0, 1, 0, vlayers[i]},
        };
        if (vk->CreateImageView(vk->dev, &vi, NULL, &out->views[i]) != VK_SUCCESS) return 0;
        out->nviews = i + 1;
    }
    return 1;
}

static void rn_vk_bindless_destroy(rn_vk *vk) {
    rn_vk_bindless *bh = vk ? vk->bindless : NULL;
    if (!bh) return;
    vk->bindless = NULL;
    if (bh->pool) vk->DestroyDescriptorPool(vk->dev, bh->pool, NULL);
    if (bh->secondPlaneDsl) vk->DestroyDescriptorSetLayout(vk->dev, bh->secondPlaneDsl, NULL);
    if (bh->dsl) vk->DestroyDescriptorSetLayout(vk->dev, bh->dsl, NULL);
    if (bh->emptyDsl) vk->DestroyDescriptorSetLayout(vk->dev, bh->emptyDsl, NULL);
    for (uint32_t i = 0; i < bh->staticSamplerCount; i++)
        if (bh->staticSamplers[i].sampler) vk->DestroySampler(vk->dev, bh->staticSamplers[i].sampler, NULL);
    free(bh->staticSamplers);
    for (unsigned i = 0; i < 2; i++)
        if (bh->neutralSamplers[i]) vk->DestroySampler(vk->dev, bh->neutralSamplers[i], NULL);
    for (unsigned i = 0; i < 3; i++)
        if (bh->neutralTexelViews[i]) vk->DestroyBufferView(vk->dev, bh->neutralTexelViews[i], NULL);
    for (unsigned i = 0; i < bh->neutralImgCount; i++) {
        for (unsigned j = 0; j < bh->neutralImgs[i].nviews; j++)
            if (bh->neutralImgs[i].views[j]) vk->DestroyImageView(vk->dev, bh->neutralImgs[i].views[j], NULL);
        if (bh->neutralImgs[i].img) vk->DestroyImage(vk->dev, bh->neutralImgs[i].img, NULL);
        if (bh->neutralImgs[i].mem) vk->FreeMemory(vk->dev, bh->neutralImgs[i].mem, NULL);
    }
    if (bh->neutralBuf) rn_vk_buffer_destroy(vk, bh->neutralBuf);
    if (bh->handleTableBuf) rn_vk_buffer_destroy(vk, bh->handleTableBuf);
    if (bh->samplerTableBuf) rn_vk_buffer_destroy(vk, bh->samplerTableBuf);
    if (bh->funcTableDirBuf) rn_vk_buffer_destroy(vk, bh->funcTableDirBuf);
    if (bh->rootTableBuf) rn_vk_buffer_destroy(vk, bh->rootTableBuf);
    if (bh->argTableBuf) rn_vk_buffer_destroy(vk, bh->argTableBuf);
    if (bh->sinkBuf) rn_vk_buffer_destroy(vk, bh->sinkBuf);
    if (bh->execStatusBuf) rn_vk_buffer_destroy(vk, bh->execStatusBuf);
    free(bh->freeImageSlots);
    free(bh->freeSamplerSlots);
    free(bh->freeFuncTableSlots);
    free(bh->resBufs);
    free(bh->resScratch);
    free(bh->dirtyImgs);
    pthread_mutex_destroy(&bh->lock);
    free(bh);
}

static void rn_heap_retire_watermarks(rn_vk *vk, uint64_t *outTarget, uint64_t *outCompleted, int *outIdle) {
    uint64_t target = 0, completed = 0;
    int idle = 1;
    if (vk && vk->retireInit) {
        pthread_mutex_lock(&vk->retireLock);
        completed = vk->retireCompleted;
        const int inFlight = vk->retireSubmitted > vk->retireCompleted;
        const int anyActive = vk->submitHolders > 0 || vk->recordHolders > 0;
        idle = !inFlight && !anyActive;
        target = anyActive ? (vk->retireSubmitted + 1u) : vk->retireSubmitted;
        pthread_mutex_unlock(&vk->retireLock);
    }
    if (outTarget) *outTarget = target;
    if (outCompleted) *outCompleted = completed;
    if (outIdle) *outIdle = idle;
}

static uint32_t rn_heap_pop_free_slot(rn_heap_free_slot *slots, uint32_t *count, uint64_t completed, int idle) {
    if (!slots || !count || !*count) return 0;
    for (uint32_t i = 0; i < *count; i++) {
        if (idle || slots[i].afterSerial <= completed) {
            const uint32_t slot = slots[i].slot;
            slots[i] = slots[--(*count)];
            return slot;
        }
    }
    return 0;
}

static rn_vk_bindless *rn_vk_bindless_alloc(rn_vk *vk) {
    if (!vk) return NULL;
    rn_vk_bindless *existing = __atomic_load_n(&vk->bindless, __ATOMIC_ACQUIRE);
    if (existing) return existing;
    rn_vk_bindless *bh = calloc(1, sizeof(*bh));
    if (!bh) return NULL;
    pthread_mutex_init(&bh->lock, NULL);
    rn_vk_bindless *expected = NULL;
    if (!__atomic_compare_exchange_n(&vk->bindless, &expected, bh, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
        pthread_mutex_destroy(&bh->lock);
        free(bh);
        return expected;
    }
    return bh;
}

static int rn_vk_heap_ensure_identity_locked(rn_vk *vk, rn_vk_bindless *bh) {
    rn_air_identity_constants ic = vk->identityConsts;
    if (!ic.identity_binding_count) {
        ic = (rn_air_identity_constants){
            .identity_set = 1u,
            .second_plane_set = 2u,
            .input_attachment_set = 3u,
            .identity_binding_count = 7u,
            .identity_textures = 65536u,
            .identity_samplers = 4000u,
            .seq_cst_fence_word = 256u,
        };
    }
    bh->identityMode = 1;
    bh->idConsts = ic;

    uint32_t imgCap = ic.identity_textures ? ic.identity_textures : 65536u;
    if (vk->maxUabSampledImages && vk->maxUabSampledImages < imgCap)
        imgCap = vk->maxUabSampledImages;
    if (vk->maxUabStorageImages && vk->maxUabStorageImages < imgCap)
        imgCap = vk->maxUabStorageImages;
    if (imgCap < 16u) { bh->failed = 1; return 0; }

    uint32_t smpCap = ic.identity_samplers ? ic.identity_samplers : 4000u;
    if (vk->maxUabSamplers && vk->maxUabSamplers < smpCap)
        smpCap = vk->maxUabSamplers;
    if (smpCap < 16u) { bh->failed = 1; return 0; }

    bh->imageCap = imgCap;
    bh->samplerCap = smpCap;
    bh->funcTableCap = 0;
    bh->nextImageSlot = 1;
    bh->nextSamplerSlot = 1;
    bh->nextFuncTableSlot = 1;

    const VkDescriptorBindingFlags commonFlags =
        VK_DESCRIPTOR_BINDING_PARTIALLY_BOUND_BIT |
        VK_DESCRIPTOR_BINDING_UPDATE_AFTER_BIND_BIT |
        (vk->updateUnusedWhilePending ? VK_DESCRIPTOR_BINDING_UPDATE_UNUSED_WHILE_PENDING_BIT : 0u);
    static const VkDescriptorType idTypes[7] = {
        VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE,
        VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,
        VK_DESCRIPTOR_TYPE_SAMPLER,
        VK_DESCRIPTOR_TYPE_SAMPLER,
        VK_DESCRIPTOR_TYPE_SAMPLER,
        VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER,
        VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER,
    };
    VkDescriptorSetLayoutBinding bindings[7];
    VkDescriptorBindingFlags bflags[7];
    for (uint32_t i = 0; i < 7u; i++) {
        const uint32_t cnt = (i >= 2u && i <= 4u) ? smpCap : imgCap;
        bindings[i] = (VkDescriptorSetLayoutBinding){
            .binding = i,
            .descriptorType = idTypes[i],
            .descriptorCount = cnt,
            .stageFlags = VK_SHADER_STAGE_ALL,
        };
        bflags[i] = commonFlags;
    }
    const VkDescriptorSetLayoutBindingFlagsCreateInfo bfci = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_BINDING_FLAGS_CREATE_INFO,
        .bindingCount = 7u,
        .pBindingFlags = bflags,
    };
    const VkDescriptorSetLayoutCreateInfo dslci = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
        .pNext = &bfci,
        .flags = VK_DESCRIPTOR_SET_LAYOUT_CREATE_UPDATE_AFTER_BIND_POOL_BIT,
        .bindingCount = 7u,
        .pBindings = bindings,
    };
    if (vk->CreateDescriptorSetLayout(vk->dev, &dslci, NULL, &bh->dsl) != VK_SUCCESS) goto fail;

    const VkDescriptorSetLayoutBinding spBind = {
        .binding = 0,
        .descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE,
        .descriptorCount = imgCap,
        .stageFlags = VK_SHADER_STAGE_ALL,
    };
    const VkDescriptorSetLayoutBindingFlagsCreateInfo spBfci = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_BINDING_FLAGS_CREATE_INFO,
        .bindingCount = 1u,
        .pBindingFlags = &commonFlags,
    };
    const VkDescriptorSetLayoutCreateInfo spDslci = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
        .pNext = &spBfci,
        .flags = VK_DESCRIPTOR_SET_LAYOUT_CREATE_UPDATE_AFTER_BIND_POOL_BIT,
        .bindingCount = 1u,
        .pBindings = &spBind,
    };
    if (vk->CreateDescriptorSetLayout(vk->dev, &spDslci, NULL, &bh->secondPlaneDsl) != VK_SUCCESS) goto fail;

    const VkDescriptorSetLayoutCreateInfo edsl = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
    };
    if (vk->CreateDescriptorSetLayout(vk->dev, &edsl, NULL, &bh->emptyDsl) != VK_SUCCESS) goto fail;

    const VkDescriptorPoolSize poolSizes[5] = {
        {VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 2u * imgCap},
        {VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, imgCap},
        {VK_DESCRIPTOR_TYPE_SAMPLER, 3u * smpCap},
        {VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER, imgCap},
        {VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER, imgCap},
    };
    const VkDescriptorPoolCreateInfo dpci = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
        .flags = VK_DESCRIPTOR_POOL_CREATE_UPDATE_AFTER_BIND_BIT,
        .maxSets = 2u,
        .poolSizeCount = 5u,
        .pPoolSizes = poolSizes,
    };
    if (vk->CreateDescriptorPool(vk->dev, &dpci, NULL, &bh->pool) != VK_SUCCESS) goto fail;
    const VkDescriptorSetLayout allocLayouts[2] = {bh->dsl, bh->secondPlaneDsl};
    VkDescriptorSet allocSets[2] = {VK_NULL_HANDLE, VK_NULL_HANDLE};
    const VkDescriptorSetAllocateInfo dsai = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
        .descriptorPool = bh->pool,
        .descriptorSetCount = 2u,
        .pSetLayouts = allocLayouts,
    };
    if (vk->AllocateDescriptorSets(vk->dev, &dsai, allocSets) != VK_SUCCESS) goto fail;
    bh->set = allocSets[0];
    bh->secondPlaneSet = allocSets[1];

    /* ZeroAddress buffer (first 64 bytes always zero, +256 holds seq_cst fence word) +
     * parameter block ring buffer for ArgumentTableAddress push spills. */
    const size_t sinkBytes = ic.seq_cst_fence_word + 16u > 4096u ? (size_t)(ic.seq_cst_fence_word + 256u) : 4096u;
    bh->sinkBuf = rn_heap_alloc_table_buf(vk, sinkBytes, 1);
    bh->argTableBuf = rn_heap_alloc_table_buf(vk, RN_IDENTITY_ARG_RING_BYTES, 1);
    bh->neutralBuf = rn_heap_alloc_table_buf(vk, 64, 0);
    if (!bh->sinkBuf || !bh->argTableBuf || !bh->neutralBuf) goto fail;

    for (int cmp = 0; cmp < 2; cmp++) {
        const VkSamplerCreateInfo sci = {
            .sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO,
            .magFilter = VK_FILTER_NEAREST,
            .minFilter = VK_FILTER_NEAREST,
            .mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST,
            .addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
            .addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
            .addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
            .compareEnable = cmp ? VK_TRUE : VK_FALSE,
            .compareOp = VK_COMPARE_OP_NEVER,
            .maxLod = VK_LOD_CLAMP_NONE,
        };
        if (vk->CreateSampler(vk->dev, &sci, NULL, &bh->neutralSamplers[cmp]) != VK_SUCCESS) goto fail;
    }
    const VkBufferViewCreateInfo bvi = {
        .sType = VK_STRUCTURE_TYPE_BUFFER_VIEW_CREATE_INFO,
        .buffer = bh->neutralBuf->buf,
        .format = VK_FORMAT_R8G8B8A8_UNORM,
        .offset = 0,
        .range = 64,
    };
    if (vk->CreateBufferView(vk->dev, &bvi, NULL, &bh->neutralTexelViews[0]) != VK_SUCCESS)
        bh->neutralTexelViews[0] = VK_NULL_HANDLE;

    static const VkImageViewType vt2d = VK_IMAGE_VIEW_TYPE_2D;
    static const uint32_t vl2d = 1u;
    const VkImageUsageFlags csUsage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    VkWriteDescriptorSet writes[8];
    VkDescriptorImageInfo infos[8];
    unsigned nw = 0;
    // Identity shaders sample heap element 0 for a null handle, and one binding
    // holds every image shape. A 2D dummy is invalid for a 1D-array, 3D, or cube
    // sample of that element. A null descriptor is valid for every shape.
    const int nullNeutral = vk->nullDescriptor != 0;
    if (!nullNeutral)
        fprintf(stderr, "rednavi: identity heap element 0 uses a 2D dummy because nullDescriptor is unavailable\n");
    VkImageView neutralView = VK_NULL_HANDLE;
    if (!nullNeutral && rn_heap_make_neutral_image(vk, &bh->neutralImgs[0], VK_IMAGE_TYPE_2D,
            VK_FORMAT_R8G8B8A8_UNORM, 1, VK_SAMPLE_COUNT_1_BIT, 0, csUsage,
            VK_IMAGE_ASPECT_COLOR_BIT, &vt2d, &vl2d, 1)) {
        bh->neutralImgCount = 1u;
        neutralView = bh->neutralImgs[0].views[0];
    }
    if (nullNeutral || neutralView) {
        infos[nw] = (VkDescriptorImageInfo){.imageView = neutralView, .imageLayout = VK_IMAGE_LAYOUT_GENERAL};
        writes[nw] = (VkWriteDescriptorSet){.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = bh->set,
            .dstBinding = 0u, .dstArrayElement = 0, .descriptorCount = 1,
            .descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, .pImageInfo = &infos[nw]};
        nw++;
        infos[nw] = (VkDescriptorImageInfo){.imageView = neutralView, .imageLayout = VK_IMAGE_LAYOUT_GENERAL};
        writes[nw] = (VkWriteDescriptorSet){.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = bh->set,
            .dstBinding = 1u, .dstArrayElement = 0, .descriptorCount = 1,
            .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, .pImageInfo = &infos[nw]};
        nw++;
        infos[nw] = (VkDescriptorImageInfo){.imageView = neutralView, .imageLayout = VK_IMAGE_LAYOUT_GENERAL};
        writes[nw] = (VkWriteDescriptorSet){.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = bh->secondPlaneSet,
            .dstBinding = 0u, .dstArrayElement = 0, .descriptorCount = 1,
            .descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, .pImageInfo = &infos[nw]};
        nw++;
    }
    infos[nw] = (VkDescriptorImageInfo){.sampler = bh->neutralSamplers[0]};
    writes[nw] = (VkWriteDescriptorSet){.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = bh->set,
        .dstBinding = 2u, .dstArrayElement = 0, .descriptorCount = 1,
        .descriptorType = VK_DESCRIPTOR_TYPE_SAMPLER, .pImageInfo = &infos[nw]};
    nw++;
    infos[nw] = (VkDescriptorImageInfo){.sampler = bh->neutralSamplers[1]};
    writes[nw] = (VkWriteDescriptorSet){.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = bh->set,
        .dstBinding = 3u, .dstArrayElement = 0, .descriptorCount = 1,
        .descriptorType = VK_DESCRIPTOR_TYPE_SAMPLER, .pImageInfo = &infos[nw]};
    nw++;
    infos[nw] = (VkDescriptorImageInfo){.sampler = bh->neutralSamplers[0]};
    writes[nw] = (VkWriteDescriptorSet){.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = bh->set,
        .dstBinding = 4u, .dstArrayElement = 0, .descriptorCount = 1,
        .descriptorType = VK_DESCRIPTOR_TYPE_SAMPLER, .pImageInfo = &infos[nw]};
    nw++;
    if (bh->neutralTexelViews[0]) {
        writes[nw++] = (VkWriteDescriptorSet){.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = bh->set,
            .dstBinding = 5u, .dstArrayElement = 0, .descriptorCount = 1,
            .descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER, .pTexelBufferView = &bh->neutralTexelViews[0]};
        writes[nw++] = (VkWriteDescriptorSet){.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = bh->set,
            .dstBinding = 6u, .dstArrayElement = 0, .descriptorCount = 1,
            .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER, .pTexelBufferView = &bh->neutralTexelViews[0]};
    }
    if (nw) vk->UpdateDescriptorSets(vk->dev, nw, writes, 0, NULL);
    bh->neutralNeedsTransition = bh->neutralImgCount ? 1 : 0;
    bh->ready = 1;
    return 1;
fail:
    bh->failed = 1;
    return 0;
}

static int rn_vk_heap_ensure_locked(rn_vk *vk, rn_vk_bindless *bh) {
    if (bh->ready) return 1;
    if (bh->failed || vk->deviceFailed || !vk->descriptorIndexing) return 0;
    if (vk->identityDomainEnabled)
        return rn_vk_heap_ensure_identity_locked(vk, bh);

    uint32_t imgCap = 8192u;
    if (vk->maxUabSampledImages && vk->maxUabSampledImages / 36u < imgCap)
        imgCap = vk->maxUabSampledImages / 36u;
    if (vk->maxUabStorageImages && vk->maxUabStorageImages / 30u < imgCap)
        imgCap = vk->maxUabStorageImages / 30u;
    if (imgCap < 16u) { bh->failed = 1; return 0; }

    uint32_t smpCap = 2048u;
    if (vk->maxUabSamplers && vk->maxUabSamplers / 4u < smpCap)
        smpCap = vk->maxUabSamplers / 4u;
    if (smpCap < 16u) { bh->failed = 1; return 0; }

    uint32_t ftCap = 1024u;
    if (vk->maxUabStorageBuffers && vk->maxUabStorageBuffers < ftCap)
        ftCap = vk->maxUabStorageBuffers;
    if (ftCap < 16u) { bh->failed = 1; return 0; }

    bh->imageCap = imgCap;
    bh->samplerCap = smpCap;
    bh->funcTableCap = ftCap;
    bh->nextImageSlot = 1;
    bh->nextSamplerSlot = 1;
    bh->nextFuncTableSlot = 1;

    VkDescriptorSetLayoutBinding bindings[RN_HEAP_BINDING_COUNT];
    VkDescriptorBindingFlags bflags[RN_HEAP_BINDING_COUNT];
    const VkDescriptorBindingFlags commonFlags =
        VK_DESCRIPTOR_BINDING_PARTIALLY_BOUND_BIT |
        VK_DESCRIPTOR_BINDING_UPDATE_AFTER_BIND_BIT |
        (vk->updateUnusedWhilePending ? VK_DESCRIPTOR_BINDING_UPDATE_UNUSED_WHILE_PENDING_BIT : 0u);
    for (uint32_t i = 0; i < RN_HEAP_BINDING_COUNT; i++) {
        VkDescriptorType dt;
        uint32_t cnt = imgCap;
        if (i < 33u) dt = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
        else if (i < 60u) dt = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
        else if (i < 63u) dt = VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER;
        else if (i < 66u) dt = VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER;
        else if (i < 70u) { dt = VK_DESCRIPTOR_TYPE_SAMPLER; cnt = smpCap; }
        else { dt = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER; cnt = ftCap; }
        bindings[i] = (VkDescriptorSetLayoutBinding){
            .binding = i,
            .descriptorType = dt,
            .descriptorCount = cnt,
            .stageFlags = VK_SHADER_STAGE_ALL,
        };
        bflags[i] = commonFlags;
    }
    const VkDescriptorSetLayoutBindingFlagsCreateInfo bfci = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_BINDING_FLAGS_CREATE_INFO,
        .bindingCount = RN_HEAP_BINDING_COUNT,
        .pBindingFlags = bflags,
    };
    const VkDescriptorSetLayoutCreateInfo dslci = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
        .pNext = &bfci,
        .flags = VK_DESCRIPTOR_SET_LAYOUT_CREATE_UPDATE_AFTER_BIND_POOL_BIT,
        .bindingCount = RN_HEAP_BINDING_COUNT,
        .pBindings = bindings,
    };
    if (vk->CreateDescriptorSetLayout(vk->dev, &dslci, NULL, &bh->dsl) != VK_SUCCESS) goto fail;
    const VkDescriptorSetLayoutCreateInfo edsl = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
    };
    if (vk->CreateDescriptorSetLayout(vk->dev, &edsl, NULL, &bh->emptyDsl) != VK_SUCCESS) goto fail;

    const VkDescriptorPoolSize poolSizes[6] = {
        {VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 33u * imgCap},
        {VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 27u * imgCap},
        {VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER, 3u * imgCap},
        {VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER, 3u * imgCap},
        {VK_DESCRIPTOR_TYPE_SAMPLER, 4u * smpCap},
        {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, ftCap},
    };
    const VkDescriptorPoolCreateInfo dpci = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
        .flags = VK_DESCRIPTOR_POOL_CREATE_UPDATE_AFTER_BIND_BIT,
        .maxSets = 1,
        .poolSizeCount = 6,
        .pPoolSizes = poolSizes,
    };
    if (vk->CreateDescriptorPool(vk->dev, &dpci, NULL, &bh->pool) != VK_SUCCESS) goto fail;
    const VkDescriptorSetAllocateInfo dsai = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
        .descriptorPool = bh->pool,
        .descriptorSetCount = 1,
        .pSetLayouts = &bh->dsl,
    };
    if (vk->AllocateDescriptorSets(vk->dev, &dsai, &bh->set) != VK_SUCCESS) goto fail;

    /* Allocate and pre-populate permanently sorted table buffers. */
    bh->handleTableBuf = rn_heap_alloc_table_buf(vk, (size_t)imgCap * sizeof(rn_heap_table_entry), 0);
    bh->samplerTableBuf = rn_heap_alloc_table_buf(vk, (size_t)smpCap * sizeof(rn_heap_table_entry), 0);
    bh->funcTableDirBuf = rn_heap_alloc_table_buf(vk, (size_t)ftCap * sizeof(rn_heap_table_entry), 0);
    bh->rootTableBuf = rn_heap_alloc_table_buf(
        vk,
        (size_t)(RN_HEAP_RESIDENT_RING * RN_HEAP_MAX_RESIDENT_BUFS + RN_HEAP_HEADER_RING * RN_HEAP_HEADER_STRIDE) *
            sizeof(rn_heap_root_entry),
        1);
    bh->resScratch = calloc(RN_HEAP_MAX_RESIDENT_BUFS, sizeof(rn_heap_root_entry));
    bh->sinkBuf = rn_heap_alloc_table_buf(vk, 4096, 1);
    bh->execStatusBuf = rn_heap_alloc_table_buf(vk, 256, 1);
    bh->neutralBuf = rn_heap_alloc_table_buf(vk, 64, 0);
    if (!bh->handleTableBuf || !bh->samplerTableBuf || !bh->funcTableDirBuf ||
        !bh->rootTableBuf || !bh->resScratch || !bh->sinkBuf || !bh->execStatusBuf || !bh->neutralBuf)
        goto fail;

    rn_heap_table_entry *ht = (rn_heap_table_entry *)bh->handleTableBuf->map;
    ht[0] = (rn_heap_table_entry){0, 0, 0};
    for (uint32_t k = 1; k < imgCap; k++) ht[k] = (rn_heap_table_entry){RN_HEAP_TEX_ID_BASE + k, 0, 0};

    rn_heap_table_entry *st = (rn_heap_table_entry *)bh->samplerTableBuf->map;
    st[0] = (rn_heap_table_entry){0, 0, 0};
    for (uint32_t k = 1; k < smpCap; k++) st[k] = (rn_heap_table_entry){RN_HEAP_SMP_ID_BASE + k, 0, 0};

    rn_heap_table_entry *ft = (rn_heap_table_entry *)bh->funcTableDirBuf->map;
    ft[0] = (rn_heap_table_entry){0, 0, 0};
    for (uint32_t k = 1; k < ftCap; k++) ft[k] = (rn_heap_table_entry){RN_HEAP_FT_ID_BASE + k, 0, 0};

    /* Create neutral samplers (0: normal, 1: depth-compare). */
    for (int cmp = 0; cmp < 2; cmp++) {
        const VkSamplerCreateInfo sci = {
            .sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO,
            .magFilter = VK_FILTER_NEAREST,
            .minFilter = VK_FILTER_NEAREST,
            .mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST,
            .addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
            .addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
            .addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
            .compareEnable = cmp ? VK_TRUE : VK_FALSE,
            .compareOp = VK_COMPARE_OP_NEVER,
            .maxLod = VK_LOD_CLAMP_NONE,
        };
        if (vk->CreateSampler(vk->dev, &sci, NULL, &bh->neutralSamplers[cmp]) != VK_SUCCESS) goto fail;
    }

    /* Create neutral texel buffer views. */
    static const VkFormat numFmts[3] = {
        VK_FORMAT_R8G8B8A8_UNORM, VK_FORMAT_R32G32B32A32_UINT, VK_FORMAT_R32G32B32A32_SINT
    };
    for (int t = 0; t < 3; t++) {
        const VkBufferViewCreateInfo bvi = {
            .sType = VK_STRUCTURE_TYPE_BUFFER_VIEW_CREATE_INFO,
            .buffer = bh->neutralBuf->buf,
            .format = numFmts[t],
            .offset = 0,
            .range = 64,
        };
        if (vk->CreateBufferView(vk->dev, &bvi, NULL, &bh->neutralTexelViews[t]) != VK_SUCCESS)
            bh->neutralTexelViews[t] = VK_NULL_HANDLE;
    }

    /* Create neutral 1x1 images and write element 0 of all 71 canonical Set 2 bindings. */
    VkWriteDescriptorSet writes[RN_HEAP_BINDING_COUNT];
    VkDescriptorImageInfo imgInfos[RN_HEAP_BINDING_COUNT];
    VkDescriptorBufferInfo bufInfo = {.buffer = bh->neutralBuf->buf, .offset = 0, .range = 64};
    unsigned nw = 0;

    static const VkImageViewType vt1d[2] = {VK_IMAGE_VIEW_TYPE_1D, VK_IMAGE_VIEW_TYPE_1D_ARRAY};
    static const uint32_t vl1d[2] = {1, 1};
    static const VkImageViewType vt2d[4] = {
        VK_IMAGE_VIEW_TYPE_2D, VK_IMAGE_VIEW_TYPE_2D_ARRAY, VK_IMAGE_VIEW_TYPE_CUBE, VK_IMAGE_VIEW_TYPE_CUBE_ARRAY
    };
    static const uint32_t vl2d[4] = {1, 1, 6, 6};
    static const VkImageViewType vt2dms[2] = {VK_IMAGE_VIEW_TYPE_2D, VK_IMAGE_VIEW_TYPE_2D_ARRAY};
    static const uint32_t vl2dms[2] = {1, 1};
    static const VkImageViewType vt3d[1] = {VK_IMAGE_VIEW_TYPE_3D};
    static const uint32_t vl3d[1] = {1};

    const VkImageUsageFlags csUsage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    for (int t = 0; t < 3; t++) {
        /* 1D + 1DArray (shapes 0, 1) */
        if (rn_heap_make_neutral_image(vk, &bh->neutralImgs[bh->neutralImgCount], VK_IMAGE_TYPE_1D,
                numFmts[t], 1, VK_SAMPLE_COUNT_1_BIT, 0, csUsage, VK_IMAGE_ASPECT_COLOR_BIT, vt1d, vl1d, 2)) {
            rn_heap_neutral_img *ni = &bh->neutralImgs[bh->neutralImgCount++];
            for (int k = 0; k < 2; k++) {
                imgInfos[nw] = (VkDescriptorImageInfo){.imageView = ni->views[k], .imageLayout = VK_IMAGE_LAYOUT_GENERAL};
                writes[nw] = (VkWriteDescriptorSet){.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = bh->set,
                    .dstBinding = (uint32_t)(k * 3 + t), .dstArrayElement = 0, .descriptorCount = 1,
                    .descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, .pImageInfo = &imgInfos[nw]};
                nw++;
                imgInfos[nw] = (VkDescriptorImageInfo){.imageView = ni->views[k], .imageLayout = VK_IMAGE_LAYOUT_GENERAL};
                writes[nw] = (VkWriteDescriptorSet){.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = bh->set,
                    .dstBinding = (uint32_t)(33 + k * 3 + t), .dstArrayElement = 0, .descriptorCount = 1,
                    .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, .pImageInfo = &imgInfos[nw]};
                nw++;
            }
        }
        /* 2D, 2DArray, Cube, CubeArray (shapes 2, 3, 7, 8) */
        const unsigned n2dViews = vk->cubeArray ? 4u : 3u;
        if (rn_heap_make_neutral_image(vk, &bh->neutralImgs[bh->neutralImgCount], VK_IMAGE_TYPE_2D,
                numFmts[t], 6, VK_SAMPLE_COUNT_1_BIT, VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT, csUsage,
                VK_IMAGE_ASPECT_COLOR_BIT, vt2d, vl2d, n2dViews)) {
            static const uint32_t shapes2d[4] = {2, 3, 7, 8};
            rn_heap_neutral_img *ni = &bh->neutralImgs[bh->neutralImgCount++];
            for (unsigned k = 0; k < n2dViews; k++) {
                imgInfos[nw] = (VkDescriptorImageInfo){.imageView = ni->views[k], .imageLayout = VK_IMAGE_LAYOUT_GENERAL};
                writes[nw] = (VkWriteDescriptorSet){.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = bh->set,
                    .dstBinding = shapes2d[k] * 3u + (uint32_t)t, .dstArrayElement = 0, .descriptorCount = 1,
                    .descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, .pImageInfo = &imgInfos[nw]};
                nw++;
                imgInfos[nw] = (VkDescriptorImageInfo){.imageView = ni->views[k], .imageLayout = VK_IMAGE_LAYOUT_GENERAL};
                writes[nw] = (VkWriteDescriptorSet){.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = bh->set,
                    .dstBinding = 33u + shapes2d[k] * 3u + (uint32_t)t, .dstArrayElement = 0, .descriptorCount = 1,
                    .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, .pImageInfo = &imgInfos[nw]};
                nw++;
            }
        }
        /* 2DMS + 2DMSArray (shapes 4, 5) */
        if ((vk->sampleCounts & VK_SAMPLE_COUNT_4_BIT) &&
            rn_heap_make_neutral_image(vk, &bh->neutralImgs[bh->neutralImgCount], VK_IMAGE_TYPE_2D,
                numFmts[t], 1, VK_SAMPLE_COUNT_4_BIT, 0, csUsage,
                VK_IMAGE_ASPECT_COLOR_BIT, vt2dms, vl2dms, 2)) {
            rn_heap_neutral_img *ni = &bh->neutralImgs[bh->neutralImgCount++];
            for (unsigned k = 0; k < 2; k++) {
                const uint32_t sh = 4u + k;
                imgInfos[nw] = (VkDescriptorImageInfo){.imageView = ni->views[k], .imageLayout = VK_IMAGE_LAYOUT_GENERAL};
                writes[nw] = (VkWriteDescriptorSet){.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = bh->set,
                    .dstBinding = sh * 3u + (uint32_t)t, .dstArrayElement = 0, .descriptorCount = 1,
                    .descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, .pImageInfo = &imgInfos[nw]};
                nw++;
                imgInfos[nw] = (VkDescriptorImageInfo){.imageView = ni->views[k], .imageLayout = VK_IMAGE_LAYOUT_GENERAL};
                writes[nw] = (VkWriteDescriptorSet){.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = bh->set,
                    .dstBinding = 33u + sh * 3u + (uint32_t)t, .dstArrayElement = 0, .descriptorCount = 1,
                    .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, .pImageInfo = &imgInfos[nw]};
                nw++;
            }
        }
        /* 3D (shape 6) */
        if (rn_heap_make_neutral_image(vk, &bh->neutralImgs[bh->neutralImgCount], VK_IMAGE_TYPE_3D,
                numFmts[t], 1, VK_SAMPLE_COUNT_1_BIT, 0, csUsage,
                VK_IMAGE_ASPECT_COLOR_BIT, vt3d, vl3d, 1)) {
            rn_heap_neutral_img *ni = &bh->neutralImgs[bh->neutralImgCount++];
            imgInfos[nw] = (VkDescriptorImageInfo){.imageView = ni->views[0], .imageLayout = VK_IMAGE_LAYOUT_GENERAL};
            writes[nw] = (VkWriteDescriptorSet){.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = bh->set,
                .dstBinding = 6u * 3u + (uint32_t)t, .dstArrayElement = 0, .descriptorCount = 1,
                .descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, .pImageInfo = &imgInfos[nw]};
            nw++;
            imgInfos[nw] = (VkDescriptorImageInfo){.imageView = ni->views[0], .imageLayout = VK_IMAGE_LAYOUT_GENERAL};
            writes[nw] = (VkWriteDescriptorSet){.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = bh->set,
                .dstBinding = 33u + 6u * 3u + (uint32_t)t, .dstArrayElement = 0, .descriptorCount = 1,
                .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, .pImageInfo = &imgInfos[nw]};
            nw++;
        }
    }
    /* Depth-compare neutral images (bindings 27..32). */
    const VkImageUsageFlags dUsage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    {
        const unsigned n2dDepth = vk->cubeArray ? 4u : 3u;
        if (rn_heap_make_neutral_image(vk, &bh->neutralImgs[bh->neutralImgCount], VK_IMAGE_TYPE_2D,
                VK_FORMAT_D32_SFLOAT, 6, VK_SAMPLE_COUNT_1_BIT, VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT,
                dUsage, VK_IMAGE_ASPECT_DEPTH_BIT, vt2d, vl2d, n2dDepth)) {
            static const uint32_t dBinds[4] = {27, 28, 31, 32};
            rn_heap_neutral_img *ni = &bh->neutralImgs[bh->neutralImgCount++];
            for (unsigned k = 0; k < n2dDepth; k++) {
                imgInfos[nw] = (VkDescriptorImageInfo){.imageView = ni->views[k], .imageLayout = VK_IMAGE_LAYOUT_GENERAL};
                writes[nw] = (VkWriteDescriptorSet){.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = bh->set,
                    .dstBinding = dBinds[k], .dstArrayElement = 0, .descriptorCount = 1,
                    .descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, .pImageInfo = &imgInfos[nw]};
                nw++;
            }
        }
        if ((vk->sampleCounts & VK_SAMPLE_COUNT_4_BIT) &&
            rn_heap_make_neutral_image(vk, &bh->neutralImgs[bh->neutralImgCount], VK_IMAGE_TYPE_2D,
                VK_FORMAT_D32_SFLOAT, 1, VK_SAMPLE_COUNT_4_BIT, 0, dUsage,
                VK_IMAGE_ASPECT_DEPTH_BIT, vt2dms, vl2dms, 2)) {
            rn_heap_neutral_img *ni = &bh->neutralImgs[bh->neutralImgCount++];
            for (unsigned k = 0; k < 2; k++) {
                imgInfos[nw] = (VkDescriptorImageInfo){.imageView = ni->views[k], .imageLayout = VK_IMAGE_LAYOUT_GENERAL};
                writes[nw] = (VkWriteDescriptorSet){.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = bh->set,
                    .dstBinding = 29u + k, .dstArrayElement = 0, .descriptorCount = 1,
                    .descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, .pImageInfo = &imgInfos[nw]};
                nw++;
            }
        }
    }
    /* Texel buffers (bindings 60..65). */
    for (int t = 0; t < 3; t++) {
        if (!bh->neutralTexelViews[t]) continue;
        writes[nw++] = (VkWriteDescriptorSet){.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = bh->set,
            .dstBinding = (uint32_t)(60 + t), .dstArrayElement = 0, .descriptorCount = 1,
            .descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER, .pTexelBufferView = &bh->neutralTexelViews[t]};
        writes[nw++] = (VkWriteDescriptorSet){.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = bh->set,
            .dstBinding = (uint32_t)(63 + t), .dstArrayElement = 0, .descriptorCount = 1,
            .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER, .pTexelBufferView = &bh->neutralTexelViews[t]};
    }
    /* Neutral samplers (bindings 66..69). */
    for (uint32_t i = 0; i < 4; i++) {
        imgInfos[nw] = (VkDescriptorImageInfo){.sampler = bh->neutralSamplers[(i >> 1) & 1u]};
        writes[nw] = (VkWriteDescriptorSet){.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = bh->set,
            .dstBinding = 66u + i, .dstArrayElement = 0, .descriptorCount = 1,
            .descriptorType = VK_DESCRIPTOR_TYPE_SAMPLER, .pImageInfo = &imgInfos[nw]};
        nw++;
    }
    /* Neutral function table storage buffer (binding 70). */
    writes[nw++] = (VkWriteDescriptorSet){.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = bh->set,
        .dstBinding = 70u, .dstArrayElement = 0, .descriptorCount = 1,
        .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .pBufferInfo = &bufInfo};

    vk->UpdateDescriptorSets(vk->dev, nw, writes, 0, NULL);
    bh->neutralNeedsTransition = 1;
    bh->ready = 1;
    return 1;
fail:
    bh->failed = 1;
    return 0;
}

static int rn_vk_heap_ensure(rn_vk *vk) {
    rn_vk_bindless *bh = rn_vk_bindless_alloc(vk);
    if (!bh) return 0;
    pthread_mutex_lock(&bh->lock);
    const int ok = rn_vk_heap_ensure_locked(vk, bh);
    pthread_mutex_unlock(&bh->lock);
    return ok;
}

static void rn_vk_heap_track_buffer(rn_vk *vk, rn_vk_buffer *b) {
    if (!vk || !b || !b->address || vk->identityDomainEnabled) return;
    rn_vk_bindless *bh = rn_vk_bindless_alloc(vk);
    if (!bh) return;
    pthread_mutex_lock(&bh->lock);
    if (bh->resCount == bh->resCap) {
        const uint32_t nextCap = bh->resCap ? bh->resCap * 2u : 256u;
        if (nextCap <= RN_HEAP_MAX_RESIDENT_BUFS) {
            rn_vk_buffer **grown = realloc(bh->resBufs, (size_t)nextCap * sizeof(*grown));
            if (grown) { bh->resBufs = grown; bh->resCap = nextCap; }
        }
    }
    if (bh->resCount < bh->resCap) {
        bh->resBufs[bh->resCount++] = b;
        bh->resDirty = 1;
    } else {
        static _Atomic unsigned resDropSaid = 0;
        const unsigned n = atomic_fetch_add_explicit(&resDropSaid, 1u, memory_order_relaxed);
        if (n < 4u || (n & (n - 1u)) == 0u)
            fprintf(stderr, "rednavi: bindless resident buffer table full (%u); dropped tracking #%u\n",
                    RN_HEAP_MAX_RESIDENT_BUFS, n + 1u);
    }
    pthread_mutex_unlock(&bh->lock);
}

static void rn_vk_heap_untrack_buffer(rn_vk *vk, rn_vk_buffer *b) {
    if (!vk || !b || !b->address || !vk->bindless || vk->bindless->identityMode) return;
    rn_vk_bindless *bh = vk->bindless;
    pthread_mutex_lock(&bh->lock);
    for (uint32_t i = 0; i < bh->resCount; i++) {
        if (bh->resBufs[i] == b) {
            bh->resBufs[i] = bh->resBufs[--bh->resCount];
            bh->resDirty = 1;
            break;
        }
    }
    pthread_mutex_unlock(&bh->lock);
}

static int rn_heap_root_cmp(const void *a, const void *b) {
    const rn_heap_root_entry *ea = (const rn_heap_root_entry *)a;
    const rn_heap_root_entry *eb = (const rn_heap_root_entry *)b;
    if (ea->guest < eb->guest) return -1;
    if (ea->guest > eb->guest) return 1;
    if (ea->size > eb->size) return -1;
    if (ea->size < eb->size) return 1;
    return 0;
}

/* Flush dirty sorted resident set if needed, allocate a 40-entry header slot for this
 * command, populate static buffer slots 0..31, and return the root table BDA and byte offset. */
static int rn_vk_heap_prepare_root_table(rn_vk *vk, rn_vk_buffer *const *slotBufs,
                                         const uint64_t *slotOffsets, unsigned nslots,
                                         uint64_t *outBda, uint64_t *outByteOffset) {
    if (outBda) *outBda = 0;
    if (outByteOffset) *outByteOffset = 0;
    if (!rn_vk_heap_ensure(vk)) return 0;
    rn_vk_bindless *bh = vk->bindless;
    if (bh->identityMode) return 1; /* Identity-domain uses direct BDA push fields; no root table qsort. */
    pthread_mutex_lock(&bh->lock);
    rn_heap_root_entry *table = (rn_heap_root_entry *)bh->rootTableBuf->map;
    if (bh->resDirty) {
        rn_heap_root_entry *scratch = bh->resScratch;
        uint32_t n = 0;
        for (uint32_t i = 0; i < bh->resCount && n < RN_HEAP_MAX_RESIDENT_BUFS; i++) {
            rn_vk_buffer *b = bh->resBufs[i];
            if (!b || !b->address || !b->size) continue;
            scratch[n++] = (rn_heap_root_entry){b->address, b->address, b->size, 0};
        }
        if (n > 1) qsort(scratch, n, sizeof(rn_heap_root_entry), rn_heap_root_cmp);
        /* Coalesce overlapping ranges by keeping outermost (m2v invariant). */
        uint32_t outN = 0;
        for (uint32_t i = 0; i < n; i++) {
            if (outN > 0) {
                rn_heap_root_entry *prev = &scratch[outN - 1];
                const uint64_t prevEnd = prev->guest + prev->size;
                const uint64_t curEnd = scratch[i].guest + scratch[i].size;
                if (scratch[i].guest <= prevEnd && curEnd <= prevEnd) continue;
            }
            scratch[outN++] = scratch[i];
        }
        /* Publish into a fresh resident snapshot ring slot so in-flight GPU work never sees unsorted data. */
        const uint32_t snapIdx = (bh->resSnapCursor++) % RN_HEAP_RESIDENT_RING;
        const uint64_t snapBase = (uint64_t)snapIdx * RN_HEAP_MAX_RESIDENT_BUFS;
        if (outN) memcpy(&table[snapBase], scratch, (size_t)outN * sizeof(rn_heap_root_entry));
        bh->resSnapIdx = snapIdx;
        bh->resCoalescedCount = outN;
        bh->resDirty = 0;
    }
    const uint64_t residentN = bh->resCoalescedCount;
    const uint64_t snapBase = (uint64_t)bh->resSnapIdx * RN_HEAP_MAX_RESIDENT_BUFS;
    const uint32_t ringSlot = (bh->headerCursor++) % RN_HEAP_HEADER_RING;
    const uint64_t H = (uint64_t)(RN_HEAP_RESIDENT_RING * RN_HEAP_MAX_RESIDENT_BUFS) +
        (uint64_t)ringSlot * RN_HEAP_HEADER_STRIDE;
    rn_heap_root_entry *hdr = &table[H];
    memset(hdr, 0, 34u * sizeof(rn_heap_root_entry));
    hdr[0] = (rn_heap_root_entry){0, 0, 0, 0};
    hdr[1] = (rn_heap_root_entry){
        .host = bh->sinkBuf->address,
        .guest = (uint64_t)(-(int64_t)(H - snapBase)),
        .size = residentN,
        .bind_offset = 0,
    };
    const unsigned lim = nslots < 32u ? nslots : 32u;
    for (unsigned s = 0; s < lim; s++) {
        if (slotBufs && slotBufs[s] && slotBufs[s]->address) {
            hdr[2u + s] = (rn_heap_root_entry){
                .host = slotBufs[s]->address,
                .guest = slotBufs[s]->address,
                .size = slotBufs[s]->size,
                .bind_offset = slotOffsets ? slotOffsets[s] : 0,
            };
        }
    }
    const uint64_t byteOff = H * sizeof(rn_heap_root_entry);
    if (outBda) *outBda = bh->rootTableBuf->address + byteOff;
    if (outByteOffset) *outByteOffset = byteOff;
    pthread_mutex_unlock(&bh->lock);
    return 1;
}

uint64_t rn_vk_heap_register_image(rn_vk *vk, rn_vk_image *img, uint32_t handle_flags) {
    if (!vk || !img) return 0;
    if (handle_flags) img->heapWord = handle_flags;
    if (!rn_vk_heap_ensure(vk)) return 0;
    rn_vk_bindless *bh = vk->bindless;
    if (img->heapSlot) {
        return bh->identityMode
            ? ((uint64_t)img->heapSlot | ((uint64_t)(handle_flags ? handle_flags : img->heapWord) << 32))
            : (RN_HEAP_TEX_ID_BASE + img->heapSlot);
    }

    /* Ensure view exists before taking heapLock. */
    if (!img->isBufferView) {
        rn_vk_image *root = img->base ? img->base : img;
        if (root->lazySurface && !root->view && !realize_surface(vk, root)) return 0;
    }

    uint64_t retireCompleted = 0;
    int retireIdle = 1;
    rn_heap_retire_watermarks(vk, NULL, &retireCompleted, &retireIdle);

    pthread_mutex_lock(&bh->lock);
    if (img->heapSlot) {
        const uint64_t id = bh->identityMode
            ? ((uint64_t)img->heapSlot | ((uint64_t)(handle_flags ? handle_flags : img->heapWord) << 32))
            : (RN_HEAP_TEX_ID_BASE + img->heapSlot);
        pthread_mutex_unlock(&bh->lock);
        return id;
    }
    // Do not publish an ID for an unwritten identity descriptor. A failed view
    // must leave the slot available so that a later draw can retry the import.
    VkImageView identityView = VK_NULL_HANDLE;
    if (bh->identityMode) {
        if (!img->isBufferView) identityView = image_sampled_view(vk, img);
        if (img->isBufferView ? (!img->bufView || !(img->uniformTexel || img->storage)) : !identityView) {
            pthread_mutex_unlock(&bh->lock);
            return 0;
        }
    }
    uint32_t slot = rn_heap_pop_free_slot(bh->freeImageSlots, &bh->freeImageCount, retireCompleted, retireIdle);
    if (!slot && bh->nextImageSlot < bh->imageCap) slot = bh->nextImageSlot++;
    if (!slot) {
        pthread_mutex_unlock(&bh->lock);
        static _Atomic unsigned warnedHeapFull;
        if (atomic_fetch_add_explicit(&warnedHeapFull, 1u, memory_order_relaxed) < 8u)
            fprintf(stderr, "rednavi: identity heap has no free image slot (cap %u)\n", bh->imageCap);
        return 0;
    }

    const int ti = rn_heap_fmt_numeric_type(img->fmt);
    VkWriteDescriptorSet writes[4];
    VkDescriptorImageInfo infos[4];
    VkBufferView bview = img->bufView;
    unsigned nw = 0;

    if (bh->identityMode) {
        if (img->isBufferView) {
            if (img->uniformTexel && bview) {
                writes[nw++] = (VkWriteDescriptorSet){
                    .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                    .dstSet = bh->set,
                    .dstBinding = 5u,
                    .dstArrayElement = slot,
                    .descriptorCount = 1,
                    .descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER,
                    .pTexelBufferView = &bview,
                };
            }
            if (img->storage && bview) {
                writes[nw++] = (VkWriteDescriptorSet){
                    .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                    .dstSet = bh->set,
                    .dstBinding = 6u,
                    .dstArrayElement = slot,
                    .descriptorCount = 1,
                    .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER,
                    .pTexelBufferView = &bview,
                };
            }
        } else {
            infos[nw] = (VkDescriptorImageInfo){.imageView = identityView, .imageLayout = VK_IMAGE_LAYOUT_GENERAL};
            writes[nw] = (VkWriteDescriptorSet){
                .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                .dstSet = bh->set,
                .dstBinding = 0u,
                .dstArrayElement = slot,
                .descriptorCount = 1,
                .descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE,
                .pImageInfo = &infos[nw],
            };
            nw++;
            if (img->storage && img->view && !(img->aspect & (VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT))) {
                VkImageView stView = img->view;
                if (img->viewType == VK_IMAGE_VIEW_TYPE_CUBE || img->viewType == VK_IMAGE_VIEW_TYPE_CUBE_ARRAY) {
                    if (!img->heapCubeStorageView) {
                        rn_vk_image *root = img->base ? img->base : img;
                        const VkImageViewCreateInfo cvi = {
                            .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
                            .image = root->img,
                            .viewType = VK_IMAGE_VIEW_TYPE_2D_ARRAY,
                            .format = img->fmt,
                            .subresourceRange = {img->aspect, img->level, img->levels ? img->levels : 1u, img->layer, img->layers ? img->layers : 6u},
                        };
                        vk->CreateImageView(vk->dev, &cvi, NULL, &img->heapCubeStorageView);
                    }
                    if (img->heapCubeStorageView) stView = img->heapCubeStorageView;
                }
                infos[nw] = (VkDescriptorImageInfo){.imageView = stView, .imageLayout = VK_IMAGE_LAYOUT_GENERAL};
                writes[nw] = (VkWriteDescriptorSet){
                    .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                    .dstSet = bh->set,
                    .dstBinding = 1u,
                    .dstArrayElement = slot,
                    .descriptorCount = 1,
                    .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,
                    .pImageInfo = &infos[nw],
                };
                nw++;
            }
        }
    } else if (img->isBufferView) {
        if (img->uniformTexel && bview) {
            writes[nw++] = (VkWriteDescriptorSet){
                .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                .dstSet = bh->set,
                .dstBinding = (uint32_t)(60 + ti),
                .dstArrayElement = slot,
                .descriptorCount = 1,
                .descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER,
                .pTexelBufferView = &bview,
            };
        }
        if (img->storage && bview) {
            writes[nw++] = (VkWriteDescriptorSet){
                .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                .dstSet = bh->set,
                .dstBinding = (uint32_t)(63 + ti),
                .dstArrayElement = slot,
                .descriptorCount = 1,
                .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER,
                .pTexelBufferView = &bview,
            };
        }
    } else {
        const int si = rn_heap_shape_index(img->viewType, img->samples);
        VkImageView sv = image_sampled_view(vk, img);
        if (sv) {
            infos[nw] = (VkDescriptorImageInfo){.imageView = sv, .imageLayout = VK_IMAGE_LAYOUT_GENERAL};
            writes[nw] = (VkWriteDescriptorSet){
                .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                .dstSet = bh->set,
                .dstBinding = (uint32_t)(si * 3 + ti),
                .dstArrayElement = slot,
                .descriptorCount = 1,
                .descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE,
                .pImageInfo = &infos[nw],
            };
            nw++;
            if (img->aspect & VK_IMAGE_ASPECT_DEPTH_BIT) {
                const int dsi = rn_heap_depth_shape_index(img->viewType, img->samples);
                if (dsi >= 0) {
                    infos[nw] = (VkDescriptorImageInfo){.imageView = sv, .imageLayout = VK_IMAGE_LAYOUT_GENERAL};
                    writes[nw] = (VkWriteDescriptorSet){
                        .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                        .dstSet = bh->set,
                        .dstBinding = (uint32_t)(27 + dsi),
                        .dstArrayElement = slot,
                        .descriptorCount = 1,
                        .descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE,
                        .pImageInfo = &infos[nw],
                    };
                    nw++;
                }
            }
        }
        if (img->storage && img->view && !(img->aspect & (VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT))) {
            infos[nw] = (VkDescriptorImageInfo){.imageView = img->view, .imageLayout = VK_IMAGE_LAYOUT_GENERAL};
            writes[nw] = (VkWriteDescriptorSet){
                .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                .dstSet = bh->set,
                .dstBinding = (uint32_t)(33 + si * 3 + ti),
                .dstArrayElement = slot,
                .descriptorCount = 1,
                .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,
                .pImageInfo = &infos[nw],
            };
            nw++;
        }
    }

    if (nw) vk->UpdateDescriptorSets(vk->dev, nw, writes, 0, NULL);
    if (!bh->identityMode && bh->handleTableBuf && bh->handleTableBuf->map) {
        rn_heap_table_entry *ht = (rn_heap_table_entry *)bh->handleTableBuf->map;
        ht[slot] = (rn_heap_table_entry){RN_HEAP_TEX_ID_BASE + slot, slot, handle_flags};
    }
    img->heapSlot = slot;

    /* Track newly registered image so its layout transitions to GENERAL before any heap use. */
    if (!img->isBufferView && !img->heapDirtyQueued) {
        if (bh->dirtyImgCount == bh->dirtyImgCap) {
            const uint32_t nc = bh->dirtyImgCap ? bh->dirtyImgCap * 2u : 64u;
            rn_vk_image **grown = realloc(bh->dirtyImgs, (size_t)nc * sizeof(*grown));
            if (grown) { bh->dirtyImgs = grown; bh->dirtyImgCap = nc; }
        }
        if (bh->dirtyImgCount < bh->dirtyImgCap) {
            bh->dirtyImgs[bh->dirtyImgCount++] = img;
            img->heapDirtyQueued = 1;
        }
    }

    const uint64_t retId = bh->identityMode
        ? ((uint64_t)slot | ((uint64_t)(handle_flags ? handle_flags : img->heapWord) << 32))
        : (RN_HEAP_TEX_ID_BASE + slot);
    if (img->base) img->base->heapUsed = 1;
    img->heapUsed = 1;
    pthread_mutex_unlock(&bh->lock);
    return retId;
}

void rn_vk_heap_image_mark_dirty(rn_vk *vk, rn_vk_image *img) {
    if (!vk || !img || !img->heapSlot || !vk->bindless || img->isBufferView) return;
    rn_vk_bindless *bh = vk->bindless;
    pthread_mutex_lock(&bh->lock);
    if (!img->heapDirtyQueued) {
        if (bh->dirtyImgCount == bh->dirtyImgCap) {
            const uint32_t nc = bh->dirtyImgCap ? bh->dirtyImgCap * 2u : 64u;
            rn_vk_image **grown = realloc(bh->dirtyImgs, (size_t)nc * sizeof(*grown));
            if (grown) { bh->dirtyImgs = grown; bh->dirtyImgCap = nc; }
        }
        if (bh->dirtyImgCount < bh->dirtyImgCap) {
            bh->dirtyImgs[bh->dirtyImgCount++] = img;
            img->heapDirtyQueued = 1;
        }
    }
    pthread_mutex_unlock(&bh->lock);
}

static void rn_heap_identity_null_image_slot(rn_vk *vk, rn_vk_bindless *bh, uint32_t slot) {
    if (!vk || !bh || !vk->UpdateDescriptorSets || !slot || slot >= bh->imageCap) return;
    // A freed slot must not keep the destroyed view. A null descriptor is valid
    // for every sampled shape. Without it, point the slot at the 2D dummy so a
    // later 2D sample of that ID cannot read a released image.
    VkImageView releasedView = VK_NULL_HANDLE;
    if (!vk->nullDescriptor) {
        if (!bh->neutralImgCount || !bh->neutralImgs[0].views[0]) return;
        releasedView = bh->neutralImgs[0].views[0];
    }
    VkDescriptorImageInfo infos[3] = {
        {.imageView = releasedView, .imageLayout = VK_IMAGE_LAYOUT_GENERAL},
        {.imageView = releasedView, .imageLayout = VK_IMAGE_LAYOUT_GENERAL},
        {.imageView = releasedView, .imageLayout = VK_IMAGE_LAYOUT_GENERAL},
    };
    VkWriteDescriptorSet writes[3] = {
        {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = bh->set, .dstBinding = 0u,
         .dstArrayElement = slot, .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, .pImageInfo = &infos[0]},
        {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = bh->set, .dstBinding = 1u,
         .dstArrayElement = slot, .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, .pImageInfo = &infos[1]},
        {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = bh->secondPlaneSet, .dstBinding = 0u,
         .dstArrayElement = slot, .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, .pImageInfo = &infos[2]},
    };
    const uint32_t n = bh->secondPlaneSet ? 3u : 2u;
    vk->UpdateDescriptorSets(vk->dev, n, writes, 0, NULL);
}

void rn_vk_heap_unregister_image(rn_vk *vk, rn_vk_image *img) {
    if (!vk || !img || !img->heapSlot || !vk->bindless) return;
    rn_vk_bindless *bh = vk->bindless;
    uint64_t retireTarget = 0;
    int retireIdle = 1;
    rn_heap_retire_watermarks(vk, &retireTarget, NULL, &retireIdle);
    pthread_mutex_lock(&bh->lock);
    const uint32_t slot = img->heapSlot;
    img->heapSlot = 0;
    if (bh->identityMode) rn_heap_identity_null_image_slot(vk, bh, slot);
    if (!bh->identityMode && retireIdle && bh->handleTableBuf && bh->handleTableBuf->map && slot < bh->imageCap) {
        rn_heap_table_entry *ht = (rn_heap_table_entry *)bh->handleTableBuf->map;
        ht[slot] = (rn_heap_table_entry){RN_HEAP_TEX_ID_BASE + slot, 0, 0};
    }
    if (img->heapDirtyQueued) {
        for (uint32_t i = 0; i < bh->dirtyImgCount; i++) {
            if (bh->dirtyImgs[i] == img) {
                bh->dirtyImgs[i] = bh->dirtyImgs[--bh->dirtyImgCount];
                break;
            }
        }
        img->heapDirtyQueued = 0;
    }
    if (bh->freeImageCount == bh->freeImageCap) {
        const uint32_t nc = bh->freeImageCap ? bh->freeImageCap * 2u : 64u;
        rn_heap_free_slot *grown = realloc(bh->freeImageSlots, (size_t)nc * sizeof(*grown));
        if (grown) { bh->freeImageSlots = grown; bh->freeImageCap = nc; }
    }
    if (bh->freeImageCount < bh->freeImageCap)
        bh->freeImageSlots[bh->freeImageCount++] = (rn_heap_free_slot){slot, retireIdle ? 0ull : retireTarget};
    pthread_mutex_unlock(&bh->lock);
}

uint64_t rn_vk_heap_register_sampler(rn_vk *vk, rn_vk_sampler *s, uint32_t sampler_word) {
    if (!vk || !s) return 0;
    if (sampler_word) s->heapWord = sampler_word;
    if (!rn_vk_heap_ensure(vk)) return 0;
    rn_vk_bindless *bh = vk->bindless;
    if (s->heapSlot) {
        return bh->identityMode
            ? ((uint64_t)s->heapSlot | ((uint64_t)(sampler_word ? sampler_word : s->heapWord) << 32))
            : (RN_HEAP_SMP_ID_BASE + s->heapSlot);
    }
    uint64_t retireCompleted = 0;
    int retireIdle = 1;
    rn_heap_retire_watermarks(vk, NULL, &retireCompleted, &retireIdle);
    pthread_mutex_lock(&bh->lock);
    if (s->heapSlot) {
        const uint64_t id = bh->identityMode
            ? ((uint64_t)s->heapSlot | ((uint64_t)(sampler_word ? sampler_word : s->heapWord) << 32))
            : (RN_HEAP_SMP_ID_BASE + s->heapSlot);
        pthread_mutex_unlock(&bh->lock);
        return id;
    }
    uint32_t slot = rn_heap_pop_free_slot(bh->freeSamplerSlots, &bh->freeSamplerCount, retireCompleted, retireIdle);
    if (!slot && bh->nextSamplerSlot < bh->samplerCap) slot = bh->nextSamplerSlot++;
    if (!slot) {
        pthread_mutex_unlock(&bh->lock);
        return 0;
    }
    /* Create compare-enabled and plain twins as needed for the sampler heap. */
    VkSampler plainSampler = s->s;
    if (bh->identityMode && s->key.compare_enable) {
        if (!s->sPlain) {
            rn_vk_sampler_desc pd = s->key;
            pd.compare_enable = 0;
            VkSamplerReductionModeCreateInfo red;
            VkSamplerCreateInfo si = sampler_info_ex(vk, &pd, &red, 0);
            vk->CreateSampler(vk->dev, &si, NULL, &s->sPlain);
        }
        if (s->sPlain) plainSampler = s->sPlain;
    }
    VkSampler cmpSampler = s->s;
    if (!s->key.compare_enable) {
        if (!s->sCmp) {
            rn_vk_sampler_desc cd = s->key;
            cd.compare_enable = 1;
            VkSamplerReductionModeCreateInfo red;
            VkSamplerCreateInfo si = sampler_info_ex(vk, &cd, &red, 0);
            vk->CreateSampler(vk->dev, &si, NULL, &s->sCmp);
        }
        if (s->sCmp) cmpSampler = s->sCmp;
    }
    if (bh->identityMode) {
        VkSampler intSampler = plainSampler;
        const int hasBorder = s->key.address[0] == 0 || s->key.address[0] == 4 ||
                              s->key.address[1] == 0 || s->key.address[1] == 4 ||
                              s->key.address[2] == 0 || s->key.address[2] == 4;
        if (s->key.min_filter != 0 || s->key.mag_filter != 0 || s->key.mip_filter == 2 ||
            s->key.max_anisotropy > 1.0f || s->key.compare_enable || hasBorder) {
            if (!s->sInt) {
                rn_vk_sampler_desc idesc = s->key;
                idesc.min_filter = 0;
                idesc.mag_filter = 0;
                idesc.mip_filter = s->key.mip_filter ? 1u : 0u;
                idesc.max_anisotropy = 0.0f;
                idesc.compare_enable = 0;
                VkSamplerReductionModeCreateInfo red;
                VkSamplerCreateInfo si = sampler_info_ex(vk, &idesc, &red, 1);
                vk->CreateSampler(vk->dev, &si, NULL, &s->sInt);
            }
            if (s->sInt) intSampler = s->sInt;
        }
        VkDescriptorImageInfo infos[3] = {
            {.sampler = plainSampler},
            {.sampler = cmpSampler},
            {.sampler = intSampler},
        };
        VkWriteDescriptorSet writes[3];
        for (uint32_t i = 0; i < 3u; i++) {
            writes[i] = (VkWriteDescriptorSet){
                .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                .dstSet = bh->set,
                .dstBinding = 2u + i,
                .dstArrayElement = slot,
                .descriptorCount = 1,
                .descriptorType = VK_DESCRIPTOR_TYPE_SAMPLER,
                .pImageInfo = &infos[i],
            };
        }
        vk->UpdateDescriptorSets(vk->dev, 3u, writes, 0, NULL);
    } else {
        VkDescriptorImageInfo infos[4] = {
            {.sampler = s->s},
            {.sampler = s->s},
            {.sampler = cmpSampler},
            {.sampler = cmpSampler},
        };
        VkWriteDescriptorSet writes[4];
        for (uint32_t i = 0; i < 4; i++) {
            writes[i] = (VkWriteDescriptorSet){
                .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                .dstSet = bh->set,
                .dstBinding = 66u + i,
                .dstArrayElement = slot,
                .descriptorCount = 1,
                .descriptorType = VK_DESCRIPTOR_TYPE_SAMPLER,
                .pImageInfo = &infos[i],
            };
        }
        vk->UpdateDescriptorSets(vk->dev, 4, writes, 0, NULL);
        if (bh->samplerTableBuf && bh->samplerTableBuf->map) {
            rn_heap_table_entry *st = (rn_heap_table_entry *)bh->samplerTableBuf->map;
            st[slot] = (rn_heap_table_entry){RN_HEAP_SMP_ID_BASE + slot, slot, sampler_word};
        }
    }
    s->heapSlot = slot;
    const uint64_t retId = bh->identityMode
        ? ((uint64_t)slot | ((uint64_t)(sampler_word ? sampler_word : s->heapWord) << 32))
        : (RN_HEAP_SMP_ID_BASE + slot);
    pthread_mutex_unlock(&bh->lock);
    return retId;
}

uint32_t rn_vk_heap_register_static_sampler(rn_vk *vk, const rn_vk_sampler_desc *sd, uint32_t array_kind) {
    if (!vk || !sd || array_kind > 2u || !rn_vk_heap_ensure(vk)) return 0;
    rn_vk_bindless *bh = vk->bindless;
    if (!bh->identityMode) return 0;
    rn_vk_sampler_desc key = *sd;
    if (array_kind == 1u) {
        key.compare_enable = 1;
        if (key.compare_op > 7u) key.compare_op = 0;
    } else if (array_kind == 2u) {
        key.min_filter = 0;
        key.mag_filter = 0;
        key.mip_filter = key.mip_filter ? 1u : 0u;
        key.max_anisotropy = 0.0f;
        key.compare_enable = 0;
    } else {
        key.compare_enable = 0;
    }
    pthread_mutex_lock(&bh->lock);
    for (uint32_t i = 0; i < bh->staticSamplerCount; i++) {
        if (bh->staticSamplers[i].arrayKind == array_kind &&
            memcmp(&bh->staticSamplers[i].desc, &key, sizeof(key)) == 0) {
            const uint32_t slot = bh->staticSamplers[i].slot;
            pthread_mutex_unlock(&bh->lock);
            return slot;
        }
    }
    uint32_t slot = 0;
    if (bh->nextSamplerSlot < bh->samplerCap) slot = bh->nextSamplerSlot++;
    if (!slot) {
        pthread_mutex_unlock(&bh->lock);
        return 0;
    }
    VkSamplerReductionModeCreateInfo red;
    VkSamplerCreateInfo si = sampler_info_ex(vk, &key, &red, array_kind == 2u ? 1 : 0);
    VkSampler smp = VK_NULL_HANDLE;
    if (vk->CreateSampler(vk->dev, &si, NULL, &smp) != VK_SUCCESS) {
        pthread_mutex_unlock(&bh->lock);
        return 0;
    }
    if (bh->staticSamplerCount == bh->staticSamplerCap) {
        const uint32_t nc = bh->staticSamplerCap ? bh->staticSamplerCap * 2u : 32u;
        rn_heap_static_sampler *grown = realloc(bh->staticSamplers, (size_t)nc * sizeof(*grown));
        if (grown) { bh->staticSamplers = grown; bh->staticSamplerCap = nc; }
    }
    if (bh->staticSamplerCount < bh->staticSamplerCap) {
        bh->staticSamplers[bh->staticSamplerCount++] = (rn_heap_static_sampler){
            .desc = key, .arrayKind = array_kind, .slot = slot, .sampler = smp,
        };
    }
    VkDescriptorImageInfo info = {.sampler = smp};
    VkWriteDescriptorSet w = {
        .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
        .dstSet = bh->set,
        .dstBinding = 2u + array_kind,
        .dstArrayElement = slot,
        .descriptorCount = 1,
        .descriptorType = VK_DESCRIPTOR_TYPE_SAMPLER,
        .pImageInfo = &info,
    };
    vk->UpdateDescriptorSets(vk->dev, 1u, &w, 0, NULL);
    pthread_mutex_unlock(&bh->lock);
    return slot;
}

void rn_vk_heap_unregister_sampler(rn_vk *vk, rn_vk_sampler *s) {
    if (!vk || !s || !s->heapSlot || !vk->bindless) return;
    rn_vk_bindless *bh = vk->bindless;
    uint64_t retireTarget = 0;
    int retireIdle = 1;
    rn_heap_retire_watermarks(vk, &retireTarget, NULL, &retireIdle);
    pthread_mutex_lock(&bh->lock);
    const uint32_t slot = s->heapSlot;
    s->heapSlot = 0;
    if (!bh->identityMode && retireIdle && bh->samplerTableBuf && bh->samplerTableBuf->map && slot < bh->samplerCap) {
        rn_heap_table_entry *st = (rn_heap_table_entry *)bh->samplerTableBuf->map;
        st[slot] = (rn_heap_table_entry){RN_HEAP_SMP_ID_BASE + slot, 0, 0};
    }
    if (bh->freeSamplerCount == bh->freeSamplerCap) {
        const uint32_t nc = bh->freeSamplerCap ? bh->freeSamplerCap * 2u : 64u;
        rn_heap_free_slot *grown = realloc(bh->freeSamplerSlots, (size_t)nc * sizeof(*grown));
        if (grown) { bh->freeSamplerSlots = grown; bh->freeSamplerCap = nc; }
    }
    if (bh->freeSamplerCount < bh->freeSamplerCap)
        bh->freeSamplerSlots[bh->freeSamplerCount++] = (rn_heap_free_slot){slot, retireIdle ? 0ull : retireTarget};
    pthread_mutex_unlock(&bh->lock);
}

uint64_t rn_vk_heap_register_func_table(rn_vk *vk, rn_vk_buffer *buf) {
    if (!vk || !buf || !rn_vk_heap_ensure(vk)) return 0;
    rn_vk_bindless *bh = vk->bindless;
    if (bh->identityMode) return 0;
    uint64_t retireCompleted = 0;
    int retireIdle = 1;
    rn_heap_retire_watermarks(vk, NULL, &retireCompleted, &retireIdle);
    pthread_mutex_lock(&bh->lock);
    uint32_t slot = rn_heap_pop_free_slot(bh->freeFuncTableSlots, &bh->freeFuncTableCount, retireCompleted, retireIdle);
    if (!slot && bh->nextFuncTableSlot < bh->funcTableCap) slot = bh->nextFuncTableSlot++;
    if (!slot) {
        pthread_mutex_unlock(&bh->lock);
        return 0;
    }
    VkDescriptorBufferInfo bi = {.buffer = buf->buf, .offset = 0, .range = buf->size};
    VkWriteDescriptorSet w = {
        .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
        .dstSet = bh->set,
        .dstBinding = 70u,
        .dstArrayElement = slot,
        .descriptorCount = 1,
        .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
        .pBufferInfo = &bi,
    };
    vk->UpdateDescriptorSets(vk->dev, 1, &w, 0, NULL);
    rn_heap_table_entry *ft = (rn_heap_table_entry *)bh->funcTableDirBuf->map;
    ft[slot] = (rn_heap_table_entry){RN_HEAP_FT_ID_BASE + slot, slot, 0};
    pthread_mutex_unlock(&bh->lock);
    return RN_HEAP_FT_ID_BASE + slot;
}

void rn_vk_heap_unregister_func_table(rn_vk *vk, uint64_t resource_id) {
    if (!vk || !vk->bindless || resource_id <= RN_HEAP_FT_ID_BASE) return;
    rn_vk_bindless *bh = vk->bindless;
    const uint64_t diff = resource_id - RN_HEAP_FT_ID_BASE;
    uint64_t retireTarget = 0;
    int retireIdle = 1;
    rn_heap_retire_watermarks(vk, &retireTarget, NULL, &retireIdle);
    pthread_mutex_lock(&bh->lock);
    if (diff < bh->funcTableCap) {
        const uint32_t slot = (uint32_t)diff;
        if (retireIdle && bh->funcTableDirBuf && bh->funcTableDirBuf->map) {
            rn_heap_table_entry *ft = (rn_heap_table_entry *)bh->funcTableDirBuf->map;
            ft[slot] = (rn_heap_table_entry){RN_HEAP_FT_ID_BASE + slot, 0, 0};
        }
        if (bh->freeFuncTableCount == bh->freeFuncTableCap) {
            const uint32_t nc = bh->freeFuncTableCap ? bh->freeFuncTableCap * 2u : 64u;
            rn_heap_free_slot *grown = realloc(bh->freeFuncTableSlots, (size_t)nc * sizeof(*grown));
            if (grown) { bh->freeFuncTableSlots = grown; bh->freeFuncTableCap = nc; }
        }
        if (bh->freeFuncTableCount < bh->freeFuncTableCap)
            bh->freeFuncTableSlots[bh->freeFuncTableCount++] = (rn_heap_free_slot){slot, retireIdle ? 0ull : retireTarget};
    }
    pthread_mutex_unlock(&bh->lock);
}

/* Flush neutral image layout init and all dirty bindless images onto the active command buffer (caller holds recordLock). */
static int rn_vk_heap_flush_dirty_images(rn_vk *vk, VkCommandBuffer cb) {
    rn_vk_bindless *bh = vk ? __atomic_load_n(&vk->bindless, __ATOMIC_ACQUIRE) : NULL;
    if (!bh || !bh->ready) return 0;
    int doNeutral = 0;
    int didWork = 0;
    unsigned neutralCount = 0;
    VkImage neutralHandles[16];
    pthread_mutex_lock(&bh->lock);
    if (bh->neutralNeedsTransition) {
        bh->neutralNeedsTransition = 0;
        doNeutral = 1;
        neutralCount = bh->neutralImgCount < 16u ? bh->neutralImgCount : 16u;
        for (unsigned i = 0; i < neutralCount; i++) neutralHandles[i] = bh->neutralImgs[i].img;
    }
    const int hasDirty = bh->dirtyImgCount > 0;
    pthread_mutex_unlock(&bh->lock);
    if (doNeutral && neutralCount) {
        VkImageMemoryBarrier bars[16];
        const unsigned depthImgs = bh->identityMode ? 0u : ((vk->sampleCounts & VK_SAMPLE_COUNT_4_BIT) ? 2u : 1u);
        if (vk->sync2 && vk->CmdPipelineBarrier2) {
            VkImageMemoryBarrier2 bars2[14];
            for (unsigned i = 0; i < neutralCount; i++) {
                const int isDepth = i + depthImgs >= neutralCount;
                bars2[i] = (VkImageMemoryBarrier2){
                    .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2,
                    .srcStageMask = VK_PIPELINE_STAGE_2_NONE,
                    .srcAccessMask = VK_ACCESS_2_NONE,
                    .dstStageMask = rn_sampled_shader_stages2(vk),
                    .dstAccessMask = VK_ACCESS_2_SHADER_READ_BIT | VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT,
                    .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED,
                    .newLayout = VK_IMAGE_LAYOUT_GENERAL,
                    .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                    .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                    .image = neutralHandles[i],
                    .subresourceRange = {isDepth ? VK_IMAGE_ASPECT_DEPTH_BIT : VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, VK_REMAINING_ARRAY_LAYERS},
                };
            }
            const VkDependencyInfo di = {
                .sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO,
                .imageMemoryBarrierCount = neutralCount,
                .pImageMemoryBarriers = bars2,
            };
            vk->CmdPipelineBarrier2(cb, &di);
        } else {
            for (unsigned i = 0; i < neutralCount; i++) {
                const int isDepth = i + depthImgs >= neutralCount;
                bars[i] = (VkImageMemoryBarrier){
                    .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
                    .srcAccessMask = 0,
                    .dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT,
                    .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED,
                    .newLayout = VK_IMAGE_LAYOUT_GENERAL,
                    .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                    .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                    .image = neutralHandles[i],
                    .subresourceRange = {isDepth ? VK_IMAGE_ASPECT_DEPTH_BIT : VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, VK_REMAINING_ARRAY_LAYERS},
                };
            }
            vk->CmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, NULL, 0, NULL, neutralCount, bars);
        }
        didWork = 1;
    }
    if (!hasDirty) return didWork;
    for (;;) {
        rn_vk_image *batch[64];
        unsigned n = 0;
        pthread_mutex_lock(&bh->lock);
        while (bh->dirtyImgCount > 0 && n < 64u) {
            rn_vk_image *im = bh->dirtyImgs[--bh->dirtyImgCount];
            im->heapDirtyQueued = 0;
            batch[n++] = im;
        }
        pthread_mutex_unlock(&bh->lock);
        if (!n) break;
        if (images_in(vk, cb, batch, n)) didWork = 1;
        for (unsigned i = 0; i < n; i++) {
            rn_vk_image *root = batch[i]->base ? batch[i]->base : batch[i];
            if (root->img && root->initialized && root->layout != VK_IMAGE_LAYOUT_GENERAL &&
                !(root->sharedDirectBuf && root->sharedDirectBuf->sharedImg)) {
                image_transition(vk, cb, root, VK_IMAGE_LAYOUT_GENERAL, 0);
                didWork = 1;
            }
        }
    }
    return didWork;
}

/* Mark an image as modified on the GPU (e.g. via bindless storage write) so host readbacks sync it. */
void rn_vk_image_mark_gpu_wrote(rn_vk *vk, rn_vk_image *img) {
    (void)vk;
    if (!img || img->isBufferView) return;
    rn_vk_image *root = img->base ? img->base : img;
    root->gpudirty = 1;
    root->mirrorValid = 0;
    root->gpuSeedValid = 0;
    root->hostImported = 0;
    root->hostDigestValid = 0;
}

/* Synchronously upload/transition a single image to GPU GENERAL layout (e.g. useResource:). */
int rn_vk_image_ensure_gpu(rn_vk *vk, rn_vk_image *img) {
    if (!vk || !img || img->isBufferView) return 0;
    rn_vk_image *root = img->base ? img->base : img;
    if (root->initialized && !root->dirty) return 0;
    lock_submit(vk);
    if (vk->deviceFailed) { unlock_submit(vk); return 3; }
    VkCommandBufferAllocateInfo cba = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
        .commandPool = vk->pool,
        .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY,
        .commandBufferCount = 1,
    };
    VkCommandBuffer cb = VK_NULL_HANDLE;
    int rc = 1;
    if (vk->AllocateCommandBuffers(vk->dev, &cba, &cb) == VK_SUCCESS) {
        VkCommandBufferBeginInfo cbb = {
            .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
            .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT,
        };
        if (vk->BeginCommandBuffer(cb, &cbb) == VK_SUCCESS) {
            rn_vk_image *one = img;
            images_in(vk, cb, &one, 1);
            vk->EndCommandBuffer(cb);
            VkFence fence = fence_acquire(vk);
            if (fence) {
                uint64_t serial = 0;
                int executed = 0;
                if (submit_command(vk, "image_ensure_gpu", cb, fence, &serial) == VK_SUCCESS)
                    rc = wait_command(vk, "image_ensure_gpu", fence, serial, &executed);
                fence_release(vk, fence, executed);
            }
        }
        vk->FreeCommandBuffers(vk->dev, vk->pool, 1, &cb);
    }
    unlock_submit(vk);
    return rc;
}

static const rn_vk_arg *rn_vk_find_push_slot_arg(const rn_vk_push_slot *pushSlots, unsigned npushSlots,
                                                  const rn_vk_arg *pushArgs,
                                                  uint32_t slotClass, uint32_t stageIdx, uint32_t slotIdx) {
    if (!pushSlots || !pushArgs) return NULL;
    for (unsigned i = 0; i < npushSlots; i++) {
        if (pushSlots[i].slot_class == slotClass &&
            pushSlots[i].stage == stageIdx &&
            pushSlots[i].slot_index == slotIdx) {
            return &pushArgs[i];
        }
    }
    return NULL;
}

static void rn_vk_write_one_push_field(rn_vk *vk, rn_vk_bindless *bh, uint8_t *dst,
                                       const rn_vk_push_field *f, uint64_t rootBda,
                                       uint64_t argTableBda, const rn_vk_buffer *constData,
                                       const rn_vk_push_slot *pushSlots, unsigned npushSlots,
                                       const rn_vk_arg *pushArgs,
                                       rn_vk_buffer *const (*stageBufs)[32],
                                       const uint64_t (*stageOffsets)[32],
                                       const uint32_t (*stageTexLevels)[32],
                                       const uint64_t (*stageTexIds)[32],
                                       const uint64_t (*stageSmpIds)[32],
                                       const uint32_t (*stageTexSizes)[32],
                                       unsigned nstages,
                                       const uint32_t vstrides[32],
                                       const uint16_t samplePosPacked[8],
                                       uint32_t baseVertex, uint32_t baseInstance,
                                       uint32_t instanceCount, uint32_t viewportCount,
                                       uint32_t rtArrayLen) {
    const uint32_t slotClass = (f->aux >> 24) & 0xffu;
    const uint32_t stageIdx = (f->aux >> 16) & 0xffu;
    const uint32_t slotIdx = f->aux & 0xffffu;
    const unsigned st = (stageIdx < nstages) ? stageIdx : 0u;
    const int identity = bh && bh->identityMode;
    const rn_vk_arg *parg = rn_vk_find_push_slot_arg(pushSlots, npushSlots, pushArgs, slotClass, stageIdx, slotIdx);
    switch (f->kind) {
    case RN_PUSH_ROOT_TABLE_ADDR:
        if (f->size == 8) memcpy(dst, &rootBda, 8);
        break;
    case RN_PUSH_EXEC_STATUS_ADDR: {
        const uint64_t addr = (bh && bh->execStatusBuf) ? bh->execStatusBuf->address : 0;
        if (f->size == 8) memcpy(dst, &addr, 8);
        break;
    }
    case RN_PUSH_ARGUMENT_TABLE_ADDR:
        if (f->size == 8) memcpy(dst, &argTableBda, 8);
        break;
    case RN_PUSH_ZERO_ADDR: {
        const uint64_t addr = (bh && bh->sinkBuf) ? bh->sinkBuf->address : 0;
        if (f->size == 8) memcpy(dst, &addr, 8);
        break;
    }
    case RN_PUSH_CONSTANT_DATA_ADDR: {
        const uint64_t addr = (constData && constData->address) ? constData->address : 0;
        if (f->size == 8) memcpy(dst, &addr, 8);
        break;
    }
    case RN_PUSH_TAIL_WORD: {
        const uint32_t zero = 0u;
        if (f->size == 4) memcpy(dst, &zero, 4);
        break;
    }
    case RN_PUSH_SLOT_BIND_OFFSET: {
        const uint64_t off = parg ? parg->offset :
            ((stageOffsets && slotIdx < 32u && st < nstages) ? stageOffsets[st][slotIdx] : 0);
        if (f->size == 8) memcpy(dst, &off, 8);
        else if (f->size == 4) { const uint32_t v = (uint32_t)off; memcpy(dst, &v, 4); }
        break;
    }
    case RN_PUSH_SLOT_GUEST_BASE: {
        uint64_t val = 0;
        if (identity && slotClass == 1u) {
            if (parg && parg->image)
                val = rn_vk_heap_register_image(vk, parg->image, parg->image->heapWord);
            else if (stageTexIds && slotIdx < 32u && st < nstages)
                val = stageTexIds[st][slotIdx];
        } else if (identity && slotClass == 2u) {
            if (parg && parg->sampler)
                val = rn_vk_heap_register_sampler(vk, parg->sampler, parg->sampler->heapWord);
            else if (stageSmpIds && slotIdx < 32u && st < nstages)
                val = stageSmpIds[st][slotIdx];
        } else {
            const rn_vk_buffer *b = parg ? parg->buffer :
                ((stageBufs && slotIdx < 32u && st < nstages) ? stageBufs[st][slotIdx] : NULL);
            const uint64_t off = parg ? parg->offset :
                ((stageOffsets && slotIdx < 32u && st < nstages) ? stageOffsets[st][slotIdx] : 0ull);
            if (b && b->address) {
                val = identity ? ((b->address + off) - (1ull << 31)) : b->address;
            } else if (b && b->size && identity) {
                static _Atomic unsigned warnedZeroBda;
                if (atomic_fetch_add_explicit(&warnedZeroBda, 1u, memory_order_relaxed) < 8u)
                    fprintf(stderr, "rednavi: buffer %p (%zu bytes, ext=%u) bound to push slot 0x%x has zero BDA\n",
                            (const void *)b, b->size, b->externalHost, f->aux);
            }
        }
        if (f->size == 8) memcpy(dst, &val, 8);
        break;
    }
    case RN_PUSH_SLOT_BOUNDS: {
        uint32_t bounds[2] = {0u, 0u};
        const rn_vk_buffer *b = parg ? parg->buffer :
            ((stageBufs && slotIdx < 32u && st < nstages) ? stageBufs[st][slotIdx] : NULL);
        const uint64_t off = parg ? parg->offset :
            ((stageOffsets && slotIdx < 32u && st < nstages) ? stageOffsets[st][slotIdx] : 0ull);
        if (identity && parg && parg->push_local) {
            // GuestBase already includes the arena offset. Only the bytes of
            // this binding are addressable, including zero bytes for nil.
            bounds[1] = (uint32_t)parg->range;
        } else if (b && b->size) {
            bounds[0] = (uint32_t)off;
            bounds[1] = (uint32_t)b->size;
        }
        if (f->size == 8) memcpy(dst, bounds, 8);
        break;
    }
    case RN_PUSH_TEXTURE_SIZE: {
        uint32_t sz = 0u;
        if (parg && parg->image) {
            const rn_vk_image *im = parg->image;
            const uint32_t h = (im->viewType == VK_IMAGE_VIEW_TYPE_1D || im->viewType == VK_IMAGE_VIEW_TYPE_1D_ARRAY) ? 1u : (im->h & 0xffffu);
            sz = (h << 16) | (im->w & 0xffffu);
        } else if (stageTexSizes && slotIdx < 32u && st < nstages) {
            sz = stageTexSizes[st][slotIdx];
        }
        if (f->size == 4) memcpy(dst, &sz, 4);
        break;
    }
    case RN_PUSH_TEXTURE_LEVEL_BASE: {
        uint32_t lb = 0u;
        if (parg && parg->image) {
            const uint64_t rid = rn_vk_heap_register_image(vk, parg->image, parg->image->heapWord);
            lb = (uint32_t)(rid & 0xffffffffull);
        } else if (stageTexIds && slotIdx < 32u && st < nstages) {
            lb = (uint32_t)(stageTexIds[st][slotIdx] & 0xffffffffull);
        }
        if (f->size == 4) memcpy(dst, &lb, 4);
        break;
    }
    case RN_PUSH_TEXTURE_LEVELS: {
        uint32_t lv = 1u;
        if (parg && parg->image)
            lv = parg->image->levels ? parg->image->levels : 1u;
        else if (stageTexLevels && slotIdx < 32u && st < nstages)
            lv = stageTexLevels[st][slotIdx];
        if (f->size == 4) memcpy(dst, &lv, 4);
        break;
    }
    case RN_PUSH_CONSTEXPR_SAMPLER: {
        const uint32_t slot = f->aux;
        if (f->size == 4) memcpy(dst, &slot, 4);
        break;
    }
    case RN_PUSH_INSTANCE_COUNT:
        if (f->size == 4) memcpy(dst, &instanceCount, 4);
        break;
    case RN_PUSH_VIEWPORT_COUNT:
        if (f->size == 4) memcpy(dst, &viewportCount, 4);
        break;
    case RN_PUSH_RT_ARRAY_LENGTH:
        if (f->size == 4) memcpy(dst, &rtArrayLen, 4);
        break;
    case RN_PUSH_BASE_VERTEX_INSTANCE:
        if (f->size == 8) {
            uint32_t pair[2] = {baseVertex, baseInstance};
            memcpy(dst, pair, 8);
        } else if (f->size == 4) {
            memcpy(dst, &baseVertex, 4);
        }
        break;
    case RN_PUSH_VERTEX_BUFFER_STRIDE: {
        const uint32_t stride = (vstrides && f->aux < 32u) ? vstrides[f->aux] : 0u;
        if (f->size == 4) memcpy(dst, &stride, 4);
        break;
    }
    case RN_PUSH_TEXTURE_ROWS: {
        uint32_t rows[2] = {0u, 0u};
        if (parg && parg->image) {
            const rn_vk_image *im = parg->image;
            const uint32_t h = (im->viewType == VK_IMAGE_VIEW_TYPE_1D || im->viewType == VK_IMAGE_VIEW_TYPE_1D_ARRAY) ? 1u : (im->h & 0xffffu);
            rows[1] = (h << 16) | (im->w & 0xffffu);
        } else if (stageTexSizes && slotIdx < 32u && st < nstages) {
            rows[1] = stageTexSizes[st][slotIdx];
        }
        if (f->size == 8) memcpy(dst, rows, 8);
        break;
    }
    case RN_PUSH_SAMPLE_POSITIONS: {
        if (f->size == 16) {
            if (samplePosPacked) {
                memcpy(dst, samplePosPacked, 16);
            } else {
                const uint16_t def[8] = {0x0808u, 0x0808u, 0x0808u, 0x0808u, 0x0808u, 0x0808u, 0x0808u, 0x0808u};
                memcpy(dst, def, 16);
            }
        }
        break;
    }
    case RN_PUSH_ALPHA_TEST_REF:
        if (f->size == 4) memset(dst, 0, 4);
        break;
    case RN_PUSH_STENCIL_BIT: {
        // m2v::pipeline::sym::PushField::StencilBit: >= 8 keeps every fragment; < 8 discards on bit k == 0.
        const uint32_t keepAll = 8u;
        if (f->size == 4) memcpy(dst, &keepAll, 4);
        break;
    }
    case RN_PUSH_DISPATCH_REGION:
        // Written directly into the compute region push buffer by compute_thread_regions / indirect dispatch.
        break;
    default: {
        static _Atomic uint64_t seenKinds;
        if (f->kind < 64u) {
            const uint64_t bit = 1ull << f->kind;
            if (!(atomic_fetch_or_explicit(&seenKinds, bit, memory_order_relaxed) & bit))
                fprintf(stderr, "rednavi: unhandled push field kind %u (off=0x%x size=%u aux=0x%x)\n",
                        f->kind, f->offset, f->size, f->aux);
        }
        (void)vk;
        break;
    }
    }
}

static void rn_vk_alloc_arg_table_slice(rn_vk *vk, uint32_t argEnd, uint8_t **outBase, uint64_t *outBda) {
    if (outBase) *outBase = NULL;
    if (outBda) *outBda = 0;
    rn_vk_bindless *bh = vk ? vk->bindless : NULL;
    if (!argEnd || !bh || !bh->argTableBuf || !bh->argTableBuf->map || !bh->argTableBuf->address) return;
    const uint32_t argAligned = (argEnd + 255u) & ~255u;
    uint8_t *argBase = NULL;
    uint64_t argTableBda = 0;
    pthread_mutex_lock(&bh->lock);
    if (argAligned <= bh->argTableBuf->size) {
        if (bh->argTableCursor + argAligned > bh->argTableBuf->size)
            bh->argTableCursor = 0;
        const uint32_t cur = bh->argTableCursor;
        bh->argTableCursor += argAligned;
        argBase = (uint8_t *)bh->argTableBuf->map + cur;
        argTableBda = bh->argTableBuf->address + cur;
    }
    pthread_mutex_unlock(&bh->lock);
    if (argBase) memset(argBase, 0, argAligned);
    if (outBase) *outBase = argBase;
    if (outBda) *outBda = argTableBda;
}

static void rn_vk_fill_push_fields_shared(rn_vk *vk, uint8_t *pushBuf, uint32_t pushCap,
                                          unsigned nfields, const rn_vk_push_field *fields,
                                          uint64_t rootBda, const rn_vk_buffer *constData,
                                          const rn_vk_push_slot *pushSlots, unsigned npushSlots,
                                          const rn_vk_arg *pushArgs,
                                          rn_vk_buffer *const (*stageBufs)[32],
                                          const uint64_t (*stageOffsets)[32],
                                          const uint32_t (*stageTexLevels)[32],
                                          const uint64_t (*stageTexIds)[32],
                                          const uint64_t (*stageSmpIds)[32],
                                          const uint32_t (*stageTexSizes)[32],
                                          unsigned nstages,
                                          const uint32_t vstrides[32],
                                          const uint16_t samplePosPacked[8],
                                          uint32_t baseVertex, uint32_t baseInstance,
                                          uint32_t instanceCount, uint32_t viewportCount,
                                          uint32_t rtArrayLen,
                                          uint8_t *preArgBase, uint32_t preArgEnd, uint64_t preArgBda) {
    if (!nfields || !fields || !pushBuf) return;
    rn_vk_bindless *bh = vk ? vk->bindless : NULL;
    uint32_t argEnd = preArgEnd;
    uint8_t *argBase = preArgBase;
    uint64_t argTableBda = preArgBda;
    if (!argBase && !preArgEnd) {
        for (unsigned i = 0; i < nfields; i++) {
            if (fields[i].offset & RN_PUSH_LOC_ARG_TABLE_BIT) {
                const uint32_t off = fields[i].offset & ~RN_PUSH_LOC_ARG_TABLE_BIT;
                if (off + fields[i].size > argEnd) argEnd = off + fields[i].size;
            }
        }
        if (argEnd) rn_vk_alloc_arg_table_slice(vk, argEnd, &argBase, &argTableBda);
    }
    for (unsigned i = 0; i < nfields; i++) {
        const rn_vk_push_field *f = &fields[i];
        if (f->offset & RN_PUSH_LOC_ARG_TABLE_BIT) {
            if (!argBase) continue;
            const uint32_t off = f->offset & ~RN_PUSH_LOC_ARG_TABLE_BIT;
            if (off >= argEnd || f->size > argEnd - off) continue;
            rn_vk_write_one_push_field(vk, bh, argBase + off, f, rootBda, argTableBda, constData,
                pushSlots, npushSlots, pushArgs,
                stageBufs, stageOffsets, stageTexLevels, stageTexIds, stageSmpIds, stageTexSizes,
                nstages, vstrides, samplePosPacked, baseVertex, baseInstance, instanceCount, viewportCount, rtArrayLen);
            continue;
        }
        if (f->offset >= pushCap || f->size > pushCap - f->offset) continue;
        rn_vk_write_one_push_field(vk, bh, pushBuf + f->offset, f, rootBda, argTableBda, constData,
            pushSlots, npushSlots, pushArgs,
            stageBufs, stageOffsets, stageTexLevels, stageTexIds, stageSmpIds, stageTexSizes,
            nstages, vstrides, samplePosPacked, baseVertex, baseInstance, instanceCount, viewportCount, rtArrayLen);
    }
}

/* Populate runtime push constant fields (and optional ArgumentTable parameter block) for compute or graphics stages. */
static void rn_vk_fill_push_fields_ex(rn_vk *vk, uint8_t *pushBuf, uint32_t pushCap,
                                      unsigned nfields, const rn_vk_push_field *fields,
                                      uint64_t rootBda, const rn_vk_buffer *constData,
                                      const rn_vk_push_slot *pushSlots, unsigned npushSlots,
                                      const rn_vk_arg *pushArgs,
                                      rn_vk_buffer *const (*stageBufs)[32],
                                      const uint64_t (*stageOffsets)[32],
                                      const uint32_t (*stageTexLevels)[32],
                                      const uint64_t (*stageTexIds)[32],
                                      const uint64_t (*stageSmpIds)[32],
                                      const uint32_t (*stageTexSizes)[32],
                                      unsigned nstages,
                                      const uint32_t vstrides[32],
                                      const uint16_t samplePosPacked[8],
                                      uint32_t baseVertex, uint32_t baseInstance,
                                      uint32_t instanceCount, uint32_t viewportCount,
                                      uint32_t rtArrayLen) {
    rn_vk_fill_push_fields_shared(vk, pushBuf, pushCap, nfields, fields, rootBda, constData,
        pushSlots, npushSlots, pushArgs, stageBufs, stageOffsets, stageTexLevels,
        stageTexIds, stageSmpIds, stageTexSizes, nstages, vstrides, samplePosPacked,
        baseVertex, baseInstance, instanceCount, viewportCount, rtArrayLen, NULL, 0u, 0ull);
}

void rn_vk_set_identity_domain(rn_vk *vk, uint32_t identity_set, uint32_t second_plane_set,
                               uint32_t input_attachment_set, uint32_t binding_count,
                               uint32_t max_textures, uint32_t max_samplers, uint32_t seq_cst_fence_word) {
    if (!vk) return;
    vk->identityConsts = (rn_air_identity_constants){
        .identity_set = identity_set ? identity_set : 1u,
        .second_plane_set = second_plane_set ? second_plane_set : 2u,
        .input_attachment_set = input_attachment_set ? input_attachment_set : 3u,
        .identity_binding_count = binding_count ? binding_count : 7u,
        .identity_textures = max_textures ? max_textures : 65536u,
        .identity_samplers = max_samplers ? max_samplers : 4000u,
        .seq_cst_fence_word = seq_cst_fence_word ? seq_cst_fence_word : 256u,
    };
    vk->identityDomainEnabled = 1u;
}
int rn_vk_heap_is_identity(const rn_vk *vk) {
    rn_vk_bindless *bh = vk ? vk->bindless : NULL;
    return (bh && bh->ready) ? bh->identityMode : (vk && vk->identityDomainEnabled);
}
void rn_vk_image_set_heap_word(rn_vk_image *img, uint32_t word) {
    if (img) img->heapWord = word;
}
uint32_t rn_vk_image_heap_word(const rn_vk_image *img) {
    return img ? img->heapWord : 0u;
}
void rn_vk_sampler_set_heap_word(rn_vk_sampler *s, uint32_t word) {
    if (s) s->heapWord = word;
}
uint32_t rn_vk_sampler_heap_word(const rn_vk_sampler *s) {
    return s ? s->heapWord : 0u;
}
static VkDescriptorSetLayout rn_vk_heap_dsl(rn_vk *vk) {
    return (vk && vk->bindless && vk->bindless->ready) ? vk->bindless->dsl : VK_NULL_HANDLE;
}
static VkDescriptorSetLayout rn_vk_heap_second_plane_dsl(rn_vk *vk) {
    return (vk && vk->bindless && vk->bindless->ready && vk->bindless->identityMode) ? vk->bindless->secondPlaneDsl : VK_NULL_HANDLE;
}
static VkDescriptorSetLayout rn_vk_heap_empty_dsl(rn_vk *vk) {
    return (vk && vk->bindless && vk->bindless->ready) ? vk->bindless->emptyDsl : VK_NULL_HANDLE;
}
static VkDescriptorSet rn_vk_heap_set(rn_vk *vk) {
    return (vk && vk->bindless && vk->bindless->ready) ? vk->bindless->set : VK_NULL_HANDLE;
}
static VkDescriptorSet rn_vk_heap_second_plane_set(rn_vk *vk) {
    return (vk && vk->bindless && vk->bindless->ready && vk->bindless->identityMode) ? vk->bindless->secondPlaneSet : VK_NULL_HANDLE;
}
static rn_vk_buffer *rn_vk_heap_synth_buffer(rn_vk *vk, unsigned kind, uint64_t *outOffset) {
    if (outOffset) *outOffset = 0;
    if (!rn_vk_heap_ensure(vk)) return NULL;
    rn_vk_bindless *bh = vk->bindless;
    switch (kind) {
    case RN_VK_HANDLE_TABLE: return bh->handleTableBuf;
    case RN_VK_SAMPLER_TABLE: return bh->samplerTableBuf;
    case RN_VK_FUNC_TABLE_DIR: return bh->funcTableDirBuf;
    case RN_VK_EXEC_STATUS: return bh->execStatusBuf;
    case RN_VK_ROOT_TABLE:
        if (!rn_vk_heap_prepare_root_table(vk, NULL, NULL, 0, NULL, outOffset)) return NULL;
        return bh->rootTableBuf;
    default:
        return bh->neutralBuf;
    }
}

