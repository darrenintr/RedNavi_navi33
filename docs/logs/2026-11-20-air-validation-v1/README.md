# External SPIR-V validation gate (2026-11-20)

This branch addresses the upstream review of the 64-binding AIR wrapper. The in-process translator may run with `METAL2VULKAN_NO_VALIDATE=1` (especially with `RN_AIR_CACHE_ONLY=1`); a translator return code of zero therefore **does not count as successful translation** in the offline tools. Each successful result is independently checked by `spirv-val --target-env vulkan1.2`.

- `air_batch` reports **validated** functions separately from SPIR-V validation failures.
- `air_translate_test` only writes an output `.spv` after independent validation.
- `air_prewarm` uses a private cache staging directory: unvalidated entries cannot be published to the selected shared cache by this tool. It only promotes entries and writes the advisory translations marker if every requested function passes.
- `tools_ok()` checks both `llvm-dis --version` and `spirv-val --version` and respects explicit `METAL2VULKAN_*` paths. The separate `tools/air_spirv_validate.c` helper launches the validator as a child of the normal test/prewarm process, never as a child of WindowServer.
- `make test-air-spirv-validator` tests validator invocation, error capture and missing-tool failures with a mock; this is **not** a real SPIR-V validity test.

## Results on the RX 7600

The macOS 15.8.2 (24H232) x86_64 build and validator self-test passed at `399b776`. SPIRV-Tools v2026.4 accepted all four modules under Vulkan 1.2. Both wrappers used prepared LLVM text and disabled the SPIR-V caches. The 32-slot build at `f02f2d6` needed a local no-op `rn_log` definition to link. The old tool's output was validated separately with the same executable.

| QuartzCore specialization | 32-slot | 64-slot |
| --- | ---: | ---: |
| `fixed_vert_lpf_gen`, `fc_generic=1` | 9,932 bytes, 5 bindings | 9,456 bytes, 3 bindings |
| `fixed_frag_lpf_cpf`, seven constants | 20,576 bytes, 3 bindings | 586,052 bytes, 6 bindings |
| Fragment translation, wall time (one run each) | 1.57 s | 3.89 s |

The 64-slot fragment timing includes external validation. The 32-slot timing covers translation and output only. The validator accepted the vertex module despite the missing texture and chroma matrix bindings.

The QuartzCore slice-0 inventory validated 152 of 161 functions. Six kernels failed external validation because they read a storage image without the required `StorageImageReadWithoutFormat` capability. Three kernels failed translation because threadgroup buffers are unsupported. The separate Vulkan self-test exercised the installed RADV ICD on the RX 7600 and reported zero wrong values out of 256. These shader A/B results were collected offline. A live display A/B remains pending.

The [test log](rx7600-macos-validation.log) contains the environment, module hashes, exit codes and validator output.

## Reproduce the shader A/B

On macOS 15.8.2 x86_64, use the exact 64-slot translator SHA-256 `58f28ad3c0695f2ed89b2a237f2affd13893173fd14edea2bf4a2b4c22bc4b96`, prepared LLVM text and a runnable `spirv-val`.

```sh
make build/Release/air_translate_test build/Release/air_batch test-air-spirv-validator
qc=/System/Library/Frameworks/QuartzCore.framework/Resources/default.metallib
vk_dir=/Users/Shared/rednavi-air/vk-upstream64
export RN_AIR_CACHE_ONLY=1
export RN_AIR_LL_DIR=/Users/Shared/rednavi-air-cache/ll64
export RN_AIR_NO_CACHE=1
export METAL2VULKAN_SPIRV_VAL="$vk_dir/spirv-val"
shasum -a 256 "$vk_dir/librn_air2spirv.dylib"
"$METAL2VULKAN_SPIRV_VAL" --version

build/Release/air_translate_test "$qc" fixed_vert_lpf_gen "$vk_dir" /tmp/fixed_vert_64_validated.spv vertex fc_generic:01
/usr/bin/time -lp build/Release/air_translate_test "$qc" fixed_frag_lpf_cpf "$vk_dir" /tmp/fixed_frag_64_validated.spv fragment \
  fc_generic:00 fc_dest_count:00 fc_dest_index:00 fc_attachment_count:01 \
  fc_framebuffer_fetch:01 fc_memoryless_index0:00 fc_memoryless_index1:00
```

Capture stdout, stderr, exit codes, file hashes, SPIR-V bytes, binding counts, and `spirv-val` diagnostics. Re-run the old **32-slot** baseline with its matching old wrapper and translator on the same input and `spirv-val` setting; the new wrapper's UUID guard deliberately refuses the old dylib. Do not report a successful A/B comparison until **both** outputs validate. For a full cache-only inventory, execute `air_batch` with `AIR_SLICE=0`, `RN_AIR_LL_DIR` and the same translator directory.

## Limitations

`spirv-val` validates structural/semantic SPIR-V rules for Vulkan 1.2; it cannot establish that the Metal shader's behavior is correct or that the Vulkan pipeline can be created. This branch does **not** fix missed `RN_AIR_COLOR_INPUT` framebuffer-fetch draws, shader specialization errors, IOSurface copies, or the live WindowServer performance bottleneck. Existing cache files written by previous builds may still be unvalidated; use a **fresh cache directory** for the full prewarm A/B before activating a display trial.
