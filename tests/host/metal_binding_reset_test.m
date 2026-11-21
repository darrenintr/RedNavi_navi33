// Build this file instead of compute.m in a TEST bundle. It exercises the
// actual private binding helper without submitting work to the display.
#include "../../RedNaviMTL/compute.m"

int rn_test_binding_reset(id<MTLDevice> device) {
    const unsigned kinds[1] = {RN_VK_BUFFER}, indices[1] = {0};
    RedNaviMTLBuffer *buffers[RN_MTL_MAX_BUFFERS] = {nil};
    uint64_t offsets[RN_MTL_MAX_BUFFERS] = {8192};
    NSData *bytes[RN_MTL_MAX_BUFFERS] = {nil};
    RedNaviMTLTexture *textures[RN_MTL_MAX_TEXTURES] = {nil};
    RedNaviMTLSamplerState *samplers[RN_MTL_MAX_SAMPLERS] = {nil};
    rn_vk_arg args[1] = {{0}};
    NSMutableArray<NSValue *> *temporaries = [NSMutableArray new];
    rn_vk *vk = rn_vk_shared();
    buffers[0] = [[RedNaviMTLBuffer alloc] initWithDevice:device length:16384 options:0];
    if (!buffers[0]) return 2;
    NSString *error = rn_bind_args(vk, 1, kinds, indices, buffers, offsets, bytes, textures, samplers, args, temporaries);
    if (error || args[0].offset != 8192) return 3;
    // runRenderPass reuses this argument row when a later binding makes the
    // preceding draw get skipped. setBytes must replace the previous offset.
    buffers[0] = nil;
    bytes[0] = [NSMutableData dataWithLength:64];
    error = rn_bind_args(vk, 1, kinds, indices, buffers, offsets, bytes, textures, samplers, args, temporaries);
    const size_t length = args[0].buffer ? rn_vk_buffer_length(args[0].buffer) : 0;
    printf("setBytes after skipped draw: buffer %zu bytes, offset %llu (want 64, 0)\n",
           length, (unsigned long long)args[0].offset);
    rn_finish_uploads(vk, temporaries, YES);
    return error || args[0].offset != 0 || length != 64;
}
