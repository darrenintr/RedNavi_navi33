// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026 Helemen7 and RedNavi contributors

// Optional M2V backend. All native objects here are private to FidelityFX.
// The game images stay with their owner. Its blits and submit callbacks bridge
// at the encoder boundary without exposing a runtime texture or queue handle.
#import "RNFXVulkan.h"
#import "RNFSR314Internal.h"
#import <objc/runtime.h>
#include <cwchar>

#define RN_FX_VK_CALLS(X) \
    X(AllocateMemory) X(FreeMemory) X(MapMemory) X(UnmapMemory) \
    X(CreateBuffer) X(GetBufferMemoryRequirements) X(BindBufferMemory) X(DestroyBuffer) \
    X(CreateImage) X(GetImageMemoryRequirements) X(BindImageMemory) X(DestroyImage) \
    X(CreateImageView) X(DestroyImageView) X(CreateSampler) X(DestroySampler) \
    X(CreateShaderModule) X(DestroyShaderModule) X(CreatePipelineLayout) X(DestroyPipelineLayout) \
    X(CreateComputePipelines) X(DestroyPipeline) X(CreateDescriptorSetLayout) X(DestroyDescriptorSetLayout) \
    X(CreateDescriptorPool) X(DestroyDescriptorPool) X(AllocateDescriptorSets) X(UpdateDescriptorSets) \
    X(CreateCommandPool) X(DestroyCommandPool) X(AllocateCommandBuffers) X(BeginCommandBuffer) X(EndCommandBuffer) \
    X(CmdBindDescriptorSets) X(CmdBindPipeline) X(CmdDispatch) X(CmdPipelineBarrier) X(CmdCopyImage) \
    X(CmdCopyImageToBuffer) X(CmdCopyBufferToImage) X(CreateFence) X(DestroyFence) X(WaitForFences)

static char contextKey;
@interface RNFXVulkan : NSObject {
@public
    RNFXVKDevice api;
    RNFXStage stage;
    VkDevice dev;
    VkSampler samplers[2];
#define DECLARE(name) PFN_vk##name name;
    RN_FX_VK_CALLS(DECLARE)
#undef DECLARE
}
@end
@implementation RNFXVulkan
- (void)dealloc {
    for (auto sampler : samplers) if (sampler) DestroySampler(dev, sampler, nullptr);
}
@end

static RNFXVulkan *context(id device) { return objc_getAssociatedObject(device, &contextKey); }
BOOL RNFXHasVulkan(id device) { return context(device) != nil; }

BOOL RNFXAttachVulkan(id device, const RNFXVKDevice *api, RNFXStage stage) {
    if (!device || !api || !api->device || !api->submit || !api->lookup || !stage ||
        !api->memoryTypeCount || api->memoryTypeCount > VK_MAX_MEMORY_TYPES || context(device)) return NO;
    RNFXVulkan *v = [RNFXVulkan new];
    v->api = *api;
    v->dev = api->device;
    v->stage = [stage copy];
#define LOAD(name) if (!(v->name = (PFN_vk##name)api->lookup(v->dev, "vk" #name))) return NO;
    RN_FX_VK_CALLS(LOAD)
#undef LOAD
    for (unsigned i = 0; i < 2; ++i) {
        VkSamplerCreateInfo s{};
        s.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO;
        s.magFilter = s.minFilter = i ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
        s.mipmapMode = i ? VK_SAMPLER_MIPMAP_MODE_LINEAR : VK_SAMPLER_MIPMAP_MODE_NEAREST;
        s.addressModeU = s.addressModeV = s.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        s.maxLod = VK_LOD_CLAMP_NONE;
        if (v->CreateSampler(v->dev, &s, nullptr, &v->samplers[i]) != VK_SUCCESS) return NO;
    }
    objc_setAssociatedObject(device, &contextKey, v, OBJC_ASSOCIATION_RETAIN_NONATOMIC);
    return YES;
}

static bool allocate(RNFXVulkan *v, const VkMemoryRequirements &req, VkMemoryPropertyFlags flags, VkDeviceMemory *out) {
    for (unsigned i = 0; i < v->api.memoryTypeCount; ++i) {
        if (!(req.memoryTypeBits & (1u << i)) || (v->api.properties[i] & flags) != flags) continue;
        VkMemoryAllocateInfo a{};
        a.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
        a.allocationSize = req.size;
        a.memoryTypeIndex = i;
        if (v->AllocateMemory(v->dev, &a, nullptr, out) == VK_SUCCESS) return true;
    }
    return false;
}

@interface RNFXVBuffer : NSObject {
@public
    id owner;
    VkDeviceMemory memory;
    VkBuffer buffer;
    void *mapping;
    size_t size;
}
@end
@implementation RNFXVBuffer
- (void *)contents { return mapping; }
- (void)dealloc {
    RNFXVulkan *v = context(owner);
    if (mapping) v->UnmapMemory(v->dev, memory);
    if (buffer) v->DestroyBuffer(v->dev, buffer, nullptr);
    if (memory) v->FreeMemory(v->dev, memory, nullptr);
}
@end

id<MTLBuffer> RNFXBuffer(id<MTLDevice> device, size_t length) {
    RNFXVulkan *v = context(device);
    if (!v || !length) return nil;
    RNFXVBuffer *b = [RNFXVBuffer new];
    b->owner = device;
    b->size = length;
    VkBufferCreateInfo desc{};
    desc.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
    desc.size = length;
    desc.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT |
                 VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT;
    if (v->CreateBuffer(v->dev, &desc, nullptr, &b->buffer) != VK_SUCCESS) return nil;
    VkMemoryRequirements req{};
    v->GetBufferMemoryRequirements(v->dev, b->buffer, &req);
    if (!allocate(v, req, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, &b->memory) ||
        v->BindBufferMemory(v->dev, b->buffer, b->memory, 0) != VK_SUCCESS ||
        v->MapMemory(v->dev, b->memory, 0, length, 0, &b->mapping) != VK_SUCCESS) return nil;
    return (id)b;
}

struct Format { VkFormat code; unsigned bytes; };
static Format formatOf(MTLPixelFormat f) {
    switch (f) {
        case MTLPixelFormatR8Uint: return {VK_FORMAT_R8_UINT, 1};
        case MTLPixelFormatR8Unorm: return {VK_FORMAT_R8_UNORM, 1};
        case MTLPixelFormatR16Snorm: return {VK_FORMAT_R16_SNORM, 2};
        case MTLPixelFormatR16Float: return {VK_FORMAT_R16_SFLOAT, 2};
        case MTLPixelFormatRG8Unorm: return {VK_FORMAT_R8G8_UNORM, 2};
        case MTLPixelFormatRG16Sint: return {VK_FORMAT_R16G16_SINT, 4};
        case MTLPixelFormatRG16Float: return {VK_FORMAT_R16G16_SFLOAT, 4};
        case MTLPixelFormatRGBA8Unorm: return {VK_FORMAT_R8G8B8A8_UNORM, 4};
        case MTLPixelFormatR32Uint: return {VK_FORMAT_R32_UINT, 4};
        case MTLPixelFormatDepth32Float: // D32 blit yields the original IEEE float bits.
        case MTLPixelFormatR32Float: return {VK_FORMAT_R32_SFLOAT, 4};
        case MTLPixelFormatRG32Float: return {VK_FORMAT_R32G32_SFLOAT, 8};
        case MTLPixelFormatRGBA16Float: return {VK_FORMAT_R16G16B16A16_SFLOAT, 8};
        case MTLPixelFormatRGBA32Float: return {VK_FORMAT_R32G32B32A32_SFLOAT, 16};
        default: return {};
    }
}

@interface RNFXVImage : NSObject {
@public
    id owner;
    VkDeviceMemory memory;
    VkImage image;
    VkImageView view;
    RNFXVImage *parent;
    RNFXVBuffer *transfer;
    BOOL initialized;
    size_t stride;
}
@property(nonatomic) MTLPixelFormat pixelFormat;
@property(nonatomic) NSUInteger width, height, mipmapLevelCount;
@end
static bool makeView(RNFXVImage *t, unsigned base) {
    RNFXVulkan *v = context(t->owner);
    VkImageViewCreateInfo desc{};
    desc.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
    desc.image = t->image;
    desc.format = formatOf(t.pixelFormat).code;
    desc.viewType = VK_IMAGE_VIEW_TYPE_2D;
    desc.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, base, uint32_t(t.mipmapLevelCount), 0, 1};
    return v->CreateImageView(v->dev, &desc, nullptr, &t->view) == VK_SUCCESS;
}
@implementation RNFXVImage
- (id)newTextureViewWithPixelFormat:(MTLPixelFormat)format textureType:(MTLTextureType)type
                             levels:(NSRange)levels slices:(NSRange)slices {
    if (format != _pixelFormat || type != MTLTextureType2D || levels.length != 1 ||
        levels.location >= _mipmapLevelCount || slices.location || slices.length != 1 || parent) return nil;
    RNFXVImage *child = [RNFXVImage new];
    child->owner = owner;
    child->image = image;
    child->parent = self;
    child.width = MAX(1ul, _width >> levels.location);
    child.height = MAX(1ul, _height >> levels.location);
    child.pixelFormat = format;
    child.mipmapLevelCount = 1;
    return makeView(child, unsigned(levels.location)) ? child : nil;
}
- (void)replaceRegion:(MTLRegion)region mipmapLevel:(NSUInteger)level withBytes:(const void *)bytes bytesPerRow:(NSUInteger)row {
    if (!transfer || !bytes || level || region.size.height != 1 || _height != 1 || region.size.width != _width || row != stride)
        [NSException raise:NSInvalidArgumentException format:@"Unsupported FSR initialization data"];
    memcpy(transfer->mapping, bytes, row);
}
- (void)dealloc {
    RNFXVulkan *v = context(owner);
    if (view) v->DestroyImageView(v->dev, view, nullptr);
    if (image && !parent) v->DestroyImage(v->dev, image, nullptr);
    if (memory) v->FreeMemory(v->dev, memory, nullptr);
}
@end

id<MTLTexture> RNFXTexture(id<MTLDevice> device, MTLTextureDescriptor *d) {
    RNFXVulkan *v = context(device);
    const Format f = formatOf(d.pixelFormat);
    if (!v || !f.bytes || !d.width || !d.height || d.width > 16384 || d.height > 16384) return nil;
    RNFXVImage *t = [RNFXVImage new];
    t->owner = device;
    t.pixelFormat = d.pixelFormat;
    t.width = d.width;
    t.height = d.height;
    t.mipmapLevelCount = d.mipmapLevelCount;
    t->stride = d.width * f.bytes;
    VkImageCreateInfo desc{};
    desc.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
    desc.imageType = VK_IMAGE_TYPE_2D;
    desc.format = f.code;
    desc.extent = {uint32_t(d.width), uint32_t(d.height), 1};
    desc.mipLevels = uint32_t(d.mipmapLevelCount);
    desc.arrayLayers = 1;
    desc.samples = VK_SAMPLE_COUNT_1_BIT;
    desc.usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    if (d.usage & MTLTextureUsageShaderWrite) desc.usage |= VK_IMAGE_USAGE_STORAGE_BIT;
    if (v->CreateImage(v->dev, &desc, nullptr, &t->image) != VK_SUCCESS) return nil;
    VkMemoryRequirements req{};
    v->GetImageMemoryRequirements(v->dev, t->image, &req);
    if (!allocate(v, req, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, &t->memory) ||
        v->BindImageMemory(v->dev, t->image, t->memory, 0) != VK_SUCCESS || !makeView(t, 0)) return nil;
    if (d.storageMode == MTLStorageModeShared) {
        t->transfer = (id)RNFXBuffer(device, t->stride * d.height);
        if (!t->transfer) return nil;
    }
    return (id)t;
}

@interface RNFXVPipeline : NSObject {
@public
    id owner;
    VkPipeline pipeline;
    VkPipelineLayout layout;
    VkDescriptorSetLayout bindings;
}
@end
@implementation RNFXVPipeline
- (void)dealloc {
    RNFXVulkan *v = context(owner);
    if (pipeline) v->DestroyPipeline(v->dev, pipeline, nullptr);
    if (layout) v->DestroyPipelineLayout(v->dev, layout, nullptr);
    if (bindings) v->DestroyDescriptorSetLayout(v->dev, bindings, nullptr);
}
@end

static VkDescriptorType kind(RNFXKind k) {
    switch (k) {
        case RNFXRead: return VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
        case RNFXWrite: return VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
        case RNFXSampler: return VK_DESCRIPTOR_TYPE_SAMPLER;
        case RNFXUniform: return VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
        case RNFXBufferRead: case RNFXBufferWrite: return VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
    }
}

id<MTLComputePipelineState> RNFXPipeline(id<MTLDevice> device, const RNFXProgram *p) {
    RNFXVulkan *v = context(device);
    if (!v || !p || !p->count || p->count > 32) return nil;
    RNFXVPipeline *state = [RNFXVPipeline new];
    state->owner = device;
    VkDescriptorSetLayoutBinding slots[32]{};
    for (unsigned i = 0; i < p->count; ++i) {
        auto &b = slots[i];
        b.binding = p->slots[i].binding;
        b.descriptorType = kind(p->slots[i].kind);
        b.descriptorCount = 1;
        b.stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
    }
    VkDescriptorSetLayoutCreateInfo set{};
    set.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
    set.bindingCount = p->count;
    set.pBindings = slots;
    if (v->CreateDescriptorSetLayout(v->dev, &set, nullptr, &state->bindings) != VK_SUCCESS) return nil;
    VkPipelineLayoutCreateInfo layout{};
    layout.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
    layout.setLayoutCount = 1;
    layout.pSetLayouts = &state->bindings;
    if (v->CreatePipelineLayout(v->dev, &layout, nullptr, &state->layout) != VK_SUCCESS) return nil;
    VkShaderModuleCreateInfo shader{};
    shader.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
    shader.codeSize = p->bytes;
    shader.pCode = p->code;
    VkComputePipelineCreateInfo info{};
    info.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO;
    info.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    info.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
    info.stage.pName = "main";
    info.layout = state->layout;
    if (v->CreateShaderModule(v->dev, &shader, nullptr, &info.stage.module) != VK_SUCCESS) return nil;
    auto result = v->CreateComputePipelines(v->dev, VK_NULL_HANDLE, 1, &info, nullptr, &state->pipeline);
    v->DestroyShaderModule(v->dev, info.stage.module, nullptr);
    return result == VK_SUCCESS ? (id)state : nil;
}

// Exactly one command pool, descriptor pool and fence per encoded effect.
// The deferred submit block holds this batch and all resources through its fence.
@interface RNFXVBatch : NSObject {
@public
    RNFXVulkan *vk;
    VkCommandPool pool;
    VkCommandBuffer cmd;
    VkDescriptorPool descriptors;
    VkFence done;
    NSMutableArray *held;
    NSMapTable *gameImages;
    RNFXTransfer transfers[5];
    NSUInteger count;
}
@property(nonatomic, strong) id device;
- (RNFXVImage *)resolve:(id)texture;
- (void)barrier;
- (BOOL)submit;
@end

static VkBufferImageCopy region(RNFXVImage *image) {
    VkBufferImageCopy r{};
    r.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    r.imageExtent = {uint32_t(image.width), uint32_t(image.height), 1};
    return r;
}

@implementation RNFXVBatch
- (void)dealloc {
    if (done) vk->DestroyFence(vk->dev, done, nullptr);
    if (pool) vk->DestroyCommandPool(vk->dev, pool, nullptr);
    if (descriptors) vk->DestroyDescriptorPool(vk->dev, descriptors, nullptr);
}
- (BOOL)start {
    held = [NSMutableArray new];
    gameImages = [NSMapTable mapTableWithKeyOptions:NSPointerFunctionsObjectPointerPersonality
                                      valueOptions:NSPointerFunctionsStrongMemory];
    VkCommandPoolCreateInfo p{};
    p.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
    p.queueFamilyIndex = vk->api.family;
    if (vk->CreateCommandPool(vk->dev, &p, nullptr, &pool) != VK_SUCCESS) return NO;
    VkCommandBufferAllocateInfo a{};
    a.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
    a.commandPool = pool;
    a.commandBufferCount = 1;
    if (vk->AllocateCommandBuffers(vk->dev, &a, &cmd) != VK_SUCCESS) return NO;
    VkDescriptorPoolSize sizes[] = {{VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 512}, {VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 512},
        {VK_DESCRIPTOR_TYPE_SAMPLER, 128}, {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 64}, {VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 256}};
    VkDescriptorPoolCreateInfo d{};
    d.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
    d.maxSets = 128;
    d.poolSizeCount = sizeof(sizes) / sizeof(*sizes);
    d.pPoolSizes = sizes;
    if (vk->CreateDescriptorPool(vk->dev, &d, nullptr, &descriptors) != VK_SUCCESS) return NO;
    VkFenceCreateInfo f{};
    f.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
    if (vk->CreateFence(vk->dev, &f, nullptr, &done) != VK_SUCCESS) return NO;
    VkCommandBufferBeginInfo b{};
    b.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
    b.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    return vk->BeginCommandBuffer(cmd, &b) == VK_SUCCESS;
}
- (void)barrier {
    VkMemoryBarrier b{};
    b.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER;
    b.srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT;
    b.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
    vk->CmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                           0, 1, &b, 0, nullptr, 0, nullptr);
}
- (RNFXVImage *)resolve:(id)texture {
    RNFXVImage *t = [texture isKindOfClass:RNFXVImage.class] ? texture : [gameImages objectForKey:texture];
    if (!t || t->owner != _device) return nil;
    [held addObject:t];
    RNFXVImage *base = t->parent ?: t;
    if (!base->initialized) {
        VkImageMemoryBarrier b{};
        b.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
        b.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
        b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b.image = base->image;
        b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, uint32_t(base.mipmapLevelCount), 0, 1};
        b.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        b.newLayout = VK_IMAGE_LAYOUT_GENERAL;
        vk->CmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                               0, 0, nullptr, 0, nullptr, 1, &b);
        base->initialized = YES;
        if (base->transfer && base != [gameImages objectForKey:transfers[0].texture]) {
            auto copy = region(base);
            vk->CmdCopyBufferToImage(cmd, base->transfer->buffer, base->image, VK_IMAGE_LAYOUT_GENERAL, 1, &copy);
            [self barrier];
        }
    }
    return t;
}
- (id)computeCommandEncoder { return self; }
- (void)barrierAfterQueueStages:(MTLStages)a beforeStages:(MTLStages)b visibilityOptions:(MTL4VisibilityOptions)c {
    (void)a; (void)b; (void)c; [self barrier];
}
- (void)barrierAfterEncoderStages:(MTLStages)a beforeEncoderStages:(MTLStages)b visibilityOptions:(MTL4VisibilityOptions)c {
    (void)a; (void)b; (void)c; [self barrier];
}
- (void)barrierAfterStages:(MTLStages)a beforeQueueStages:(MTLStages)b visibilityOptions:(MTL4VisibilityOptions)c {
    (void)a; (void)b; (void)c; [self barrier];
}
- (void)copyFromTexture:(id)source toTexture:(id)destination {
    RNFXVImage *src = [self resolve:source], *dst = [self resolve:destination];
    if (!src || !dst) [NSException raise:NSInvalidArgumentException format:@"Invalid interpolation history"];
    VkImageCopy copy{};
    copy.srcSubresource = copy.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    copy.extent = region(src).imageExtent;
    vk->CmdCopyImage(cmd, src->image, VK_IMAGE_LAYOUT_GENERAL, dst->image, VK_IMAGE_LAYOUT_GENERAL, 1, &copy);
}
- (void)endEncoding {}
- (BOOL)submit {
    if (vk->api.submit(vk->api.owner, cmd, done) != VK_SUCCESS) return NO;
    return vk->WaitForFences(vk->dev, 1, &done, VK_TRUE, UINT64_MAX) == VK_SUCCESS;
}
@end

id<MTL4CommandBuffer> RNFXBegin(id commands, const RNFXFrame *frame) {
    id device = [commands device];
    RNFXVulkan *v = context(device);
    if (!v) return nil;
    RNFXVBatch *batch = [RNFXVBatch new];
    batch->vk = v;
    batch.device = device;
    if (![batch start]) return nil;
    id<MTLTexture> textures[] = {frame->output, frame->color, frame->depth, frame->motion, frame->reactive};
    batch->count = frame->reactive ? 5 : 4;
    for (unsigned i = 0; i < batch->count; ++i) {
        id<MTLTexture> texture = textures[i];
        if (!texture || texture.device != device || [batch->gameImages objectForKey:texture]) return nil;
        MTLTextureDescriptor *d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:texture.pixelFormat
            width:texture.width height:texture.height mipmapped:NO];
        d.storageMode = MTLStorageModeShared;
        d.usage = MTLTextureUsageShaderRead | (i ? 0 : MTLTextureUsageShaderWrite);
        RNFXVImage *image = (id)RNFXTexture(device, d);
        if (!image || !image->transfer) return nil;
        [batch->gameImages setObject:image forKey:texture];
        batch->transfers[i] = {texture, image->transfer->mapping, image->stride, image->transfer->size};
    }
    return (id)batch;
}

BOOL RNFXEncode(id<MTL4ComputeCommandEncoder> encoder, id<MTLComputePipelineState> pipeline,
                const RNFXProgram *p, MTLSize groups, const RNFXArgument *args) {
    RNFXVBatch *batch = (id)encoder;
    RNFXVPipeline *state = (id)pipeline;
    if (!state || !batch || !p || p->count > 32 || state->owner != batch.device) return NO;
    RNFXVulkan *v = batch->vk;
    [batch->held addObject:state];
    VkDescriptorSet set{};
    VkDescriptorSetAllocateInfo allocate{};
    allocate.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
    allocate.descriptorPool = batch->descriptors;
    allocate.descriptorSetCount = 1;
    allocate.pSetLayouts = &state->bindings;
    if (v->AllocateDescriptorSets(v->dev, &allocate, &set) != VK_SUCCESS) return NO;
    VkWriteDescriptorSet writes[32]{};
    VkDescriptorBufferInfo buffers[32]{};
    VkDescriptorImageInfo images[32]{};
    for (unsigned i = 0; i < p->count; ++i) {
        auto &w = writes[i];
        w.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        w.dstSet = set;
        w.dstBinding = p->slots[i].binding;
        w.descriptorCount = 1;
        w.descriptorType = kind(p->slots[i].kind);
        const auto &a = args[i];
        switch (p->slots[i].kind) {
            case RNFXRead: case RNFXWrite: {
                RNFXVImage *t = [batch resolve:a.texture];
                if (!t) return NO;
                images[i].imageView = t->view;
                images[i].imageLayout = VK_IMAGE_LAYOUT_GENERAL;
                w.pImageInfo = &images[i];
                break;
            }
            case RNFXSampler:
                images[i].sampler = v->samplers[std::wcscmp(p->slots[i].name, L"s_LinearClamp") == 0];
                w.pImageInfo = &images[i];
                break;
            case RNFXBufferRead: case RNFXBufferWrite: case RNFXUniform: {
                RNFXVBuffer *b = (id)a.buffer;
                if (p->slots[i].kind == RNFXUniform) {
                    if (!a.data || !a.bytes || a.bytes > 1024) return NO;
                    b = (id)RNFXBuffer(batch.device, (a.bytes + 255) & ~(size_t)255);
                    if (!b) return NO;
                    memset(b->mapping, 0, b->size);
                    memcpy(b->mapping, a.data, a.bytes);
                }
                if (!b || b->owner != batch.device) return NO;
                [batch->held addObject:b];
                buffers[i] = {b->buffer, 0, b->size};
                w.pBufferInfo = &buffers[i];
                break;
            }
        }
    }
    v->UpdateDescriptorSets(v->dev, p->count, writes, 0, nullptr);
    v->CmdBindPipeline(batch->cmd, VK_PIPELINE_BIND_POINT_COMPUTE, state->pipeline);
    v->CmdBindDescriptorSets(batch->cmd, VK_PIPELINE_BIND_POINT_COMPUTE, state->layout, 0, 1, &set, 0, nullptr);
    v->CmdDispatch(batch->cmd, uint32_t(groups.width), uint32_t(groups.height), uint32_t(groups.depth));
    [batch barrier];
    return YES;
}

BOOL RNFXFinish(id<MTL4CommandBuffer> recording, id commands) {
    RNFXVBatch *batch = (id)recording;
    RNFXVulkan *v = batch->vk;
    RNFXVImage *output = [batch resolve:batch->transfers[0].texture];
    if (!output || !output->transfer) return NO;
    auto copy = region(output);
    v->CmdCopyImageToBuffer(batch->cmd, output->image, VK_IMAGE_LAYOUT_GENERAL, output->transfer->buffer, 1, &copy);
    VkMemoryBarrier b{};
    b.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER;
    b.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    b.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
    v->CmdPipelineBarrier(batch->cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT,
                          0, 1, &b, 0, nullptr, 0, nullptr);
    if (v->EndCommandBuffer(batch->cmd) != VK_SUCCESS) return NO;
    return v->stage(commands, batch->transfers, batch->count, ^BOOL{ return [batch submit]; });
}
