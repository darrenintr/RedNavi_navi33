#version 450
// The colour of the overlay and how much of the desktop shows through it. The alpha is the same over the whole middle of the
// square and falls off towards its edges, so the square has soft corners and the picture under it stays readable.
layout(push_constant) uniform PC { mat4 mvp; vec4 tint; vec4 tint2; } pc;
layout(location = 0) in vec2 vlocal;
layout(location = 0) out vec4 color;
void main() {
    float d = max(abs(vlocal.x), abs(vlocal.y));
    float a = pc.tint.a * smoothstep(1.0, 0.75, d);
    color = vec4(pc.tint.rgb, a);
}
