#version 450
// SPDX-License-Identifier: BSD-3-Clause
// Synthetic control, not a desktop shader. The copy pass produces the last
// draw's auxiliary texture from the result of the first draw.
#extension GL_EXT_samplerless_texture_functions : require
layout(location = 0) out vec4 color;
#ifdef FIELD_BINDING
layout(set = 1, binding = 0, std430) readonly buffer Parameters { int offsetX; } params;
layout(set = 1, binding = FIELD_BINDING) uniform texture2D field;
layout(set = 1, binding = FIELD_BINDING + 1) uniform texture2D aux;
void main() {
    ivec2 p = ivec2(gl_FragCoord.xy);
    ivec2 q = ivec2(max(0, p.x - params.offsetX), p.y);
    vec3 base = texelFetch(field, q, 0).rgb;
    float mask = round(texelFetch(aux, ivec2(0), 0).r * 5.0);
    float ink = p.x >= 53 && p.x < 223 && p.y >= 9 && p.y < 50 ? 13.0 : 0.0;
    color = vec4(base - (ink + mask) / 255.0, 1.0);
}
#else
layout(set = 1, binding = 1) uniform texture2D field;
void main() {
    color = texelFetch(field, ivec2(gl_FragCoord.xy), 0);
}
#endif
