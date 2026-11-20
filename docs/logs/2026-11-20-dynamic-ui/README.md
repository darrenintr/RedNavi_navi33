# RX 7600 dynamic UI corruption

Hardware was the Radeon RX 7600 (1002:7480, RADV NAVI33) on macOS 15.8.2 (24H232). The baseline was `0e48aaf`. Both offscreen bundles used the same RADV ICD and paired 64-slot AIR translator. The physical reports describe extra blue fragments on the Finder Dock icon and a green ChatGPT traffic-light button that becomes rectangular during animation. The named photo and recording were unavailable in this checkout. The offscreen scene reproduces rectangular clipping and color errors of the same kind.

## First bad pass

The test animates four CoreAnimation layers into a persistent BGRA IOSurface. It moves, resizes, overlaps, hides and redraws two rounded buttons and two clipped translucent icons. The default update region covers the old and new bounds for each affected layer. Each frame is compared against an independent Core Graphics bitmap. The comparator checks every pixel and all four channels. It allows up to three RGB levels of rounding within the colored region and allows coverage to vary within a one-pixel neighborhood of an antialiased edge. It reports color outside the mask and separately counts those pixels that were colored in the previous software frame.

The first bad frame in the traced baseline was frame 10. Its only render pass had five draws, using `fixed_vert_lpf_spc` and `fixed_frag_lpf_cpf`. The last two draws bound 16×16 BGRA sampled icons and used blending. The pass dump and the exported IOSurface matched across all 49,152 pixels. The corruption was already visible in the Vulkan render-target readback. This excludes IOSurface writeback and DCN scanout as the source of this offscreen instance.

| Before | After | Core Graphics reference | Before diff |
| --- | --- | --- | --- |
| ![Cyan icon cut into fragments](frame-010-before.png) | ![Intact cyan icon](frame-010-after.png) | ![Software reference](frame-010-reference.png) | ![Rejected pixels in red](frame-010-before-diff.png) |

At frame 10, the baseline had 1,062 pixels outside the comparator's tolerance. The patched output had zero. Between the two GPU images, 1,164 raw pixels changed with a maximum channel delta of 191. The patched pass dump and IOSurface again matched byte for byte.

## Cause and fix

The failure depends on the ordering of blended draws on the RX 7600 with the Darwin RADV bridge. Before the fix, the translated shaders produced intermittent rectangular errors with normal draw ordering. The errors persisted with cache controls, full damage and additional upload or readback barriers. An in-pass dependency at color attachment output removed the errors. Serializing shaders with RADV's diagnostic flag and splitting passes before blended draws also removed them. Splitting only at the first blended draw did not.

The fix declares a framebuffer-local subpass self-dependency on the affected PCI device and uses it before a blended draw with earlier draws in the same pass. It orders prior color attachment writes against the blend read and output write. A draw that already restarts the pass uses the existing inter-pass barrier. Both LOAD and CLEAR render passes declare the same dependency, so opaque and blended pipelines can share a pass. Fixed-function blend ordering is already part of Vulkan's rasterization guarantee. The tests narrow the failure to render-pass synchronization on this stack. They do not identify the specific RADV or hardware event responsible. [Vulkan rasterization order](https://docs.vulkan.org/spec/latest/chapters/primsrast.html#primsrast-order)

The failed pass used the specialized vertex shader. The historical `fixed_vert_lpf_gen` matrix fix is present, and its generic shader was also translated and dumped in this scene. All 10 stage dumps from each bundle passed `spirv-val --target-env vulkan1.2`. The RADV disk-cache workaround still sets `MESA_SHADER_CACHE_DISABLE=true` before ICD load when no value is supplied. Fresh runs with an isolated `MESA_SHADER_CACHE_DIR` created no entries. The translated AIR cache is a separate cache and supplied independently validated modules for the repeated runs.

## Verification

| Offscreen case | Before, failed / total | After, failed / total |
| --- | ---: | ---: |
| Default | 23 / 1,200 | 0 / 1,200 and 0 / 1,200 |
| Render batching disabled | 2 / 120 | 0 / 1,200 |
| Descriptor pool caching disabled | 7 / 120 | 0 / 1,200 |
| Async frames enabled | 1 / 120 | 0 / 1,200 |
| Full damage | 5 / 120 | 0 / 1,200 |
| IOSurface mirror reuse disabled | 1 / 120 | |
| IOSurface row damage enabled | | 0 / 1,200 |
| Pass, draw, buffer and SPIR-V capture | 6 / 120 | 0 / 120 |

The dynamic fixture typically submits one Metal render pass per frame. The async trace recorded 8 asynchronous and 1,192 synchronous submissions with the patch because mixed records took the synchronous path. The attachment regression separately checked mixed blended and opaque draws with a clear, a prior pass batched in the same Vulkan submission, and a prior pass submitted on its own. All three results matched pixel for pixel. The Vulkan self-test, attachment suite, Metal descriptor pool, pipeline trace, command lifecycle and AIR validator self-test passed. [Run summaries](rx7600-ui-results.log)

To run the regression, build the local offscreen bundle and driver tools. Supply the paired RADV ICD and an AIR text/cache setup from the [AIR validation run](../2026-11-20-air-validation-v1/README.md). The fixture exits nonzero on pixel mismatches. Its PNGs capture the first failing frame and the final frame, or an explicitly selected frame.

```sh
make RN_MTL_OFFSCREEN_TEST=1 RN_RADV_DYLIB="$radv" \
  build/Release/Offscreen/RedNaviMTLDriver.bundle build/Release/ca_renderer_test
bundle="$PWD/build/Release/Offscreen/RedNaviMTLDriver.bundle"
RN_DYNAMIC_UI_TEST=1 RN_DYNAMIC_UI_FRAMES=1200 RN_DYNAMIC_UI_SAVE_FRAME=10 \
  RN_METAL_COMPUTE=1 RN_AIR_CACHE_ONLY=1 RN_AIR_CACHE_DIR="$cache_dir" \
  RN_AIR_LL_DIR="$air_text_dir" RN_VK_DIR="$bundle/Contents/Resources/vk" \
  build/Release/ca_renderer_test "$bundle" "$PWD/scene.png"
```

Repeat the command in fresh processes with `RN_VK_DISABLE_RENDER_BATCH=1`, `RN_VK_DISABLE_DESCRIPTOR_CACHE=1` and `RN_MTL_ASYNC_FRAMES=1` independently. For pass attribution, use 120 frames, set `RN_DUMP_PASSES` and `RN_DUMP_SPV` to separate existing directories and enable `RN_LOG_DRAWS=1 RN_LOG_BUFFERS=1`. Pass dumps force single-pass synchronous submissions. The plug-in writes draw and buffer records to `/tmp/rednavi-metal-<uid>.log` with the test process ID.

## Frame budgets

After the full pixel regression passed, the default and 16-extra-layer 1080p offscreen benchmarks completed all 360 measured frames per case within 16.67 ms and therefore within both the 30 and 60 FPS service budgets. The benchmark checks four IOSurface corners. The separate dynamic fixture compares full frames.

| 1080p workload | Before p95 / max | After p95 / max |
| --- | ---: | ---: |
| Standard scene | 10.66 / 11.43 ms | 9.25 / 11.64 ms |
| 16 extra asset layers | 11.78 / 12.65 ms | 11.74 / 12.59 ms |

The patched 1080p trace also met the 60 FPS budget on all 360 frames, with a maximum of 11.93 ms. GPU batch time was 2.75 ms at the median and 2.87 ms at p95. Its readback took 1.85 ms at the median. Host fence waits ranged from 3.10 ms at the median to 8.21 ms at p95. The remaining offscreen tail is in host-observed completion. These timings do not measure presentation or vblank.

## Physical validation pending

An approved live trial must confirm the Finder Dock animation and ChatGPT traffic-light animation at the physical display. Correlate the complete compositor target, the published IOSurface and the physical frame for the same frame sequence. If the target and IOSurface agree with the reference while the panel still corrupts, capture the scanout slot contents and correlate the corresponding GPU completion fence, DCN flip and vblank. Measure displayed frame cadence against 33.33 ms and 16.67 ms on the same workload. This work used isolated processes, with no reboot, WindowServer restart, kext replacement or display-pipeline switch.
