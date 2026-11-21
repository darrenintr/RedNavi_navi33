# The upstream AIR translator of 2026-11-21

The upstream author sent a new build of his tree. It is the same ABI as the build of 2026-11-19: a 64-slot result, the prepared text of an entry in `RN_AIR_LL_DIR` under the name of the entry, and the switch `METAL2VULKAN_NO_VALIDATE`. Only the bytes are new.

- SHA-256 `579cb1778c2ea85fa94953e7d9d126da699e732ef69e74c26cdf069653f386a3`
- Mach-O UUID `AFD7456F-466C-3BBE-B405-9388CF873B26`
- 13123528 bytes

Both values were read off the file the author sent and agree with the ones he wrote. The library is installed in the prepared directory `/Users/Shared/rednavi-air/vk-upstream64`; the build of 2026-11-19 is kept next to it as `librn_air2spirv.dylib.58f28ad3.bak`.

## What the repository had to change

- `RedNaviMTL/rn_air.c`: the UUID in `translator_matches_abi`. The plug-in refuses a library whose UUID is not the one it was built for, before any call.
- `Makefile`: `RN_AIR_PREPARED_HASH` is the SHA-256 of the library in the prepared directory. `RN_AIR_ADHOC_HASH` named one ad-hoc signed copy of the old library; it names one signed copy of the new one now. The ad-hoc signature is reproducible for the same bytes and the same file name (its identifier is the name of the file and the UUID of the library), so that value is the copy that ships in the bundle; it changes when the file is renamed. The prepared hash is the gate that matters.

## The inventory of the compositor's own library

`tools/air_batch` over the x86_64 slice of `QuartzCore.framework/Resources/default.metallib` (161 functions: 41 vertex, 102 fragment, 18 kernel), with the prepared text of the cache and the external validator (`spirv-val --target-env vulkan1.2`, run by `tools/air_spirv_validate.c`, not by the translator).

| | 2026-11-19 build | 2026-11-21 build |
| --- | ---: | ---: |
| vertex, validated | 41 | 41 |
| fragment, validated | 102 | 102 |
| kernel, validated | 9 | 15 |
| failed the external validator | 6 | 0 |
| failed the translation | 3 | 3 |

The six kernels that failed the validator read a storage image without the `StorageImageReadWithoutFormat` capability; the build of 2026-11-21 does not fail them any more. The three that fail the translation are `compute_apl`, `compute_apl_fast` and `sum_apl_and_compute_dimming_factor`: `resource kind ThreadgroupBuffer (index 0) is not supported yet`. That is the limit of the translator, and it is the only one left in this library.

The whole run took 14.3 s of wall time (the prepared text is read, no llvm-dis is run).

The other two libraries the compositor asks for, with the same library and the same validator:

| library | functions | validated | failed the validator | failed the translation |
| --- | ---: | ---: | ---: | ---: |
| `CoreDisplay.framework/Resources/default.metallib` | 4 (1 vertex, 3 fragment) | 4 | 0 | 0 |
| `SkyLightShaders.air64.metallib` | 37 (8 vertex, 24 fragment, 5 kernel) | 37 | 0 | 0 |

So the three threadgroup-buffer kernels are the only thing missing from the compositor's own libraries: 199 of the 202 functions of the three libraries come through.

The case of the 33 resources is closed. `fixed_frag_lpf_cpf` without any constant reports its 33 resources (the array of the interface holds 64), among them the three colour inputs at the bindings 192, 193 and 194 and the two null textures at the bindings 47 and 48; the module is 588540 bytes and passes the validator.

## Why `fixed_vert_lpf_gen` loses the buffers 3 and 4

This is the question the author left open, and the answer is in the AIR of the entry, in the prepared text `/Users/Shared/rednavi-air-cache/ll64/fixed_vert_lpf_gen.ll`.

The two arguments are in the metadata of the entry:

```
!35 = ... !"air.buffer", !"air.location_index", i32 3, ... !"air.arg_name", !"texture_matrix"
!36 = !{ptr addrspace(2) @__metal_implicit_fc_pred_7, !"bool", !"fc_has_texture_matrix"}
!37 = ... !"air.buffer", !"air.location_index", i32 4, ... !"air.arg_name", !"chroma_matrix"
!38 = !{ptr addrspace(2) @__metal_implicit_fc_pred_8, !"bool", !"fc_has_chroma_matrix"}
```

Both predicates are computed in the static initializer of the entry, out of the function constants:

```
%0 = load i8, ptr addrspace(2) @_Z10fc_generic.MTL_FC_INIT_0_b          ; fc_generic
%2 = load i8, ptr addrspace(2) @_Z16fc_vertex_layout.MTL_FC_INIT_3_h    ; fc_vertex_layout
%3 = load i8, ptr addrspace(2) @_Z18fc_texcoord_count0.MTL_FC_INIT_51_h
%4 = load i8, ptr addrspace(2) @_Z18fc_texcoord_count1.MTL_FC_INIT_52_h
%5 = icmp ne i8 %0, 0        ; fc_generic != 0
%6 = icmp eq i8 %2, 0        ; fc_vertex_layout == 0
%7 = or i8 %4, %3            ; fc_texcoord_count1 | fc_texcoord_count0
%8 = icmp ne i8 %7, 0
%9 = and i1 %6, %8
%10 = or i1 %5, %9           ; fc_has_texture_matrix
%12 = icmp ugt i8 %7, 1
%13 = and i1 %6, %12
%14 = or i1 %5, %13          ; fc_has_chroma_matrix
```

An `MTL_FC_INIT` slot of a constant the caller did not give holds `undef`. The translator can only fold the predicate when **every** function constant it reads is defined. The caller (the compositor) gives `fc_generic` and leaves `fc_vertex_layout`, `fc_texcoord_count0` and `fc_texcoord_count1` undefined in the common case, so the predicate is unknown and the argument guarded by it is left out of the module.

The table below is the translator alone, called through its C interface with no wrapper around it (the probe is `/tmp/air_raw_probe.c`; it links the metallib reader and the dylib and nothing of the plug-in). The two builds answer the same.

| constants given | SPIR-V, new build | SPIR-V, 2026-11-19 build | bindings |
| --- | ---: | ---: | ---: |
| `fc_generic=1` | 9456 | 9456 | 3 |
| `fc_generic=1`, `fc_vertex_layout=0` | 9400 | 9400 | 3 |
| `fc_generic=1`, `fc_texcoord_count0=0`, `fc_texcoord_count1=0` | 9336 | 9336 | 3 |
| `fc_generic=1`, `fc_vertex_layout=0`, `fc_texcoord_count0=0` | 9340 | 9340 | 3 |
| `fc_generic=1` and all three of them | 9644 | 9644 | 5 |

The third and fourth rows are the interesting ones. The `and` of a defined and an undefined operand is not folded to false either: the translator is conservative about every undefined constant it reads, not only about the ones that reach the `or`. The build of 2026-11-21 does not change any of this; its output for this entry is byte for byte the output of the build of 2026-11-19.

**What the translator could do.** The Metal semantics of the predicate are the ones of `air.normalize_function_constant_predicate`, which the shader itself calls on the result, and of `air.is_function_constant_defined`, which the shader calls on each constant. A constant that is not defined is a defined *false* for the purpose of the predicate, so `fc_generic != 0 || (fc_vertex_layout == 0 && (tc0 | tc1) != 0)` is true as soon as `fc_generic` is 1, whatever the other three are. Folding the `or` with that rule (or using the `is_function_constant_defined` calls the shader already makes) would keep the two arguments and make the workaround of the plug-in unnecessary.

**The direction of the fallback matters.** When a predicate cannot be folded at all, the conservative direction is to **keep** the argument and not to drop it: dropping changes what the shader computes and does it silently, while keeping costs at most one binding that nobody reads. The rule on our side is the same: an argument whose predicate is false is left out of the module, an argument whose predicate cannot be decided is kept. The change of 2026-11-16 (the commit `c9443ad` of the translator, "read the predicate of a function constant from the static initializer") is what made the destination predicates of the compositor foldable: with the values of the compositor the module of `fixed_frag_lpf_cpf` has no input attachment at all, where it had three before (set 3, the bindings 192 to 194, with three `OpImageFetch`). See checkpoint 0.0.121 of `docs/NAVI33_NATIVE_BOOT_LADDER.md`.

**What the plug-in does in the meantime.** `quartzcore_matrix_constants()` in `RedNaviMTL/rn_air.c` gives the omitted constants of this exact payload the value 0, so that the whole expression is defined and folds to true. It is a wrapper, not a fix: it knows one entry of one library.

## The capture of the draw

The upstream author asked for a capture of the draw. The offscreen fixture (256x256 CARenderer, `tools/ca_renderer_test.m`) exercises the generic vertex path, and it was run with the new translator, the pass dumps and the SPIR-V of every translated stage, and the specializations written down.

- The draw: `draw 2: fixed_vert_lpf_gen + fixed_frag_lpf_cpf, prim 3, 6 vertices (indexed), blend 0, viewport 1 (0 0 256 256) scissor 1 (136 140 100 90) cull 0`
- The constants the compositor gives it: `fc_base_color=01, fc_generic=01, fc_vertex_layout=00`. The two texcoord counts are not given.
- The module the plug-in built: `fixed_vert_lpf_gen.spv`, 9116 bytes, SPIR-V hash `2f66a609`, **five** descriptors in set 0 (bindings 0 to 4): the texture matrix and the chroma matrix are in it. `spirv-val --target-env vulkan1.2` accepts it.
- The specialized LLVM module it was built from is `fixed_vert_lpf_gen.specialized.ll`; the two `MTL_FC_INIT_52_h` and `MTL_FC_INIT_51_h` slots hold 0 there, put there by the wrapper.
- The eighteen passes of the frame are in `passes/`.

The frame is the one of the fixture, not of the live desktop.

## The samplers reported as writable

`fixed_frag_lpf_cpf` without any constant reports its 33 resources, and five of them are samplers:

```
Metal sampler(0) -> binding 160, writable
Metal sampler(1) -> binding 161, writable
Metal static sampler(2) -> binding 162, writable
Metal static sampler(3) -> binding 163, writable
Metal static sampler(4) -> binding 164, writable
```

With the seven constants of the compositor the same function has three of them (the bindings 160, 161 and 162), also reported as writable. The rule should be that the flag is set for buffers only: every other kind must be 0. The buffers themselves are reported correctly (the bindings 0, 2, 3, 4, 7 and 8 writable, the bindings 1 and 5 read-only), and so are the textures, the colour inputs and the null textures.

A sampler has no writable form: in Vulkan both `RN_VK_SAMPLER` and `RN_VK_STATIC_SAMPLER` are `VK_DESCRIPTOR_TYPE_SAMPLER`, and a constexpr sampler is a constant of the shader that the app never writes. The field means `0: the kernel only reads it` and has meaning for buffers only.

On this side it changes nothing: `RedNaviMTL/rn_vk.c` never reads the flag (it is copied into `rn_vk_binding` by `compute.m` and nothing reads it there), and a static sampler takes nothing from the app. The value the translator puts there is read by nobody on this side, but it is wrong information, and the field should keep the one meaning it has.

## What is verified here and what is not

Verified on the RX 7600 of this machine (macOS 15.8.2, x86_64): the hashes and the UUID of the library, the inventory of the 161 functions, the table of the translator alone, the module of the fragment function, the offscreen capture and the descriptor count of its vertex module.

Not verified: nothing was run on the live desktop, so no A/B of the live picture was made with this build; the capture is the offscreen fixture; the frame of the live desktop that the author is looking for is not in it.

Two things the author does not have to worry about, measured in the checkpoints 0.0.121 and 0.0.122 of `docs/NAVI33_NATIVE_BOOT_LADDER.md`: reporting a colour input does not make the window server die (the draw still faults with a module that reads no colour attachment at all, in the first hub, 0x101536), and the compositor is never given a nil pipeline (the plug-in hands the pipeline over even when it cannot build it). The skips and the refusals that this causes are ours, on our side of the interface, and not a reason to take any kind of resource out of the translator's report.
