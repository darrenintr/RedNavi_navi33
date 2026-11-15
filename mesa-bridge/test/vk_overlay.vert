#version 450
// The overlay of the program: a square that turns in the plane of the screen. The model-view-projection matrix, the colour
// and the angle are in one push constant, so the program needs no descriptor set at all.
layout(location = 0) in vec3 pos;
layout(push_constant) uniform PC { mat4 mvp; vec4 tint; vec4 tint2; } pc;
layout(location = 0) out vec2 vlocal;
void main() {
    float s = sin(pc.tint2.w);
    float c = cos(pc.tint2.w);
    vec2 p = vec2(pos.x * c - pos.y * s, pos.x * s + pos.y * c);
    gl_Position = pc.mvp * vec4(p, pos.z, 1.0);
    vlocal = p;
}
