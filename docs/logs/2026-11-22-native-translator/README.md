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
