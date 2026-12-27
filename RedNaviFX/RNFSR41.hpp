// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026 Helemen7 and RedNavi contributors

#pragma once
#import "RNTemporalScaler.h"

// Optional Objective-C++ adapter. Only the external SDK supplies these declarations.
#include <upscalers/include/ffx_upscale.h>
#include <api/include/vk/ffx_api_vk.h>
#include <cstring>

static_assert(FFX_UPSCALER_VERSION_MAJOR == 4 && FFX_UPSCALER_VERSION_MINOR == 1 &&
              FFX_UPSCALER_VERSION_PATCH == 2, "Tested with FSR SDK 2.4.0 (Upscaling 4.1.2)");

namespace rn_fsr41 {

// Version ID is the opaque, explicitly selected 4.1.2 provider from the SDK's
// device-specific enumeration. FFX_UPSCALER_VERSION alone identifies headers.
struct ContextRequest {
    ffxCreateContextDescUpscale upscale{};
    ffxCreateContextDescUpscaleVersion api{};
    ffxCreateBackendVKDesc backend{};
    ffxOverrideVersion provider{};

    ContextRequest(const RNFXFrame &frame, VkDeviceContext device, uint64_t providerID) {
        provider.header.type = FFX_API_DESC_TYPE_OVERRIDE_VERSION;
        provider.versionId = providerID;
        backend.header = {FFX_API_CREATE_CONTEXT_DESC_TYPE_BACKEND_VK, &provider.header};
        backend.deviceContext = device;
        api.header = {FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE_VERSION, &backend.header};
        api.version = FFX_UPSCALER_VERSION;
        upscale.header = {FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE, &api.header};
        upscale.flags = flags(frame);
        upscale.maxRenderSize = size(frame.color);
        upscale.maxUpscaleSize = size(frame.output);
    }
    // The descriptors form a linked list. Keep them at a stable address until context teardown.
    ContextRequest(const ContextRequest &) = delete;
    ContextRequest &operator=(const ContextRequest &) = delete;

    static FfxApiDimensions2D size(id<MTLTexture> t) { return {uint32_t(t.width), uint32_t(t.height)}; }
    static uint32_t flags(const RNFXFrame &f) {
        uint32_t value = FFX_UPSCALE_ENABLE_AUTO_EXPOSURE;
        if (f.depthReversed) value |= FFX_UPSCALE_ENABLE_DEPTH_INVERTED;
        if (f.camera.linearHDR) value |= FFX_UPSCALE_ENABLE_HIGH_DYNAMIC_RANGE;
        return value;
    }
};

// Supplied by the owner of the command stream after layout transitions.
// A Metal resource ID or an Objective-C object address is never a VkImage.
struct Image {
    VkDevice device;
    VkImage handle;
    VkImageCreateInfo info;
    VkImageLayout layout;
};
using Resolve = Image (^)(id<MTLTexture> texture);

inline bool describe(const Image &image, VkDevice device, VkFormat format, FfxApiDimensions2D size,
                     bool output, FfxApiResource &result) {
    const auto &info = image.info;
    if (!image.handle || image.device != device || info.format != format ||
        info.imageType != VK_IMAGE_TYPE_2D || info.samples != VK_SAMPLE_COUNT_1_BIT ||
        info.extent.width != size.width || info.extent.height != size.height || info.extent.depth != 1 ||
        info.mipLevels != 1 || info.arrayLayers != 1 ||
        !(info.usage & (output ? VK_IMAGE_USAGE_STORAGE_BIT : VK_IMAGE_USAGE_SAMPLED_BIT)) ||
        image.layout != (output ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL))
        return false;
    auto description = ffxApiGetImageResourceDescriptionVK(image.handle, info, 0);
    if (description.format == FFX_API_SURFACE_FORMAT_UNKNOWN) return false;
    result = ffxApiGetResourceVK(image.handle, description, output ? FFX_API_RESOURCE_STATE_UNORDERED_ACCESS
                                                                 : FFX_API_RESOURCE_STATE_COMPUTE_READ);
    return true;
}

// Called when replaying a validated RNFXFrame on its own Vulkan queue, never
// directly at Metal encode time. The caller owns synchronization and residency.
inline bool record(const ContextRequest &request, ffxContext *context, PfnFfxQuery query, PfnFfxDispatch dispatch,
                   const RNFXFrame &frame, VkCommandBuffer commands, Resolve resolve) {
    const auto device = request.backend.deviceContext.vkDevice;
    const auto &up = request.upscale;
    if (!device || !commands || !resolve || !query || !dispatch || !context || !*context ||
        !request.provider.versionId || up.flags != ContextRequest::flags(frame) ||
        frame.color.width != up.maxRenderSize.width || frame.color.height != up.maxRenderSize.height ||
        frame.output.width != up.maxUpscaleSize.width || frame.output.height != up.maxUpscaleSize.height) return false;

    ffxQueryGetProviderVersion active{};
    active.header.type = FFX_API_QUERY_DESC_TYPE_GET_PROVIDER_VERSION;
    // The API also ships analytical providers. Only accept the documented SDK
    // and driver spellings, even when the caller selected an incorrect ID.
    if (query(context, &active.header) != FFX_API_RETURN_OK || active.versionId != request.provider.versionId ||
        !active.versionName || (std::strcmp(active.versionName, "FSR 4.1.2") &&
                                std::strcmp(active.versionName, "FSR 4.1.2 *"))) return false;

    ffxDispatchDescUpscale d{};
    d.header.type = FFX_API_DISPATCH_DESC_TYPE_UPSCALE;
    d.commandList = commands;
    d.renderSize = up.maxRenderSize;
    d.upscaleSize = up.maxUpscaleSize;
    if (!describe(resolve(frame.color), device, VK_FORMAT_R16G16B16A16_SFLOAT, d.renderSize, false, d.color) ||
        !describe(resolve(frame.depth), device, VK_FORMAT_D32_SFLOAT, d.renderSize, false, d.depth) ||
        !describe(resolve(frame.motion), device, VK_FORMAT_R16G16_SFLOAT, d.renderSize, false, d.motionVectors) ||
        (frame.reactive && !describe(resolve(frame.reactive), device, VK_FORMAT_R8_UNORM, d.renderSize, false, d.reactive)) ||
        !describe(resolve(frame.output), device, VK_FORMAT_R16G16B16A16_SFLOAT, d.upscaleSize, true, d.output) ||
        d.output.resource == d.color.resource || d.output.resource == d.depth.resource ||
        d.output.resource == d.motionVectors.resource || d.output.resource == d.reactive.resource) return false;

    d.jitterOffset = {frame.jitterX, frame.jitterY};
    d.motionVectorScale = {frame.motionScaleX, frame.motionScaleY};
    d.preExposure = frame.preExposure;
    d.reset = frame.reset;
    const auto &camera = frame.camera;
    d.frameTimeDelta = camera.milliseconds;
    d.cameraNear = frame.depthReversed ? camera.farDistance : camera.nearDistance;
    d.cameraFar = frame.depthReversed ? camera.nearDistance : camera.farDistance;
    d.cameraFovAngleVertical = camera.verticalFovRadians;
    d.viewSpaceToMetersFactor = camera.metersPerUnit;
    return dispatch(context, &d.header) == FFX_API_RETURN_OK;
}

} // namespace rn_fsr41
