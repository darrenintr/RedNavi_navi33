// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026 Helemen7 and RedNavi contributors

// The private bridge takes only programs compiled into this optional build.
// All commands go through the ordinary Metal 4 queue, barriers and retention.
#import "RNFSR314Internal.h"
#import "RNFXRouting.h"
#include <wchar.h>

id<MTL4CommandBuffer> RNFXBegin(id commands, const RNFXFrame *frame) {
    BOOL legacy = [commands isKindOfClass:RedNaviMTLCommandBuffer.class];
    if (!legacy && ![commands isKindOfClass:RNMetal4CommandBuffer.class]) return nil;
    id<MTLDevice> device = [commands device];
    id<MTLTexture> resources[] = {frame->output, frame->color, frame->depth, frame->motion, frame->reactive};
    for (unsigned i = 0; i < (frame->reactive ? 5u : 4u); ++i) {
        id<MTLTexture> t = resources[i];
        // No heap aliasing, surfaces or subresource views on this experimental path.
        if (![t isKindOfClass:[RedNaviMTLTexture class]] || t.device != device ||
            t.parentTexture || t.heap || t.buffer || t.iosurface || !((RedNaviMTLTexture *)t)->img) return nil;
    }
    if (!legacy) return commands;
    if ([(id<MTLCommandBuffer>)commands status] > MTLCommandBufferStatusEnqueued) return nil;
    // Both front ends share the same backing recorder. Never commit on
    // behalf of a game or run work ahead of its previous encoders.
    RNMetal4CommandBuffer *wrapper = [[RNMetal4CommandBuffer alloc] initWithDevice:device];
    [wrapper beginCommandBufferWithAllocator:[[RNMetal4Allocator alloc] initWithDevice:device label:nil]];
    wrapper->recording->commands = commands;
    wrapper.label = [commands label];
    return wrapper;
}

BOOL RNFXFinish(id<MTL4CommandBuffer> recording, id commands) {
    if (recording != commands) [recording endCommandBuffer];
    return YES;
}

id<MTLTexture> RNFXTexture(id<MTLDevice> device, MTLTextureDescriptor *desc) {
    return (id)[[RedNaviMTLTexture alloc] initWithDevice:device descriptor:desc];
}

id<MTLBuffer> RNFXBuffer(id<MTLDevice> device, size_t length) {
    return (id)[[RedNaviMTLBuffer alloc] initWithDevice:device length:length options:MTLResourceStorageModeShared];
}

id<MTLComputePipelineState> RNFXPipeline(id<MTLDevice> device, const RNFXProgram *program) {
    rn_vk *vk = rn_vk_shared();
    if (!vk || !program->count || program->count > 32 ||
        rn_vk_max_compute_threads(vk) < program->local.width * program->local.height * program->local.depth) return nil;
    const rn_vk_sampler_desc samplers[] = {
        {.mip_filter = 1, .address = {1,1,1}, .lod_max = 1000},
        {.min_filter = 1, .mag_filter = 1, .mip_filter = 2, .address = {1,1,1}, .lod_max = 1000}
    };
    rn_vk_binding bindings[32] = {0};
    RedNaviMTLComputePipelineState *p = [RedNaviMTLComputePipelineState new];
    p->dev = device;
    p->nbind = program->count;
    p->pushIndex = UINT32_MAX;
    p->requiredThreads_ = program->local;
    p->kernelName = [NSString stringWithFormat:@"FSR 3.1.4 pass %u", program->pass];
    for (unsigned i = 0; i < p->nbind; ++i) {
        const RNFXSlot *s = &program->slots[i];
        rn_vk_binding *b = &bindings[i];
        b->binding = s->binding;
        b->count = 1;
        b->metal_index = i;
        switch (s->kind) {
            case RNFXRead: b->kind = RN_VK_SAMPLED_IMAGE; break;
            case RNFXWrite: b->kind = RN_VK_STORAGE_IMAGE; b->writable = 1; break;
            case RNFXUniform: b->kind = RN_VK_UNIFORM_BUFFER; break;
            case RNFXBufferRead: case RNFXBufferWrite:
                b->kind = RN_VK_BUFFER;
                b->writable = s->kind == RNFXBufferWrite;
                break;
            case RNFXSampler:
                if (s->binding < 1000 || s->binding > 1001) return nil;
                b->kind = RN_VK_STATIC_SAMPLER;
                b->sampler = &samplers[wcscmp(s->name, L"s_LinearClamp") == 0];
                b->metal_index = 0;
                break;
        }
        p->metalIndex[i] = b->metal_index;
        p->kind[i] = b->kind;
        p->count[i] = 1;
    }
    p->c = rn_vk_compute_create(vk, program->code, program->bytes, program->count, bindings, 0, 0);
    return p->c ? (id)p : nil;
}

BOOL RNFXEncode(id<MTL4ComputeCommandEncoder> encoder, id<MTLComputePipelineState> pipeline,
                const RNFXProgram *program, MTLSize groups, const RNFXArgument *args) {
    if (!encoder || !pipeline || program->count > RN_MTL_MAX_BUFFERS) return NO;
    id<MTLDevice> device = pipeline.device;
    RNMetal4ArgumentTable *table = [[RNMetal4ArgumentTable alloc] initWithDevice:device bufferCount:program->count
        textureCount:program->count samplerCount:0 maxAttributeStride:0 label:nil];
    // Internally allocated constants use the same table snapshot as setAddress:.
    // They don't require publishing a client-visible GPU virtual address.
    __attribute__((objc_precise_lifetime)) NSMutableArray *buffers = [NSMutableArray new];
    for (unsigned i = 0; i < program->count; i++) {
        const RNFXArgument *arg = &args[i];
        switch (program->slots[i].kind) {
            case RNFXRead: case RNFXWrite: {
                RedNaviMTLTexture *t = (RedNaviMTLTexture *)arg->texture;
                if (!t || t->dev != device || !t->img) return NO;
                MTLResourceID rid = rn_mtl4_publish_resource(device, t, &t->publishedResourceID);
                if (!rid._impl) return NO;
                [table setTexture:rid atIndex:i];
                break;
            }
            case RNFXUniform: {
                if (!arg->data || !arg->bytes || arg->bytes > 1024) return NO;
                size_t length = (arg->bytes + 255) & ~(size_t)255;
                RedNaviMTLBuffer *buf = (id)RNFXBuffer(device, length);
                if (!buf || !buf.contents) return NO;
                memset(buf.contents, 0, length);
                memcpy(buf.contents, arg->data, arg->bytes);
                [buffers addObject:buf];
                table->buffers[i] = buf;
                table->bufMask |= 1u << i;
                break;
            }
            case RNFXBufferRead: case RNFXBufferWrite:
                if (!arg->buffer || arg->buffer.device != device) return NO;
                table->buffers[i] = (id)arg->buffer;
                table->bufMask |= 1u << i;
                break;
            case RNFXSampler: break;
        }
    }
    [encoder setComputePipelineState:pipeline];
    [encoder setArgumentTable:table];
    [encoder dispatchThreadgroups:groups threadsPerThreadgroup:program->local];
    return YES;
}
