#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-3-Clause
"""Pack validated, redistributable x86_64 dependency inputs for prerelease CI."""

from argparse import ArgumentParser
from gzip import GzipFile
from hashlib import sha256
from io import BytesIO
from pathlib import Path
import re
import tarfile

SOURCES = """# RedNavi prerelease bootstrap inputs

This archive contains the native prerequisites for a macOS 26 Intel build.
Use the immutable SHA-256 and the pinned source revisions in the bootstrap script.

- Mesa RADV: https://gitlab.freedesktop.org/mesa/mesa/-/tree/bd830ce2eead03d775486234902fe22215e334b8.
  Built with the RedNavi Darwin driver patches in mesa-bridge/, macOS WSI,
  AMD Vulkan only, no LLVM, and all video codecs. Mesa notices are in licenses/mesa/.
  The exact input is the already ad-hoc-signed ICD from the integrated build.
- Vulkan Loader: https://github.com/KhronosGroup/Vulkan-Loader.
  This is the LunarG macOS universal loader with
  VK_LUNARG_direct_driver_loading. The adapter pins its exact bytes.
  The precise Vulkan-Loader upstream Git revision was not recorded with the
  original binary. The binary retains the upstream LunarG build paths.
- AMD FidelityFX SDK v1.1.4:
  https://github.com/GPUOpen-LibrariesAndSDKs/FidelityFX-SDK/tree/c6efa6bf7f2027b3ec94f28578bb5965eabb9e55.
  The bootstrap script fetches these source inputs separately. Build FSR with
  RedNavi's Makefile and preserve the license from the AMD SDK checkout.
- Khronos glslang 16.7.0:
  https://github.com/KhronosGroup/glslang/tree/d1af4663be4afac702c852479b233a93272165b9.
  This x86_64 validator was built without SPIRV-Tools integration. See
  licenses/glslang/. It is needed only when rebuilding the FSR shader objects.

Vulkan-Headers and MacKernelSDK are pinned public Git inputs fetched separately.
Verify all archive members with `shasum -a 256 -c SHA256SUMS`.
"""

BINARIES = {
    "vk/libvulkan_radeon.dylib": "e91a03e12770b64aea8c1fb5651919b9f2afea3a6fc0e67e586f596941e3ec51",
    "vk/libvulkan.1.dylib": "0bcd62c6b3bcba4ef7c82344da3eb058892bb00b56b75ac6a6e7c8765a208c85",
    "tools/glslangValidator": "dea88d45f5451d478a5efdf8e9d2a579185632b501936fecf970dacb53ef5614",
}


def add_bytes(archive, name, data, mode=0o644):
    member = tarfile.TarInfo(name)
    member.size = len(data)
    member.mode = mode
    archive.addfile(member, BytesIO(data))


def main():
    parser = ArgumentParser(description=__doc__)
    parser.add_argument("output", type=Path)
    for argument in ("radv", "loader", "glslang", "glslang-source", "notices", "driver"):
        parser.add_argument(f"--{argument}", required=True, type=Path)
    args = parser.parse_args()

    files = {
        "vk/libvulkan_radeon.dylib": args.radv,
        "vk/libvulkan.1.dylib": args.loader,
        "tools/glslangValidator": args.glslang,
        "licenses/driver/LICENSE": args.driver / "LICENSE",
        "licenses/driver/NOTICE": args.driver / "NOTICE",
        "licenses/vulkan-loader/Apache-2.0.txt": args.notices / "Apache-2.0.txt",
        "licenses/vulkan-loader/MIT.txt": args.notices / "MIT.txt",
        "licenses/glslang/LICENSE.txt": args.glslang_source / "LICENSE.txt",
        "licenses/glslang/MIT-CONTRIBUTIONS.md": args.glslang_source / "MIT-CONTRIBUTIONS.md",
    }
    for base, prefix in [(args.notices / "Mesa", "licenses/mesa"),
                         (args.glslang_source / "LICENSES", "licenses/glslang/LICENSES")]:
        for path in base.rglob("*"):
            if path.is_file():
                files[f"{prefix}/{path.relative_to(base).as_posix()}"] = path

    data = {name: source.read_bytes() for name, source in files.items()}
    data["SOURCES.md"] = SOURCES.encode()
    for name, digest in BINARIES.items():
        if sha256(data[name]).hexdigest() != digest:
            raise SystemExit(f"Unexpected prebuilt input: {name}")
        if re.search(rb"/(?:Users/(?!lunarg/)|private/var/folders/|Volumes/)", data[name]):
            raise SystemExit(f"Local build paths in {name}")

    manifest = "".join(f"{sha256(content).hexdigest()}  {name}\n"
                       for name, content in sorted(data.items()))
    data["SHA256SUMS"] = manifest.encode()
    with args.output.open("xb") as output:
        with GzipFile(filename="", mode="wb", fileobj=output, mtime=0) as compressed:
            with tarfile.open(fileobj=compressed, mode="w", format=tarfile.USTAR_FORMAT) as archive:
                for name, content in sorted(data.items()):
                    mode = 0o755 if name.startswith("vk/") or name.startswith("tools/") else 0o644
                    add_bytes(archive, name, content, mode)
    print(f"{sha256(args.output.read_bytes()).hexdigest()}  {args.output.name}")


if __name__ == "__main__":
    main()
