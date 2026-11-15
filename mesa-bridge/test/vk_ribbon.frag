#version 450
// The ribbon: a wave that moves along the band. The alpha is high where the wave is and falls off towards the edges of the
// band, so the picture of the system shows through it.
layout(push_constant) uniform PC { mat4 mvp; vec4 tint; vec4 tint2; } pc;
layout(location = 0) in vec2 vlocal;
layout(location = 0) out vec4 color;
void main() {
    float t = pc.tint2.w;
    float wave = sin(vlocal.x * 5.0 + t * 2.5);
    float a = pc.tint.a * (1.0 - smoothstep(0.0, 0.9, abs(vlocal.y - wave * 0.55)));
    vec3 c = mix(pc.tint.rgb, pc.tint2.rgb, 0.5 + 0.5 * sin(vlocal.x * 3.0 - t * 1.7));
    color = vec4(c, a);
}
