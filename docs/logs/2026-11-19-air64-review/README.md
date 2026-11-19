# AIR translator 64-slot review

RedNaviMTL 0.0.21 ran on the RX 7600 under macOS 15.8.2 (24H232, x86_64). The unsigned upstream dylib is SHA-256 `58f28ad3c0695f2ed89b2a237f2affd13893173fd14edea2bf4a2b4c22bc4b96`. The previous paired translator is SHA-256 `b871502df63b64d1388bb6942563e2fb79a44c3c65705c062721a704500e4005`.

## Two differences in an offline A/B

- `fixed_frag_lpf_cpf` with the same seven function constants grew from 20,576 to 586,052 SPIR-V bytes, about 28.5×. In one cache-only run the old translator took 1.28 s of user CPU and the upstream build took 3.34 s. Reflection changed from three bindings to six.
- For `fixed_vert_lpf_gen` with only `fc_generic=1`, reflection changed from five buffers to three. Buffer indices 3 and 4 disappeared. The AIR metadata identifies index 3 as `texture_matrix`, gated by `fc_has_texture_matrix`. This resembles the earlier QuartzCore generic-path issue with a partially undefined function-constant expression. The A/B establishes the missing binding, while its connection to the live colour problem still needs a matching capture of that draw.

The inputs are the local x86_64 slice of `/System/Library/Frameworks/QuartzCore.framework/Resources/default.metallib`. The old run used its 32-slot ABI and hash-named LLVM text. The new run used its 64-slot ABI and entry-named LLVM text. Both disabled the SPIR-V caches and used prepared LLVM IR. The arguments below reproduce the specializations through the RedNavi wrapper. Use the driver header matching each dylib.

```sh
export RN_AIR_CACHE_ONLY=1 RN_AIR_NO_CACHE=1
export RN_AIR_LL_DIR=/path/to/prepared/text
qc=/System/Library/Frameworks/QuartzCore.framework/Resources/default.metallib
air_translate_test "$qc" fixed_vert_lpf_gen "$vk_dir" /tmp/vertex.spv vertex fc_generic:01
/usr/bin/time -lp air_translate_test "$qc" fixed_frag_lpf_cpf "$vk_dir" /tmp/fragment.spv fragment \
    fc_generic:00 fc_dest_count:00 fc_dest_index:00 fc_attachment_count:01 \
    fc_framebuffer_fetch:01 fc_memoryless_index0:00 fc_memoryless_index1:00
```

New-build cache preparation is `make air-text-cache`. The two source entry points are [the AIR wrapper](../../../RedNaviMTL/rn_air.c) and [render pipeline construction](../../../RedNaviMTL/compute.m).

## WindowServer symptoms

The process loaded the upstream translator in prepared-text mode and the hardware confirmed 949 flips by the final sample. A four-second sample captured a WindowServer worker spending 375 samples inside `rn_air_translate_stage_fc`, including native inlining and switch lowering. Across the live trace, the longest command-buffer age was 2.62 s. After the initial 45 s, recurring render-fence waits and IOSurface comparisons remained substantial. See [profile summary](profile-summary.txt), [WindowServer log excerpt](windowserver.txt) and [offline A/B](offline-ab.txt).

A macOS screenshot taken during the session recorded a mostly dark olive desktop with readable white menu text. The offscreen CARenderer fixture produced a byte-identical PNG against the previous captured baseline for that scene. That narrows the difference to the live desktop path or a variant the offscreen fixture does not exercise. The exact draw responsible for the desktop colour remains unconfirmed.

The earlier automatic rollback crash was a separate CoreDisplay startup assertion. The rollback disabled the Metal device while the accelerator remained registered, then hot-restarted WindowServer.
