// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026 Helemen7 and RedNavi contributors

// Hardware Ray Tracing (VK_KHR_acceleration_structure + VK_KHR_ray_query)
// Included by RedNaviMTL/rn_vk.c after rn_vk_bindless.inc.

// struct rn_vk_accel_struct is defined in rn_vk.c above fill_writes.

static VkFormat rn_accel_vertex_format(uint32_t mtlFmt) {
    // MTLAttributeFormat / MTLVertexFormat common float/half vertex position formats.
    switch (mtlFmt) {
    case 30: return VK_FORMAT_R32G32B32_SFLOAT;    // Float3
    case 31: return VK_FORMAT_R32G32B32A32_SFLOAT; // Float4
    case 29: return VK_FORMAT_R32G32_SFLOAT;       // Float2
    case 25: return VK_FORMAT_R16G16_SFLOAT;       // Half2
    case 26: return VK_FORMAT_R16G16B16_SFLOAT;    // Half3 (fallback to RGBA16F if needed)
    case 27: return VK_FORMAT_R16G16B16A16_SFLOAT; // Half4
    default: return VK_FORMAT_R32G32B32_SFLOAT;
    }
}

static VkBuildAccelerationStructureFlagsKHR rn_accel_build_flags(uint32_t mtlUsage) {
    // Metal allows compacting any built acceleration structure regardless of usage flags.
    VkBuildAccelerationStructureFlagsKHR f = VK_BUILD_ACCELERATION_STRUCTURE_ALLOW_COMPACTION_BIT_KHR;
    if (mtlUsage & (1u << 0)) f |= VK_BUILD_ACCELERATION_STRUCTURE_ALLOW_UPDATE_BIT_KHR;      // Refit
    if (mtlUsage & (1u << 1)) f |= VK_BUILD_ACCELERATION_STRUCTURE_PREFER_FAST_BUILD_BIT_KHR; // PreferFastBuild
    else f |= VK_BUILD_ACCELERATION_STRUCTURE_PREFER_FAST_TRACE_BIT_KHR;
    return f;
}

static int rn_accel_fill_geoms(rn_vk *vk, const rn_vk_accel_build_desc *desc, int forBuild,
        VkAccelerationStructureGeometryKHR *geoms, uint32_t *primCounts,
        VkAccelerationStructureBuildRangeInfoKHR *ranges, rn_vk_buffer **outInstBuf, rn_vk_buffer **outXformBuf) {
    if (outInstBuf) *outInstBuf = NULL;
    if (outXformBuf) *outXformBuf = NULL;
    if (!desc || !desc->ngeoms || !desc->geoms) return 0;
    unsigned xformCount = 0;
    if (forBuild) {
        for (unsigned i = 0; i < desc->ngeoms; i++) {
            if (desc->geoms[i].kind == 0 && desc->geoms[i].transform_buf) xformCount++;
        }
    }
    rn_vk_buffer *xformBuf = NULL;
    uint8_t *xformDst = NULL;
    unsigned xformIdx = 0;
    if (xformCount > 0) {
        // 64 bytes per matrix guarantees 16-byte VkTransformMatrixKHR alignment for every geometry.
        xformBuf = rn_vk_buffer_create(vk, (size_t)xformCount * 64u);
        if (!xformBuf || !xformBuf->address || !(xformDst = (uint8_t *)rn_vk_buffer_contents(xformBuf))) {
            if (xformBuf) rn_vk_buffer_destroy(vk, xformBuf);
            return 0;
        }
        memset(xformDst, 0, (size_t)xformCount * 64u);
    }
    for (unsigned i = 0; i < desc->ngeoms; i++) {
        const rn_vk_accel_geom *g = &desc->geoms[i];
        memset(&geoms[i], 0, sizeof(geoms[i]));
        geoms[i].sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_KHR;
        if (g->opaque) geoms[i].flags |= VK_GEOMETRY_OPAQUE_BIT_KHR;
        if (g->no_dup_anyhit) geoms[i].flags |= VK_GEOMETRY_NO_DUPLICATE_ANY_HIT_INVOCATION_BIT_KHR;
        memset(&ranges[i], 0, sizeof(ranges[i]));
        if (g->kind == 0) {
            // Triangle geometry
            geoms[i].geometryType = VK_GEOMETRY_TYPE_TRIANGLES_KHR;
            VkAccelerationStructureGeometryTrianglesDataKHR *tri = &geoms[i].geometry.triangles;
            tri->sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_TRIANGLES_DATA_KHR;
            tri->vertexFormat = rn_accel_vertex_format(g->vertex_format);
            tri->vertexStride = g->vertex_stride ? g->vertex_stride : 12u;
            if (tri->vertexFormat == VK_FORMAT_R16G16B16_SFLOAT) {
                VkFormatProperties fp = {0};
                if (vk->GetPhysicalDeviceFormatProperties)
                    vk->GetPhysicalDeviceFormatProperties(vk->pd, VK_FORMAT_R16G16B16_SFLOAT, &fp);
                if (!(fp.bufferFeatures & VK_FORMAT_FEATURE_ACCELERATION_STRUCTURE_VERTEX_BUFFER_BIT_KHR)) {
                    // Never alias tightly packed 6-byte Half3 to 8-byte Half4 (OOB read on final vertex).
                    if (tri->vertexStride < 8u) goto fail;
                    tri->vertexFormat = VK_FORMAT_R16G16B16A16_SFLOAT;
                }
            }
            tri->maxVertex = g->max_vertex ? g->max_vertex : (g->prim_count * 3u);
            if (tri->maxVertex > 0) tri->maxVertex -= 1u;
            tri->indexType = g->index_type == 1 ? VK_INDEX_TYPE_UINT32 :
                             g->index_type == 2 ? VK_INDEX_TYPE_UINT16 : VK_INDEX_TYPE_NONE_KHR;
            if (forBuild) {
                if (!g->vertex_buf || !g->vertex_buf->address) goto fail;
                tri->vertexData.deviceAddress = g->vertex_buf->address + g->vertex_offset;
                if (tri->indexType != VK_INDEX_TYPE_NONE_KHR && g->index_buf && g->index_buf->address)
                    tri->indexData.deviceAddress = g->index_buf->address + g->index_offset;
                if (g->transform_buf) {
                    if (g->transform_offset > g->transform_buf->size || 48u > g->transform_buf->size - g->transform_offset)
                        goto fail;
                    const uint8_t *tsrc = (const uint8_t *)rn_vk_buffer_contents(g->transform_buf);
                    rn_vk_buffer *tstaging = NULL;
                    if (!tsrc) {
                        tstaging = rn_vk_upload_acquire(vk, 48u);
                        if (!tstaging || !rn_vk_buffer_copy(vk, g->transform_buf, g->transform_offset, tstaging, 0, 48u)) {
                            if (tstaging) rn_vk_upload_release(vk, tstaging);
                            goto fail;
                        }
                        tsrc = (const uint8_t *)rn_vk_buffer_contents(tstaging);
                    } else {
                        tsrc += g->transform_offset;
                    }
                    // Metal MTLPackedFloat4x3 (4 cols x 3 rows, 4-byte aligned) -> Vulkan VkTransformMatrixKHR (3 rows x 4 cols, 16-byte aligned).
                    float m[12];
                    memcpy(m, tsrc, 48u);
                    if (tstaging) rn_vk_upload_release(vk, tstaging);
                    VkTransformMatrixKHR *tm = (VkTransformMatrixKHR *)(xformDst + (size_t)xformIdx * 64u);
                    for (int row = 0; row < 3; row++) {
                        for (int col = 0; col < 4; col++)
                            tm->matrix[row][col] = m[col * 3 + row];
                    }
                    tri->transformData.deviceAddress = xformBuf->address + (uint64_t)xformIdx * 64u;
                    xformIdx++;
                }
            }
            primCounts[i] = g->prim_count;
            ranges[i].primitiveCount = g->prim_count;
        } else if (g->kind == 1) {
            // Bounding box (AABB) geometry
            geoms[i].geometryType = VK_GEOMETRY_TYPE_AABBS_KHR;
            VkAccelerationStructureGeometryAabbsDataKHR *ab = &geoms[i].geometry.aabbs;
            ab->sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_AABBS_DATA_KHR;
            ab->stride = g->vertex_stride ? g->vertex_stride : 24u;
            if (forBuild) {
                if (!g->vertex_buf || !g->vertex_buf->address) goto fail;
                ab->data.deviceAddress = g->vertex_buf->address + g->vertex_offset;
            }
            primCounts[i] = g->prim_count;
            ranges[i].primitiveCount = g->prim_count;
        } else {
            // TLAS Instances geometry: convert Metal instance descriptors into VkAccelerationStructureInstanceKHR.
            geoms[i].geometryType = VK_GEOMETRY_TYPE_INSTANCES_KHR;
            VkAccelerationStructureGeometryInstancesDataKHR *inst = &geoms[i].geometry.instances;
            inst->sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_INSTANCES_DATA_KHR;
            inst->arrayOfPointers = VK_FALSE;
            primCounts[i] = g->prim_count;
            ranges[i].primitiveCount = g->prim_count;
            if (forBuild && g->prim_count > 0) {
                if (!g->instance_buf) goto fail;
                const uint8_t *src = (const uint8_t *)rn_vk_buffer_contents(g->instance_buf);
                rn_vk_buffer *stagingSrc = NULL;
                const size_t stride = g->instance_stride ? g->instance_stride :
                    (g->instance_has_user_id == 2 ? 72u : (g->instance_has_user_id ? 68u : 64u));
                const size_t readBytes = (size_t)g->prim_count * stride;
                if (!src) {
                    if (g->instance_offset >= g->instance_buf->size) goto fail;
                    const size_t avail = g->instance_buf->size - (size_t)g->instance_offset;
                    if (readBytes > avail) goto fail;
                    const size_t copyLen = readBytes;
                    stagingSrc = rn_vk_upload_acquire(vk, copyLen);
                    if (!stagingSrc || !rn_vk_buffer_copy(vk, g->instance_buf, g->instance_offset, stagingSrc, 0, copyLen)) {
                        if (stagingSrc) rn_vk_upload_release(vk, stagingSrc);
                        goto fail;
                    }
                    src = (const uint8_t *)rn_vk_buffer_contents(stagingSrc);
                } else {
                    if (g->instance_offset >= g->instance_buf->size) goto fail;
                    src += g->instance_offset;
                }
                const size_t srcAvail = stagingSrc ? stagingSrc->size : (g->instance_buf->size - (size_t)g->instance_offset);
                if (g->prim_count > 0 && (((size_t)(g->prim_count - 1u) * stride + 64u) > srcAvail)) {
                    if (stagingSrc) rn_vk_upload_release(vk, stagingSrc);
                    goto fail;
                }
                const size_t needBytes = (size_t)g->prim_count * sizeof(VkAccelerationStructureInstanceKHR);
                rn_vk_buffer *vkInst = rn_vk_buffer_create(vk, needBytes);
                if (!vkInst || !vkInst->address) {
                    if (vkInst) rn_vk_buffer_destroy(vk, vkInst);
                    if (stagingSrc) rn_vk_upload_release(vk, stagingSrc);
                    goto fail;
                }
                VkAccelerationStructureInstanceKHR *dst = (VkAccelerationStructureInstanceKHR *)rn_vk_buffer_contents(vkInst);
                memset(dst, 0, needBytes);
                for (uint32_t k = 0; k < g->prim_count; k++) {
                    const size_t off = (size_t)k * stride;
                    const float *m = (const float *)(src + off);
                    // Metal MTLPackedFloat4x3 is 4 columns x 3 rows -> transpose into Vulkan 3 rows x 4 columns.
                    for (int row = 0; row < 3; row++) {
                        for (int col = 0; col < 4; col++)
                            dst[k].transform.matrix[row][col] = m[col * 3 + row];
                    }
                    uint32_t opts = 0, mask = 0, sbtOff = 0, asIdx = 0, userId = k;
                    uint64_t refAddr = 0;
                    memcpy(&opts, src + off + 48, 4);
                    memcpy(&mask, src + off + 52, 4);
                    memcpy(&sbtOff, src + off + 56, 4);
                    if (g->instance_has_user_id == 2) {
                        // MTLIndirectAccelerationStructureInstanceDescriptor: userID at +60, MTLResourceID (BDA) at +64
                        memcpy(&userId, src + off + 60, 4);
                        if (off + 72u <= srcAvail) memcpy(&refAddr, src + off + 64, 8);
                    } else {
                        memcpy(&asIdx, src + off + 60, 4);
                        if (g->instance_has_user_id == 1 && stride >= 68u && off + 68u <= srcAvail)
                            memcpy(&userId, src + off + 64, 4);
                        if (g->blas_addrs && asIdx < g->nblas_addrs) refAddr = g->blas_addrs[asIdx];
                    }
                    VkGeometryInstanceFlagsKHR flags = 0;
                    if (opts & (1u << 0)) flags |= VK_GEOMETRY_INSTANCE_TRIANGLE_FACING_CULL_DISABLE_BIT_KHR;
                    if (opts & (1u << 1)) flags |= VK_GEOMETRY_INSTANCE_TRIANGLE_FLIP_FACING_BIT_KHR;
                    if (opts & (1u << 2)) flags |= VK_GEOMETRY_INSTANCE_FORCE_OPAQUE_BIT_KHR;
                    if (opts & (1u << 3)) flags |= VK_GEOMETRY_INSTANCE_FORCE_NO_OPAQUE_BIT_KHR;
                    dst[k].instanceCustomIndex = userId & 0x00ffffffu;
                    dst[k].mask = mask & 0xffu;
                    dst[k].instanceShaderBindingTableRecordOffset = sbtOff & 0x00ffffffu;
                    dst[k].flags = flags & 0xffu;
                    dst[k].accelerationStructureReference = refAddr;
                }
                if (stagingSrc) rn_vk_upload_release(vk, stagingSrc);
                inst->data.deviceAddress = vkInst->address;
                if (outInstBuf) *outInstBuf = vkInst;
            }
        }
    }
    if (outXformBuf) *outXformBuf = xformBuf;
    return 1;
fail:
    if (outInstBuf && *outInstBuf) { rn_vk_buffer_destroy(vk, *outInstBuf); *outInstBuf = NULL; }
    if (xformBuf) rn_vk_buffer_destroy(vk, xformBuf);
    return 0;
}

int rn_vk_accel_get_sizes(rn_vk *vk, const rn_vk_accel_build_desc *desc, rn_vk_accel_sizes *out) {
    if (!out) return 1;
    memset(out, 0, sizeof(*out));
    if (!vk || !vk->accelerationStructure || !vk->GetAccelerationStructureBuildSizesKHR || !desc || !desc->ngeoms) return 1;
    VkAccelerationStructureGeometryKHR *geoms = calloc(desc->ngeoms, sizeof(*geoms));
    uint32_t *primCounts = calloc(desc->ngeoms, sizeof(*primCounts));
    VkAccelerationStructureBuildRangeInfoKHR *ranges = calloc(desc->ngeoms, sizeof(*ranges));
    if (!geoms || !primCounts || !ranges) { free(geoms); free(primCounts); free(ranges); return 1; }
    int ok = rn_accel_fill_geoms(vk, desc, 0, geoms, primCounts, ranges, NULL, NULL);
    if (ok) {
        VkAccelerationStructureBuildGeometryInfoKHR bgi = {
            .sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_GEOMETRY_INFO_KHR,
            .type = desc->is_tlas ? VK_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL_KHR : VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR,
            .flags = rn_accel_build_flags(desc->flags),
            .mode = VK_BUILD_ACCELERATION_STRUCTURE_MODE_BUILD_KHR,
            .geometryCount = desc->ngeoms,
            .pGeometries = geoms,
        };
        VkAccelerationStructureBuildSizesInfoKHR sizes = {
            .sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_SIZES_INFO_KHR,
        };
        vk->GetAccelerationStructureBuildSizesKHR(vk->dev, VK_ACCELERATION_STRUCTURE_BUILD_TYPE_DEVICE_KHR, &bgi, primCounts, &sizes);
        out->accel_size = sizes.accelerationStructureSize ? sizes.accelerationStructureSize : 256u;
        out->build_scratch_size = sizes.buildScratchSize ? sizes.buildScratchSize : 256u;
        out->refit_scratch_size = sizes.updateScratchSize ? sizes.updateScratchSize : 256u;
    }
    free(geoms); free(primCounts); free(ranges);
    return ok ? 0 : 1;
}

rn_vk_accel_struct *rn_vk_accel_create(rn_vk *vk, uint64_t size, int is_tlas) {
    if (!vk || !vk->accelerationStructure || !vk->CreateAccelerationStructureKHR) return NULL;
    if (size < 256u) size = 256u;
    size = (size + 255ull) & ~255ull;
    rn_vk_accel_struct *as = calloc(1, sizeof(*as));
    if (!as) return NULL;
    as->storage = rn_vk_buffer_create(vk, (size_t)size);
    if (!as->storage) { free(as); return NULL; }
    VkAccelerationStructureCreateInfoKHR ci = {
        .sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_CREATE_INFO_KHR,
        .buffer = as->storage->buf,
        .offset = 0,
        .size = size,
        .type = is_tlas == 2 ? VK_ACCELERATION_STRUCTURE_TYPE_GENERIC_KHR :
                (is_tlas ? VK_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL_KHR : VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR),
    };
    if (vk->CreateAccelerationStructureKHR(vk->dev, &ci, NULL, &as->handle) != VK_SUCCESS) {
        rn_vk_buffer_destroy(vk, as->storage);
        free(as);
        return NULL;
    }
    VkAccelerationStructureDeviceAddressInfoKHR dai = {
        .sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_DEVICE_ADDRESS_INFO_KHR,
        .accelerationStructure = as->handle,
    };
    as->deviceAddress = vk->GetAccelerationStructureDeviceAddressKHR(vk->dev, &dai);
    as->size = size;
    as->isTlas = is_tlas ? 1u : 0u;
    return as;
}

void rn_vk_accel_destroy(rn_vk *vk, rn_vk_accel_struct *as) {
    if (!as) return;
    if (vk && !vk->quarantined && as->handle && vk->DestroyAccelerationStructureKHR)
        vk->DestroyAccelerationStructureKHR(vk->dev, as->handle, NULL);
    if (vk && as->storage) rn_vk_buffer_destroy(vk, as->storage);
    free(as);
}

uint64_t rn_vk_accel_gpu_address(const rn_vk_accel_struct *as) { return as ? as->deviceAddress : 0; }
uint64_t rn_vk_accel_size(const rn_vk_accel_struct *as) { return as ? as->size : 0; }

struct rn_vk_accel_batch {
    rn_vk *vk;
    VkCommandPool pool;
    VkCommandBuffer cb;
    uint32_t opCount;
    rn_vk_buffer **tempBufs;
    uint32_t tempBufCount, tempBufCap;
    VkQueryPool *tempQueries;
    uint32_t tempQueryCount, tempQueryCap;
    int preBarrierDone;
};

static int rn_accel_batch_defer_buf(rn_vk_accel_batch *b, rn_vk_buffer *buf) {
    if (!buf) return 1;
    if (b->tempBufCount == b->tempBufCap) {
        const uint32_t ncap = b->tempBufCap ? b->tempBufCap * 2u : 16u;
        rn_vk_buffer **nb = realloc(b->tempBufs, ncap * sizeof(*nb));
        if (!nb) return 0;
        b->tempBufs = nb;
        b->tempBufCap = ncap;
    }
    b->tempBufs[b->tempBufCount++] = buf;
    return 1;
}

static int rn_accel_batch_defer_query(rn_vk_accel_batch *b, VkQueryPool qp) {
    if (!qp) return 1;
    if (b->tempQueryCount == b->tempQueryCap) {
        const uint32_t ncap = b->tempQueryCap ? b->tempQueryCap * 2u : 8u;
        VkQueryPool *nq = realloc(b->tempQueries, ncap * sizeof(*nq));
        if (!nq) return 0;
        b->tempQueries = nq;
        b->tempQueryCap = ncap;
    }
    b->tempQueries[b->tempQueryCount++] = qp;
    return 1;
}

static int rn_accel_finish_pool(rn_vk *vk, VkCommandPool pool, VkCommandBuffer cb) {
    if (vk->EndCommandBuffer(cb) != VK_SUCCESS) {
        vk->DestroyCommandPool(vk->dev, pool, NULL);
        return 1;
    }
    lock_submit(vk);
    VkFence fence = fence_acquire(vk);
    if (fence == VK_NULL_HANDLE) {
        unlock_submit(vk);
        vk->DestroyCommandPool(vk->dev, pool, NULL);
        return 1;
    }
    uint64_t serial = 0;
    VkResult sr = submit_command(vk, "accel", cb, fence, &serial);
    VkResult wr = VK_SUCCESS;
    if (sr == VK_SUCCESS) {
        wr = vk->WaitForFences(vk->dev, 1, &fence, VK_TRUE, submit_timeout_ns);
        if (wr != VK_SUCCESS) {
            if (wr == VK_TIMEOUT) {
                wr = vk->WaitForFences(vk->dev, 1, &fence, VK_TRUE, recovery_timeout_ns);
            }
            if (wr != VK_SUCCESS) {
                vk->deviceFailed = 1;
                if (wr != VK_ERROR_DEVICE_LOST) vk->quarantined = 1;
                sr = wr;
            }
        }
        if (wr == VK_SUCCESS && serial)
            advance_completed_serial(vk, serial);
    }
    if (wr == VK_SUCCESS) {
        fence_release(vk, fence, sr == VK_SUCCESS);
    } else if (sr != VK_SUCCESS && wr == VK_ERROR_DEVICE_LOST) {
        fence_release(vk, fence, 0);
    }
    unlock_submit(vk);
    if (wr == VK_SUCCESS) {
        vk->DestroyCommandPool(vk->dev, pool, NULL);
    }
    return sr == VK_SUCCESS ? 0 : 1;
}

rn_vk_accel_batch *rn_vk_accel_batch_begin(rn_vk *vk) {
    if (!vk || !vk->accelerationStructure || !vk->CmdBuildAccelerationStructuresKHR ||
        atomic_load_explicit(&vk->quarantined, memory_order_acquire))
        return NULL;
    rn_vk_accel_batch *b = calloc(1, sizeof(*b));
    if (!b) return NULL;
    b->vk = vk;
    VkCommandPoolCreateInfo cpci = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
        .flags = VK_COMMAND_POOL_CREATE_TRANSIENT_BIT,
        .queueFamilyIndex = vk->family,
    };
    if (vk->CreateCommandPool(vk->dev, &cpci, NULL, &b->pool) != VK_SUCCESS) {
        free(b);
        return NULL;
    }
    VkCommandBufferAllocateInfo ai = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
        .commandPool = b->pool, .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 1,
    };
    VkCommandBufferBeginInfo bi = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
        .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT,
    };
    if (vk->AllocateCommandBuffers(vk->dev, &ai, &b->cb) != VK_SUCCESS ||
        vk->BeginCommandBuffer(b->cb, &bi) != VK_SUCCESS) {
        vk->DestroyCommandPool(vk->dev, b->pool, NULL);
        free(b);
        return NULL;
    }
    return b;
}

int rn_vk_accel_batch_build(rn_vk_accel_batch *batch, rn_vk_accel_struct *dst, rn_vk_accel_struct *src_refit,
                            const rn_vk_accel_build_desc *desc, rn_vk_buffer *scratch, uint64_t scratch_off) {
    if (!batch || !batch->vk || !dst || !desc || !desc->ngeoms) return 1;
    rn_vk *vk = batch->vk;
    VkAccelerationStructureGeometryKHR *geoms = calloc(desc->ngeoms, sizeof(*geoms));
    uint32_t *primCounts = calloc(desc->ngeoms, sizeof(*primCounts));
    VkAccelerationStructureBuildRangeInfoKHR *ranges = calloc(desc->ngeoms, sizeof(*ranges));
    rn_vk_buffer *instBuf = NULL;
    rn_vk_buffer *xformBuf = NULL;
    rn_vk_buffer *ownScratch = NULL;
    int rc = 1;
    if (!geoms || !primCounts || !ranges) goto cleanup;
    if (!rn_accel_fill_geoms(vk, desc, 1, geoms, primCounts, ranges, &instBuf, &xformBuf)) goto cleanup;
    rn_vk_accel_sizes sz = {0};
    uint64_t needScratch = 256u;
    if (rn_vk_accel_get_sizes(vk, desc, &sz) == 0) {
        uint64_t q = src_refit ? sz.refit_scratch_size : sz.build_scratch_size;
        if (q > needScratch) needScratch = q;
    }
    uint64_t scratchAddr = 0;
    if (scratch && scratch->address && scratch_off <= scratch->size &&
        needScratch <= scratch->size - scratch_off &&
        ((scratch->address + scratch_off) & 255ull) == 0) {
        scratchAddr = scratch->address + scratch_off;
    } else {
        ownScratch = rn_vk_buffer_create(vk, (size_t)(needScratch + 256u));
        if (ownScratch && ownScratch->address)
            scratchAddr = (ownScratch->address + 255ull) & ~255ull;
    }
    if (!scratchAddr) goto cleanup;
    if (!batch->preBarrierDone) {
        rn_cmd_mem_barrier2(vk, batch->cb,
            VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT | VK_PIPELINE_STAGE_2_HOST_BIT,
            VK_ACCESS_2_MEMORY_WRITE_BIT | VK_ACCESS_2_HOST_WRITE_BIT,
            VK_PIPELINE_STAGE_2_ACCELERATION_STRUCTURE_BUILD_BIT_KHR,
            VK_ACCESS_2_ACCELERATION_STRUCTURE_READ_BIT_KHR | VK_ACCESS_2_ACCELERATION_STRUCTURE_WRITE_BIT_KHR | VK_ACCESS_2_SHADER_READ_BIT, 0);
        batch->preBarrierDone = 1;
    } else {
        // Order scratch reuse and BLAS->TLAS dependencies between batched AS ops.
        rn_cmd_mem_barrier2(vk, batch->cb,
            VK_PIPELINE_STAGE_2_ACCELERATION_STRUCTURE_BUILD_BIT_KHR,
            VK_ACCESS_2_ACCELERATION_STRUCTURE_WRITE_BIT_KHR | VK_ACCESS_2_MEMORY_WRITE_BIT,
            VK_PIPELINE_STAGE_2_ACCELERATION_STRUCTURE_BUILD_BIT_KHR,
            VK_ACCESS_2_ACCELERATION_STRUCTURE_READ_BIT_KHR | VK_ACCESS_2_ACCELERATION_STRUCTURE_WRITE_BIT_KHR | VK_ACCESS_2_MEMORY_READ_BIT, 0);
    }
    VkAccelerationStructureBuildGeometryInfoKHR bgi = {
        .sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_GEOMETRY_INFO_KHR,
        .type = desc->is_tlas ? VK_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL_KHR : VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR,
        .flags = rn_accel_build_flags(desc->flags),
        .mode = src_refit ? VK_BUILD_ACCELERATION_STRUCTURE_MODE_UPDATE_KHR : VK_BUILD_ACCELERATION_STRUCTURE_MODE_BUILD_KHR,
        .srcAccelerationStructure = src_refit ? src_refit->handle : VK_NULL_HANDLE,
        .dstAccelerationStructure = dst->handle,
        .geometryCount = desc->ngeoms,
        .pGeometries = geoms,
        .scratchData = {.deviceAddress = scratchAddr},
    };
    const VkAccelerationStructureBuildRangeInfoKHR *pRange = ranges;
    vk->CmdBuildAccelerationStructuresKHR(batch->cb, 1, &bgi, &pRange);
    batch->opCount++;
    if (instBuf && rn_accel_batch_defer_buf(batch, instBuf)) instBuf = NULL;
    if (xformBuf && rn_accel_batch_defer_buf(batch, xformBuf)) xformBuf = NULL;
    if (ownScratch && rn_accel_batch_defer_buf(batch, ownScratch)) ownScratch = NULL;
    rc = 0;
cleanup:
    if (instBuf) rn_vk_buffer_destroy(vk, instBuf);
    if (xformBuf) rn_vk_buffer_destroy(vk, xformBuf);
    if (ownScratch) rn_vk_buffer_destroy(vk, ownScratch);
    free(geoms); free(primCounts); free(ranges);
    return rc;
}

int rn_vk_accel_batch_copy(rn_vk_accel_batch *batch, rn_vk_accel_struct *src, rn_vk_accel_struct *dst, int compact) {
    if (!batch || !batch->vk || !batch->vk->CmdCopyAccelerationStructureKHR || !src || !dst) return 1;
    rn_vk *vk = batch->vk;
    if (batch->opCount) {
        rn_cmd_mem_barrier2(vk, batch->cb,
            VK_PIPELINE_STAGE_2_ACCELERATION_STRUCTURE_BUILD_BIT_KHR,
            VK_ACCESS_2_ACCELERATION_STRUCTURE_WRITE_BIT_KHR,
            VK_PIPELINE_STAGE_2_ACCELERATION_STRUCTURE_BUILD_BIT_KHR,
            VK_ACCESS_2_ACCELERATION_STRUCTURE_READ_BIT_KHR | VK_ACCESS_2_ACCELERATION_STRUCTURE_WRITE_BIT_KHR, 0);
    }
    VkCopyAccelerationStructureInfoKHR ci = {
        .sType = VK_STRUCTURE_TYPE_COPY_ACCELERATION_STRUCTURE_INFO_KHR,
        .src = src->handle,
        .dst = dst->handle,
        .mode = compact ? VK_COPY_ACCELERATION_STRUCTURE_MODE_COMPACT_KHR : VK_COPY_ACCELERATION_STRUCTURE_MODE_CLONE_KHR,
    };
    vk->CmdCopyAccelerationStructureKHR(batch->cb, &ci);
    batch->opCount++;
    return 0;
}

int rn_vk_accel_batch_write_compacted_size(rn_vk_accel_batch *batch, rn_vk_accel_struct *as, rn_vk_buffer *dst, uint64_t offset, int size32) {
    if (!batch || !batch->vk || !as || !dst || !dst->buf) return 1;
    rn_vk *vk = batch->vk;
    const size_t need = size32 ? 4u : 8u;
    if (offset > dst->size || need > dst->size - offset || (offset & 3ull)) return 1;
    if (vk->CmdWriteAccelerationStructuresPropertiesKHR && vk->CmdCopyQueryPoolResults && vk->CreateQueryPool) {
        VkQueryPool qp = VK_NULL_HANDLE;
        VkQueryPoolCreateInfo qci = {
            .sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO,
            .queryType = VK_QUERY_TYPE_ACCELERATION_STRUCTURE_COMPACTED_SIZE_KHR,
            .queryCount = 1,
        };
        if (vk->CreateQueryPool(vk->dev, &qci, NULL, &qp) == VK_SUCCESS) {
            if (!rn_accel_batch_defer_query(batch, qp)) {
                vk->DestroyQueryPool(vk->dev, qp, NULL);
                return 1;
            }
            if (batch->opCount) {
                rn_cmd_mem_barrier2(vk, batch->cb,
                    VK_PIPELINE_STAGE_2_ACCELERATION_STRUCTURE_BUILD_BIT_KHR,
                    VK_ACCESS_2_ACCELERATION_STRUCTURE_WRITE_BIT_KHR,
                    VK_PIPELINE_STAGE_2_ACCELERATION_STRUCTURE_BUILD_BIT_KHR,
                    VK_ACCESS_2_ACCELERATION_STRUCTURE_READ_BIT_KHR, 0);
            }
            vk->CmdResetQueryPool(batch->cb, qp, 0, 1);
            vk->CmdWriteAccelerationStructuresPropertiesKHR(batch->cb, 1, &as->handle,
                VK_QUERY_TYPE_ACCELERATION_STRUCTURE_COMPACTED_SIZE_KHR, qp, 0);
            vk->CmdCopyQueryPoolResults(batch->cb, qp, 0, 1, dst->buf, offset, need,
                (size32 ? 0u : VK_QUERY_RESULT_64_BIT) | VK_QUERY_RESULT_WAIT_BIT);
            batch->opCount++;
            return 0;
        }
    }
    // Fallback when query copy is unavailable: write uncompacted size via CmdFillBuffer/CmdUpdateBuffer-equivalent staging.
    uint8_t *ptr = (uint8_t *)rn_vk_buffer_contents(dst);
    if (ptr) {
        if (size32) { uint32_t v = (uint32_t)as->size; memcpy(ptr + offset, &v, 4); }
        else { uint64_t v = as->size; memcpy(ptr + offset, &v, 8); }
        return 0;
    }
    return 1;
}

int rn_vk_accel_batch_finish(rn_vk_accel_batch *batch, int commit) {
    if (!batch) return 1;
    rn_vk *vk = batch->vk;
    int rc = 0;
    if (commit && batch->opCount > 0) {
        rn_cmd_mem_barrier2(vk, batch->cb,
            VK_PIPELINE_STAGE_2_ACCELERATION_STRUCTURE_BUILD_BIT_KHR | VK_PIPELINE_STAGE_2_COPY_BIT,
            VK_ACCESS_2_ACCELERATION_STRUCTURE_WRITE_BIT_KHR | VK_ACCESS_2_TRANSFER_WRITE_BIT,
            VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT | VK_PIPELINE_STAGE_2_HOST_BIT,
            VK_ACCESS_2_ACCELERATION_STRUCTURE_READ_BIT_KHR | VK_ACCESS_2_SHADER_READ_BIT |
            VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_HOST_READ_BIT, 0);
        rc = rn_accel_finish_pool(vk, batch->pool, batch->cb);
    } else {
        vk->EndCommandBuffer(batch->cb);
        vk->DestroyCommandPool(vk->dev, batch->pool, NULL);
    }
    const int quarantined = atomic_load_explicit(&vk->quarantined, memory_order_acquire);
    if (!quarantined) {
        for (uint32_t i = 0; i < batch->tempQueryCount; i++)
            if (batch->tempQueries[i]) vk->DestroyQueryPool(vk->dev, batch->tempQueries[i], NULL);
        for (uint32_t i = 0; i < batch->tempBufCount; i++)
            if (batch->tempBufs[i]) rn_vk_buffer_destroy(vk, batch->tempBufs[i]);
    }
    free(batch->tempQueries);
    free(batch->tempBufs);
    free(batch);
    return rc;
}

int rn_vk_accel_build(rn_vk *vk, rn_vk_accel_struct *dst, rn_vk_accel_struct *src_refit,
                      const rn_vk_accel_build_desc *desc, rn_vk_buffer *scratch, uint64_t scratch_off) {
    rn_vk_accel_batch *b = rn_vk_accel_batch_begin(vk);
    if (!b) return 1;
    int rc = rn_vk_accel_batch_build(b, dst, src_refit, desc, scratch, scratch_off);
    int frc = rn_vk_accel_batch_finish(b, rc == 0);
    return (rc || frc) ? 1 : 0;
}

int rn_vk_accel_copy(rn_vk *vk, rn_vk_accel_struct *src, rn_vk_accel_struct *dst, int compact) {
    rn_vk_accel_batch *b = rn_vk_accel_batch_begin(vk);
    if (!b) return 1;
    int rc = rn_vk_accel_batch_copy(b, src, dst, compact);
    int frc = rn_vk_accel_batch_finish(b, rc == 0);
    return (rc || frc) ? 1 : 0;
}

int rn_vk_accel_write_compacted_size(rn_vk *vk, rn_vk_accel_struct *as, rn_vk_buffer *dst, uint64_t offset, int size32) {
    if (!vk || !vk->accelerationStructure || !as || !dst) return 1;
    rn_vk_accel_batch *b = rn_vk_accel_batch_begin(vk);
    if (!b) return 1;
    int rc = rn_vk_accel_batch_write_compacted_size(b, as, dst, offset, size32);
    int frc = rn_vk_accel_batch_finish(b, rc == 0);
    return (rc || frc) ? 1 : 0;
}
