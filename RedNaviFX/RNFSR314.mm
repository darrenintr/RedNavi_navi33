// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026 Helemen7 and RedNavi contributors

#import "RNFSR314Internal.h"
#include "RNFSR314Port.hpp"
#include <FidelityFX/host/ffx_fsr3upscaler.h>
#include <FidelityFX/host/ffx_frameinterpolation.h>
#include <FidelityFX/host/ffx_opticalflow.h>
#include <memory>
#include <vector>

namespace {
constexpr unsigned RNFlowBase = 64, RNInterpBase = 128;
#include "RNFSR314Programs.h"

static_assert(FFX_FSR3UPSCALER_VERSION_MAJOR == 3 && FFX_FSR3UPSCALER_VERSION_MINOR == 1 &&
              FFX_FSR3UPSCALER_VERSION_PATCH == 4, "Requires FSR Upscaler 3.1.4");

MTLPixelFormat pixelFormat(FfxSurfaceFormat format) {
    switch (format) {
        case FFX_SURFACE_FORMAT_R8_UNORM: return MTLPixelFormatR8Unorm;
        case FFX_SURFACE_FORMAT_R8_UINT: return MTLPixelFormatR8Uint;
        case FFX_SURFACE_FORMAT_R8G8_UNORM: return MTLPixelFormatRG8Unorm;
        case FFX_SURFACE_FORMAT_R16G16_SINT: return MTLPixelFormatRG16Sint;
        case FFX_SURFACE_FORMAT_R16_SNORM: return MTLPixelFormatR16Snorm;
        case FFX_SURFACE_FORMAT_R16_FLOAT: return MTLPixelFormatR16Float;
        case FFX_SURFACE_FORMAT_R32_FLOAT: return MTLPixelFormatR32Float;
        case FFX_SURFACE_FORMAT_R32_UINT: return MTLPixelFormatR32Uint;
        case FFX_SURFACE_FORMAT_R16G16_FLOAT: return MTLPixelFormatRG16Float;
        case FFX_SURFACE_FORMAT_R32G32_FLOAT: return MTLPixelFormatRG32Float;
        case FFX_SURFACE_FORMAT_R8G8B8A8_UNORM: return MTLPixelFormatRGBA8Unorm;
        case FFX_SURFACE_FORMAT_R16G16B16A16_FLOAT: return MTLPixelFormatRGBA16Float;
        case FFX_SURFACE_FORMAT_R32G32B32A32_FLOAT: return MTLPixelFormatRGBA32Float;
        default: return MTLPixelFormatInvalid;
    }
}

FfxResource external(id<MTLTexture> t, FfxSurfaceFormat format, bool writable = false) {
    FfxResource r{};
    if (t) {
        r.resource = (__bridge void *)t;
        r.state = writable ? FFX_RESOURCE_STATE_UNORDERED_ACCESS : FFX_RESOURCE_STATE_COMPUTE_READ;
        r.description.type = FFX_RESOURCE_TYPE_TEXTURE2D;
        r.description.width = uint32_t(t.width);
        r.description.height = uint32_t(t.height);
        r.description.mipCount = r.description.depth = 1;
        r.description.format = format;
        r.description.usage = writable ? FFX_RESOURCE_USAGE_UAV : FFX_RESOURCE_USAGE_READ_ONLY;
    }
    return r;
}

struct Resource {
    id<MTLTexture> texture;
    FfxResourceDescription desc{};
    NSArray<id<MTLTexture>> *levels;
    id<MTLBuffer> buffer;
};

// One view, one ordered queue. SDK resource indices refer to this context only.
// Internal textures and pipelines have context lifetime. Each recorded dispatch
// retains its own snapshot, even if a later frame requires a new context.
struct Context {
    alignas(16) FfxFsr3UpscalerContext sdk{};
    id<MTLDevice> device;
    id<MTL4ComputeCommandEncoder> encoder;
    id<MTLComputePipelineState> pipelines[std::size(rn_programs)]{};
    std::vector<Resource> resources{Resource{}};
    id<MTLTexture> dilatedDepth, dilatedMotion, nearestDepth;
    unsigned variant, passCount = 0;
    bool created = false, failed = false;
    uint32_t flowMask = 0, interpolationMask = 0;

    Context(id<MTLDevice> d, unsigned v) : device(d), variant(v) {}
    ~Context() { if (created) ffxFsr3UpscalerContextDestroy(&sdk); }
    Context(const Context &) = delete;
    Context &operator=(const Context &) = delete;

    static Context &get(FfxInterface *api) { return *static_cast<Context *>(api->device); }
    static FfxInterface interfaceFor(Context *owner);
    bool create(const RNFXFrame &frame);
    bool record(id<MTL4CommandBuffer> commands, const RNFXFrame &frame);

    id<MTLTexture> allocate(const FfxCreateResourceDescription &req) {
        const auto &d = req.resourceDescription;
        const auto format = pixelFormat(d.format);
        if (d.type != FFX_RESOURCE_TYPE_TEXTURE2D || format == MTLPixelFormatInvalid) return nil;
        MTLTextureDescriptor *desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:format
            width:d.width height:d.height mipmapped:d.mipCount == 0];
        if (d.mipCount) desc.mipmapLevelCount = d.mipCount;
        desc.usage = MTLTextureUsageShaderRead;
        if (d.usage & FFX_RESOURCE_USAGE_UAV) desc.usage |= MTLTextureUsageShaderWrite;
        if (desc.mipmapLevelCount > 1) desc.usage |= MTLTextureUsagePixelFormatView;
        const auto &init = req.initData;
        desc.storageMode = init.type == FFX_RESOURCE_INIT_DATA_TYPE_UNINITIALIZED ?
                           MTLStorageModePrivate : MTLStorageModeShared;
        id<MTLTexture> t = RNFXTexture(device, desc);
        if (!t || init.type == FFX_RESOURCE_INIT_DATA_TYPE_UNINITIALIZED) return t;
        // The 3.1.4 component only supplies single-row LUTs and scalar defaults.
        if (!init.size || d.height != 1 || (init.type != FFX_RESOURCE_INIT_DATA_TYPE_BUFFER &&
                                           init.type != FFX_RESOURCE_INIT_DATA_TYPE_VALUE)) return nil;
        std::vector<unsigned char> fill;
        if (init.type == FFX_RESOURCE_INIT_DATA_TYPE_VALUE) fill.assign(init.size, init.value);
        [t replaceRegion:MTLRegionMake2D(0, 0, d.width, 1) mipmapLevel:0
               withBytes:fill.empty() ? init.buffer : fill.data() bytesPerRow:init.size];
        return t;
    }

    FfxErrorCode add(id<MTLTexture> texture, FfxResourceDescription d, FfxResourceInternal *out) {
        if (!texture) return FFX_ERROR_BACKEND_API_ERROR;
        d.mipCount = uint32_t(texture.mipmapLevelCount);
        NSMutableArray *levels = nil;
        if (d.mipCount > 1) {
            levels = [NSMutableArray new];
            for (NSUInteger i = 0; i < d.mipCount; ++i) {
                id<MTLTexture> view = [texture newTextureViewWithPixelFormat:texture.pixelFormat
                    textureType:MTLTextureType2D levels:NSMakeRange(i, 1) slices:NSMakeRange(0, 1)];
                if (!view) return FFX_ERROR_BACKEND_API_ERROR;
                [levels addObject:view];
            }
        }
        out->internalIndex = int32_t(resources.size());
        resources.push_back({texture, d, levels, nil});
        return FFX_OK;
    }

    id<MTLTexture> image(FfxResourceInternal resource, int mip = -1) {
        const auto index = size_t(resource.internalIndex);
        if (!index || index >= resources.size()) return nil;
        const auto &r = resources[index];
        if (mip < 0) return r.texture;
        if (unsigned(mip) >= r.desc.mipCount) return nil;
        return r.levels ? r.levels[mip] : r.texture;
    }

    const RNFXProgram *find(unsigned pass, MTLPixelFormat clear = MTLPixelFormatInvalid) {
        const unsigned match = pass >= RNInterpBase ? variant & 2 : pass >= RNFlowBase ? 0 : variant;
        for (const auto &p : rn_programs)
            if (pass == p.pass && clear == p.clearFormat && (clear || match == p.variant)) return &p;
        return nullptr;
    }

    FfxErrorCode pipeline(FfxPass pass, const FfxPipelineDescription *desc, FfxPipelineState *out) {
        out->passId = pass;
        wcscpy_s(out->name, desc->name);
        // AMD creates these optional passes even when no dispatch requests them.
        // Leave them unbound. Any attempt to schedule one fails in compute().
        if (pass == FFX_FSR3UPSCALER_PASS_DEBUG_VIEW || pass == FFX_FSR3UPSCALER_PASS_GENERATE_REACTIVE ||
            pass == FFX_FSR3UPSCALER_PASS_ACCUMULATE_SHARPEN || pass == FFX_FSR3UPSCALER_PASS_RCAS ||
            pass == RNInterpBase + FFX_FRAMEINTERPOLATION_PASS_DEBUG_VIEW) return FFX_OK;
        const auto *p = find(pass);
        if (!p) return FFX_ERROR_INVALID_ARGUMENT;
        for (unsigned i = 0; i < p->count; ++i) {
            const auto &slot = p->slots[i];
            FfxResourceBinding *b;
            switch (slot.kind) {
                case RNFXRead: b = &out->srvTextureBindings[out->srvTextureCount++]; break;
                case RNFXWrite: b = &out->uavTextureBindings[out->uavTextureCount++]; break;
                case RNFXBufferRead: b = &out->srvBufferBindings[out->srvBufferCount++]; break;
                case RNFXBufferWrite: b = &out->uavBufferBindings[out->uavBufferCount++]; break;
                case RNFXUniform:
                    if (out->constCount >= FFX_MAX_NUM_CONST_BUFFERS) return FFX_ERROR_INVALID_SIZE;
                    b = &out->constantBufferBindings[out->constCount++];
                    break;
                case RNFXSampler: continue;
            }
            b->slotIndex = i;
            if (wcscpy_s(b->name, slot.name)) return FFX_ERROR_INVALID_ARGUMENT;
        }
        return FFX_OK;
    }

    bool emit(const RNFXProgram *p, MTLSize groups, const RNFXArgument *args) {
        auto &state = pipelines[p - rn_programs];
        if (!state) state = RNFXPipeline(device, p);
        if (!state || !RNFXEncode(encoder, state, p, groups, args)) return false;
        return true;
    }

    bool clear(const FfxClearFloatJobDescription &job) {
        id<MTLTexture> texture = image(job.target);
        const auto *p = find(FFX_FSR3UPSCALER_PASS_COUNT, texture.pixelFormat);
        if (!texture || !p) return false;
        for (unsigned i = 0; i < texture.mipmapLevelCount; ++i) {
            id<MTLTexture> t = image(job.target, i);
            RNFXArgument args[] = {{t, nullptr, 0, nil}, {nil, job.color, sizeof(job.color), nil}};
            if (!emit(p, MTLSizeMake((t.width+7)/8, (t.height+7)/8, 1), args)) return false;
        }
        return true;
    }

    bool compute(const FfxComputeJobDescription &job) {
        const auto &pipeline = job.pipeline;
        const auto *p = find(pipeline.passId);
        if (!p) return false;
        if (p->pass >= RNInterpBase) interpolationMask |= 1u << (p->pass - RNInterpBase);
        else if (p->pass >= RNFlowBase) flowMask |= 1u << (p->pass - RNFlowBase);
        else if (pipeline.passId != passCount) return false;
        RNFXArgument args[32]{};
        for (unsigned i = 0; i < pipeline.srvTextureCount; ++i)
            args[pipeline.srvTextureBindings[i].slotIndex].texture = image(job.srvTextures[i].resource);
        for (unsigned i = 0; i < pipeline.uavTextureCount; ++i) {
            const auto &uav = job.uavTextures[i];
            auto mip = uav.mip;
            // FI declares a fixed pyramid of 13 views even at smaller display
            // sizes. As in the SDK backend, bind level zero to unused slots.
            if (p->pass >= RNInterpBase && mip >= image(uav.resource).mipmapLevelCount) mip = 0;
            args[pipeline.uavTextureBindings[i].slotIndex].texture = image(uav.resource, mip);
        }
        for (unsigned i = 0; i < pipeline.srvBufferCount; ++i)
            args[pipeline.srvBufferBindings[i].slotIndex].buffer =
                resources.at(job.srvBuffers[i].resource.internalIndex).buffer;
        for (unsigned i = 0; i < pipeline.uavBufferCount; ++i)
            args[pipeline.uavBufferBindings[i].slotIndex].buffer =
                resources.at(job.uavBuffers[i].resource.internalIndex).buffer;
        for (unsigned i = 0; i < pipeline.constCount; ++i) {
            auto &arg = args[pipeline.constantBufferBindings[i].slotIndex];
            arg.data = job.cbs[i].data;
            arg.bytes = job.cbs[i].num32BitEntries * sizeof(uint32_t);
        }
        ++passCount;
        return emit(p, MTLSizeMake(job.dimensions[0], job.dimensions[1], job.dimensions[2]), args);
    }

    bool schedule(const FfxGpuJobDescription &job) {
        switch (job.jobType) {
            case FFX_GPU_JOB_DISCARD: return true; // No transient memory aliasing.
            case FFX_GPU_JOB_BARRIER:
                [encoder barrierAfterEncoderStages:MTLStageDispatch beforeEncoderStages:MTLStageDispatch
                           visibilityOptions:MTL4VisibilityOptionDevice];
                return true;
            case FFX_GPU_JOB_COPY: {
                auto src = image(job.copyJobDescriptor.src), dst = image(job.copyJobDescriptor.dst);
                if (!src || !dst || src.width != dst.width || src.height != dst.height ||
                    src.pixelFormat != dst.pixelFormat) return false;
                [encoder barrierAfterEncoderStages:MTLStageDispatch beforeEncoderStages:MTLStageBlit
                           visibilityOptions:MTL4VisibilityOptionDevice];
                [encoder copyFromTexture:src toTexture:dst];
                [encoder barrierAfterEncoderStages:MTLStageBlit beforeEncoderStages:MTLStageDispatch
                           visibilityOptions:MTL4VisibilityOptionDevice];
                return true;
            }
            case FFX_GPU_JOB_CLEAR_FLOAT: return clear(job.clearJobDescriptor);
            case FFX_GPU_JOB_COMPUTE: return compute(job.computeJobDescriptor);
            default: return false;
        }
    }
};

FfxInterface Context::interfaceFor(Context *owner) {
    FfxInterface api{};
    api.device = owner;
    api.fpGetSDKVersion = [](FfxInterface *) -> FfxVersionNumber { return FFX_SDK_MAKE_VERSION(1, 1, 4); };
    api.fpCreateBackendContext = [](FfxInterface *, FfxEffect effect, FfxEffectBindlessConfig *, uint32_t *id)
        -> FfxErrorCode {
            *id = effect;
            return effect == FFX_EFFECT_FSR3UPSCALER || effect == FFX_EFFECT_OPTICALFLOW ||
                   effect == FFX_EFFECT_FRAMEINTERPOLATION ? FFX_OK : FFX_ERROR_INVALID_ARGUMENT;
        };
    api.fpGetDeviceCapabilities = [](FfxInterface *, FfxDeviceCapabilities *caps) -> FfxErrorCode {
        *caps = {}; // Portable FP32 permutation, no forced subgroup width.
        return FFX_OK;
    };
    api.fpCreateResource = [](FfxInterface *a, const FfxCreateResourceDescription *req, uint32_t, FfxResourceInternal *r) -> FfxErrorCode {
        auto &c = get(a);
        const auto &desc = req->resourceDescription;
        if (desc.type == FFX_RESOURCE_TYPE_BUFFER) {
            if (desc.size != 8 || desc.stride != 4) return FFX_ERROR_INVALID_SIZE;
            id<MTLBuffer> buffer = RNFXBuffer(c.device, desc.size);
            if (!buffer.contents) return FFX_ERROR_BACKEND_API_ERROR;
            memset(buffer.contents, 0, desc.size);
            r->internalIndex = int32_t(c.resources.size());
            c.resources.push_back({nil, desc, nil, buffer});
            return FFX_OK;
        }
        return c.add(c.allocate(*req), desc, r);
    };
    api.fpRegisterResource = [](FfxInterface *a, const FfxResource *r, uint32_t, FfxResourceInternal *out) {
        auto &c = get(a);
        const auto result = c.add((__bridge id<MTLTexture>)r->resource, r->description, out);
        if (result != FFX_OK) c.failed = true;
        return result;
    };
    api.fpGetResourceDescription = [](FfxInterface *a, FfxResourceInternal r) {
        return get(a).resources.at(r.internalIndex).desc;
    };
    api.fpCreatePipeline = [](FfxInterface *a, FfxEffect effect, FfxPass pass, uint32_t, const FfxPipelineDescription *desc,
                              uint32_t, FfxPipelineState *out) {
        unsigned base = effect == FFX_EFFECT_OPTICALFLOW ? RNFlowBase :
                        effect == FFX_EFFECT_FRAMEINTERPOLATION ? RNInterpBase : 0;
        return get(a).pipeline(base + pass, desc, out);
    };
    // The SDK's local data survives through scheduling. RNFXEncode copies it
    // into Metal buffers synchronously before the callback returns.
    api.fpStageConstantBufferDataFunc = [](FfxInterface *, void *bytes, uint32_t size, FfxConstantBuffer *cb)
        -> FfxErrorCode { *cb = {size / 4, static_cast<uint32_t *>(bytes)}; return FFX_OK; };
    api.fpScheduleGpuJob = [](FfxInterface *a, const FfxGpuJobDescription *job) -> FfxErrorCode {
        auto &c = get(a);
        // Dispatch in 1.1.4 does not propagate every backend error. Latch it.
        if (!c.failed && !c.schedule(*job)) c.failed = true;
        return c.failed ? FFX_ERROR_BACKEND_API_ERROR : FFX_OK;
    };
    api.fpExecuteGpuJobs = [](FfxInterface *a, FfxCommandList, uint32_t) -> FfxErrorCode {
        return get(a).failed ? FFX_ERROR_BACKEND_API_ERROR : FFX_OK;
    };
    // Lifetime is owned by the context vectors, never release aliased indices separately.
    api.fpUnregisterResources = [](FfxInterface *, FfxCommandList, uint32_t) -> FfxErrorCode { return FFX_OK; };
    api.fpDestroyPipeline = [](FfxInterface *, FfxPipelineState *, uint32_t) -> FfxErrorCode { return FFX_OK; };
    api.fpDestroyResource = [](FfxInterface *, FfxResourceInternal, uint32_t) -> FfxErrorCode { return FFX_OK; };
    api.fpDestroyBackendContext = [](FfxInterface *, uint32_t) -> FfxErrorCode { return FFX_OK; };
    return api;
}

bool Context::create(const RNFXFrame &frame) {
    FfxFsr3UpscalerContextDescription d{};
    d.maxRenderSize = {uint32_t(frame.color.width), uint32_t(frame.color.height)};
    d.maxUpscaleSize = {uint32_t(frame.output.width), uint32_t(frame.output.height)};
    d.flags = FFX_FSR3UPSCALER_ENABLE_AUTO_EXPOSURE;
    if (frame.depthReversed) d.flags |= FFX_FSR3UPSCALER_ENABLE_DEPTH_INVERTED;
    if (frame.camera.linearHDR) d.flags |= FFX_FSR3UPSCALER_ENABLE_HIGH_DYNAMIC_RANGE;
    d.backendInterface = interfaceFor(this);
    if (ffxFsr3UpscalerContextCreate(&sdk, &d) != FFX_OK) return false;
    created = true;
    FfxFsr3UpscalerSharedResourceDescriptions shared{};
    if (ffxFsr3UpscalerGetSharedResourceDescriptions(&sdk, &shared) != FFX_OK) return false;
    dilatedDepth = allocate(shared.dilatedDepth);
    dilatedMotion = allocate(shared.dilatedMotionVectors);
    nearestDepth = allocate(shared.reconstructedPrevNearestDepth);
    return dilatedDepth && dilatedMotion && nearestDepth;
}

bool Context::record(id<MTL4CommandBuffer> commands, const RNFXFrame &f) {
    FfxFsr3UpscalerDispatchDescription d{};
    d.commandList = (__bridge void *)commands;
    d.color = external(f.color, FFX_SURFACE_FORMAT_R16G16B16A16_FLOAT);
    d.depth = external(f.depth, FFX_SURFACE_FORMAT_R32_FLOAT);
    d.motionVectors = external(f.motion, FFX_SURFACE_FORMAT_R16G16_FLOAT);
    d.reactive = external(f.reactive, FFX_SURFACE_FORMAT_R8_UNORM);
    d.output = external(f.output, FFX_SURFACE_FORMAT_R16G16B16A16_FLOAT, true);
    d.dilatedDepth = external(dilatedDepth, FFX_SURFACE_FORMAT_R32_FLOAT, true);
    d.dilatedMotionVectors = external(dilatedMotion, FFX_SURFACE_FORMAT_R16G16_FLOAT, true);
    d.reconstructedPrevNearestDepth = external(nearestDepth, FFX_SURFACE_FORMAT_R32_UINT, true);
    d.renderSize = {uint32_t(f.color.width), uint32_t(f.color.height)};
    d.upscaleSize = {uint32_t(f.output.width), uint32_t(f.output.height)};
    d.jitterOffset = {f.jitterX, f.jitterY};
    d.motionVectorScale = {f.motionScaleX, f.motionScaleY};
    d.preExposure = f.preExposure;
    d.reset = f.reset;
    d.frameTimeDelta = f.camera.milliseconds;
    d.cameraNear = f.depthReversed ? f.camera.farDistance : f.camera.nearDistance;
    d.cameraFar = f.depthReversed ? f.camera.nearDistance : f.camera.farDistance;
    d.cameraFovAngleVertical = f.camera.verticalFovRadians;
    d.viewSpaceToMetersFactor = f.camera.metersPerUnit;
    passCount = 0;
    const auto permanent = resources.size();
    encoder = [commands computeCommandEncoder];
    if (!encoder) return false;
    @try {
        [encoder barrierAfterQueueStages:MTLStageAll beforeStages:MTLStageDispatch visibilityOptions:MTL4VisibilityOptionDevice];
        // RedNavi serial compute dispatches insert Vulkan memory dependencies.
        const auto rc = ffxFsr3UpscalerContextDispatch(&sdk, &d);
        [encoder barrierAfterStages:MTLStageDispatch beforeQueueStages:MTLStageAll visibilityOptions:MTL4VisibilityOptionDevice];
        return rc == FFX_OK && !failed && passCount == 7;
    } @finally {
        resources.resize(permanent);
        [encoder endEncoding];
        encoder = nil;
    }
}
} // namespace

RNTemporalScaler *RNFXCreate314(id<MTLDevice> device, MTLFXTemporalScalerDescriptor *desc) {
    // Both pyramid passes bind six levels beginning at half the render size.
    if (desc.inputWidth < 64 || desc.inputHeight < 64 ||
        ffxFsr3UpscalerGetEffectVersion() != FFX_SDK_MAKE_VERSION(3, 1, 4)) return nil;
    __block std::shared_ptr<Context> state;
    return [[RNTemporalScaler alloc] initWithDevice:device descriptor:desc
        recorder:^BOOL(id<MTL4CommandBuffer> commands, const RNFXFrame *frame) {
            id<MTL4CommandBuffer> recording = RNFXBegin(commands, frame);
            if (!recording) return NO;
            const unsigned variant = (frame->depthReversed ? 2 : 0) | (frame->camera.linearHDR ? 1 : 0);
            if (!state || state->variant != variant) {
                auto fresh = std::make_shared<Context>(device, variant);
                if (!fresh->create(*frame)) return NO;
                state = std::move(fresh);
            }
            BOOL success = NO;
            @try {
                success = state->record(recording, *frame) && RNFXFinish(recording, commands);
                return success;
            } @finally {
                if (!success) state.reset();
            }
        }];
}

namespace {
// Independent per-view history. Unlike the upscaler, the interpolator takes
// display-sized color and render-sized motion/depth. It also works at 1:1.
struct Interpolation : Context {
    alignas(16) FfxOpticalflowContext flow{};
    alignas(16) FfxFrameInterpolationContext fi{};
    id<MTLTexture> vectors, scene;
    bool flowCreated = false, fiCreated = false;
    uint64_t frameID = 0;

    using Context::Context;
    ~Interpolation() {
        if (fiCreated) ffxFrameInterpolationContextDestroy(&fi);
        if (flowCreated) ffxOpticalflowContextDestroy(&flow);
    }

    bool initialize(const RNFXFrame &f) {
        FfxOpticalflowContextDescription o{};
        o.backendInterface = interfaceFor(this);
        o.resolution = {uint32_t(f.output.width), uint32_t(f.output.height)};
        if (ffxOpticalflowContextCreate(&flow, &o) != FFX_OK) return false;
        flowCreated = true;
        FfxOpticalflowSharedResourceDescriptions images{};
        if (ffxOpticalflowGetSharedResourceDescriptions(&flow, &images) != FFX_OK) return false;
        vectors = allocate(images.opticalFlowVector);
        scene = allocate(images.opticalFlowSCD);

        FfxFrameInterpolationContextDescription d{};
        d.displaySize = o.resolution;
        d.maxRenderSize = {uint32_t(f.depth.width), uint32_t(f.depth.height)};
        d.backendInterface = interfaceFor(this);
        d.backBufferFormat = d.previousInterpolationSourceFormat = FFX_SURFACE_FORMAT_R16G16B16A16_FLOAT;
        d.flags = FFX_FRAMEINTERPOLATION_ENABLE_HDR_COLOR_INPUT;
        if (f.depthReversed) d.flags |= FFX_FRAMEINTERPOLATION_ENABLE_DEPTH_INVERTED;
        if (ffxFrameInterpolationContextCreate(&fi, &d) != FFX_OK) return false;
        fiCreated = true;
        FfxFrameInterpolationSharedResourceDescriptions shared{};
        if (ffxFrameInterpolationGetSharedResourceDescriptions(&fi, &shared) != FFX_OK) return false;
        dilatedDepth = allocate(shared.dilatedDepth);
        dilatedMotion = allocate(shared.dilatedMotionVectors);
        nearestDepth = allocate(shared.reconstructedPrevNearestDepth);
        return vectors && scene && dilatedDepth && dilatedMotion && nearestDepth;
    }

    bool interpolate(id<MTL4CommandBuffer> commands, const RNFXFrame &f) {
        FfxFrameInterpolationPrepareDescription prep{};
        prep.commandList = (__bridge void *)commands;
        prep.renderSize = {uint32_t(f.depth.width), uint32_t(f.depth.height)};
        prep.frameID = ++frameID;
        prep.jitterOffset = {f.jitterX, f.jitterY};
        prep.motionVectorScale = {f.motionScaleX, f.motionScaleY};
        prep.frameTimeDelta = f.camera.milliseconds;
        prep.cameraNear = f.depthReversed ? f.camera.farDistance : f.camera.nearDistance;
        prep.cameraFar = f.depthReversed ? f.camera.nearDistance : f.camera.farDistance;
        prep.cameraFovAngleVertical = f.camera.verticalFovRadians;
        prep.viewSpaceToMetersFactor = f.camera.metersPerUnit;
        prep.depth = external(f.depth, FFX_SURFACE_FORMAT_R32_FLOAT);
        prep.motionVectors = external(f.motion, FFX_SURFACE_FORMAT_R16G16_FLOAT);
        prep.dilatedDepth = external(dilatedDepth, FFX_SURFACE_FORMAT_R32_FLOAT, true);
        prep.dilatedMotionVectors = external(dilatedMotion, FFX_SURFACE_FORMAT_R16G16_FLOAT, true);
        prep.reconstructedPrevDepth = external(nearestDepth, FFX_SURFACE_FORMAT_R32_UINT, true);

        FfxOpticalflowDispatchDescription o{};
        o.commandList = prep.commandList;
        o.color = external(f.color, FFX_SURFACE_FORMAT_R16G16B16A16_FLOAT);
        o.reset = f.reset;
        o.backbufferTransferFunction = FFX_BACKBUFFER_TRANSFER_FUNCTION_SCRGB;
        o.minMaxLuminance = {0, 80}; // linear SDR white in scRGB
        o.opticalFlowVector = external(vectors, FFX_SURFACE_FORMAT_R16G16_SINT, true);
        o.opticalFlowSCD = external(scene, FFX_SURFACE_FORMAT_R32_UINT, true);

        FfxFrameInterpolationDispatchDescription d{};
        d.commandList = prep.commandList;
        d.frameID = prep.frameID;
        d.renderSize = prep.renderSize;
        d.displaySize = {uint32_t(f.output.width), uint32_t(f.output.height)};
        d.interpolationRect.width = d.displaySize.width;
        d.interpolationRect.height = d.displaySize.height;
        d.currentBackBuffer = o.color;
        d.output = external(f.output, FFX_SURFACE_FORMAT_R16G16B16A16_FLOAT, true);
        d.opticalFlowVector = o.opticalFlowVector;
        d.opticalFlowSceneChangeDetection = o.opticalFlowSCD;
        d.opticalFlowBufferSize = {uint32_t(vectors.width), uint32_t(vectors.height)};
        d.opticalFlowScale = {1.f / d.displaySize.width, 1.f / d.displaySize.height};
        d.opticalFlowBlockSize = 8;
        d.cameraNear = prep.cameraNear;
        d.cameraFar = prep.cameraFar;
        d.cameraFovAngleVertical = prep.cameraFovAngleVertical;
        d.viewSpaceToMetersFactor = prep.viewSpaceToMetersFactor;
        d.frameTimeDelta = prep.frameTimeDelta;
        d.reset = f.reset;
        d.backBufferTransferFunction = FFX_BACKBUFFER_TRANSFER_FUNCTION_SCRGB;
        d.minMaxLuminance[1] = o.minMaxLuminance.y;
        d.dilatedDepth = prep.dilatedDepth;
        d.dilatedMotionVectors = prep.dilatedMotionVectors;
        d.reconstructedPrevDepth = prep.reconstructedPrevDepth;

        const auto permanent = resources.size();
        passCount = flowMask = interpolationMask = 0;
        encoder = [commands computeCommandEncoder];
        if (!encoder) return false;
        @try {
            [encoder barrierAfterQueueStages:MTLStageAll beforeStages:MTLStageDispatch visibilityOptions:MTL4VisibilityOptionDevice];
            if (ffxFrameInterpolationPrepare(&fi, &prep) != FFX_OK || failed ||
                ffxOpticalflowContextDispatch(&flow, &o) != FFX_OK || failed ||
                ffxFrameInterpolationDispatch(&fi, &d) != FFX_OK || failed) return false;
            [encoder barrierAfterStages:MTLStageDispatch | MTLStageBlit beforeQueueStages:MTLStageAll
                      visibilityOptions:MTL4VisibilityOptionDevice];
            // After cuts the SDK intentionally omits motion reprojection.
            const unsigned required = d.reset ? 0x1c3u : 0x3ffu;
            return flowMask == 0x7fu && (interpolationMask & required) == required;
        } @finally {
            resources.resize(permanent);
            [encoder endEncoding];
            encoder = nil;
        }
    }
};
} // namespace

RNFrameInterpolator *RNFXCreateInterpolation(id<MTLDevice> device, MTLFXFrameInterpolatorDescriptor *desc) {
    if (ffxFrameInterpolationGetEffectVersion() != FFX_SDK_MAKE_VERSION(1, 1, 3) ||
        ffxOpticalflowGetEffectVersion() != FFX_SDK_MAKE_VERSION(1, 1, 2)) return nil;
    __block std::shared_ptr<Interpolation> state;
    return [[RNFrameInterpolator alloc] initWithDevice:device descriptor:desc
        recorder:^BOOL(id<MTL4CommandBuffer> commands, const RNFXFrame *frame) {
            id<MTL4CommandBuffer> recording = RNFXBegin(commands, frame);
            if (!recording) return NO;
            unsigned variant = frame->depthReversed ? 2 : 0;
            if (!state || state->variant != variant) {
                auto fresh = std::make_shared<Interpolation>(device, variant);
                if (!fresh->initialize(*frame)) return NO;
                state = std::move(fresh);
            }
            BOOL success = NO;
            @try {
                success = state->interpolate(recording, *frame) && RNFXFinish(recording, commands);
                return success;
            } @finally {
                if (!success) state.reset();
            }
        }];
}
