// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026 Helemen7 and RedNavi contributors

// VK_EXT_descriptor_buffer ring allocator and direct host-mapped descriptor writer.
// Eliminates per-pass VkDescriptorPool acquisition, vkAllocateDescriptorSets, and
// vkUpdateDescriptorSets for both vertex (set 0) and fragment (set 1) stages.
// Included by RedNaviMTL/rn_vk.c after rn_vk_gpl.inc.

#define RN_VK_DESCBUF_SLOT_BYTES (512u << 10)
#define RN_VK_DESCBUF_OVERFLOW_MIN (1u << 20)

struct rn_vk_descbuf_chunk {
    struct rn_vk_descbuf_chunk *next;
    VkBuffer buf;
    VkDeviceMemory mem;
    uint8_t *map;
    VkDeviceAddress address;
    VkDeviceSize size;
    VkDeviceSize cursor;
};

static rn_vk_descbuf_chunk *rn_vk_descbuf_chunk_create(rn_vk *vk, VkDeviceSize bytes) {
    if (!vk || !bytes || !rn_vk_supports_buffer_address(vk)) return NULL;
    rn_vk_descbuf_chunk *ch = calloc(1, sizeof(*ch));
    if (!ch) return NULL;
    VkBufferCreateInfo bci = {
        .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
        .size = bytes,
        .usage = VK_BUFFER_USAGE_RESOURCE_DESCRIPTOR_BUFFER_BIT_EXT |
                 VK_BUFFER_USAGE_SAMPLER_DESCRIPTOR_BUFFER_BIT_EXT |
                 VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT,
        .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
    };
    if (vk->CreateBuffer(vk->dev, &bci, NULL, &ch->buf) != VK_SUCCESS) goto fail;
    VkMemoryRequirements mr;
    vk->GetBufferMemoryRequirements(vk->dev, ch->buf, &mr);
    const int mt = host_memory_type(vk, mr.memoryTypeBits);
    if (mt < 0) goto fail;
    VkMemoryAllocateFlagsInfo afi = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO,
        .flags = VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT,
    };
    VkMemoryAllocateInfo mai = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
        .pNext = &afi,
        .allocationSize = mr.size,
        .memoryTypeIndex = (uint32_t)mt,
    };
    if (allocate_memory(vk, "desc_buffer", &mai, &ch->mem) != VK_SUCCESS) goto fail;
    if (vk->BindBufferMemory(vk->dev, ch->buf, ch->mem, 0) != VK_SUCCESS) goto fail;
    void *mapped = NULL;
    if (map_memory(vk, "desc_buffer", ch->mem, mr.size, &mapped) != VK_SUCCESS || !mapped) goto fail;
    VkBufferDeviceAddressInfo bdai = {
        .sType = VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO,
        .buffer = ch->buf,
    };
    const VkDeviceAddress addr = vk->GetBufferDeviceAddress(vk->dev, &bdai);
    if (!addr) goto fail;
    ch->map = (uint8_t *)mapped;
    ch->address = addr;
    ch->size = bytes;
    ch->cursor = 0;
    return ch;
fail:
    if (ch->buf) vk->DestroyBuffer(vk->dev, ch->buf, NULL);
    if (ch->mem) vk->FreeMemory(vk->dev, ch->mem, NULL);
    free(ch);
    return NULL;
}

static void rn_vk_descbuf_chunk_destroy(rn_vk *vk, rn_vk_descbuf_chunk *ch) {
    if (!vk || !ch) return;
    if (!vk->quarantined) {
        if (ch->buf) vk->DestroyBuffer(vk->dev, ch->buf, NULL);
        if (ch->mem) vk->FreeMemory(vk->dev, ch->mem, NULL);
    }
    free(ch);
}

static void rn_vk_descbuf_cleanup(rn_vk *vk) {
    if (!vk) return;
    rn_vk_descbuf_chunk *ring = __atomic_exchange_n(&vk->descBufRing, NULL, __ATOMIC_ACQ_REL);
    if (ring) rn_vk_descbuf_chunk_destroy(vk, ring);
}

static void rn_vk_descbuf_free_list(rn_vk *vk, rn_vk_descbuf_chunk *head) {
    while (head) {
        rn_vk_descbuf_chunk *next = head->next;
        rn_vk_descbuf_chunk_destroy(vk, head);
        head = next;
    }
}

static rn_vk_descbuf_chunk *rn_vk_descbuf_ensure_ring(rn_vk *vk) {
    if (!vk || !vk->descriptorBuffer) return NULL;
    rn_vk_descbuf_chunk *ring = __atomic_load_n(&vk->descBufRing, __ATOMIC_ACQUIRE);
    if (ring) return ring;
    const VkDeviceSize totalBytes = (VkDeviceSize)(RN_VK_FRAME_SLOTS + 1u) * RN_VK_DESCBUF_SLOT_BYTES;
    rn_vk_descbuf_chunk *nr = rn_vk_descbuf_chunk_create(vk, totalBytes);
    if (!nr) return NULL;
    rn_vk_descbuf_chunk *expected = NULL;
    if (!__atomic_compare_exchange_n(&vk->descBufRing, &expected, nr, 0, __ATOMIC_RELEASE, __ATOMIC_ACQUIRE)) {
        rn_vk_descbuf_chunk_destroy(vk, nr);
        return expected;
    }
    return nr;
}

static size_t rn_vk_descbuf_elem_size(const rn_vk *vk, unsigned kind) {
    switch (kind) {
    case RN_VK_BUFFER:
    case RN_VK_TESS_FACTORS:
    case RN_VK_VISIBLE_FUNC_TABLE:
    case RN_VK_INTERSECTION_FUNC_TABLE:
        return vk->descBufSizes.storageBuffer;
    case RN_VK_UNIFORM_BUFFER:
        return vk->descBufSizes.uniformBuffer;
    case RN_VK_SAMPLED_IMAGE:
        return vk->descBufSizes.sampledImage;
    case RN_VK_STORAGE_IMAGE:
    case RN_VK_STORAGE_MIP_CHAIN:
    case RN_VK_TILE_ATTACHMENT:
    case RN_VK_IMAGEBLOCK:
    case RN_VK_SHADOW_STENCIL:
        return vk->descBufSizes.storageImage;
    case RN_VK_SAMPLER:
    case RN_VK_STATIC_SAMPLER:
        return vk->descBufSizes.sampler;
    case RN_VK_UNIFORM_TEXEL_BUFFER:
        return vk->descBufSizes.uniformTexelBuffer;
    case RN_VK_STORAGE_TEXEL_BUFFER:
        return vk->descBufSizes.storageTexelBuffer;
    case RN_VK_ACCELERATION_STRUCTURE:
        return vk->descBufSizes.accelStruct;
    default:
        return 0;
    }
}

static int rn_vk_descbuf_kind_supported(const rn_vk *vk, unsigned kind) {
    switch (kind) {
    case RN_VK_BUFFER:
    case RN_VK_UNIFORM_BUFFER:
    case RN_VK_SAMPLED_IMAGE:
    case RN_VK_STORAGE_IMAGE:
    case RN_VK_STORAGE_MIP_CHAIN:
    case RN_VK_SAMPLER:
    case RN_VK_STATIC_SAMPLER:
    case RN_VK_UNIFORM_TEXEL_BUFFER:
    case RN_VK_STORAGE_TEXEL_BUFFER:
    case RN_VK_TESS_FACTORS:
    case RN_VK_VISIBLE_FUNC_TABLE:
    case RN_VK_INTERSECTION_FUNC_TABLE:
    case RN_VK_TILE_ATTACHMENT:
        return rn_vk_descbuf_elem_size(vk, kind) > 0;
    case RN_VK_ACCELERATION_STRUCTURE:
        return vk->accelerationStructure && rn_vk_descbuf_elem_size(vk, kind) > 0;
    default:
        return 0;
    }
}

static int rn_vk_descbuf_render_eligible(const rn_vk *vk, const rn_vk_render_desc *d, int usesHeap, int hasRootTable) {
    if (!vk || !vk->descriptorBuffer || !rn_vk_supports_buffer_address(vk) || !d) return 0;
    if (vk->identityDomainEnabled || usesHeap || hasRootTable) return 0;
    if (!d->nvbind && !d->nfbind) return 0;
    if (vk->descBufSizes.sampler > 64u) return 0;
    for (unsigned i = 0; i < d->nvbind; i++) {
        if (d->vbinds[i].kind == RN_VK_INPUT_ATTACHMENT) return 0;
        if (!rn_vk_descbuf_kind_supported(vk, d->vbinds[i].kind)) return 0;
    }
    for (unsigned i = 0; i < d->nfbind; i++) {
        if (d->fbinds[i].kind == RN_VK_INPUT_ATTACHMENT) return 0;
        if (!rn_vk_descbuf_kind_supported(vk, d->fbinds[i].kind)) return 0;
    }
    return 1;
}

static int rn_vk_descbuf_init_render(rn_vk *vk, rn_vk_render *r) {
    const VkDeviceSize align = vk->descBufOffsetAlign ? vk->descBufOffsetAlign : 16u;
    for (int s = 0; s < 2; s++) {
        if (!r->n[s]) {
            r->dslSize[s] = 0;
            continue;
        }
        VkDeviceSize sz = 0;
        vk->GetDescriptorSetLayoutSizeEXT(vk->dev, r->dsl[s], &sz);
        if (!sz) return 0;
        r->dslSize[s] = align_up(sz, align);
        for (unsigned i = 0; i < r->n[s]; i++) {
            VkDeviceSize off = 0;
            vk->GetDescriptorSetLayoutBindingOffsetEXT(vk->dev, r->dsl[s], r->binds[s][i], &off);
            r->bindOff[s][i] = off;
            if (r->kinds[s][i] == RN_VK_STATIC_SAMPLER) {
                if (!r->statics[s][i] || vk->descBufSizes.sampler > sizeof(r->staticDescBytes[s][i])) return 0;
                VkDescriptorGetInfoEXT gi = {
                    .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_GET_INFO_EXT,
                    .type = VK_DESCRIPTOR_TYPE_SAMPLER,
                    .data.pSampler = &r->statics[s][i],
                };
                vk->GetDescriptorEXT(vk->dev, &gi, vk->descBufSizes.sampler, r->staticDescBytes[s][i]);
            }
        }
    }
    return 1;
}

static uint8_t *rn_vk_descbuf_alloc(rn_vk *vk, VkDeviceSize *slotCursor, rn_vk_descbuf_chunk **overflowHead,
                                    unsigned slotIndex, VkDeviceSize bytes,
                                    VkDeviceAddress *outAddr, VkDeviceSize *outOffset) {
    if (!vk || !bytes) return NULL;
    VkDeviceSize align = vk->descBufOffsetAlign ? vk->descBufOffsetAlign : 16u;
    if (align < 16u) align = 16u;
    rn_vk_descbuf_chunk *ring = rn_vk_descbuf_ensure_ring(vk);
    if (ring) {
        const VkDeviceSize aligned = align_up(*slotCursor, align);
        if (aligned <= RN_VK_DESCBUF_SLOT_BYTES && bytes <= RN_VK_DESCBUF_SLOT_BYTES - aligned) {
            const VkDeviceSize slotBase = (VkDeviceSize)slotIndex * RN_VK_DESCBUF_SLOT_BYTES;
            *slotCursor = aligned + bytes;
            *outAddr = ring->address;
            *outOffset = slotBase + aligned;
            return ring->map + slotBase + aligned;
        }
    }
    rn_vk_descbuf_chunk *ov = *overflowHead;
    if (ov) {
        const VkDeviceSize aligned = align_up(ov->cursor, align);
        if (aligned <= ov->size && bytes <= ov->size - aligned) {
            ov->cursor = aligned + bytes;
            *outAddr = ov->address;
            *outOffset = aligned;
            return ov->map + aligned;
        }
    }
    const VkDeviceSize allocBytes = bytes > RN_VK_DESCBUF_OVERFLOW_MIN ? align_up(bytes, 4096u) : RN_VK_DESCBUF_OVERFLOW_MIN;
    rn_vk_descbuf_chunk *fresh = rn_vk_descbuf_chunk_create(vk, allocBytes);
    if (!fresh) return NULL;
    fresh->next = *overflowHead;
    *overflowHead = fresh;
    fresh->cursor = bytes;
    *outAddr = fresh->address;
    *outOffset = 0;
    return fresh->map;
}

static int rn_vk_descbuf_write_stage(rn_vk *vk, const char *stage, const rn_vk_render *p, int s,
                                     const rn_vk_arg *args, uint8_t *slicePtr,
                                     rn_vk_image **in, unsigned *nin, rn_vk_image **out, unsigned *nout,
                                     rn_color_feedback *feedback) {
    const unsigned n = p->n[s];
    if (!n || !slicePtr) return 0;
    memset(slicePtr, 0, (size_t)p->dslSize[s]);
    unsigned ai = 0;
    for (unsigned i = 0; i < n; i++) {
        const unsigned kind = p->kinds[s][i];
        const unsigned bind = p->binds[s][i];
        const unsigned cnt = p->counts[s][i] ? p->counts[s][i] : 1u;
        if (!cnt || cnt > RN_VK_MAX_BINDINGS - ai) return 6;
        const size_t elemSize = rn_vk_descbuf_elem_size(vk, kind);
        if (!elemSize) return 6;
        const VkDeviceSize baseOff = p->bindOff[s][i];
        if (baseOff + (VkDeviceSize)cnt * elemSize > p->dslSize[s]) return 6;
        uint8_t *dst = slicePtr + baseOff;

        for (unsigned j = 0; j < cnt; j++) {
            const rn_vk_arg *a = &args[ai + j];
            uint8_t *elemDst = dst + (size_t)j * elemSize;
            switch (kind) {
            case RN_VK_BUFFER:
            case RN_VK_UNIFORM_BUFFER: {
                if (!a->buffer) return 6;
                const int isUbo = kind == RN_VK_UNIFORM_BUFFER;
                const VkDeviceSize align = isUbo ? vk->uniformAlign : vk->storageAlign;
                if ((align & (align - 1)) == 0 ? (a->offset & (align - 1)) != 0 : (a->offset % align) != 0) {
                    vk_err(vk, "the %s buffer at the binding %u has the offset %llu, which is not a multiple of the %s buffer offset alignment %llu",
                        stage, bind, (unsigned long long)a->offset, isUbo ? "uniform" : "storage", (unsigned long long)align);
                    return 4;
                }
                if (a->offset >= a->buffer->size) {
                    vk_err(vk, "the %s buffer at the binding %u has the offset %llu, which is beyond its %llu bytes",
                        stage, bind, (unsigned long long)a->offset, (unsigned long long)a->buffer->size);
                    return 4;
                }
                if (!a->buffer->address) {
                    vk_err(vk, "the %s buffer at the binding %u has no device address for descriptor buffer", stage, bind);
                    return 6;
                }
                const VkDeviceSize avail = a->buffer->size - a->offset;
                VkDeviceSize range = (a->range && a->range <= avail) ? a->range : avail;
                if (isUbo && vk->maxUniformBufferRange && range > vk->maxUniformBufferRange)
                    range = vk->maxUniformBufferRange;
                VkDescriptorAddressInfoEXT addrInfo = {
                    .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_ADDRESS_INFO_EXT,
                    .address = a->buffer->address + a->offset,
                    .range = range,
                };
                VkDescriptorGetInfoEXT gi = {
                    .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_GET_INFO_EXT,
                    .type = isUbo ? VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER : VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
                };
                if (isUbo) gi.data.pUniformBuffer = &addrInfo;
                else gi.data.pStorageBuffer = &addrInfo;
                vk->GetDescriptorEXT(vk->dev, &gi, elemSize, elemDst);
                break;
            }
            case RN_VK_SAMPLED_IMAGE:
            case RN_VK_STORAGE_IMAGE:
            case RN_VK_TILE_ATTACHMENT: {
                if (!a->image || a->image->isBufferView) {
                    vk_err(vk, "the %s image at the binding %u %s", stage, bind, !a->image ? "is missing" : "is a texture buffer");
                    return 6;
                }
                const int isStore = kind != RN_VK_SAMPLED_IMAGE;
                rn_vk_image *bound = isStore ? store_target(vk, stage, a->image) : sampled_binding(vk, a->image, feedback);
                if (!bound && !isStore) return 2;
                if (!bound) {
                    vk_err(vk, "the %s image at the binding %u cannot be a storage image: Vulkan format %u, %u samples, swizzle %d",
                        stage, bind, (unsigned)a->image->fmt, (unsigned)a->image->samples, a->image->hasSwizzle);
                    return 6;
                }
                VkImageView iv = !isStore ? image_sampled_view(vk, bound) : bound->view;
                if (!iv) {
                    vk_err(vk, "the %s image at the binding %u could not create its image view", stage, bind);
                    return 6;
                }
                VkDescriptorImageInfo ii = {
                    .imageView = iv,
                    .imageLayout = !isStore ? sampled_layout_for(bound) : VK_IMAGE_LAYOUT_GENERAL,
                };
                VkDescriptorGetInfoEXT gi = {
                    .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_GET_INFO_EXT,
                    .type = !isStore ? VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE : VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,
                };
                if (!isStore) gi.data.pSampledImage = &ii;
                else gi.data.pStorageImage = &ii;
                vk->GetDescriptorEXT(vk->dev, &gi, elemSize, elemDst);
                if (kind != RN_VK_TILE_ATTACHMENT) {
                    in[(*nin)++] = a->image;
                    if (isStore) out[(*nout)++] = a->image;
                }
                break;
            }
            case RN_VK_STORAGE_MIP_CHAIN: {
                rn_vk_image *im = a->image;
                if (!im || (j && args[ai].image != im)) return 6;
                rn_vk_image *bound = store_target(vk, stage, im);
                if (j == 0) {
                    if (cnt > 32 || im->isBufferView || !bound || im->hasSwizzle || im->samples != VK_SAMPLE_COUNT_1_BIT || im->levels < 1 || im->levels > cnt)
                        return 6;
                    if (im->viewType == VK_IMAGE_VIEW_TYPE_CUBE || im->viewType == VK_IMAGE_VIEW_TYPE_CUBE_ARRAY) return 6;
                    if (im->base && im->base->viewType == VK_IMAGE_VIEW_TYPE_3D && im->viewType != VK_IMAGE_VIEW_TYPE_3D) return 6;
                    in[(*nin)++] = im;
                    out[(*nout)++] = im;
                }
                if (j < im->levels) {
                    VkImageView view = bound->levels == 1 ? bound->view : mip_level_view(vk, bound, j);
                    if (!view) return 6;
                    VkDescriptorImageInfo ii = {.imageView = view, .imageLayout = VK_IMAGE_LAYOUT_GENERAL};
                    VkDescriptorGetInfoEXT gi = {
                        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_GET_INFO_EXT,
                        .type = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,
                        .data.pStorageImage = &ii,
                    };
                    vk->GetDescriptorEXT(vk->dev, &gi, elemSize, elemDst);
                } else if (!vk->nullDescriptor) {
                    return 6;
                } else {
                    VkDescriptorGetInfoEXT gi = {
                        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_GET_INFO_EXT,
                        .type = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,
                        .data.pStorageImage = NULL,
                    };
                    vk->GetDescriptorEXT(vk->dev, &gi, elemSize, elemDst);
                }
                break;
            }
            case RN_VK_SAMPLER: {
                if (!a->sampler) return 6;
                rn_vk_sampler *smp = a->sampler;
                if (!__atomic_load_n(&smp->descReady, __ATOMIC_ACQUIRE)) {
                    VkDescriptorGetInfoEXT gi = {
                        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_GET_INFO_EXT,
                        .type = VK_DESCRIPTOR_TYPE_SAMPLER,
                        .data.pSampler = &smp->s,
                    };
                    vk->GetDescriptorEXT(vk->dev, &gi, elemSize, smp->descBytes);
                    __atomic_store_n(&smp->descReady, 1, __ATOMIC_RELEASE);
                }
                memcpy(elemDst, smp->descBytes, elemSize);
                break;
            }
            case RN_VK_STATIC_SAMPLER: {
                memcpy(elemDst, p->staticDescBytes[s][i], elemSize);
                break;
            }
            case RN_VK_UNIFORM_TEXEL_BUFFER:
            case RN_VK_STORAGE_TEXEL_BUFFER: {
                if (!a->image || !a->image->isBufferView || !a->image->bufBacking) return 6;
                if (kind == RN_VK_STORAGE_TEXEL_BUFFER && !a->image->storage) return 6;
                if (kind == RN_VK_UNIFORM_TEXEL_BUFFER && !a->image->uniformTexel) return 6;
                rn_vk_buffer *tb = (a->buffer && a->buffer == a->image->bufBacking->atomicMirror)
                    ? a->buffer : a->image->bufBacking;
                if (!tb->address) return 6;
                VkDescriptorAddressInfoEXT addrInfo = {
                    .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_ADDRESS_INFO_EXT,
                    .address = tb->address + a->image->bufViewOffset,
                    .range = a->image->bufViewBytes,
                    .format = a->image->fmt,
                };
                VkDescriptorGetInfoEXT gi = {
                    .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_GET_INFO_EXT,
                    .type = kind == RN_VK_UNIFORM_TEXEL_BUFFER
                        ? VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER : VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER,
                };
                if (kind == RN_VK_UNIFORM_TEXEL_BUFFER) gi.data.pUniformTexelBuffer = &addrInfo;
                else gi.data.pStorageTexelBuffer = &addrInfo;
                vk->GetDescriptorEXT(vk->dev, &gi, elemSize, elemDst);
                break;
            }
            case RN_VK_TESS_FACTORS:
            case RN_VK_VISIBLE_FUNC_TABLE:
            case RN_VK_INTERSECTION_FUNC_TABLE: {
                rn_vk_buffer *fb = a->buffer ? a->buffer : rn_vk_heap_synth_buffer(vk, kind, NULL);
                if (!fb || !fb->address) return 6;
                const uint64_t off = a->buffer ? a->offset : 0;
                if (off >= fb->size) return 4;
                VkDescriptorAddressInfoEXT addrInfo = {
                    .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_ADDRESS_INFO_EXT,
                    .address = fb->address + off,
                    .range = fb->size - off,
                };
                VkDescriptorGetInfoEXT gi = {
                    .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_GET_INFO_EXT,
                    .type = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
                    .data.pStorageBuffer = &addrInfo,
                };
                vk->GetDescriptorEXT(vk->dev, &gi, elemSize, elemDst);
                break;
            }
            case RN_VK_ACCELERATION_STRUCTURE: {
                if (!vk->accelerationStructure || !a->accel || !a->accel->deviceAddress) return 6;
                VkDescriptorGetInfoEXT gi = {
                    .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_GET_INFO_EXT,
                    .type = VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR,
                    .data.accelerationStructure = a->accel->deviceAddress,
                };
                vk->GetDescriptorEXT(vk->dev, &gi, elemSize, elemDst);
                break;
            }
            default:
                return 6;
            }
        }
        ai += cnt;
    }
    return 0;
}
