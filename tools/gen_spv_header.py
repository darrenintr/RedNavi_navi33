#!/usr/bin/env python3
# Writes the SPIR-V of a shader into a C header the test programs include, in the same shape as the headers that are in the
# repository: the bytes, and their length.
#
#   python3 tools/gen_spv_header.py build/toolchain/glslang/bin/glslang mesa-bridge/test/vk_overlay.vert mesa-bridge/test/vk_overlay_spv.h
import subprocess
import sys
import tempfile
import os

if len(sys.argv) != 4:
    sys.exit("usage: gen_spv_header.py GLSLANG SHADER OUT_HEADER")
glslang, shader, out = sys.argv[1], sys.argv[2], sys.argv[3]
base = os.path.basename(shader)
stem = os.path.splitext(base)[0] + "_" + base.rsplit(".", 1)[-1]
with tempfile.TemporaryDirectory() as tmp:
    spv = os.path.join(tmp, stem + ".spv")
    subprocess.run([glslang, "-V", "--target-env", "vulkan1.1", "-o", spv, shader], check=True)
    data = open(spv, "rb").read()
name = stem + "_spv"
lines = ["static const unsigned char %s[] __attribute__((aligned(4))) = {" % name]
row = []
for i, b in enumerate(data):
    row.append("0x%02x" % b)
    if len(row) == 12:
        lines.append("  " + ", ".join(row) + ("," if i + 1 < len(data) else ""))
        row = []
if row:
    lines.append("  " + ", ".join(row))
lines.append("};")
lines.append("static const unsigned int %s_len = sizeof(%s);" % (name, name))
open(out, "w").write("\n".join(lines) + "\n")
print("%s: %d bytes" % (out, len(data)))
