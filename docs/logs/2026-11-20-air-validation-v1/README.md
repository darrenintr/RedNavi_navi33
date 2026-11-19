# External SPIR-V validation gate (2026-11-20)

This branch addresses the upstream review of the 64-binding AIR wrapper. The in-process translator may run with `METAL2VULKAN_NO_VALIDATE=1` (especially with `RN_AIR_CACHE_ONLY=1`); a translator return code of zero therefore **does not count as successful translation** in the offline tools. Each successful result is independently checked by `spirv-val --target-env vulkan1.2`.

- `air_batch` reports **validated** functions separately from SPIR-V validation failures.
- `air_translate_test` only writes an output `.spv` after independent validation.
- `air_prewarm` uses a private cache staging directory: unvalidated entries cannot be published to the selected shared cache by this tool. It only promotes entries and writes the advisory translations marker if every requested function passes.
- `tools_ok()` checks both `llvm-dis --version` and `spirv-val --version` and respects explicit `METAL2VULKAN_*` paths. The separate `tools/air_spirv_validate.c` helper launches the validator as a child of the normal test/prewarm process, never as a child of WindowServer.
- `make test-air-spirv-validator` tests validator invocation, error capture and missing-tool failures with a mock; this is **not** a real SPIR-V validity test.

## Hardware A/B still required

The 19 November `fixed_frag_lpf_cpf` result (586,052 bytes, 6 bindings versus the old 20,576-byte/3-binding output) was **unvalidated**. No new macOS hardware run is claimed by this branch. Run the following on the original macOS 15.8.2 x86_64 system using the exact 64-slot translator SHA-256 `58f28ad3c0695f2ed89b2a237f2affd13893173fd14edea2bf4a2b4c22bc4b96`, the prepared LLVM text and a runnable `spirv-val`:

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
