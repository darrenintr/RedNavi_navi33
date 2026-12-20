#version 450
// SPDX-License-Identifier: BSD-3-Clause
// Indices 0..3 cover one quad. Indices 4..19 cover four disjoint strips.
// Neither case has overlapping primitives within a draw.
void main() {
    int strip = gl_VertexIndex / 4;
    float u = float(gl_VertexIndex & 1);
    if (strip != 0) u = (float(strip - 1) + u) * 0.25;
    gl_Position = vec4(2.0 * u - 1.0, float(gl_VertexIndex & 2) - 1.0, 0.0, 1.0);
}
