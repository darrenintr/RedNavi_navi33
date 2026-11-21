# The AIR to SPIR-V translator: what is shipped, where it comes from, and what the licence asks

The plug-in receives Metal kernels as AIR (LLVM bitcode with Apple's metadata, in a `.metallib` container, read by `RedNaviMTL/metallib.c`) and RADV wants SPIR-V.
Something has to translate. `RedNaviMTL/rn_air.h` is the seam: the translator is a separate shared library, `librn_air2spirv.dylib`, found next to RADV and loaded with `dlopen`,
with a four-line C interface. **Nothing of a translator is in this repository.** This page says what is shipped, where that code comes from, what the licence of it is, and what
that licence asks of us.

**The decision (2026-11-05, project owner; confirmed 2026-11-17): the translator is a component of its own, under the LGPL, loaded at run time, and it is not part of this
repository.** The translator that is used is the one built from `Helemen7/rn-air2spirv` (private), which has the history of NullMoth's `translator/` directory and builds
`librn_air2spirv.dylib` with the C interface of `RedNaviMTL/rn_air.h`.

## What is shipped

- `librn_air2spirv.dylib`: x86_64, ad-hoc signed in the bundle, 13387328 bytes. The install name is `@rpath/librn_air2spirv.dylib` (it was the absolute path of the
  machine that built it until 2026-11-17; a distributed binary should not name the path of a build machine).
- `llvm-dis` and `spirv-val`, the two tools the translator runs.
- The texts of the licence: `LGPL-3.0-or-later.txt` and `GPL-3.0.txt`, in `RedNaviMTL/licenses/` and in the bundle under `Contents/Resources/licenses/`.

The library is loaded by path from the directory the plug-in finds next to itself (`RedNaviMTL/rn_vk.c`: the bundle's own `Contents/Resources/vk`, or
`/Library/Application Support/RedNavi/vk`). The plug-in looks up four names in it: `rn_air_translate_stage`, `rn_air_translate_stage_fc`, `rn_air_translate_stage_tg` and `rn_air_free`.
Metal 0.0.16 also checks for `rn_air_cache_only_supported` in WindowServer.
The paired `rn-air2spirv` build reads prepared AIR text with `RN_AIR_CACHE_ONLY=1`.
WindowServer reads the prewarmed SPIR-V cache, retains new modules in memory
and leaves shared cache writes to the prewarm tool.

## The 64-slot upstream build

The upstream x86_64 library with source SHA-256
`ba36da596ab127676490b170f8fcfdaae905f0b2426f0d7850e8ec21f655fd33`
(Mach-O UUID `E068F0CE-3E5E-3693-A659-0797BC1A64EF`) is the one paired with
the plug-in now. It fixes `writable` reporting for samplers and sampled textures,
folds omitted function constants as not defined (0) so the generic vertex shader
workaround is no longer needed, and adds `ThreadgroupBuffer` support (binding
kind 7, no descriptor, plus `rn_air_translate_stage_tg` for dynamic lengths from
`setThreadgroupMemoryLength:atIndex:`). The earlier builds of 2026-11-21
(`579cb1778c2ea85fa94953e7d9d126da699e732ef69e74c26cdf069653f386a3`) and
2026-11-19 (`58f28ad3c0695f2ed89b2a237f2affd13893173fd14edea2bf4a2b4c22bc4b96`)
are kept as `.bak` files in `/Users/Shared/rednavi-air/vk-upstream64` and are
refused by the UUID check. The ad-hoc signature of the library is
reproducible for the same bytes and the same file name (its identifier is the
name of the file and the UUID of the library), so the SHA-256 of a signed copy
(`RN_AIR_ADHOC_HASH` in the Makefile) names the copy that ships in the bundle.
Its 64-slot result has the same exported names as the 32-slot result, so the
plug-in checks the Mach-O UUID before calling any translation entry point.
The previous build's measurement is in
[docs/logs/2026-11-21-air-upstream-579cb177](logs/2026-11-21-air-upstream-579cb177/README.md).
The library remains external. The Makefile looks for it and the translator
tools under `/Users/Shared/rednavi-air/vk-upstream64` or in `RN_AIR_DIR`.

Run `make air-text-cache` to prewarm the x86_64 CoreDisplay, SkyLight,
QuartzCore, MPSImage and MPSCore libraries before starting WindowServer.
The two MPS libraries cover compute pipelines requested after login.
The target uses `air_ll_cache FILE.metallib DIR`, which prepares
`/Users/Shared/rednavi-air-cache/ll64/<entry>.ll` and writes a `texts64`
marker for each library. Each entry links to the text keyed by its bitcode hash.
The prewarm tool rejects names shared by different bitcode and the plug-in
checks the link against the bitcode it receives. The older cache and its
readiness markers can still be used with the 32-slot plug-in.

## Where the code comes from

The library is built from two parts, and both are LGPL-3.0-or-later:

- the shell, `rn-air2spirv` (`Helemen7/rn-air2spirv`, our copy with the C interface crate): `Cargo.toml` says `license = "LGPL-3.0-or-later"`, and it says where the
  translator comes from: `metal2vulkan = { path = "../nm-driver/translator/translator" }`. Nothing of the translator is copied into it;
- the translator itself, `metal2vulkan`: from metal2vulkan by Anees Iqbal (<https://github.com/steelbrain/metal2vulkan>), through NullMoth's `translator/` directory.
  NullMoth's `NOTICE` says: "translator/ Based on metal2vulkan, Copyright (C) Anees Iqbal ... Licensed under the GNU Lesser General Public License v3.0 or later
  (translator/LICENSE, translator/COPYING). Modifications by NullMoth Systems are released under the same licence."

**PolyForm Noncommercial does not reach the translator.** The root `LICENSE` of NullMoth's repository is PolyForm Noncommercial, but that directory is a fork of a
GPL-3 project and its `NOTICE` re-licences `translator/` under the LGPL. We use that directory and nothing else of that repository: no kext, no plug-in, no code of
theirs in ours.

**Our own changes to the translator are two commits**, both in the `translator/` directory and both needed by this project:

- `c9443ad` "Read the predicate of a function constant from the static initializer": the role of an argument that a function constant gates is decided by the predicate the
  argument carries, and a predicate is often computed in the prologue of the shader rather than left in a global by a static initializer. Without this the translator
  keeps the argument, and a shader of the compositor reads the colour attachment it writes, which the pass has to read as an input attachment of itself (checkpoint
  0.0.119).
- `fdd6f4a` "Let the translator work without its tools": the switch `METAL2VULKAN_NO_VALIDATE` turns the validator off. A process that may not run any tool at all (the
  sandbox of the window server allows process-exec only for loginwindow and LockScreen) can have no verdict, and refusing every module there would refuse every shader of
  the compositor.

## The build of the upstream author, and why ours is the one that ships

On 2026-11-17 the upstream author sent a build of his own tree (`librn_air2spirv.dylib`, 10485312 bytes, built from `/private/tmp/rnair/src/translator/src`, by
`helemen7`). It was compared with ours, on the library of the compositor itself (`QuartzCore.framework/Resources/default.metallib`, 161 functions: 41 vertex, 102
fragment, 18 kernel), through the plug-in's own interface (`tools/air_batch.c`).

| | ours | the build of the author |
|---|---|---|
| the first 60 functions of that library | 22 vertex, 37 fragment, 1 kernel: all of them | 22 vertex, 33 fragment, 1 kernel: 4 refuse with "resource kind ColorInput (index #) is not supported yet" |
| the situation of the window server (llvm-dis and spirv-val may not be run, the texts are in the cache, the validator is off) | 3 of 3 translated | 0 of 3: "cannot run llvm-dis" |
| the names exported | `rn_air_translate_stage`, `rn_air_translate_stage_fc`, `rn_air_free` | those and `rn_air_translate` (the plug-in does not use that one) |
| the switch `METAL2VULKAN_NO_VALIDATE` | there | not there |

**Ours ships.** The author's build is behind on the two things the compositor needs: the cached text that spares it llvm-dis, and the validator it may not have a
verdict on. With that build the window server would get no module at all, and so no device, and the desktop would not be composed by the GPU. The author's build is kept
at `/Users/Shared/rednavi-air/vk-upstream/` for the record.

## The build of the upstream author of 2026-11-19

On 2026-11-19 the author sent a new build of his tree (`librn_air2spirv.dylib`, 13118448 bytes, sha256 `b06af4ff2e1824b9ce35f57b4c2b42c2b08ded9545fdf5a1d7c5b5a511d08656`, built from a scratchpad of his machine). It was measured the same way as the build of 2026-11-17: the first 60 functions of the library of the compositor (`QuartzCore.framework/Resources/default.metallib`, the x86_64 slice), through the plug-in's own interface (`tools/air_batch.c`), with the cache off.

| | ours (the prepared one, `vk-paired`) | the build of the author of 2026-11-17 | the build of the author of 2026-11-19 |
|---|---|---|---|
| the first 60 functions of that library | 22 vertex, 37 fragment, 1 kernel: all of them | 22 vertex, 33 fragment, 1 kernel: 4 refuse with "resource kind ColorInput (index #) is not supported yet" | 22 vertex, 34 fragment, 1 kernel: 3 refuse with "too many resources" |
| the colour inputs | reported as binding kind 6, an input attachment of the fragment stage in set 3 at binding 192 + n | not supported | reported as binding kind 6, an input attachment of the fragment stage in set 3 at binding 192 + n |
| `rn_air_cache_only_supported` | there | not there | not there |
| the switch `METAL2VULKAN_NO_VALIDATE` | there | not there | not there |
| the switch `RN_AIR_CACHE_ONLY` and the prepared text in `RN_AIR_LL_DIR` | there | not there | not there |
| the install name | `@rpath/librn_air2spirv.dylib` | `@rpath/librn_air2spirv.dylib` | the absolute path of the machine that built it |

**The colour inputs are what we needed.** On `edr_scale_lpf` (a fragment function of the library) the build of 2026-11-19 reports the `[[color(0)]]` argument as binding kind 6 with `metal_index` 0 and the descriptor binding 192, and the module reads the descriptor 192 of the set 3: the same as ours, and the same as the plug-in expects. The refusal "resource kind ColorInput (index #) is not supported yet" is gone.

**Three shaders still do not come through, and the reason is ours as well.** The three fragment functions of the compositor that read their own colour attachment (`fixed_frag_lph_cph`, `fixed_frag_lph_cpf`, `fixed_frag_lpf_cpf`) use 33 resources, and the array of the interface holds 32 (`RN_AIR_MAX_BINDINGS` in `RedNaviMTL/rn_air.h`, and the same number in the crate that fills it). Our build drops the 33rd resource without a word: the module still reads the descriptor 48 of the set 1, and the check of the plug-in (`rn_descriptors_ok` in `RedNaviMTL/compute.m`) refuses the pipeline with "reads the descriptor 48 of the set 1, which this plug-in does not bind". The build of the author of 2026-11-19 refuses the same three functions at the translation, with "too many resources". Both fail; ours fails later and quietly. The array of the interface has since grown to 64 on both sides, and the three functions come through with their 33 resources; see the section on the 64-slot build.

**The path the compositor takes does not reach that limit.** The compositor builds its shaders with function constants, and with the values of its own log (`fc_generic` 0, `fc_dest_count` 0, `fc_dest_index` 0, `fc_attachment_count` 1, `fc_framebuffer_fetch` 1, `fc_memoryless_index0` and `fc_memoryless_index1` 0) the predicate of the three destinations is false, the translator leaves the arguments out, and the module has 3 resources (ours) or 6 (the build of 2026-11-19) and no colour input at all. What the limit stops is the translation of those functions *without* constants: the count of `tools/air_batch`, the warming of the cache (`tools/air_prewarm` without constants), and any client that asks for the function without constants.

## What the translator has to do to be used by the plug-in

The plug-in loads the library by path and knows nothing of it but the interface of `RedNaviMTL/rn_air.h`. These are the conditions a build has to meet. The build of 2026-11-21 (`579cb177`) meets all of them; the build of 2026-11-19 met only the first.

1. **A colour input is an input attachment of the fragment stage in set 3, at binding 192 + n**, reported as binding kind 6 (`RN_AIR_COLOR_INPUT`) with `metal_index` n. *Met by the build of 2026-11-19, and by the build of 2026-11-21.*
2. **The library exports `rn_air_cache_only_supported`, and accepts `RN_AIR_CACHE_ONLY=1`** with the prepared text in `RN_AIR_LL_DIR`. The window server may run no tool at all (its sandbox allows process-exec only for loginwindow and LockScreen), so it can only read texts that another process prepared. Without the export the plug-in refuses the library outright (`RedNaviMTL/rn_air.c`). *Met by the build of 2026-11-21.*
3. **The library honours `METAL2VULKAN_NO_VALIDATE=1`.** The window server may not run `spirv-val`, and a module that has no verdict is a module the plug-in cannot accept; the Vulkan driver that runs the module checks it anyway. *Met by the build of 2026-11-21.*
4. **The install name is `@rpath/librn_air2spirv.dylib`**, not the absolute path of the machine that built it. *Met by the build of 2026-11-21.*
5. **Every resource a function uses is reported.** The array of the interface held 32 and the compositor's three fragment functions need 33; both sides hold 64 now (`RN_AIR_MAX_BINDINGS` in `RedNaviMTL/rn_air.h` and in the crate that fills it). The structure carries no version, so a mismatch between the two is a silent one: the plug-in checks the Mach-O UUID of the library before it calls it. *Met by the build of 2026-11-21.*
6. **Nothing is dropped quietly.** A function with more resources than the array holds must be refused with a reason that says so, not translated into a module that reads a descriptor nobody binds. *Met by the build of 2026-11-21, which refuses instead of dropping.*

## What LGPL-3.0 asks of a BSD-3 project (my reading, not legal advice)

- Our code stays ours under BSD-3 as long as the LGPL code is a **separate work that the user can replace**: a dynamically loaded library, which is how `rn_air.h` is
  built. The library is loaded by path, so a build of it that the user puts in place of ours is the one that is used.
- We may not copy LGPL code into BSD files, and a BSD file derived from it is no longer BSD. The plug-in side was written from the interface above and never from the
  translator's internals; the four functions and the structures of `rn_air.h` are the whole of what crosses.
- Distributing the translator (a binary, in a package or release) means: the licence text and notices, the source or a written offer for it, changes to the translator under
  LGPL, and (LGPL-3.0 section 4) the user must be able to replace the library with a modified one.
- Simplest shape: a **separate repository** for the translator (its own licence file), a release that carries the built `.dylib` with the source offer, and this repository
  only knowing the interface.

What we do about it:

- the texts travel with the binary (`Contents/Resources/licenses/`);
- the library is a separate work, loaded by path, replaceable by the user;
- the library is not tivoized: the two changes we made are published with the source we offer.

## Open

- **The source offer.** The library is built from the LGPL tree of NullMoth and from our two changes. What we publish has to be enough to rebuild it: the tree of the
  translator (LGPL-3.0-or-later), the shell (LGPL-3.0-or-later) and the two patches. The patches live in a clone of NullMoth's repository, whose root licence is
  PolyForm Noncommercial; they are our code and they should live in our own repository as patch files, applied to the tree at build time, so that what we publish is
  ours under a licence we choose.
- **The tree of the upstream author.** The author's tree is the one the decision names. It is private. The build of 2026-11-19 has the support of `ColorInput`
  and agrees with our interface on it, but it has neither the cached-text path nor the validator switch, so the window server could not use it. The way forward is
  the author's tree with our two patches applied and the conditions of the list above that it does not meet yet, or our own build of the current tree with the
  changes of the author. Either way both sides of the interface have to be the same build.
- **The number of resources.** The array of the interface holds 32 (`RN_AIR_MAX_BINDINGS`) and the compositor's three fragment functions need 33. Our build
  drops the 33rd and the module then reads a descriptor the plug-in does not bind, which the plug-in refuses; the build of the author refuses the translation
  instead. Both sides have to grow, together: 64 is proposed. Nothing has been changed in the code for this yet.
- **Two small things of ours.** `RedNaviMTL/rn_air.c` compares the name of the function against `fixed_frag_lpf_cph`, which is not a function of the
  compositor's library (the three are `fixed_frag_lph_cph`, `fixed_frag_lph_cpf` and `fixed_frag_lpf_cpf`), so the log of the specialisation never fires.
  `tools/air_translate_test.c` does not define `rn_log`, so its target does not link.

## Not verified

- That the author's tree has the cached-text path: the build of 2026-11-19 does not, so what the tree holds now is not known. The support of `ColorInput`
  is in that build and was measured, on one function of the library.
- That the three fragment functions of the compositor are refused by the plug-in as they stand: the refusal was reproduced by running the check of the plug-in
  over the modules, not by running the plug-in.
- That the counts of the tables hold for the whole library: they are the first 60 functions of the x86_64 slice, without constants.
- That the plug-in can replace the library at run time: the plug-in takes the library from the directory next to itself, and a user who puts another build there has to
  put it in that directory (in the bundle, or in `/Library/Application Support/RedNavi/vk`). That is replaceable, but it has not been tried.
- How much of Metal the translator covers: the count of 161 functions of the compositor's own library is a measure of the library, not of the translator.
