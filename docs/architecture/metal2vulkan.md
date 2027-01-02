# Metal2Vulkan build and verification

On Intel macOS the default build looks for the external LGPL adapter under
`../rn-air2spirv/rn-m2v` and then `../rn-m2v`. An explicit `RN_M2V_DIR` wins.
The adapter owns the Metal objects, Rust ABI and pinned upstream checkout.
The BSD driver tree provides build selection, the optional standalone video
decoder and verification. The two plug-ins use different translator ABIs.
Keep the complete bundles together with the runtime from their own build.

## Source checkout

Metal 0.0.94 uses the [rn-m2v adapter at `aac4b52`](https://github.com/darrenintr/rn-air2spirv/tree/aac4b52bfe789699a09e0c72db8f001a0f582b23/rn-m2v).
It pins steelbrain/metal2vulkan to `8ae20d2a`. Pair it with the Darwin RADV
queue teardown fix in this tree. From the RedNavi root, use a local
metal2vulkan checkout that contains the pinned revision.

```sh
git clone --single-branch --branch 'experimental/rn33-video-20261229' https://github.com/darrenintr/rn-air2spirv.git ../rn-air2spirv
git -C ../rn-air2spirv checkout --detach aac4b52bfe789699a09e0c72db8f001a0f582b23
export RN_M2V_DIR="$(cd ../rn-air2spirv/rn-m2v && pwd)"
python3 -I "$RN_M2V_DIR/tools/upstream.py" prepare --source ../metal2vulkan
make test-m2v
```

If you already have the matching adapter revision, skip the clone and checkout
commands. The root Cargo package of rn-air2spirv builds the separate AIR C ABI.

## Inputs and outputs

Use `RN_M2V_DIR` for a different adapter location. The adapter needs the
macOS 26 SDK, a Rust toolchain and cached dependencies for an offline locked
build. Its `tools/upstream.py check` verifies the translator, AIR and runtime
sources against one clean commit. Read the active revision with
`python3 -I "$RN_M2V_DIR/tools/upstream.py" pin` from the RedNavi root.
If the snapshot is missing, run
`python3 -I tools/upstream.py prepare --source /path/to/metal2vulkan` in
the external adapter with a local Git checkout containing that commit.

Set `SPIRV_VAL` to the path of a trusted SPIRV-Tools validator for full offline
SPIR-V validation. The adapter reports when the variable is unset. Staging
also needs a matching Khronos Vulkan loader (`RN_M2V_LOADER`), a signed RADV
library in `RN_M2V_VK_DIR`, the RedNavi Vulkan headers and the pinned FFmpeg
inputs. By default the adapter reads RADV from the installed bundle and the
loader from `$HOME/rednavi/inputs/vk/libvulkan.1.dylib`.

| Command | Effect |
| --- | --- |
| `make test` | Runs host tests including the external suite on macOS when M2V is selected |
| `make test-m2v` | Requires the adapter and runs the external suite without an ICD |
| `make mtl` | Selects M2V if available, or legacy AIR for a standalone checkout or legacy test flags |
| `make mtl-m2v` | Validates and stages the external pair under `$(OUT)/m2v/unsigned` |
| `make mtl-m2v-signed` | Signs and verifies a separate pair under `$(OUT)/m2v/signed` |
| `make mtl-m2v-p0` | Builds the opt-in display transport under `$(OUT)/m2v-p0/unsigned` without changing the desktop |
| `make mtl-legacy` | Selects the in-tree AIR output at `$(OUT)/RedNaviMTLDriver.bundle` for ordinary builds |

`OUT` defaults to `build/Release` and changes to `build/Debug` for `DEBUG=1`.
`RN_MTL_BACKEND=m2v` requires the external adapter, while
`RN_MTL_BACKEND=legacy` selects the in-tree backend. Each external build
uses a fresh directory and publishes its link only on success. If a build
fails, an existing link still names the previous successful build.

The legacy package and performance trial check a receipt for the selected
executable and plist. Building M2V invalidates the receipt for that configuration.
A legacy bundle left in the output directory may be much older than the desktop
driver. The ad hoc AIR test package is unsuitable for an AMFIAnchor desktop.
The M2V targets do not install bundles, restart services, change admission or
alter EFI.

## Identifying and verifying the candidate

The desktop bundle is `RedNaviMTLDriver.bundle`. Look for
`Contents/MacOS/librn_m2v.dylib`. The decoder build also contains
`Contents/MacOS/librn_vcn.dylib`. The side bundle is
`RedNaviM2VDriver.bundle` and has no decoder. Both use a loader-relative
runtime. New candidates record the backend, upstream revision, runtime digest,
export count, source digest and decoder presence in Info.plist. The older external 0.0.49
format is accepted with a provenance warning.

`source-manifest.json` covers the external adapter and the relevant RedNavi
build inputs. Both bundles record its SHA-256 in `RNMetalSourceSHA256`.
Staging checks these files before and after compilation and before updating
the link. Source edits after publication require a new build to match the
checkout. The already published candidate retains its original manifest.
Only the P0 desktop variant includes `librn_targets.dylib` and sets
`RNMetalDCNTargets`. The default make target explicitly disables this transport.

The signed target uses rcodesign 0.29.0 and the local AMFIAnchor chain.
It signs the Vulkan and video dependencies, then the MacOS dylibs, then
the bundle. The final pass preserves the signed dylibs. Keep all signing keys
outside the source tree, candidate and EFI. The verifier checks signatures,
the full three-certificate chain, runtime imports, exports and digest.

```sh
(cd build/Release/m2v/signed && shasum -a 256 -c SHA256SUMS)
python3 -I "$RN_M2V_DIR/tools/source_manifest.py" check \
  build/Release/m2v/signed/source-manifest.json "$PWD"
python3 tools/rn_verify_navi33_deploy.py --require-anchor-ca \
  --bundle build/Release/m2v/signed/RedNaviMTLDriver.bundle
```

## Coverage and limits

The 0.0.50 inventory on macOS 26.7.4 with SDK 26.5 counts a selector once
per protocol, including inherited requirements except NSObject.
`metal-coverage.json` records the class supplying each method. The check
compares Objective-C calling conventions and includes explicit refusals.
It cannot establish correct output or GPU execution.

| Scope | Protocol and selector pairs |
| --- | ---: |
| Original 13 resource, pipeline and command protocols | 441 |
| 11 additional protocols including arguments, events, residency and indirect commands | 132 |
| Five reflection and binding protocols | 43 |
| Registered MTLDevice including system superclasses | 137 |
| Optional methods | 7 |
| Total across 30 protocols | 760 |

The 760 pairs contain 557 distinct selector names. The registered device
supplies 116 required methods directly, inherits 21 and implements two
optional methods. Unsupported resource factories explicitly refuse creation
so that Metal cannot return objects from another backend. Sparse region
conversion is available as a CPU calculation. Sparse allocation is unavailable.
`currentAllocatedSize` sums the runtime's shared and private pools, independent
texture allocations, imports and exports. It includes idle pool ranges and
excludes internal staging. It cannot measure physical VRAM residency.

Each `*-entries.json` lists the binary's imported functions, the SHA-256 of
its runtime and the checks executed on all 224 C exports in the 0.0.50
snapshot with source digest `4a31c6141ef8c3ed78112e5535a230a2eb35d97292e3b1e6b8ae0dd847b48d84`.
The desktop build imports 191 and the side build imports 190. The remaining exports include
compatibility wrappers, device floor and private target probes.
The C tests call each export with missing handles, check default values and
error returns, and check release callbacks and output bounds where applicable.
`encoder-boundaries.json` covers 253 protocol and selector pairs across the
three direct encoders and the two indirect command protocols with no valid
command handle. It checks initial errors, empty operations and preservation
of the first failure through completion.

Set `RN_M2V_COVERAGE=1` for `make test-m2v` or `make test` to measure the
Objective-C side bundle with LLVM. The test prints the path to a browsable
`host-coverage/index.html` alongside text and JSON reports. This counts
functions actually reached during host tests, including failure paths.
The 106-input snapshot reached 513 of 919 functions (55.82%).
It excludes Rust internals, the desktop-only build and GPU execution.

The CPU suite also checks C/Rust record sizes and alignment, argument
writes, nested reflection, residency snapshots, error propagation,
IOSurface publication with simulated completion, and denied admission.
Translation uses the upstream AMD 780M RADV profile. Fixtures cover system
metallibs, compute, graphics, mesh, tessellation, indirect commands and
visible function tables. SwiftShader lacks features required by this runtime.

The adapter forwards shared and private heap allocations, explicit resource
declarations and supported direct and indirect encodes. Residency sets keep
committed allocations alive and declare access. RADV manages physical residency.
ICBs require device support and inherited raster state. Mesh ICBs, tile
execution, ray tracing, sparse mapping, counters, tensors, cross-process
shared events, some GPU IDs, binary archives and private SPI remain incomplete.

### Desktop process admission

Starting with M2V 0.0.93, RedNaviAccel2 gate 2 admits ordinary login apps
without a per-app entry. The desktop bundle checks the accelerator and gate at
discovery, actual device creation and explicit decoder registration. Chromium,
Electron and CEF GPU helpers use `--type=gpu-process` to select the Mac GPU
profile. Renderer and utility children stay outside the GPU path. Services
including WindowServer, simulator workers and VT encoder hosts retain their
dedicated rules. The general path grants no scanout or encoder privileges.

* `/Users/Shared/rednavi-off` disables both Metal and decoder admission.
* List executable basenames in `/Users/Shared/rednavi-deny`, or use
  `!Name` in `/Users/Shared/rednavi-on`. A matching exclusion overrides a
  positive entry. Use `*` in the deny list or `!*` in the on list for all names.
* General clients read the current lists at admission. Sandboxed clients with
  metadata access only use exclusion digests bound to the original files.
  If the files change, those clients need a rebuilt profile before admission.
  Relaunch affected applications after changes. Existing devices and registered
  VT factories live for the lifetime of their processes.
* `RN_VT_DECODER_REGISTER=0`, `RN_VIDEO_DISABLE`, `RN_VT_BRIDGE_DISABLE`,
  `--disable-accelerated-video-decode` and `/Users/Shared/rednavi-vt-decoder-off`
  suppress decoding independently of ordinary Metal access. The separate
  `rednavi-chrome-off` switch still disables Chrome GPU helper admission.

The decoder probes physical queue support, codecs and formats asynchronously.
The VT factory opens a separate Vulkan device on first use. WindowServer never
registers these decoders. Verify the negotiated codec mask, actual hardware
session and decoded output independently.

Adapters with `plugin/game_client.h` admit the non-root main player at
`/Applications/Roblox.app/Contents/MacOS/RobloxPlayer` after checking its running
code against the Apple signing anchor, identifier `com.roblox.RobloxPlayer`
and team `2CFABCH843`. Both class registration and device creation check the
same policy. The global off switch and per-process exclusions still apply.
Quit the player and its menu bar helper before retesting with both the HUD
and MetalFX off. Open Roblox from Finder and check the new player log for
`Metal renderer: AMD Radeon RX 7600` and a framebuffer creation message.

For a pacing comparison, use the same experience, window size and refresh
rate. Verify the loaded driver in both the player and WindowServer. A running
compositor can retain the previous image after a bundle update. Exclude
loading, focus changes and resizes. Compare the deltas of
`navi33-present-pacing.new_frames`, `repeat_2` and `repeat_3_plus` over the
foreground interval. At 100 Hz the two repeat counters cover intervals of
roughly 30 to 60 ms. Count longer gaps separately. These counters describe
system display requests. Check `navi33-scan-takeover.latched` for display
updates and keep both measures separate from client FPS. With the original
Mac Blue desktop visible, check the compositor's `x420_reuse_refresh`,
`shared_copy` and `queued` in complete pacing spans. Both plane counters
can stay zero when a fullscreen window hides the wallpaper.

The system handles `MTL_HUD_ENABLED`. The external adapter ignores
`RN_METAL_REQUEST` and `RN_MTL_EXPERIMENTAL_METAL4`.
The panel's in-tree Metal 4 and MetalFX tests cover a different build.
The experimental external `fx314` feature has a separate header and a
Vulkan device bridge. To check an isolated FX library with its compiled
client, pass `--fx-header plugin/fx314.h` to `tests/runtime_entries.py` in
the adapter. That configuration adds `rn_m2v_fx_device`. A passing ABI test
does not validate resource handoff, ordering, scaling or frame generation.
The standard pair leaves FX routes disabled and keeps desktop admission unchanged.

Hardware validation remains separate. The staged side probe includes an
opt-in `--extended` mode for placement heaps, reflection, residency and
indirect compute readback. Host tests only compile the GPU programs. An
RX 7600 run still needs independent display, SSH and a recovery EFI, followed
by offscreen pixel and completion checks before any desktop trial.
