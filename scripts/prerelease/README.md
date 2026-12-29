# RX 7600 precompiled driver

[Run the workflow](https://github.com/darrenintr/RedNavi_navi33/actions/workflows/rx7600-prerelease.yml) on `main` or push a change to `main`. Documentation-only changes under `docs/`, root Markdown files and issue templates are ignored. The workflow builds the public Intel Tahoe profile. It never installs on the build machine, touches a real EFI or needs signing secrets.

## Publication

Each successful revision gets one `rx7600-<12-digit Git prefix>` tag in [Releases](https://github.com/darrenintr/RedNavi_navi33/releases). Download the `RedNavi-Tahoe-RX7600-*.zip` asset for the precompiled driver. Each prerelease also carries a corresponding source tarball, `SHA256SUMS` and both English and Traditional Chinese release notes. The stable release pointer stays unchanged.

Only a separate Linux job has write access. It checks both hashes and the current `main` commit before publishing. It never runs the archive contents. If a build fails, fix the failing gate on `main` or rerun a transient failure. If GitHub interrupts publication and leaves a draft, inspect the draft and tag before retrying. A completed prerelease is preserved on reruns.

## Local build

Start from a fresh checkout with a clean worktree on Intel macOS Tahoe with Xcode 26, Git, Python 3.11 or newer and Rust 1.98 or newer. Run `bash scripts/prerelease/build.sh`. It downloads pinned sources, runs the host tests, builds the three kexts and two diagnostics, recompiles the FSR shaders and libraries, and builds the Metal plug-in with the external Rust adapter. The output is in `build/prerelease/assets/`. Use a fresh checkout for subsequent builds.

- `build.sh` pins the adapter and upstream commits. To update them, review the exact changes and refresh the source, Cargo notice inventory and build guide together. The LGPL adapter remains in its own repository.
- `dependencies.sh` pins the kernel SDK, Vulkan headers, FidelityFX SDK and the [bootstrap archive](../../prebuilt/rx7600-macos-x86_64/RedNavi-Prerelease-Bootstrap-macOS-x86_64.tar.gz). The archive holds the validated Mesa RADV ICD, Vulkan loader, glslang tool and their notices. Use `dependencies_pack.py --help` to inspect the inputs for rebuilding it. When changing the Mesa bridge, rebuild the ICD and review the input hash and notices before cutting a release.
- `firmware.py` verifies the AMD firmware by digest and generates ignored kernel build inputs. Only the firmware inside the kext and the accompanying notice ship. FFmpeg uses the [pinned VCN distribution](../../prebuilt/vcn-macos-x86_64/README.md). Its corresponding source archive is verified by SHA-256.
- `package.sh` uses ad hoc signatures for the distributable archive. `verify.sh` checks the extracted payload, architectures, signatures, checksums and a staged installation and rollback with a simulated EFI. The host checks use `RN_MTL_BACKEND=legacy` to exclude the live P0 device test. The adapter build still runs its own Metal ABI and encoder checks.
- These checks do not establish boot, physical display or game performance. For live installation, follow the [package guide](package/README.md) with an independent display, SSH, a rescue EFI and your own AMFIAnchor certificate chain. Never add private keys to this repository, CI artifacts or the EFI.
