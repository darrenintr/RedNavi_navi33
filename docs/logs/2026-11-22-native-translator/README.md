# Native AIR translator on the RX 7600 — 2026-11-22

The AIR to SPIR-V translator is now ours: `rn-air2spirv` (own repository) on the
public `metal2vulkan` 0.2.0 (`metal2vulkan` + `metal2vulkan-air`, dual
GPL-2.0/LGPL-3.0). It parses the AIR bitcode in-process in Rust — no `llvm-dis`,
no `spirv-val`, no child process — so a sandboxed client (the Chrome GPU
process, WindowServer) translates the same as an unsandboxed one.

## What is verified on hardware

- `tools/air_batch` over QuartzCore `default.metallib` through the plug-in's C
  ABI (`rn_air_translate_stage*`): **140 of 161 functions translate** (41
  vertex, 94 fragment, 5 kernel by stage probe; air_batch counts 102 fragment
  and 18 kernel candidates). The 21 refusals are honest FALLBACKs, not wrong
  modules: 13 `tile_*` functions need `MTLTileRenderPipeline` inputs the
  plug-in does not implement, and 8 framebuffer-fetch fragments lower on this
  device to a storage-image tile attachment, which needs plug-in-side
  render-target-as-storage binding plus fragment interlock.
- `ca_renderer_test` against the **installed** bundle
  (`/Library/GPUBundles/RedNaviMTLDriver.bundle`, plug-in + `librn_air2spirv.dylib`
  rebuilt and re-signed): device `AMD Radeon RX 7600 (RADV NAVI33)`, three
  frames rendered, 12 fresh `.spv` entries written to the shared cache by the
  native translator. Render pipelines for `fixed_vert_lpf_spc`,
  `fixed_frag_lpf_cpf`, `downsample_*`, `narrow_blur_11_frag_lpf` were built
  and run on the card.
- The WindowServer code path simulated with `RN_AIR_CACHE_ONLY=1`: gate file
  (`rednavi-on`), `rn_air_available` with the `cache_ready()` gate, the
  prepared-text check (`ll64/` hardlinks) and in-process translation all on
  the same path WindowServer takes. Three frames rendered. `rednavi-on` was
  restored afterwards (still `WindowServer` only).
- The installed dylib answers `rn_air_abi_version() == 2`,
  `rn_air_cache_only_supported() == 1` and exports `rn_air_translate_stage_rp`.

## What is not yet verified

- **WindowServer itself** still runs the plug-in and translator it loaded at
  login. Picking up the new bundle needs a WindowServer restart (a logout).
  Every code path it will take is verified above in simulation; the only
  untested delta is the real `_windowserver` sandbox.
- The 8 framebuffer-fetch functions and the render-state entry point
  (`rn_air_translate_stage_rp`, `rn_air_render_state` in `rn_air.h`) are wired
  through the C ABI but `compute.m` does not pass render state yet, and the
  storage-image tile-attachment binding plus fragment interlock are not
  implemented plug-in side.
- Vertex `[[stage_in]]`/vertex-fetch (`NeedsInput(StageInputDescriptor)`) is
  still refused.
- Chrome GPU-process acceleration and Apple Maps retests need the gate open
  for those processes (`rednavi_mtl_gate=1` boot-arg, or names in
  `/Users/Shared/rednavi-on` for unsandboxed ones; the GPU process is sandboxed
  so it needs the boot-arg).
- `newFunctionWithPluginData:bitcodeType:` (the GL SPI gl_probe hits) is
  unrelated to the translator and still unimplemented.

## Files

- Translator: `/Users/darren/rn-air2spirv` (commits through `c348605`).
- Plug-in: `RedNaviMTL/rn_air.{c,h}` commits `4f91020`, `22add6f`.
- Installed: `/Library/GPUBundles/RedNaviMTLDriver.bundle` (previous bundle
  kept as `.prev-native-*` is not present; `.prev` holds an older copy).

## Field result: REVERTED — the native translator is not shippable yet

WindowServer restarted onto the new plug-in + native dylib at 22:07 (PID 66100).
The desktop was visibly broken: wrong/missing colours (mouse pointer affected),
severe lag. WindowServer's own log shows why:

- `render pipeline failed: vertex function SimpleVertexShadow: function constant 0 is not declared by the AIR`
- `render pipeline failed: vertex function UberCompositeVertex: function constant 0 is not declared by the AIR`
- then a continuous `draw N is skipped: the pipeline could not be built` storm
  (draws 7 and 19 every frame) — missing compositor passes = the visual damage.

Root cause identified: `function_constants()` in the shell requires every
`rn_air_const` the caller passes to match an index (or name) declared in the
AIR metadata. QuartzCore passes positional constants (`UberCompositeVertex`
0..17, `SimpleVertexShadow` 0..56) whose indexes do not line up with the
declarations the decoder reports, so translation hard-fails where the upstream
translator tolerated the mismatch. Whether upstream ignored undeclared
constants or matched them differently is unknown — its source is private.

A second, unquantified risk: functions that DID translate may still produce
wrong-but-valid SPIR-V (m2v 0.2.0 semantics differ from the upstream build in
places the plug-in's ABI was tuned against). The corruption seen on screen is
consistent with both skipped draws and subtly wrong shaders; the pipeline
failures alone explain missing content but maybe not every artefact.

Reverted by restoring `librn_air2spirv.dylib` in the installed bundle from
`/Users/Shared/rednavi-air/vk-upstream64/` (the 64-slot upstream build, with
llvm-dis/spirv-val still beside it). The new plug-in binary stays: it accepts
the upstream dylib through the Mach-O UUID path.

Lesson for the next attempt: the C ABI's function-constant contract is looser
than "every passed index must be declared" — matching rules need to be
recovered by experiment against the upstream dylib's observable behaviour
(what it accepts, what it ignores, what it refuses), not assumed from the AIR
metadata alone. A differential harness (same .bc + constants through both
dylibs, compare SPIR-V and rn_air_kernel_info) is the right tool and does not
need upstream source.
