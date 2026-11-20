#version 450
#extension GL_EXT_samplerless_texture_functions : require

layout(set = 1, binding = 0) uniform texture2D luma;
layout(set = 1, binding = 1) uniform texture2D chroma;
layout(set = 1, binding = 2, std430) readonly buffer Parameters {
    vec4 offsets; // Y offset, C offset, Y scale, C scale
    vec4 matrix;  // Cr to R, Cb to G, Cr to G, Cb to B
    vec4 overlay; // Premultiplied linear RGBA, zero alpha selects the video fixture
} params;
layout(location = 0) out vec4 color;

void main() {
    if (params.overlay.a > 0.0) {
        color = params.overlay;
        return;
    }
    ivec2 pixel = ivec2(gl_FragCoord.xy);
    float y = (texelFetch(luma, pixel, 0).r * 255.0 - params.offsets.x) * params.offsets.z;
    vec2 c = (texelFetch(chroma, pixel / 2, 0).rg * 255.0 - params.offsets.y) * params.offsets.w;
    color = vec4(y + params.matrix.x * c.y, y + dot(params.matrix.yz, c), y + params.matrix.w * c.x, 1.0);
}
