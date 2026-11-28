// SPDX-License-Identifier: BSD-3-Clause
// Original fragment shader of tools/rn_mtl_attachments_test.c --fetch: reads colour target 2 through the input attachment set (set 3, binding 5) and writes it permuted to targets 0 and 2.
#version 450
layout(set = 3, binding = 5, input_attachment_index = 2) uniform subpassInput previous;
layout(location = 0) out vec4 out0;
layout(location = 2) out vec4 out2;
void main() {
    vec4 v = subpassLoad(previous);
    out0 = vec4(v.b, v.r, v.g, 1.0);
    out2 = vec4(v.g, v.b, v.r, 1.0);
}
