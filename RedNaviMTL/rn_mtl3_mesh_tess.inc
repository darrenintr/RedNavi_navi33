// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026 Helemen7 and RedNavi contributors

// Metal 2/3 Tessellation (post-tessellation vertex + patch draws) and Mesh/Object Shaders
// (MTLMeshRenderPipelineDescriptor, setObject*/setMesh*, drawMeshThreadgroups*/drawMeshThreads*).

static rn_vk_render *rn_mesh_render_for_draw(RedNaviMTLRenderPipelineState *p, const RNDraw *d,
        const rn_vk_color_layout *colors) {
    rn_vk *vk = rn_vk_shared();
    if (!vk || p->dead || !p->isMesh) return NULL;
    const BOOL dynRenderState = rn_vk_supports_dynamic_render_state(vk) != 0;
    uint32_t objL[3] = {
        d->objLocal[0] ? d->objLocal[0] : 1u,
        d->objLocal[1] ? d->objLocal[1] : 1u,
        d->objLocal[2] ? d->objLocal[2] : 1u,
    };
    uint32_t meshL[3] = {
        d->meshLocal[0] ? d->meshLocal[0] : 1u,
        d->meshLocal[1] ? d->meshLocal[1] : 1u,
        d->meshLocal[2] ? d->meshLocal[2] : 1u,
    };
    const uint32_t keyCull = dynRenderState ? 0u : (uint32_t)d->cull;
    const uint32_t keyCw = dynRenderState ? 1u : (d->clockwise ? 1u : 0u);
    const uint32_t keyDclamp = (dynRenderState && rn_vk_supports_dynamic_depth_clamp(vk)) ? 0u : (d->depthClamp ? 1u : 0u);
    const uint32_t keyPline = (dynRenderState && rn_vk_supports_dynamic_polygon_mode(vk)) ? 0u : (d->polygonLine ? 1u : 0u);
    rn_vk_depth_state keyDepth = {.depth_compare = MTLCompareFunctionAlways};
    if (!dynRenderState && p->depthFormat) keyDepth = d->depth;
    struct {
        uint32_t obj[3], mesh[3];
        uint32_t cull, cw, dclamp, pline, mvp, map, cnt;
        int fmts[8];
        rn_vk_depth_state ds;
    } k = {
        .obj = {objL[0], objL[1], objL[2]},
        .mesh = {meshL[0], meshL[1], meshL[2]},
        .cull = keyCull, .cw = keyCw,
        .dclamp = keyDclamp, .pline = keyPline,
        .mvp = (d->nviewports > 1 || d->nscissors > 1) ? 1u : 0u,
        .map = colors ? colors->mapping : RN_VK_COLOR_MAP_IDENTITY,
        .cnt = colors ? colors->count : 0u,
        .ds = keyDepth,
    };
    if (colors) memcpy(k.fmts, colors->formats, sizeof(k.fmts));
    NSData *keyData = [NSData dataWithBytes:&k length:sizeof(k)];
    @synchronized (p) {
        NSValue *hit = p->meshVariants[keyData];
        if (hit) return (rn_vk_render *)hit.pointerValue;
        rn_vk_render_desc desc;
        memset(&desc, 0, sizeof(desc));
        desc.ts = p->tsSpv.bytes; desc.ts_bytes = p->tsSpv.length;
        desc.ms = p->msSpv.bytes; desc.ms_bytes = p->msSpv.length;
        desc.fs = p->spv[1].bytes; desc.fs_bytes = p->spv[1].length;
        desc.nvbind = p->n[0]; desc.vbinds = p->binds[0];
        desc.nfbind = p->n[1]; desc.fbinds = p->binds[1];
        desc.ntargets = p->nt;
        desc.cull_mode = keyCull; desc.front_clockwise = keyCw ? 1 : 0;
        desc.samples = p->samples; desc.depth_stencil_format = p->depthFormat;
        desc.depth = keyDepth; desc.depth_format = p->dfmt;
        desc.depth_clamp = keyDclamp ? 1 : 0;
        desc.polygon_line = keyPline ? 1 : 0;
        desc.alpha_to_coverage = p->alphaToCoverage ? 1 : 0;
        desc.alpha_to_one = p->alphaToOne ? 1 : 0;
        desc.rasterizer_discard = p->rasterizerDiscard ? 1 : 0;
        desc.multi_viewport = k.mvp ? 1 : 0;
        desc.attachmentless = p->attachmentless ? 1 : 0;
        desc.dynamic_state = dynRenderState ? 1 : 0;
        desc.uses_heap = p->usesHeap ? 1 : 0;
        desc.vs_push_bytes = p->stagePushBytes[0];
        desc.fs_push_bytes = p->stagePushBytes[1];
        desc.nvs_push_fields = p->npushFields[0];
        desc.vs_push_fields = p->npushFields[0] ? p->pushFields[0] : NULL;
        desc.nfs_push_fields = p->npushFields[1];
        desc.fs_push_fields = p->npushFields[1] ? p->pushFields[1] : NULL;
        memcpy(desc.obj_local_spec_ids, p->objLocalSpecIds, sizeof(desc.obj_local_spec_ids));
        memcpy(desc.obj_local, objL, sizeof(desc.obj_local));
        memcpy(desc.mesh_local_spec_ids, p->meshLocalSpecIds, sizeof(desc.mesh_local_spec_ids));
        memcpy(desc.mesh_local, meshL, sizeof(desc.mesh_local));
        desc.unified_set0 = 1;
        for (unsigned i = 0; i < p->nt; i++) { desc.target_formats[i] = p->tfmt[i]; desc.blend[i] = p->blend[i]; }
        rn_vk_render *res = colors ? rn_vk_render_create_mapped(vk, &desc, colors) : rn_vk_render_create(vk, &desc);
        if (res) {
            if (!p->meshVariants) p->meshVariants = [NSMutableDictionary new];
            p->meshVariants[keyData] = [NSValue valueWithPointer:res];
        }
        return res;
    }
}

// Pack unified Set 0 arguments across Vertex/Eval (0), Fragment (1), Object (2), and Mesh (3)
// stages plus synthetic tessellation factor/index buffers.
static NSString *rn_bind_unified_set0(rn_vk *vk, rn_vk_render_batch *batch,
        RedNaviMTLRenderPipelineState *p, const RNDraw *d,
        const rn_vk_target tg[8], unsigned nt,
        rn_vk_arg outArgs[RN_VK_MAX_BINDINGS], NSMutableArray<NSValue *> *temps) {
    unsigned aip = 0;
    for (unsigned i = 0; i < p->n[0]; i++) {
        const unsigned cnt = p->count[0][i] ? p->count[0][i] : 1u;
        const unsigned rawKind = p->kind[0][i];
        const unsigned k = rawKind & 0xffu;
        const unsigned rawMi = p->mi[0][i];
        const unsigned stageTag = rawMi >> RN_AIR_STAGE_SHIFT;
        const unsigned slot = rawMi & 0xffffu;
        if (k == RN_VK_TESS_FACTORS) {
            RedNaviMTLBuffer *tb = (slot == 0) ? d->tessFactorBuf : (slot == 1) ? d->patchIndexBuf : d->ctrlPtIndexBuf;
            const uint64_t toff = (slot == 0) ? d->tessFactorOff : (slot == 1) ? d->patchIndexOff : d->ctrlPtIndexOff;
            if (tb && tb->b) {
                outArgs[aip] = (rn_vk_arg){.buffer = tb->b, .offset = toff};
            } else {
                outArgs[aip] = (rn_vk_arg){0};
            }
            aip += cnt;
            continue;
        }
        if (k == RN_VK_TILE_ATTACHMENT) {
            if (slot >= nt || !tg[slot].image)
                return [NSString stringWithFormat:@"reads tile attachment %u, the pass has %u", slot, nt];
            outArgs[aip] = (rn_vk_arg){.image = tg[slot].image};
            aip += cnt;
            continue;
        }
        uint32_t bMask = 0, byMask = 0, aMask = 0;
        rn_tex_mask tMask = 0;
        uint16_t sMask = 0;
        RedNaviMTLBuffer *const *bArr = NULL;
        const uint64_t *oArr = NULL;
        const void *const *byArr = NULL;
        const uint32_t *blArr = NULL;
        RedNaviMTLTexture *const *tArr = NULL;
        RedNaviMTLSamplerState *const *sArr = NULL;
        RedNaviMTLAccelerationStructure *const *aArr = NULL;
        const BOOL *hlArr = NULL;
        const float *lminArr = NULL, *lmaxArr = NULL;
        if (stageTag == 0 || stageTag == 1) {
            bMask = d->bufMask[stageTag]; byMask = d->bytesMask[stageTag];
            tMask = d->texMask[stageTag]; sMask = d->sampMask[stageTag];
            aMask = d->accelMask[stageTag];
            bArr = d->bufs[stageTag]; oArr = d->offs[stageTag];
            byArr = d->bytesPtr[stageTag]; blArr = d->bytesLen[stageTag];
            tArr = d->texs[stageTag]; sArr = d->samps[stageTag];
            aArr = d->accels[stageTag];
            hlArr = d->hasSampLod[stageTag]; lminArr = d->sampLodMin[stageTag]; lmaxArr = d->sampLodMax[stageTag];
        } else if (d->meshState && (stageTag == 2 || stageTag == 3)) {
            const unsigned mi = stageTag - 2u;
            RNMeshStageState *ms = d->meshState;
            bMask = ms->bufMask[mi]; byMask = ms->bytesMask[mi];
            tMask = ms->texMask[mi]; sMask = ms->sampMask[mi];
            aMask = ms->accelMask[mi];
            bArr = ms->bufs[mi]; oArr = ms->offs[mi];
            byArr = ms->bytesPtr[mi]; blArr = ms->bytesLen[mi];
            tArr = ms->texs[mi]; sArr = ms->samps[mi];
            aArr = ms->accels[mi];
            hlArr = ms->hasSampLod[mi]; lminArr = ms->sampLodMin[mi]; lmaxArr = ms->sampLodMax[mi];
        }
        unsigned oneKind = rawKind, oneMi = slot, oneCnt = cnt;
        NSString *why = rn_bind_args(vk, batch, 1, &oneKind, &oneMi, &oneCnt,
            bMask, byMask, tMask, sMask, aMask,
            (RedNaviMTLBuffer *__unsafe_unretained *)bArr, oArr, byArr, blArr,
            (RedNaviMTLTexture *__unsafe_unretained *)tArr,
            (RedNaviMTLSamplerState *__unsafe_unretained *)sArr,
            (id __unsafe_unretained const *)aArr,
            hlArr, lminArr, lmaxArr, &outArgs[aip], temps, NULL, NULL);
        if (why) return why;
        aip += cnt;
    }
    return nil;
}

static NSString *rn_collect_unified_set0_bindings(const rn_air_kernel_info *info,
        RedNaviMTLRenderPipelineState *p, uint32_t pushBytes, BOOL usesHeap) {
    unsigned n = 0;
    p->usesHeap = usesHeap;
    p->stagePushBytes[0] = pushBytes;
    p->stagePushBytes[1] = 0;
    p->npushFields[0] = 0;
    p->npushFields[1] = 0;
    for (unsigned i = 0; i < info->binding_count; i++) {
        const rn_air_binding *ab = &info->bindings[i];
        if (ab->kind == RN_AIR_HEAP_MARKER) { p->usesHeap = YES; continue; }
        if (ab->kind == RN_AIR_STATIC_PUSH_SAMPLER) {
            p->usesHeap = YES;
            rn_vk_sampler_desc sd = rn_static_sampler_desc(ab);
            uint32_t slot = rn_vk_heap_register_static_sampler(rn_vk_shared(), &sd, ab->metal_index);
            if (p->npushFields[0] < RN_VK_MAX_PUSH_FIELDS) {
                p->pushFields[0][p->npushFields[0]++] = (rn_vk_push_field){
                    .kind = RN_PUSH_CONSTEXPR_SAMPLER,
                    .offset = ab->binding,
                    .aux = slot,
                    .size = 4u,
                };
            }
            continue;
        }
        if (ab->kind == RN_AIR_PUSH_FIELD) {
            if (p->npushFields[0] < RN_VK_MAX_PUSH_FIELDS) {
                p->pushFields[0][p->npushFields[0]++] = (rn_vk_push_field){
                    .kind = ab->metal_index, .offset = ab->binding,
                    .aux = ab->writable, .size = ab->dim,
                };
            }
            continue;
        }
        if (n >= RN_VK_MAX_BINDINGS) return @"unified pipeline exceeds maximum bindings";
        unsigned vkKind = ab->kind == RN_AIR_NULL_TEXTURE ? RN_VK_SAMPLED_IMAGE : ab->kind;
        if ((ab->kind == RN_AIR_TEXTURE || ab->kind == RN_AIR_STORAGE_IMAGE) && ab->dim == 4)
            vkKind = ab->kind == RN_AIR_STORAGE_IMAGE ? RN_VK_STORAGE_TEXEL_BUFFER : RN_VK_UNIFORM_TEXEL_BUFFER;
        p->binds[0][n] = (rn_vk_binding){
            .binding = ab->binding, .writable = ab->writable, .kind = vkKind, .count = 1, .metal_index = ab->metal_index
        };
        if (ab->kind == RN_AIR_COLOR_INPUT) p->binds[0][n].input_attachment_index = ab->metal_index & 0xffffu;
        p->kind[0][n] = ab->kind == RN_AIR_NULL_TEXTURE ? (RN_AIR_NULL_TEXTURE | (ab->dim << 8)) : vkKind;
        p->mi[0][n] = ab->metal_index;
        p->count[0][n] = 1;
        if (ab->kind == RN_AIR_STATIC_SAMPLER) {
            p->sampl[0][n] = rn_static_sampler_desc(ab);
            p->binds[0][n].sampler = &p->sampl[0][n];
        }
        n++;
    }
    p->n[0] = n;
    p->n[1] = 0;
    p->unifiedSet0 = YES;
    p->npushSlots[0] = rn_vk_collect_push_slots(p->npushFields[0], p->pushFields[0], p->pushSlots[0], RN_VK_MAX_PUSH_SLOTS);
    p->npushSlots[1] = 0;
    return nil;
}

static NSString *rn_tess_translate_into_pso(id<MTLDevice> dev, MTLRenderPipelineDescriptor *desc,
        RedNaviMTLFunction *vsFn, RedNaviMTLFunction *fsFn,
        const rn_air_render_state *renderState,
        const rn_air_linked_function *vsLinks, unsigned nvsLinks,
        const rn_air_linked_function *fsLinks, unsigned nfsLinks,
        const rn_air_dynamic_library *vsLibs, unsigned nvsLibs,
        const rn_air_dynamic_library *fsLibs, unsigned nfsLibs,
        RedNaviMTLRenderPipelineState *p) {
    (void)dev;
    NSData * __attribute__((objc_precise_lifetime)) vsConsts = rn_fc_storage(vsFn->fcs);
    NSData * __attribute__((objc_precise_lifetime)) fsConsts = fsFn ? rn_fc_storage(fsFn->fcs) : nil;
    if (!vsConsts || (fsFn && !fsConsts)) return @"too many function constants";
    rn_air_stage_input vsIn = {
        .bitcode = vsFn->bitcode.bytes, .bytes = vsFn->bitcode.length, .entry = vsFn->name.UTF8String,
        .consts = vsConsts.length ? vsConsts.bytes : NULL, .nconsts = (uint32_t)vsFn->fcs.count,
        .links = vsLinks, .nlinks = nvsLinks, .libraries = vsLibs, .nlibraries = nvsLibs,
    };
    rn_air_stage_input fsIn = {0};
    if (fsFn) {
        fsIn = (rn_air_stage_input){
            .bitcode = fsFn->bitcode.bytes, .bytes = fsFn->bitcode.length, .entry = fsFn->name.UTF8String,
            .consts = fsConsts.length ? fsConsts.bytes : NULL, .nconsts = (uint32_t)fsFn->fcs.count,
            .links = fsLinks, .nlinks = nfsLinks, .libraries = fsLibs, .nlibraries = nfsLibs,
        };
    }
    rn_air_vattr_desc vattrs[31];
    rn_air_vlayout_desc vlayouts[31];
    unsigned nva = 0, nvl = 0;
    MTLVertexDescriptor *vd = desc.vertexDescriptor;
    for (NSUInteger i = 0; vd && i < 31; i++) {
        MTLVertexAttributeDescriptor *a = vd.attributes[i];
        if (a.format != MTLVertexFormatInvalid)
            vattrs[nva++] = (rn_air_vattr_desc){(uint32_t)i, (uint32_t)a.format, (uint32_t)a.offset, (uint32_t)a.bufferIndex};
        MTLVertexBufferLayoutDescriptor *l = vd.layouts[i];
        if (l.stride != 0)
            vlayouts[nvl++] = (rn_air_vlayout_desc){
                (uint32_t)i,
                l.stride == MTLBufferLayoutStrideDynamic ? UINT32_MAX : (uint32_t)l.stride,
                (uint32_t)l.stepFunction, (uint32_t)l.stepRate
            };
    }
    rn_air_tess_desc td = {
        .max_tessellation_factor = (uint32_t)desc.maxTessellationFactor,
        .partition_mode = (uint32_t)desc.tessellationPartitionMode,
        .factor_format = (uint32_t)desc.tessellationFactorFormat,
        .factor_step_function = (uint32_t)desc.tessellationFactorStepFunction,
        .output_winding_order = (uint32_t)desc.tessellationOutputWindingOrder,
        .control_point_index_type = (uint32_t)desc.tessellationControlPointIndexType,
        .factor_scale_enabled = desc.isTessellationFactorScaleEnabled ? 1u : 0u,
        .nvattr = nva, .vattrs = nva ? vattrs : NULL,
        .nvlayout = nvl, .vlayouts = nvl ? vlayouts : NULL,
    };
    rn_air_tess_result res = {0};
    char err[300] = "";
    if (rn_air_translate_tessellation_pipeline(NULL, &vsIn, fsFn ? &fsIn : NULL, renderState, &td, &res, err, sizeof(err)))
        return @(err);
    p->isTess = YES;
    p->names[0] = vsFn->name;
    p->names[1] = fsFn ? fsFn->name : nil;
    p->spv[0] = [NSData dataWithBytes:res.vs_spirv length:res.vs_bytes];
    p->tcsSpv = [NSData dataWithBytes:res.tcs_spirv length:res.tcs_bytes];
    p->tesSpv = [NSData dataWithBytes:res.tes_spirv length:res.tes_bytes];
    if (res.fs_spirv && res.fs_bytes) p->spv[1] = [NSData dataWithBytes:res.fs_spirv length:res.fs_bytes];
    p->patchControlPoints = res.patch_control_points ? res.patch_control_points : 1u;
    p->tessPushOffset = res.tess_push_offset;
    rn_air_free(res.vs_spirv, res.vs_bytes);
    rn_air_free(res.tcs_spirv, res.tcs_bytes);
    rn_air_free(res.tes_spirv, res.tes_bytes);
    if (res.fs_spirv) rn_air_free(res.fs_spirv, res.fs_bytes);
    return rn_collect_unified_set0_bindings(&res.info, p, res.push_bytes, res.uses_heap != 0);
}

static id rn_mesh_pso_from_descriptor(id<MTLDevice> dev, MTLMeshRenderPipelineDescriptor *desc,
        MTLPipelineOption options, MTLRenderPipelineReflection * __autoreleasing *reflection, NSError **error) {
    if (error) *error = nil;
    if (reflection) *reflection = nil;
    // Mesh archives cannot be populated yet; a strict miss must not compile.
    if (rn_archive_requires_hit(options, error)) return nil;
    if (!desc || !desc.meshFunction) {
        if (error) *error = [NSError errorWithDomain:MTLLibraryErrorDomain code:MTLLibraryErrorCompileFailure
            userInfo:@{NSLocalizedDescriptionKey: @"a mesh render pipeline requires a meshFunction"}];
        return nil;
    }
    rn_vk *vk = rn_vk_shared();
    if (!vk || !rn_vk_supports_mesh_shader(vk)) {
        if (error) *error = [NSError errorWithDomain:MTLLibraryErrorDomain code:MTLLibraryErrorUnsupported
            userInfo:@{NSLocalizedDescriptionKey: @"VK_EXT_mesh_shader is not supported on this Vulkan device"}];
        return nil;
    }
    RedNaviMTLFunction *osFn = desc.objectFunction ? rn_ensure_function(dev, desc.objectFunction) : nil;
    RedNaviMTLFunction *msFn = rn_ensure_function(dev, desc.meshFunction);
    RedNaviMTLFunction *fsFn = desc.fragmentFunction ? rn_ensure_function(dev, desc.fragmentFunction) : nil;
    if ((desc.objectFunction && !osFn) || !msFn || (desc.fragmentFunction && !fsFn)) {
        if (error) *error = rn_unresolved_function_error(@"mesh");
        return nil;
    }
    NSMutableArray<RedNaviMTLFunction *> *oLinks = [NSMutableArray array], *mLinks = [NSMutableArray array], *fLinks = [NSMutableArray array];
    NSMutableArray<NSNumber *> *oFlags = [NSMutableArray array], *mFlags = [NSMutableArray array], *fFlags = [NSMutableArray array];
    NSString *why = nil;
    if (desc.objectLinkedFunctions) why = rn_collect_linked_functions(dev, desc.objectLinkedFunctions, oLinks, oFlags, NULL);
    if (!why && desc.meshLinkedFunctions) why = rn_collect_linked_functions(dev, desc.meshLinkedFunctions, mLinks, mFlags, NULL);
    if (!why && desc.fragmentLinkedFunctions) why = rn_collect_linked_functions(dev, desc.fragmentLinkedFunctions, fLinks, fFlags, NULL);
    if (why) {
        if (error) *error = [NSError errorWithDomain:MTLLibraryErrorDomain code:MTLLibraryErrorCompileFailure userInfo:@{NSLocalizedDescriptionKey: why}];
        return nil;
    }
    NSMutableData * __attribute__((objc_precise_lifetime)) oLinkStore = nil, *mLinkStore = nil, *fLinkStore = nil;
    NSMutableArray<NSData *> * __attribute__((objc_precise_lifetime)) oLConsts = nil, *mLConsts = nil, *fLConsts = nil;
    NSArray<RedNaviMTLFunctionHandle *> *oHandles = nil, *mHandles = nil, *fHandles = nil;
    if (oLinks.count) why = rn_pack_linked_functions(dev, oLinks, oFlags, YES, &oLinkStore, &oLConsts, &oHandles);
    if (!why && mLinks.count) why = rn_pack_linked_functions(dev, mLinks, mFlags, YES, &mLinkStore, &mLConsts, &mHandles);
    if (!why && fLinks.count) why = rn_pack_linked_functions(dev, fLinks, fFlags, YES, &fLinkStore, &fLConsts, &fHandles);
    NSData * __attribute__((objc_precise_lifetime)) osConsts = osFn ? rn_fc_storage(osFn->fcs) : nil;
    NSData * __attribute__((objc_precise_lifetime)) msConsts = rn_fc_storage(msFn->fcs);
    NSData * __attribute__((objc_precise_lifetime)) fsConsts = fsFn ? rn_fc_storage(fsFn->fcs) : nil;
    if (!why && ((osFn && !osConsts) || !msConsts || (fsFn && !fsConsts))) why = @"too many function constants";
    if (why) {
        if (error) *error = [NSError errorWithDomain:MTLLibraryErrorDomain code:MTLLibraryErrorCompileFailure userInfo:@{NSLocalizedDescriptionKey: why}];
        return nil;
    }
    rn_air_stage_input osIn = {0}, msIn = {0}, fsIn = {0};
    if (osFn) {
        osIn = (rn_air_stage_input){
            .bitcode = osFn->bitcode.bytes, .bytes = osFn->bitcode.length, .entry = osFn->name.UTF8String,
            .consts = osConsts.length ? osConsts.bytes : NULL, .nconsts = (uint32_t)osFn->fcs.count,
            .links = oLinkStore.bytes, .nlinks = (uint32_t)oLinks.count,
        };
    }
    msIn = (rn_air_stage_input){
        .bitcode = msFn->bitcode.bytes, .bytes = msFn->bitcode.length, .entry = msFn->name.UTF8String,
        .consts = msConsts.length ? msConsts.bytes : NULL, .nconsts = (uint32_t)msFn->fcs.count,
        .links = mLinkStore.bytes, .nlinks = (uint32_t)mLinks.count,
    };
    if (fsFn) {
        fsIn = (rn_air_stage_input){
            .bitcode = fsFn->bitcode.bytes, .bytes = fsFn->bitcode.length, .entry = fsFn->name.UTF8String,
            .consts = fsConsts.length ? fsConsts.bytes : NULL, .nconsts = (uint32_t)fsFn->fcs.count,
            .links = fLinkStore.bytes, .nlinks = (uint32_t)fLinks.count,
        };
    }
    rn_air_attachment atts[8];
    for (NSUInteger i = 0; i < 8; i++) {
        MTLRenderPipelineColorAttachmentDescriptor *ca = desc.colorAttachments[i];
        atts[i] = (rn_air_attachment){
            .pixel_format = (uint32_t)ca.pixelFormat, .blending_enabled = ca.blendingEnabled, .write_mask = (uint32_t)ca.writeMask,
            .src_rgb = (uint32_t)ca.sourceRGBBlendFactor, .dst_rgb = (uint32_t)ca.destinationRGBBlendFactor,
            .src_a = (uint32_t)ca.sourceAlphaBlendFactor, .dst_a = (uint32_t)ca.destinationAlphaBlendFactor,
            .op_rgb = (uint32_t)ca.rgbBlendOperation, .op_a = (uint32_t)ca.alphaBlendOperation,
        };
    }
    rn_air_render_state rs = {
        .attachments = atts, .nattachments = 8,
        .depth_or_stencil = (desc.depthAttachmentPixelFormat != MTLPixelFormatInvalid || desc.stencilAttachmentPixelFormat != MTLPixelFormatInvalid),
        .alpha_to_coverage = desc.alphaToCoverageEnabled,
        .raster_sample_count = desc.rasterSampleCount > UINT32_MAX ? UINT32_MAX : (uint32_t)desc.rasterSampleCount,
        .rasterization_enabled = desc.isRasterizationEnabled,
        .max_call_stack_depth = 1,
    };
    rn_air_mesh_desc md = {
        .payload_memory_length = (uint32_t)desc.payloadMemoryLength,
        .max_object_threads = (uint32_t)desc.maxTotalThreadsPerObjectThreadgroup,
        .max_mesh_threads = (uint32_t)desc.maxTotalThreadsPerMeshThreadgroup,
        .max_mesh_grid = (uint32_t)desc.maxTotalThreadgroupsPerMeshGrid,
        .object_multiple_of_width = desc.objectThreadgroupSizeIsMultipleOfThreadExecutionWidth ? 1u : 0u,
        .mesh_multiple_of_width = desc.meshThreadgroupSizeIsMultipleOfThreadExecutionWidth ? 1u : 0u,
    };
    rn_air_mesh_result res = {0};
    char err[300] = "";
    if (rn_air_translate_mesh_pipeline(NULL, osFn ? &osIn : NULL, &msIn, fsFn ? &fsIn : NULL, &rs, &md, &res, err, sizeof(err))) {
        if (error) *error = [NSError errorWithDomain:MTLLibraryErrorDomain code:MTLLibraryErrorCompileFailure userInfo:@{NSLocalizedDescriptionKey: @(err)}];
        return nil;
    }
    RedNaviMTLRenderPipelineState *p = [RedNaviMTLRenderPipelineState new];
    p->dev = dev;
    p->label_ = [desc.label copy];
    p->isMesh = YES;
    p->indirectCommands = desc.supportIndirectCommandBuffers;
    p->samples = (unsigned)desc.rasterSampleCount;
    p->alphaToCoverage = desc.alphaToCoverageEnabled;
    p->alphaToOne = desc.alphaToOneEnabled;
    p->rasterizerDiscard = !desc.isRasterizationEnabled;
    p->depthFormat = rn_pipeline_depth_format(desc.depthAttachmentPixelFormat, desc.stencilAttachmentPixelFormat);
    p->names[0] = msFn->name;
    p->names[1] = fsFn ? fsFn->name : nil;
    if (res.ts_spirv && res.ts_bytes) p->tsSpv = [NSData dataWithBytes:res.ts_spirv length:res.ts_bytes];
    p->msSpv = [NSData dataWithBytes:res.ms_spirv length:res.ms_bytes];
    if (res.fs_spirv && res.fs_bytes) p->spv[1] = [NSData dataWithBytes:res.fs_spirv length:res.fs_bytes];
    p->objThreadExecWidth = res.object_thread_execution_width ? res.object_thread_execution_width : (osFn ? 32 : 0);
    p->meshThreadExecWidth = res.mesh_thread_execution_width ? res.mesh_thread_execution_width : 32;
    p->maxObjThreads = res.max_total_threads_per_object_threadgroup;
    p->maxMeshThreads = res.max_total_threads_per_mesh_threadgroup;
    p->maxMeshGrid = res.max_total_threadgroups_per_mesh_grid;
    memcpy(p->objLocalSpecIds, res.object_local_spec_ids, sizeof(p->objLocalSpecIds));
    memcpy(p->meshLocalSpecIds, res.mesh_local_spec_ids, sizeof(p->meshLocalSpecIds));
    p->functionHandles[0] = mHandles;
    p->functionHandles[1] = fHandles;
    p->objectFunctionHandles = oHandles;
    if (res.ts_spirv) rn_air_free(res.ts_spirv, res.ts_bytes);
    rn_air_free(res.ms_spirv, res.ms_bytes);
    if (res.fs_spirv) rn_air_free(res.fs_spirv, res.fs_bytes);
    for (NSUInteger i = 0; i < 8; i++) {
        const MTLPixelFormat pf = desc.colorAttachments[i].pixelFormat;
        if (pf == MTLPixelFormatInvalid) {
            p->tfmt[i] = 0; p->blend[i] = (rn_vk_blend){.src_rgb = 1, .src_a = 1};
            continue;
        }
        const int f = rn_vk_format_of(pf);
        if (!f) {
            if (error) *error = [NSError errorWithDomain:MTLLibraryErrorDomain code:MTLLibraryErrorUnsupported userInfo:@{NSLocalizedDescriptionKey: @"unsupported mesh color attachment format"}];
            return nil;
        }
        MTLRenderPipelineColorAttachmentDescriptor *ca = desc.colorAttachments[i];
        rn_vk_blend *bl = &p->blend[i];
        bl->write_mask = rn_vk_write_mask(ca.writeMask);
        if (ca.blendingEnabled) {
            bl->enabled = 1;
            if (!rn_vk_blend_factor(ca.sourceRGBBlendFactor, &bl->src_rgb) || !rn_vk_blend_factor(ca.destinationRGBBlendFactor, &bl->dst_rgb) ||
                !rn_vk_blend_factor(ca.sourceAlphaBlendFactor, &bl->src_a) || !rn_vk_blend_factor(ca.destinationAlphaBlendFactor, &bl->dst_a) ||
                !rn_vk_blend_op(ca.rgbBlendOperation, &bl->op_rgb) || !rn_vk_blend_op(ca.alphaBlendOperation, &bl->op_a)) {
                if (error) *error = [NSError errorWithDomain:MTLLibraryErrorDomain code:MTLLibraryErrorUnsupported userInfo:@{NSLocalizedDescriptionKey: @"unsupported mesh blend state"}];
                return nil;
            }
        } else {
            bl->src_rgb = bl->src_a = 1;
        }
        p->tfmt[i] = f; p->nt = (unsigned)i + 1;
    }
    p->attachmentless = (!p->nt && !p->depthFormat);
    why = rn_collect_unified_set0_bindings(&res.info, p, res.push_bytes, res.uses_heap != 0);
    if (why) {
        if (error) *error = [NSError errorWithDomain:MTLLibraryErrorDomain code:MTLLibraryErrorCompileFailure userInfo:@{NSLocalizedDescriptionKey: why}];
        return nil;
    }
    if (reflection) {
        RedNaviMTLRenderPipelineReflection *r = [RedNaviMTLRenderPipelineReflection new];
        p->embeddedReflection_ = r;
        *reflection = r;
    }
    return p;
}

@implementation RedNaviMTLRenderCommandEncoder (RNMeshAndTessellation)
- (RNMeshStageState *)ensureMeshState {
    if (!meshState) meshState = [RNMeshStageState new];
    return meshState;
}
- (void)setTessellationFactorBuffer:(id<MTLBuffer>)buffer offset:(NSUInteger)offset instanceStride:(NSUInteger)instanceStride {
    tessFactorBuf = [buffer isKindOfClass:[RedNaviMTLBuffer class]] ? (RedNaviMTLBuffer *)buffer : nil;
    tessFactorOff = (uint64_t)offset;
    tessFactorStride = (uint32_t)instanceStride;
    if (tessFactorBuf) rn_pass_retain(pass, tessFactorBuf);
}
- (void)setTessellationFactorScale:(float)scale {
    tessFactorScale = scale;
}
- (void)drawPatches:(NSUInteger)numberOfPatchControlPoints patchStart:(NSUInteger)patchStart patchCount:(NSUInteger)patchCount
   patchIndexBuffer:(id<MTLBuffer>)patchIndexBuffer patchIndexBufferOffset:(NSUInteger)patchIndexBufferOffset
      instanceCount:(NSUInteger)instanceCount baseInstance:(NSUInteger)baseInstance {
    if (!pso || !patchCount || !instanceCount) return;
    RNDraw *d = [self captureDrawState];
    if (!d) return;
    d->isTess = YES;
    d->patchControlPoints = (uint8_t)(numberOfPatchControlPoints <= 32 ? numberOfPatchControlPoints : 32);
    d->vertexStart = (unsigned)patchStart;
    d->vertexCount = (unsigned)patchCount;
    d->instanceCount = (unsigned)instanceCount;
    d->baseInstance = (unsigned)baseInstance;
    d->tessFactorBuf = tessFactorBuf;
    d->tessFactorOff = tessFactorOff;
    d->tessFactorStride = tessFactorStride;
    d->tessFactorScale = tessFactorScale;
    if ([patchIndexBuffer isKindOfClass:[RedNaviMTLBuffer class]]) {
        d->patchIndexBuf = (RedNaviMTLBuffer *)patchIndexBuffer;
        d->patchIndexOff = (uint64_t)patchIndexBufferOffset;
        d->patchIndexBound = 1u;
        rn_pass_retain(pass, patchIndexBuffer);
    }
}
- (void)drawPatches:(NSUInteger)numberOfPatchControlPoints patchIndexBuffer:(id<MTLBuffer>)patchIndexBuffer
patchIndexBufferOffset:(NSUInteger)patchIndexBufferOffset indirectBuffer:(id<MTLBuffer>)indirectBuffer
indirectBufferOffset:(NSUInteger)indirectBufferOffset {
    if (!pso || ![indirectBuffer isKindOfClass:[RedNaviMTLBuffer class]]) return;
    RNDraw *d = [self captureDrawState];
    if (!d) return;
    d->isTess = YES;
    d->patchControlPoints = (uint8_t)(numberOfPatchControlPoints <= 32 ? numberOfPatchControlPoints : 32);
    d->indirect = (RedNaviMTLBuffer *)indirectBuffer;
    d->indirectOffset = indirectBufferOffset;
    d->tessFactorBuf = tessFactorBuf;
    d->tessFactorOff = tessFactorOff;
    d->tessFactorStride = tessFactorStride;
    d->tessFactorScale = tessFactorScale;
    rn_pass_retain(pass, indirectBuffer);
    if ([patchIndexBuffer isKindOfClass:[RedNaviMTLBuffer class]]) {
        d->patchIndexBuf = (RedNaviMTLBuffer *)patchIndexBuffer;
        d->patchIndexOff = (uint64_t)patchIndexBufferOffset;
        d->patchIndexBound = 1u;
        rn_pass_retain(pass, patchIndexBuffer);
    }
}
- (void)drawIndexedPatches:(NSUInteger)numberOfPatchControlPoints patchStart:(NSUInteger)patchStart patchCount:(NSUInteger)patchCount
          patchIndexBuffer:(id<MTLBuffer>)patchIndexBuffer patchIndexBufferOffset:(NSUInteger)patchIndexBufferOffset
   controlPointIndexBuffer:(id<MTLBuffer>)controlPointIndexBuffer controlPointIndexBufferOffset:(NSUInteger)controlPointIndexBufferOffset
             instanceCount:(NSUInteger)instanceCount baseInstance:(NSUInteger)baseInstance {
    if (!pso || !patchCount || !instanceCount) return;
    RNDraw *d = [self captureDrawState];
    if (!d) return;
    d->isTess = YES;
    d->patchControlPoints = (uint8_t)(numberOfPatchControlPoints <= 32 ? numberOfPatchControlPoints : 32);
    d->vertexStart = (unsigned)patchStart;
    d->vertexCount = (unsigned)patchCount;
    d->instanceCount = (unsigned)instanceCount;
    d->baseInstance = (unsigned)baseInstance;
    d->tessFactorBuf = tessFactorBuf;
    d->tessFactorOff = tessFactorOff;
    d->tessFactorStride = tessFactorStride;
    d->tessFactorScale = tessFactorScale;
    if ([patchIndexBuffer isKindOfClass:[RedNaviMTLBuffer class]]) {
        d->patchIndexBuf = (RedNaviMTLBuffer *)patchIndexBuffer;
        d->patchIndexOff = (uint64_t)patchIndexBufferOffset;
        d->patchIndexBound = 1u;
        rn_pass_retain(pass, patchIndexBuffer);
    }
    if ([controlPointIndexBuffer isKindOfClass:[RedNaviMTLBuffer class]]) {
        d->ctrlPtIndexBuf = (RedNaviMTLBuffer *)controlPointIndexBuffer;
        d->ctrlPtIndexOff = (uint64_t)controlPointIndexBufferOffset;
        rn_pass_retain(pass, controlPointIndexBuffer);
    }
}
- (void)drawIndexedPatches:(NSUInteger)numberOfPatchControlPoints patchIndexBuffer:(id<MTLBuffer>)patchIndexBuffer
    patchIndexBufferOffset:(NSUInteger)patchIndexBufferOffset controlPointIndexBuffer:(id<MTLBuffer>)controlPointIndexBuffer
controlPointIndexBufferOffset:(NSUInteger)controlPointIndexBufferOffset indirectBuffer:(id<MTLBuffer>)indirectBuffer
      indirectBufferOffset:(NSUInteger)indirectBufferOffset {
    if (!pso || ![indirectBuffer isKindOfClass:[RedNaviMTLBuffer class]]) return;
    RNDraw *d = [self captureDrawState];
    if (!d) return;
    d->isTess = YES;
    d->patchControlPoints = (uint8_t)(numberOfPatchControlPoints <= 32 ? numberOfPatchControlPoints : 32);
    d->indirect = (RedNaviMTLBuffer *)indirectBuffer;
    d->indirectOffset = indirectBufferOffset;
    d->tessFactorBuf = tessFactorBuf;
    d->tessFactorOff = tessFactorOff;
    d->tessFactorStride = tessFactorStride;
    d->tessFactorScale = tessFactorScale;
    rn_pass_retain(pass, indirectBuffer);
    if ([patchIndexBuffer isKindOfClass:[RedNaviMTLBuffer class]]) {
        d->patchIndexBuf = (RedNaviMTLBuffer *)patchIndexBuffer;
        d->patchIndexOff = (uint64_t)patchIndexBufferOffset;
        d->patchIndexBound = 1u;
        rn_pass_retain(pass, patchIndexBuffer);
    }
    if ([controlPointIndexBuffer isKindOfClass:[RedNaviMTLBuffer class]]) {
        d->ctrlPtIndexBuf = (RedNaviMTLBuffer *)controlPointIndexBuffer;
        d->ctrlPtIndexOff = (uint64_t)controlPointIndexBufferOffset;
        rn_pass_retain(pass, controlPointIndexBuffer);
    }
}
- (void)bindMeshStageBuffer:(id<MTLBuffer>)b offset:(NSUInteger)o index:(NSUInteger)i slot:(unsigned)s {
    if (i >= RN_MTL_MAX_BUFFERS) return;
    RNMeshStageState *ms = [self ensureMeshState];
    if (b) rn_pass_retain(pass, b);
    ms->bufs[s][i] = [b isKindOfClass:[RedNaviMTLBuffer class]] ? (RedNaviMTLBuffer *)b : nil;
    ms->offs[s][i] = (uint64_t)o;
    ms->bytesPtr[s][i] = NULL; ms->bytesLen[s][i] = 0;
    if (ms->bufs[s][i]) ms->bufMask[s] |= (1u << i); else ms->bufMask[s] &= ~(1u << i);
    ms->bytesMask[s] &= ~(1u << i);
}
- (void)bindMeshStageBytes:(const void *)bytes length:(NSUInteger)len index:(NSUInteger)i slot:(unsigned)s {
    if (i >= RN_MTL_MAX_BUFFERS) return;
    RNMeshStageState *ms = [self ensureMeshState];
    void *copy = rn_slab_alloc(&pass->byteSlabs, bytes, len, 16);
    if (!copy) { [cb fail:@"out of memory for mesh/object setBytes"]; return; }
    ms->bytesPtr[s][i] = copy; ms->bytesLen[s][i] = (uint32_t)len;
    ms->bufs[s][i] = nil;
    ms->bytesMask[s] |= (1u << i); ms->bufMask[s] &= ~(1u << i);
}
- (void)setObjectBuffer:(id<MTLBuffer>)b offset:(NSUInteger)o atIndex:(NSUInteger)i { [self bindMeshStageBuffer:b offset:o index:i slot:0]; }
- (void)setObjectBuffers:(const id<MTLBuffer> __unsafe_unretained [])b offsets:(const NSUInteger [])o withRange:(NSRange)r {
    for (NSUInteger i = 0; i < r.length; i++) [self bindMeshStageBuffer:(b ? b[i] : nil) offset:(o ? o[i] : 0) index:r.location + i slot:0];
}
- (void)setObjectBufferOffset:(NSUInteger)o atIndex:(NSUInteger)i { if (meshState && i < RN_MTL_MAX_BUFFERS) meshState->offs[0][i] = (uint64_t)o; }
- (void)setObjectBytes:(const void *)bytes length:(NSUInteger)len atIndex:(NSUInteger)i { [self bindMeshStageBytes:bytes length:len index:i slot:0]; }
- (void)setObjectTexture:(id<MTLTexture>)t atIndex:(NSUInteger)i {
    if (i >= RN_MTL_MAX_TEXTURES) return;
    RNMeshStageState *ms = [self ensureMeshState];
    if (t) rn_pass_retain(pass, t);
    ms->texs[0][i] = (RedNaviMTLTexture *)t;
    if (t) ms->texMask[0] |= RN_TM_BIT(i); else ms->texMask[0] &= ~RN_TM_BIT(i);
}
- (void)setObjectTextures:(const id<MTLTexture> __unsafe_unretained [])t withRange:(NSRange)r {
    for (NSUInteger i = 0; i < r.length; i++) [self setObjectTexture:(t ? t[i] : nil) atIndex:r.location + i];
}
- (void)setObjectSamplerState:(id<MTLSamplerState>)s atIndex:(NSUInteger)i {
    if (i >= RN_MTL_MAX_SAMPLERS) return;
    RNMeshStageState *ms = [self ensureMeshState];
    if (s) rn_pass_retain(pass, s);
    ms->samps[0][i] = (RedNaviMTLSamplerState *)s; ms->hasSampLod[0][i] = NO;
    if (s) ms->sampMask[0] |= (uint16_t)(1u << i); else ms->sampMask[0] &= (uint16_t)~(1u << i);
}
- (void)setObjectSamplerStates:(const id<MTLSamplerState> __unsafe_unretained [])s withRange:(NSRange)r {
    for (NSUInteger i = 0; i < r.length; i++) [self setObjectSamplerState:(s ? s[i] : nil) atIndex:r.location + i];
}
- (void)setObjectSamplerState:(id<MTLSamplerState>)s lodMinClamp:(float)lo lodMaxClamp:(float)hi atIndex:(NSUInteger)i {
    [self setObjectSamplerState:s atIndex:i];
    if (meshState && i < RN_MTL_MAX_SAMPLERS) { meshState->hasSampLod[0][i] = YES; meshState->sampLodMin[0][i] = lo; meshState->sampLodMax[0][i] = hi; }
}
- (void)setObjectSamplerStates:(const id<MTLSamplerState> __unsafe_unretained [])s lodMinClamps:(const float [])lo lodMaxClamps:(const float [])hi withRange:(NSRange)r {
    for (NSUInteger i = 0; i < r.length; i++) [self setObjectSamplerState:(s ? s[i] : nil) lodMinClamp:(lo ? lo[i] : 0.0f) lodMaxClamp:(hi ? hi[i] : 1000.0f) atIndex:r.location + i];
}
- (void)setObjectThreadgroupMemoryLength:(NSUInteger)length atIndex:(NSUInteger)index {
    if (index < RN_MTL_MAX_THREADGROUP) [self ensureMeshState]->objTgLen[index] = (uint32_t)length;
}
- (void)setObjectVisibleFunctionTable:(id<MTLVisibleFunctionTable>)t atBufferIndex:(NSUInteger)i {
    id<MTLBuffer> buf = [t isKindOfClass:[RedNaviMTLVisibleFunctionTable class]] ? ((RedNaviMTLVisibleFunctionTable *)t)->backingBuffer : nil;
    if (t) rn_pass_retain(pass, t);
    [self bindMeshStageBuffer:buf offset:0 index:i slot:0];
}
- (void)setObjectVisibleFunctionTables:(const id<MTLVisibleFunctionTable> __unsafe_unretained [])t withBufferRange:(NSRange)r {
    for (NSUInteger i = 0; i < r.length; i++) [self setObjectVisibleFunctionTable:(t ? t[i] : nil) atBufferIndex:r.location + i];
}
- (void)setObjectIntersectionFunctionTable:(id<MTLIntersectionFunctionTable>)t atBufferIndex:(NSUInteger)i {
    id<MTLBuffer> buf = [t isKindOfClass:[RedNaviMTLIntersectionFunctionTable class]] ? ((RedNaviMTLIntersectionFunctionTable *)t)->backingBuffer : nil;
    if (t) rn_pass_retain(pass, t);
    [self bindMeshStageBuffer:buf offset:0 index:i slot:0];
}
- (void)setObjectIntersectionFunctionTables:(const id<MTLIntersectionFunctionTable> __unsafe_unretained [])t withBufferRange:(NSRange)r {
    for (NSUInteger i = 0; i < r.length; i++) [self setObjectIntersectionFunctionTable:(t ? t[i] : nil) atBufferIndex:r.location + i];
}
- (void)setObjectAccelerationStructure:(id<MTLAccelerationStructure>)a atBufferIndex:(NSUInteger)i {
    if (i >= RN_MTL_MAX_BUFFERS) return;
    RNMeshStageState *ms = [self ensureMeshState];
    if ([a isKindOfClass:[RedNaviMTLAccelerationStructure class]]) {
        rn_pass_retain(pass, a);
        ms->accels[0][i] = (RedNaviMTLAccelerationStructure *)a;
        ms->accelMask[0] |= 1u << i;
    } else {
        ms->accels[0][i] = nil;
        ms->accelMask[0] &= ~(1u << i);
    }
}
- (void)setMeshBuffer:(id<MTLBuffer>)b offset:(NSUInteger)o atIndex:(NSUInteger)i { [self bindMeshStageBuffer:b offset:o index:i slot:1]; }
- (void)setMeshBuffers:(const id<MTLBuffer> __unsafe_unretained [])b offsets:(const NSUInteger [])o withRange:(NSRange)r {
    for (NSUInteger i = 0; i < r.length; i++) [self bindMeshStageBuffer:(b ? b[i] : nil) offset:(o ? o[i] : 0) index:r.location + i slot:1];
}
- (void)setMeshBufferOffset:(NSUInteger)o atIndex:(NSUInteger)i { if (meshState && i < RN_MTL_MAX_BUFFERS) meshState->offs[1][i] = (uint64_t)o; }
- (void)setMeshBytes:(const void *)bytes length:(NSUInteger)len atIndex:(NSUInteger)i { [self bindMeshStageBytes:bytes length:len index:i slot:1]; }
- (void)setMeshTexture:(id<MTLTexture>)t atIndex:(NSUInteger)i {
    if (i >= RN_MTL_MAX_TEXTURES) return;
    RNMeshStageState *ms = [self ensureMeshState];
    if (t) rn_pass_retain(pass, t);
    ms->texs[1][i] = (RedNaviMTLTexture *)t;
    if (t) ms->texMask[1] |= RN_TM_BIT(i); else ms->texMask[1] &= ~RN_TM_BIT(i);
}
- (void)setMeshTextures:(const id<MTLTexture> __unsafe_unretained [])t withRange:(NSRange)r {
    for (NSUInteger i = 0; i < r.length; i++) [self setMeshTexture:(t ? t[i] : nil) atIndex:r.location + i];
}
- (void)setMeshSamplerState:(id<MTLSamplerState>)s atIndex:(NSUInteger)i {
    if (i >= RN_MTL_MAX_SAMPLERS) return;
    RNMeshStageState *ms = [self ensureMeshState];
    if (s) rn_pass_retain(pass, s);
    ms->samps[1][i] = (RedNaviMTLSamplerState *)s; ms->hasSampLod[1][i] = NO;
    if (s) ms->sampMask[1] |= (uint16_t)(1u << i); else ms->sampMask[1] &= (uint16_t)~(1u << i);
}
- (void)setMeshSamplerStates:(const id<MTLSamplerState> __unsafe_unretained [])s withRange:(NSRange)r {
    for (NSUInteger i = 0; i < r.length; i++) [self setMeshSamplerState:(s ? s[i] : nil) atIndex:r.location + i];
}
- (void)setMeshSamplerState:(id<MTLSamplerState>)s lodMinClamp:(float)lo lodMaxClamp:(float)hi atIndex:(NSUInteger)i {
    [self setMeshSamplerState:s atIndex:i];
    if (meshState && i < RN_MTL_MAX_SAMPLERS) { meshState->hasSampLod[1][i] = YES; meshState->sampLodMin[1][i] = lo; meshState->sampLodMax[1][i] = hi; }
}
- (void)setMeshSamplerStates:(const id<MTLSamplerState> __unsafe_unretained [])s lodMinClamps:(const float [])lo lodMaxClamps:(const float [])hi withRange:(NSRange)r {
    for (NSUInteger i = 0; i < r.length; i++) [self setMeshSamplerState:(s ? s[i] : nil) lodMinClamp:(lo ? lo[i] : 0.0f) lodMaxClamp:(hi ? hi[i] : 1000.0f) atIndex:r.location + i];
}
- (void)setMeshVisibleFunctionTable:(id<MTLVisibleFunctionTable>)t atBufferIndex:(NSUInteger)i {
    id<MTLBuffer> buf = [t isKindOfClass:[RedNaviMTLVisibleFunctionTable class]] ? ((RedNaviMTLVisibleFunctionTable *)t)->backingBuffer : nil;
    if (t) rn_pass_retain(pass, t);
    [self bindMeshStageBuffer:buf offset:0 index:i slot:1];
}
- (void)setMeshVisibleFunctionTables:(const id<MTLVisibleFunctionTable> __unsafe_unretained [])t withBufferRange:(NSRange)r {
    for (NSUInteger i = 0; i < r.length; i++) [self setMeshVisibleFunctionTable:(t ? t[i] : nil) atBufferIndex:r.location + i];
}
- (void)setMeshIntersectionFunctionTable:(id<MTLIntersectionFunctionTable>)t atBufferIndex:(NSUInteger)i {
    id<MTLBuffer> buf = [t isKindOfClass:[RedNaviMTLIntersectionFunctionTable class]] ? ((RedNaviMTLIntersectionFunctionTable *)t)->backingBuffer : nil;
    if (t) rn_pass_retain(pass, t);
    [self bindMeshStageBuffer:buf offset:0 index:i slot:1];
}
- (void)setMeshIntersectionFunctionTables:(const id<MTLIntersectionFunctionTable> __unsafe_unretained [])t withBufferRange:(NSRange)r {
    for (NSUInteger i = 0; i < r.length; i++) [self setMeshIntersectionFunctionTable:(t ? t[i] : nil) atBufferIndex:r.location + i];
}
- (void)setMeshAccelerationStructure:(id<MTLAccelerationStructure>)a atBufferIndex:(NSUInteger)i {
    if (i >= RN_MTL_MAX_BUFFERS) return;
    RNMeshStageState *ms = [self ensureMeshState];
    if ([a isKindOfClass:[RedNaviMTLAccelerationStructure class]]) {
        rn_pass_retain(pass, a);
        ms->accels[1][i] = (RedNaviMTLAccelerationStructure *)a;
        ms->accelMask[1] |= 1u << i;
    } else {
        ms->accels[1][i] = nil;
        ms->accelMask[1] &= ~(1u << i);
    }
}
- (void)drawMeshThreadgroups:(MTLSize)threadgroupsPerGrid threadsPerObjectThreadgroup:(MTLSize)threadsPerObjectThreadgroup
   threadsPerMeshThreadgroup:(MTLSize)threadsPerMeshThreadgroup {
    if (!pso || !threadgroupsPerGrid.width || !threadgroupsPerGrid.height || !threadgroupsPerGrid.depth) return;
    RNDraw *d = [self captureDrawState];
    if (!d) return;
    d->isMesh = YES;
    d->meshGroups[0] = (uint32_t)threadgroupsPerGrid.width;
    d->meshGroups[1] = (uint32_t)threadgroupsPerGrid.height;
    d->meshGroups[2] = (uint32_t)threadgroupsPerGrid.depth;
    d->objLocal[0] = (uint32_t)threadsPerObjectThreadgroup.width;
    d->objLocal[1] = (uint32_t)threadsPerObjectThreadgroup.height;
    d->objLocal[2] = (uint32_t)threadsPerObjectThreadgroup.depth;
    d->meshLocal[0] = (uint32_t)threadsPerMeshThreadgroup.width;
    d->meshLocal[1] = (uint32_t)threadsPerMeshThreadgroup.height;
    d->meshLocal[2] = (uint32_t)threadsPerMeshThreadgroup.depth;
    if (meshState) {
        RNMeshStageState *snap = [meshState snapshotCopy];
        d->meshState = snap;
        rn_pass_retain(pass, snap);
    }
}
- (void)drawMeshThreads:(MTLSize)threadsPerGrid threadsPerObjectThreadgroup:(MTLSize)threadsPerObjectThreadgroup
threadsPerMeshThreadgroup:(MTLSize)threadsPerMeshThreadgroup {
    MTLSize tg = pso && pso->tsSpv.length ? threadsPerObjectThreadgroup : threadsPerMeshThreadgroup;
    MTLSize groups = {
        tg.width ? (threadsPerGrid.width + tg.width - 1) / tg.width : threadsPerGrid.width,
        tg.height ? (threadsPerGrid.height + tg.height - 1) / tg.height : threadsPerGrid.height,
        tg.depth ? (threadsPerGrid.depth + tg.depth - 1) / tg.depth : threadsPerGrid.depth,
    };
    [self drawMeshThreadgroups:groups threadsPerObjectThreadgroup:threadsPerObjectThreadgroup threadsPerMeshThreadgroup:threadsPerMeshThreadgroup];
}
- (void)drawMeshThreadgroupsWithIndirectBuffer:(id<MTLBuffer>)indirectBuffer indirectBufferOffset:(NSUInteger)indirectBufferOffset
                   threadsPerObjectThreadgroup:(MTLSize)threadsPerObjectThreadgroup
                     threadsPerMeshThreadgroup:(MTLSize)threadsPerMeshThreadgroup {
    if (!pso || ![indirectBuffer isKindOfClass:[RedNaviMTLBuffer class]]) return;
    RNDraw *d = [self captureDrawState];
    if (!d) return;
    d->isMesh = YES;
    d->indirect = (RedNaviMTLBuffer *)indirectBuffer;
    d->indirectOffset = indirectBufferOffset;
    d->objLocal[0] = (uint32_t)threadsPerObjectThreadgroup.width;
    d->objLocal[1] = (uint32_t)threadsPerObjectThreadgroup.height;
    d->objLocal[2] = (uint32_t)threadsPerObjectThreadgroup.depth;
    d->meshLocal[0] = (uint32_t)threadsPerMeshThreadgroup.width;
    d->meshLocal[1] = (uint32_t)threadsPerMeshThreadgroup.height;
    d->meshLocal[2] = (uint32_t)threadsPerMeshThreadgroup.depth;
    rn_pass_retain(pass, indirectBuffer);
    if (meshState) {
        RNMeshStageState *snap = [meshState snapshotCopy];
        d->meshState = snap;
        rn_pass_retain(pass, snap);
    }
}
@end

static void rn_mesh_scan_textures(id meshStateObj, void (^note)(RedNaviMTLTexture *, BOOL, BOOL)) {
    if (!meshStateObj || !note) return;
    RNMeshStageState *ms = (RNMeshStageState *)meshStateObj;
    for (unsigned s = 0; s < 2; s++) {
        for (rn_tex_mask m = ms->texMask[s]; m; ) {
            const unsigned slot = rn_tm_pop(&m);
            if (ms->texs[s][slot]) note(ms->texs[s][slot], YES, NO);
        }
    }
}

static void rn_mesh_scan_nocopy(id meshStateObj, NSMutableSet *out) {
    if (!meshStateObj || !out) return;
    RNMeshStageState *ms = (RNMeshStageState *)meshStateObj;
    for (unsigned s = 0; s < 2; s++) {
        for (uint32_t m = ms->bufMask[s]; m; m &= m - 1) {
            const unsigned slot = (unsigned)__builtin_ctz(m);
            if (ms->bufs[s][slot]) [out addObject:ms->bufs[s][slot]];
        }
        for (rn_tex_mask m = ms->texMask[s]; m; ) {
            const unsigned slot = rn_tm_pop(&m);
            rn_note_texel_backing(out, ms->texs[s][slot]);
        }
    }
}
