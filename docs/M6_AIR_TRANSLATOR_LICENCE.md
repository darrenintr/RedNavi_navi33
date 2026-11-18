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
`/Library/Application Support/RedNavi/vk`). The plug-in looks up three names in it: `rn_air_translate_stage`, `rn_air_translate_stage_fc` and `rn_air_free`.
Metal 0.0.16 also checks for `rn_air_cache_only_supported` in WindowServer.
The paired `rn-air2spirv` build reads prepared AIR text with `RN_AIR_CACHE_ONLY=1`.
WindowServer reads the prewarmed SPIR-V cache, retains new modules in memory
and leaves shared cache writes to the prewarm tool.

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
- **The tree of the upstream author.** The author's tree is the one the decision names. It is private, and the build that came from it is behind. The way forward is a build
  of the current tree with the two changes above (and the support of `ColorInput`, which our tree has and that build does not), or the author's tree with our patches
  applied.

## Not verified

- That the author's tree has the support of `ColorInput` and the cached-text path: the build that came from it does not, so what the tree holds now is not known.
- That the plug-in can replace the library at run time: the plug-in takes the library from the directory next to itself, and a user who puts another build there has to
  put it in that directory (in the bundle, or in `/Library/Application Support/RedNavi/vk`). That is replaceable, but it has not been tried.
- How much of Metal the translator covers: the count of 161 functions of the compositor's own library is a measure of the library, not of the translator.
