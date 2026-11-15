#version 450
// The ribbon of the program: a band across the picture of the system. The model-view-projection matrix, the colours and the
// time are in one push constant, so the program needs no descriptor set at all.
layout(location = 0) in vec3 pos;
layout(push_constant) uniform PC { mat4 mvp; vec4 tint; vec4 tint2; } pc;
layout(location = 0) out vec2 vlocal;
void main() {
    gl_Position = pc.mvp * vec4(pos, 1.0);
    vlocal = pos.xy;
}
