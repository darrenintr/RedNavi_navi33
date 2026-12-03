# RedNavi

RedNavi is a native macOS graphics driver for the AMD Radeon RX 7600
(Navi 33, PCI `1002:7480`, GC 11.0.2). The older RX 7800 XT path
(Navi 32, PCI `1002:747E`, GC 11.0.3) shares this repository. Use the
target chip's IP discovery data, register definitions and firmware.

## Where to look

- Start with the [README](README.md) and [contribution rules](CONTRIBUTING.md).
  See the [architecture](docs/ARCHITECTURE.md) and [roadmap](docs/ROADMAP.md)
  for project context, and the [Preview guide](docs/PREVIEW.md) for the RX 7600
  build, bench setup and recovery procedure.
- `RedNaviP4/` defines the Navi 33 probe bundle. Shared probe code and the
  older Navi 32 path live in `RedNavi/`. See the
  [native boot ladder](docs/NAVI33_NATIVE_BOOT_LADDER.md) for bring-up and the
  [hardcoding audit](docs/navi33/NAVI33_HARDCODING_AUDIT.md) for chip differences.
- `RedNaviFB/` handles the framebuffer, `RedNaviAccel2/` the macOS accelerator,
  `RedNaviMTL/` Metal on RADV, and `RedNaviVideo/` video decode.
- `RedNavi/rn_uapi.h` is the kernel/user ABI. After changing it or the Mesa
  bridge implementation, refresh the patch with
  `python3 mesa-bridge/refresh_patch.py`. See the
  [Mesa bridge guide](mesa-bridge/README.md).

## Build and verify

- On macOS, run `sh scripts/bootstrap.sh` to fetch MacKernelSDK, then
  `make` or `make DEBUG=1`. Build the stock Navi 33 probe separately with
  `make navi33-p4`. Use the Preview guide for firmware-enabled builds.
- For host tests on Linux or macOS, run `make test`. The
  [build workflow](.github/workflows/build.yml) pins Vulkan headers under
  `build/toolchain/vulkan-headers`. The [conformance guide](docs/architecture/CONFORMANCE.md)
  describes the other test lanes.
- For a new AIR translator build, follow the
  [ABI and pre-staging checklist](docs/M6_AIR_TRANSLATOR_LICENCE.md).
  Check [verification records](docs/architecture/VERIFICATION.md) before
  making hardware claims. Record the commands, tested hardware and gaps.

## Hardware and repository rules

- Keep GPU-writing stages opt-in. Read registers only from known live blocks.
  Before live tests, keep SSH available, use a display independent of the card
  under test, and prepare a recovery EFI as described in the Preview guide.
- Keep vendor firmware, firmware-derived headers, raw VBIOS or EDID dumps,
  machine-specific paths and agent session artifacts out of commits.
- Write code, comments, docs and commit messages in English. Follow the
  licensing and sign-off requirements in the contribution rules.
