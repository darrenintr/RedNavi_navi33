# 2026-11-22 — upstream OpenGL (AppleMetalOpenGLRenderer) on the RX 7600

Boot: USB OpenCore entry, `rednavi_accel2_exp=99` (adds bit 6 = `IOGLBundleName`).
Internal EFI untouched; previous config `rednavi_accel2_exp=35` had no GL bundle.
USB `config.plist` backup: `config.plist.pre-gl-exp-20261122` on the HACKINTOSH volume.

## Verified on hardware

- `ioreg -rc IOAccelerator`: `IOGLBundleName = AppleMetalOpenGLRenderer`, plug-in still `RedNaviMTLDriver`.
- `~/rn-gl/gl_probe` (built from `tools/gl_probe.m`, run with `RN_METAL_COMPUTE=1`):

```
renderer 0: id 0x01027f00 accelerated 1 online 1
  GL_VENDOR   AMD
  GL_RENDERER AMD Radeon RX 7600 (RADV NAVI33)
  GL_VERSION  4.1 Metal - 89.4
  GLSL        4.10
  pixel ( 16, 32) =   0   0 255, want 128   0 128  BAD
  ...
  FAIL
renderer 1: id 0x01020400 accelerated 0  (software fallback, no 3.2 core)
1 context(s) made, 1 failed
```

So: the accelerated CGL renderer is Apple's `AppleMetalOpenGLRenderer.bundle`,
it opens our `RedNaviMTLDevice`, RADV opens `AMD Radeon RX 7600 (RADV NAVI33)`,
`default.metallib` (47 functions) and `PixelConverter.metallib` (1 function) load,
three caller-memory buffers wrap fine. Context creation and GL 4.1 / GLSL 4.10 work.

## Why the pixels are blue — NOT a shading bug

`/tmp/rednavi-metal-501.log` (plug-in trace for the gl_probe pid) shows the draw
never happened:

```
function requested: texturedFragment2DStencil ... (the fixed-function library lookups)
library from .../AppleMetalOpenGLRenderer.bundle/.../default.metallib (358792 bytes)
library: 47 functions
unimplemented -[RedNaviMTLFunction newFunctionWithPluginData:bitcodeType:]: answering zero (no protocol declares it)
render pipeline asked: vertex -, fragment -
render pipeline failed: a render pipeline needs a vertex function and, for color, a fragment function
draw 0 is skipped: the pipeline could not be built
```

The "want 128 0 128, got 0 0 255" pixels are just the `glClearColor(0,0,1)` clear —
the triangle draw was skipped because the pipeline had nil vertex/fragment
functions. There is no evidence yet of a blend/readback/shader correctness bug.

## The actual gap

On this macOS the GL renderer creates shader functions through the SPI
`newFunctionWithPluginData:bitcodeType:` (present in the renderer binary's
selector strings, next to `pluginReturnData` / `fragmentPluginReturnData`),
**not** through `newFunctionWithGLCoreIR:` / `newFunctionWithGLIR:` which the
plug-in wraps in `RedNaviMTL/compute.m` (~line 5400, the path Kitty exercised on
the RX 7800 XT). The receiver in the log is `RedNaviMTLFunction`, so the SPI is
sent to a function object (likely "bind compiled plugin bitcode to this
function"), and our catch-all answers nil → renderer proceeds with nil functions.

The renderer binary also references `MTLRenderPipelineStateSPI` /
`MTLComputePipelineStateSPI`, multi-stage variants (VSFS/ESFS/GSFS, transform
feedback, geometry-shader phases) — a larger SPI surface than GLCoreIR alone.

## Not verified / open

- `newFunctionWithPluginData:bitcodeType:` is unimplemented; the plugin-data
  format and `bitcodeType` enum are unknown. Next step: instrument the plug-in to
  dump the arguments (length, first bytes, bitcodeType value) on next GL run,
  then route the payload through the existing AIR→SPIR-V translator
  (`rn_air_translate_stage_*`) or the GL-IR path depending on what it contains.
- Whether `newFunctionWithGLCoreIR:` still gets used by other GL programs
  (Kitty hit it on the 7800 XT) is unknown on the 7600 — worth re-testing Kitty.
- Apple Maps: plug-in loads, device path proven once with a permissive gate;
  sandboxed Maps cannot read `/Users/Shared/rednavi-on` (gate defaults to deny).
  That remains a plug-in policy issue, not a driver bug.
