<div align="center">

<img src="docs/images/logo.png" alt="RedNavi logo" width="200">

# RedNavi

Native macOS graphics driver for AMD **Navi 33 (Radeon RX 7600, `1002:7480`)** and legacy **Navi 32 (RX 7800 XT, `1002:747E`)**.

[![Licence](https://img.shields.io/badge/LICENCE-BSD--3--Clause-a8123a?style=for-the-badge&labelColor=555)](LICENSE)
[![Status](https://img.shields.io/badge/STATUS-EXPERIMENTAL-a8123a?style=for-the-badge&labelColor=555)](#)
[![Discord](https://img.shields.io/badge/DISCORD-JOIN-d9072d?style=for-the-badge&logo=discord&logoColor=white&labelColor=555)](https://discord.gg/7G3bVnKgQM)

</div>

> **For developers only.** Experimental kernel driver requiring OpenCore, relaxed SIP, and opt-in `rednavi_*` boot-args. Test only with SSH, an independent display, and a rescue EFI USB.

**RX 7600 on Intel macOS Tahoe** · [Precompiled driver prereleases](https://github.com/darrenintr/RedNavi_navi33/releases) · [Build and verification](scripts/prerelease/README.md)

Download the `RedNavi-Tahoe-RX7600-*.zip` release asset and check its SHA-256. Live installation requires your own AMFIAnchor certificate chain. Follow the installation guide inside the ZIP.

```sh
sh scripts/bootstrap.sh && make && make navi33-p4 && make test
```

[RedNavi Monitor](https://github.com/rednavi-devs/RedNavi-Monitor) is the standalone
macOS app for GPU clocks, temperatures, power and fan speed. Its source, build
instructions and tests live in that repository.

## Metal builds

On macOS, `make mtl` selects the external LGPL adapter when
`../rn-m2v/tools/build-display.sh` exists. Use `RN_M2V_DIR` to select a different
checkout. The in-tree AIR backend remains available with `make mtl-legacy`.
The offscreen and caret test flags select that backend by default.

| Target | Release output or check |
| --- | --- |
| `make test-m2v` | External CPU tests, shader translation and Metal ABI inventory |
| `make mtl-m2v` | `build/Release/m2v/unsigned/RedNaviMTLDriver.bundle` |
| `make mtl-m2v-signed` | `build/Release/m2v/signed/RedNaviMTLDriver.bundle` |
| `make mtl-legacy` | `build/Release/RedNaviMTLDriver.bundle` |

Each external build also stages a side probe, checksums, `metal-coverage.json`,
`encoder-boundaries.json` and a runtime entry report for each bundle.
Use `RN_M2V_COVERAGE=1 make test-m2v` for an LLVM host coverage report.
The targets leave the running driver alone. Desktop adapters with
`plugin/game_client.h` admit the signed Roblox player in `/Applications` with
MetalFX and the Metal HUD off. WindowServer and the eligible Chrome GPU helper
in decoder builds retain their own admission checks.
See [Metal2Vulkan integration and verification](docs/architecture/metal2vulkan.md)
for dependencies, coverage boundaries and signing.

## In-tree AIR admission (global by default)

Global Metal admission is enabled by default (`rednavi_mtl_gate=2` or unset).
Boot/auth daemons (`loginwindow`, `SecurityAgent`, `efilogin-helper`,
`Installer Progress`) remain excluded by default unless explicitly opted in.
Individual processes can be excluded without rebooting via `/Users/Shared/rednavi-deny`
(one process name per line) or `!ProcessName` lines in `/Users/Shared/rednavi-on`;
`/Users/Shared/rednavi-off` or `rednavi_mtl_gate=0` disables Metal globally.

To restrict Metal to the packaged allowlist, set `rednavi_mtl_gate=1`. Under
`rednavi_mtl_gate=1`, an unlisted app can still request the device for one
launch without changing boot-args or editing a process list:

```sh
RN_METAL_REQUEST=1 "/path/to/App.app/Contents/MacOS/App"
```

Set the variable on the process that uses Metal (or its launcher if it passes
the environment to its GPU helper). Restart an already running app. This is a
request, not a forced backend: normal driver and AIR translator checks still
apply. It cannot override gate 0, `rednavi-off`, an explicit exclusion, or the
default boot/auth-daemon restriction. The existing global gate 2 needs no
per-app variable. Enumeration probes the device; a Vulkan logical device is
created on first use. Neither mode accelerates a software-only OpenGL renderer.

With gate 1, native apps declaring the Games category (or a game subcategory)
in `LSApplicationCategoryType` now implicitly request the device. This applies
to the main game app, not arbitrary child executables. The implicit request
requires a readable bundle allowlist and honors the same shared-file exclusions
as an explicit request. Untagged games can still use `RN_METAL_REQUEST=1`.

Web games use the **browser GPU process**, not a per-site Metal permission.
WebKit's GPU process is already listed. To check Safari without a game server,
run `open -a Safari tools/webgl2_probe.html` from the checkout. The page
compiles shaders, draws a triangle and checks a pixel; passing does not prove
which GPU rendered it. If it fails, check for a driver load denial:

```sh
/usr/bin/log show --last 5m --style compact --predicate 'process == "com.apple.WebKit.GPU" AND eventMessage CONTAINS "RedNaviMTLDriver" AND eventMessage CONTAINS "sandbox blocked mmap"'
```

A matching denial occurs before the driver admission code runs. Neither
gate 2 nor adding game URLs to an allowlist fixes that loader restriction.

Tile shaders are experimental. Leave `RN_MTL_TILE_SHADERS` unset for desktop
use: QuartzCore uses its non-tile blur path. `RN_MTL_TILE_SHADERS=1` opts an
individual test process into tile pipelines if the translator provides them.
The desktop preflight checks the pixels across a shadow edge before marking
a candidate ready; a successful flip alone does not verify compositing.

For a repeatable host comparison, build `build/Release/rn_mtl_color_test`
with `make` and run `rn_mtl_color_test --descriptor-ring DIR` from that build
for each revision, using the same SwiftShader ICD directory (`DIR` contains
`libvulkan_radeon.dylib` pointing to `libvk_swiftshader.dylib`). The workload
validates the output of every frame and reports recording and completion
p50/p95 separately. It does not measure display presentation or game FPS.

For Metal command submission and partial IOSurface updates, see the
[checked A/B results and reproduction commands](docs/architecture/metal-performance.md).

## RedNavi Panel and MetalFX research

On Intel macOS 13 or later, build and open the standalone control panel with
`make panel && open build/Release/RedNaviPanel.app`. It reads cached
`RedNaviAccel2` statistics and saves per-app launch settings locally. The
panel distinguishes the external `rn-m2v` layout from the in-tree plug-in.
It leaves the installed driver, boot arguments and shared admission files alone.

The [optional MetalFX builds](docs/architecture/panel-metalfx.md) route compatible
games' existing MetalFX calls to AMD FSR 3.1.4 and frame interpolation.
Select a game and mode under Applications. The game supplies depth and motion,
requests interpolation and presents each output. `make mtl-fsr314` builds
the in-tree Metal 4 offscreen variant. `make mtl-m2v-fsr314` builds a separate
unsigned external variant for standard Metal command buffers. Both use a
pinned external FidelityFX SDK 1.1.4 checkout. SwiftShader tests cover AMD
pixel output with simulated M2V transfers. The default desktop driver is
unchanged. RX 7600 execution and game performance remain unverified.

## Screen recording on the RX 7600

The [native VideoToolbox encoder](docs/logs/navi33/recording-2026-12-29.md#native-videotoolbox-encoder)
supports H.264 on VCN when a client explicitly registers it. **Shift–Command–5
still used Apple software H.264** in the macOS 26.7.4 installation test.
The [system encoder registry](docs/logs/navi33/recording-2026-12-29.md#system-encoder-discovery)
excluded the locally signed bundle. The trial was removed. Building or
testing the encoder leaves the installed GPU driver unchanged.

Double-click [RedNavi-Record.command](tools/RedNavi-Record.command) in Finder
to build and start the recorder. If macOS asks for screen recording permission,
grant it to Terminal and relaunch as prompted. Press Return in that window to
save a dated H.264 movie in `~/Movies`. **All visible windows on the main
display are included.** The default is SDR video without audio or the pointer.
The pointer stays visible on your desktop.

The recorder uses ScreenCaptureKit and the installed RedNavi RADV driver
directly. It requires the Vulkan headers used by this checkout and a working
VCN H.264 queue. It stops if hardware encoding is unavailable. It leaves the
installed bundle and other screen recorders unchanged.

```sh
make build/Release/rn_record
build/Release/rn_record --seconds 10 --monitor
build/Release/rn_record --seconds 10 --benchmark
build/Release/rn_record --cursor --seconds 30 ~/Movies/demo.mov
make test-vcn-record
```

`--monitor` reads system-wide display counters without starting a capture.
Use it during a recording made with the macOS toolbar to check for longer
display updates. `--benchmark` captures and encodes in memory only. `--fps` sets a ceiling
(default 60). The movie follows the capture timestamps, including idle periods.
`--cursor` includes the pointer and can slow desktop updates during remote
sharing. The [RX 7600 measurements](docs/logs/navi33/recording-2026-12-29.md)
separate display updates from encoded frames. The opt-in test uses synthetic
frames and reads the temporary movies back without screen access.

## Hardware video decode

The optional external `rn-m2v` desktop bundle has its own admission rules.
Build it with `--vcn-root` pointing at this checkout to include
`Contents/MacOS/librn_vcn.dylib` and the FFmpeg runtime. Its decoder uses
in-process VideoToolbox registration in the admitted Chrome GPU helper.
It leaves WindowServer without video queues. It does not replace a system
framework or expose the legacy Metal entry points. Test the signed bundle
with `build/rn_vt_decoder_test --standalone /path/to/RedNaviMTLDriver.bundle`
and with the external adapter's `video_and_metal` in both load orders.
On RADV, requesting loader interface v5 in the decoder prevents the
adapter's exclusive direct driver loading in the same process.

With the in-tree Metal plug-in, each admitted process except WindowServer registers
the VCN 4.0 decoders for H.264, HEVC, VP9 and AV1 with VideoToolbox itself,
flagged as hardware and rated above the software decoders. A
`VTDecompressionSession` created in that process then gets VCN from
VideoToolbox's own decoder choice, whichever framework creates it
(AVAssetReader decoding H.264 and HEVC was checked on the RX 7600). A client
that turns hardware decoding off, or a stream VCN cannot decode (4:2:2, 4:4:4,
H.264 High 10, sizes above the limits), gets the software decoder as before.
Calls made directly by non-system binaries keep going through the GOT bridge
in `rn_vt_bridge.m`. The choice happens in the client: `VTDecoderXPCService`
builds the decoder its client picked, so a sandboxed client that cannot load
the plug-in keeps the system decoder. Safari is one: its GPU process may not
map `/Library/GPUBundles`, plays YouTube's VP9 with WebKit's own software
decoder, and hands H.264 to the system's software decoder. Set
`RN_VT_DECODER_REGISTER=0` in a process, or create
`/Users/Shared/rednavi-vt-decoder-off` (unsandboxed processes only), to keep
VideoToolbox's own choice. `make test-vt-decoder` compares the VCN decoder
against the software decoder bit for bit on the card. See the
[decoder packet audit and benchmarks](docs/architecture/decoder-packets.md)
for host tests and the Navi 33 validation procedure.

## Credits & Contributors
- **Helemen7** — Project founder, kernel display architecture, Metal/RADV translation layer.
- **Frame121** — Navi 33 (RX 7600) Linux IP-discovery capture, directory layout parsing, and test evidence.
- **Naessah** — Strix Halo (Ryzen AI Max+ 395 / Radeon 8060S) RDNA 3.5 live IP-discovery capture and hardware evidence.
- **GGBBZZS** — RX 7600 Linux captures, project logo, and first macOS Navi 33 IP-discovery confirmation.
- **darrenintr** — AIR-to-SPIR-V integration, Navi 33 desktop bring-up, blended-draw barrier (`RN_VK_BLENDSYNC`), and NGG `BIG_PAGE` fix.
- **porcelainhorse** — RX 7700 XT (Navi 32) Linux captures and display register dumps.

## License
BSD-3-Clause (`LICENSE`); Linux/FreeBSD MIT references credited in [NOTICE](NOTICE). Vendor firmware is never committed; the LGPL-3.0 AIR translator loads dynamically as an external library.
