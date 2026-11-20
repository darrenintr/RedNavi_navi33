#import <AVFoundation/AVFoundation.h>
#import <Metal/Metal.h>
#import <IOSurface/IOSurface.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static const uint8_t samples[][3] = {
    {16, 128, 128}, {235, 128, 128}, {81, 90, 240}, {145, 54, 34},
    {41, 240, 110}, {128, 128, 128}, {120, 100, 172}, {180, 202, 100},
};

static CVPixelBufferRef make_frame(OSType format, size_t width, size_t height) {
    NSDictionary *properties = @{(__bridge NSString *)kCVPixelBufferIOSurfacePropertiesKey: @{},
        (__bridge NSString *)kCVPixelBufferBytesPerRowAlignmentKey: @256,
        (__bridge NSString *)kCVPixelBufferPlaneAlignmentKey: @4096};
    CVPixelBufferRef frame = NULL;
    CVReturn status = CVPixelBufferCreate(kCFAllocatorDefault, width, height, format,
        (__bridge CFDictionaryRef)properties, &frame);
    if (status != kCVReturnSuccess) fprintf(stderr, "CVPixelBufferCreate returned %d\n", status);
    return frame;
}

static void fill_frame(CVPixelBufferRef frame, unsigned revision) {
    for (unsigned plane = 0; plane < 2; plane++) {
        uint8_t *base = CVPixelBufferGetBaseAddressOfPlane(frame, plane);
        size_t pitch = CVPixelBufferGetBytesPerRowOfPlane(frame, plane);
        size_t width = CVPixelBufferGetWidthOfPlane(frame, plane);
        size_t height = CVPixelBufferGetHeightOfPlane(frame, plane);
        for (size_t y = 0; y < height; y++) {
            memset(base + y * pitch, 0xa5, pitch);
            for (size_t x = 0; x < width; x++) {
                const size_t sample = plane ? (x + y + (y == 1 ? revision : 0)) % 8 : (x / 2 + y / 2) % 8;
                if (!plane) base[y * pitch + x] = samples[sample][0];
                else memcpy(base + y * pitch + x * 2, samples[sample] + 1, 2);
            }
        }
    }
}

static id<MTLTexture> plane_texture(id<MTLDevice> device, IOSurfaceRef surface, unsigned plane) {
    MTLTextureDescriptor *desc = [MTLTextureDescriptor
        texture2DDescriptorWithPixelFormat:plane ? MTLPixelFormatRG8Unorm : MTLPixelFormatR8Unorm
        width:IOSurfaceGetWidthOfPlane(surface, plane) height:IOSurfaceGetHeightOfPlane(surface, plane) mipmapped:NO];
    desc.storageMode = MTLStorageModeShared;
    desc.usage = MTLTextureUsageShaderRead;
    return [device newTextureWithDescriptor:desc iosurface:surface plane:plane];
}

static int check_surface_clear(id<MTLDevice> device) {
    enum { width = 8, height = 4, pitch = 64 };
    IOSurfaceRef surface = IOSurfaceCreate((__bridge CFDictionaryRef)@{
        (__bridge NSString *)kIOSurfaceWidth: @(width), (__bridge NSString *)kIOSurfaceHeight: @(height),
        (__bridge NSString *)kIOSurfaceBytesPerElement: @4, (__bridge NSString *)kIOSurfaceBytesPerRow: @(pitch),
        (__bridge NSString *)kIOSurfacePixelFormat: @(kCVPixelFormatType_32BGRA)});
    if (!surface) return 1;
    MTLTextureDescriptor *desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
        width:width height:height mipmapped:NO];
    desc.storageMode = MTLStorageModeShared;
    desc.usage = MTLTextureUsageRenderTarget | MTLTextureUsagePixelFormatView;
    id<MTLTexture> root = [device newTextureWithDescriptor:desc iosurface:surface plane:0];
    id<MTLTexture> view = [root newTextureViewWithPixelFormat:MTLPixelFormatBGRA8Unorm_sRGB];
    id<MTLCommandQueue> queue = [device newCommandQueue];
    id<MTLCommandBuffer> cmd = [queue commandBuffer];
    MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor];
    pass.colorAttachments[0].texture = view;
    pass.colorAttachments[0].loadAction = MTLLoadActionClear;
    pass.colorAttachments[0].storeAction = MTLStoreActionStore;
    pass.colorAttachments[0].clearColor = MTLClearColorMake(0.12, 0.30, 0.70, 0.40);
    id<MTLRenderCommandEncoder> encoder = view ? [cmd renderCommandEncoderWithDescriptor:pass] : nil;
    int result = 1;
    if (encoder) {
        [encoder endEncoding];
        [cmd commit];
        [cmd waitUntilCompleted];
        if (cmd.status == MTLCommandBufferStatusCompleted && IOSurfaceLock(surface, kIOSurfaceLockReadOnly, NULL) == kIOReturnSuccess) {
            const uint8_t *bytes = IOSurfaceGetBaseAddress(surface);
            const size_t rowPitch = IOSurfaceGetBytesPerRow(surface);
            // IEC sRGB transfer and UNORM alpha, quantized to BGRA8.
            const uint8_t expected[] = {218, 149, 97, 102};
            unsigned errors = 0;
            for (unsigned y = 0; y < height; y++) {
                for (unsigned x = 0; x < width; x++) {
                    const uint8_t *pixel = bytes + y * rowPitch + x * 4;
                    errors += memcmp(pixel, expected, sizeof(expected)) != 0;
                }
            }
            printf("Metal sRGB view clear -> IOSurface BGRA=%u,%u,%u,%u cpu=%u,%u,%u,%u mismatched pixels=%u\n",
                bytes[0], bytes[1], bytes[2], bytes[3], expected[0], expected[1], expected[2], expected[3], errors);
            result = errors != 0;
            if (IOSurfaceUnlock(surface, kIOSurfaceLockReadOnly, NULL) != kIOReturnSuccess) result = 1;
        }
    }
    if (result) fprintf(stderr, "IOSurface render clear test failed: %s\n", cmd.error.localizedDescription.UTF8String ?: "see pixel results");
    CFRelease(surface);
    return result;
}

static int check_frame(id<MTLDevice> device, CVPixelBufferRef frame, BOOL synthetic) {
    IOSurfaceRef in = CVPixelBufferGetIOSurface(frame);
    if (!in || IOSurfaceGetPlaneCount(in) != 2) {
        fprintf(stderr, "input must be IOSurface-backed NV12\n");
        return 1;
    }
    OSType format = CVPixelBufferGetPixelFormatType(frame);
    CVPixelBufferRef copy = make_frame(format, CVPixelBufferGetWidth(frame), CVPixelBufferGetHeight(frame));
    if (!copy) return 1;
    IOSurfaceRef out = CVPixelBufferGetIOSurface(copy);
    id<MTLCommandQueue> queue = [device newCommandQueue];
    id<MTLTexture> input[2] = {plane_texture(device, in, 0), plane_texture(device, in, 1)};
    id<MTLTexture> output[2] = {plane_texture(device, out, 0), plane_texture(device, out, 1)};
    int failures = 0;
    for (unsigned plane = 0; plane < 2; plane++) {
        if (!input[plane] || !output[plane]) failures++;
    }
    if (failures || !queue) {
        fprintf(stderr, "could not create NV12 plane textures or command queue\n");
        CFRelease(copy);
        return 1;
    }

    for (unsigned revision = 0; revision < (synthetic ? 2u : 1u); revision++) {
        if (synthetic) {
            if (CVPixelBufferLockBaseAddress(frame, 0) != kCVReturnSuccess) { failures++; break; }
            fill_frame(frame, revision);
            if (CVPixelBufferUnlockBaseAddress(frame, 0) != kCVReturnSuccess) { failures++; break; }
        }
        if (CVPixelBufferLockBaseAddress(copy, 0) != kCVReturnSuccess) { failures++; break; }
        for (unsigned plane = 0; plane < 2; plane++) {
            memset(CVPixelBufferGetBaseAddressOfPlane(copy, plane), 0x5a,
                CVPixelBufferGetHeightOfPlane(copy, plane) * CVPixelBufferGetBytesPerRowOfPlane(copy, plane));
        }
        if (CVPixelBufferUnlockBaseAddress(copy, 0) != kCVReturnSuccess) { failures++; break; }

        id<MTLBuffer> staging[2];
        size_t readPitch[2];
        id<MTLCommandBuffer> cmd = [queue commandBuffer];
        id<MTLBlitCommandEncoder> blit = [cmd blitCommandEncoder];
        for (unsigned plane = 0; plane < 2; plane++) {
            MTLSize size = MTLSizeMake(input[plane].width, input[plane].height, 1);
            readPitch[plane] = (size.width * (plane + 1) + 255) & ~(size_t)255;
            staging[plane] = [device newBufferWithLength:readPitch[plane] * size.height options:MTLResourceStorageModeShared];
            if (!staging[plane] || !blit) { failures++; break; }
            [blit copyFromTexture:input[plane] sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0)
                sourceSize:size toBuffer:staging[plane] destinationOffset:0 destinationBytesPerRow:readPitch[plane]
                destinationBytesPerImage:readPitch[plane] * size.height];
            [blit copyFromTexture:input[plane] toTexture:output[plane]];
        }
        [blit endEncoding];
        if (failures) break;
        [cmd commit];
        [cmd waitUntilCompleted];
        if (cmd.status != MTLCommandBufferStatusCompleted) {
            fprintf(stderr, "NV12 blits failed: %s\n", cmd.error.localizedDescription.UTF8String ?: "unknown error");
            failures++;
            break;
        }
        if (IOSurfaceLock(in, kIOSurfaceLockReadOnly, NULL) != kIOReturnSuccess) { failures++; break; }
        if (IOSurfaceLock(out, kIOSurfaceLockReadOnly, NULL) != kIOReturnSuccess) {
            IOSurfaceUnlock(in, kIOSurfaceLockReadOnly, NULL);
            failures++;
            break;
        }
        for (unsigned plane = 0; plane < 2; plane++) {
            const uint8_t *src = IOSurfaceGetBaseAddressOfPlane(in, plane);
            const uint8_t *dst = IOSurfaceGetBaseAddressOfPlane(out, plane);
            const uint8_t *readback = staging[plane].contents;
            const size_t srcPitch = IOSurfaceGetBytesPerRowOfPlane(in, plane);
            const size_t dstPitch = IOSurfaceGetBytesPerRowOfPlane(out, plane);
            const size_t width = input[plane].width, height = input[plane].height, row = width * (plane + 1);
            unsigned sourceErrors = 0, textureErrors = 0, exportErrors = 0, paddingErrors = 0;
            for (size_t y = 0; y < height; y++) {
                for (size_t x = 0; x < row; x++) {
                    const size_t sample = (x / 2 + (plane ? y + (y == 1 ? revision : 0) : y / 2)) % 8;
                    const uint8_t want = synthetic ? samples[sample][plane ? 1 + x % 2 : 0] : src[y * srcPitch + x];
                    sourceErrors += src[y * srcPitch + x] != want;
                    textureErrors += readback[y * readPitch[plane] + x] != want;
                    exportErrors += dst[y * dstPitch + x] != want;
                }
                for (size_t x = row; x < dstPitch; x++) paddingErrors += dst[y * dstPitch + x] != 0x5a;
            }
            printf("%s %.4s frame=%u plane=%u %zux%zu offset=%td pitches=%zu/%zu/%zu "
                   "mismatch source=%u staging=%u export=%u padding=%u\n", synthetic ? "fixture" : "decoded",
                (char[]){format >> 24, format >> 16, format >> 8, format}, revision, plane, width, height,
                src - (const uint8_t *)IOSurfaceGetBaseAddress(in), srcPitch, readPitch[plane], dstPitch,
                sourceErrors, textureErrors, exportErrors, paddingErrors);
            failures += sourceErrors || textureErrors || exportErrors || paddingErrors;
        }
        IOSurfaceUnlock(out, kIOSurfaceLockReadOnly, NULL);
        IOSurfaceUnlock(in, kIOSurfaceLockReadOnly, NULL);
        if (failures) break;
    }
    CFRelease(copy);
    return failures != 0;
}

int rn_mtl_color_planes(id<MTLDevice> device, const char *clip) {
    int result = check_surface_clear(device);
    const OSType formats[] = {kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange, kCVPixelFormatType_420YpCbCr8BiPlanarFullRange};
    for (unsigned i = 0; i < 2; i++) {
        CVPixelBufferRef frame = make_frame(formats[i], 34, 12);
        if (!frame) return 1;
        result |= check_frame(device, frame, YES);
        CFRelease(frame);
    }
    if (!clip) return result;
    AVURLAsset *asset = [AVURLAsset URLAssetWithURL:[NSURL fileURLWithPath:@(clip)] options:nil];
    AVAssetTrack *track = [asset tracksWithMediaType:AVMediaTypeVideo].firstObject;
    NSError *error = nil;
    AVAssetReader *reader = track ? [AVAssetReader assetReaderWithAsset:asset error:&error] : nil;
    AVAssetReaderTrackOutput *video = track ? [AVAssetReaderTrackOutput assetReaderTrackOutputWithTrack:track
        outputSettings:@{(__bridge NSString *)kCVPixelBufferPixelFormatTypeKey: @(formats[0]),
            (__bridge NSString *)kCVPixelBufferIOSurfacePropertiesKey: @{}}] : nil;
    if (!reader || ![reader canAddOutput:video]) {
        fprintf(stderr, "could not open video: %s\n", error.localizedDescription.UTF8String ?: clip);
        return 1;
    }
    [reader addOutput:video];
    if (![reader startReading]) return 1;
    CMSampleBufferRef sample = [video copyNextSampleBuffer];
    if (!sample) {
        fprintf(stderr, "could not decode frame: %s\n", reader.error.localizedDescription.UTF8String ?: clip);
        return 1;
    }
    CVPixelBufferRef frame = CMSampleBufferGetImageBuffer(sample);
    CMFormatDescriptionRef description = CMSampleBufferGetFormatDescription(sample);
    printf("decoded frame pts=%.3f matrix=%s transfer=%s primaries=%s\n",
        CMTimeGetSeconds(CMSampleBufferGetPresentationTimeStamp(sample)),
        [(__bridge id)CMFormatDescriptionGetExtension(description, kCMFormatDescriptionExtension_YCbCrMatrix) description].UTF8String ?: "(unspecified)",
        [(__bridge id)CMFormatDescriptionGetExtension(description, kCMFormatDescriptionExtension_TransferFunction) description].UTF8String ?: "(unspecified)",
        [(__bridge id)CMFormatDescriptionGetExtension(description, kCMFormatDescriptionExtension_ColorPrimaries) description].UTF8String ?: "(unspecified)");
    result |= check_frame(device, frame, NO);
    CFRelease(sample);
    [reader cancelReading];
    return result;
}
