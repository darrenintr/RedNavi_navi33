# Live WindowServer run on the fixed native AIR translator — 2026-11-23

## Test configuration

- Hardware: AMD Radeon RX 7600 (Navi 33, `1002:7480`, 8 GB VRAM, GC 11.0.2).
- Translator: `/Users/darren/rn-air2spirv` commit `c078aa8` (metal2vulkan 0.2.0,
  in-process bitcode parsing, `rn_air_translate_render_pair`, Vulkan 1.2
  `EnableSet` matching `rn_vk.c`, `direct_storage_buffers`, undeclared function
  constants ignored).
- Plug-in: `/Users/darren/RedNavi` commit `49c1ebe` installed into
  `/Library/GPUBundles/RedNaviMTLDriver.bundle` and re-signed.
- WindowServer restarted onto the new bundle at `07:08:58` (PID `8588`,
  replacing PID `900`).

## Result: native translator succeeded cleanly; lag was caused by DCN direct-scanout quarantine

### 1. Native translator & rendering (PASS)

Captured in `windowserver-pid8588.log` (869 lines, `07:08:58`–`07:10:03`):

- `RADV opened: AMD Radeon RX 7600 (RADV NAVI33)`
- `native AIR translator ready (in-process bitcode, pair-linked)`
- Libraries loaded: CoreDisplay `default.metallib` (4 fns), QuartzCore
  `default.metallib` (161 fns), SkyLight `SkyLightShaders.air64.metallib` (37
  fns), MPSImage `default.metallib`.
- **95** render pipelines built on live WindowServer (`ViewportToNDC+GPUPass`,
  `ViewportToNDC+ColorFill`, `SimpleColor*`, `UberComposite*`,
  `SimpleVertexShadow+Shadow*`, `fixed_vert_lpf_{spc,gen}+fixed_frag_lpf_cpf`,
  `downsample_*`, `narrow_blur_*`).
- **0** pipeline failures (`render pipeline failed`: 0).
- **0** skipped draws (`draw .* is skipped`: 0).
- **0** GFX or compute GPU faults (`navi33-gfx-queue.fault_status = 0`,
  `navi33-native-compute.fault_status = 0`).
- Colors, desktop compositing, and cursor rendered correctly (unlike the
  2026-11-22 first attempt).

### 2. Lag root cause: DCN direct scanout quarantined by `killall -9 WindowServer`

User reported severe lag on PID `8588`. Comparing the 5-second `commit:` stats
before and after the restart isolates the cause completely:

| Metric | PID `900` (before restart, 07:05–07:08) | PID `8588` (after restart, 07:09–07:10) |
|---|---|---|
| Command buffers / 5 s | 545–900 | 80–170 |
| Avg commit latency | **1.54–2.34 ms** | **9.38–17.42 ms** |
| Worst commit latency | **4.99–7.96 ms** | **83.11–191.61 ms** |
| `late writeback candidates` / 5 s | **136–300** (1.1–2.4 GB), all rewrapped | **0 (0.0 MB), rewrapped 0** |
| `syncToSurface` (8 MB GPU→CPU readback) | skipped via DCN direct scanout | **every frame** (`#0` → `#1200+` in 45 s) |

`ioreg -rn RedNaviProbe` confirms why direct scanout stopped:

```text
"navi33-scan-takeover" = {
  "async"=0, "status"=4 (kScanFailed), "async_fallbacks"=1,
  "requests"=41990, "takes"=41989, "latched"=41986, "gives"=1,
  "superseded"=2, "present_misses"=1062, "unknown_destinations"=26445
}
```

Killing PID `900` abruptly with `killall -9 WindowServer` while an async DCN
flip/lease was active tripped the kext's direct-flip quarantine
(`RedNavi/kern_probe.cpp:6026`: `directFlipFailed = true`, `status =
kScanFailed (4)`, `async = 0`). Once quarantined, direct scanout stays disabled
until a clean reboot (or a synchronous restore clears it), forcing PID `8588`
onto full 1920x1080 BGRA (8 MB) PCIe readbacks (`syncToSurface`) every frame.

## Running log

Full `org.rednavi.metal` unified log for WindowServer PID `8588` (`07:08:58`–`07:10:03`)
is saved in `windowserver-pid8588.log` in this directory.

## Next step

- Clean reboot (or gentle WindowServer logout rather than `killall -9`) so
  `navi33-scan-takeover` starts with `async=1`, `directFlipFailed=false` — then
  re-measure PID commit latency on the native translator with direct scanout
  active (expected back to ~1.5–2.3 ms).
- Follow-up kext fix: allow `RedNaviP4` to recover from a `killall -9
  WindowServer` lease drop without permanently quarantining `directFlipFailed`.
