# The icons and the pointer on the RX 7600

**RX 7600, macOS 15.8.2 (24H232).** The dynamic corruption of the desktop icons and of the mouse pointer was traced to the ordering of blended draws on this card. The fix existed in the repository, but the bundle that was installed and running did not contain it.

## What was reported

The physical reports describe extra fragments that do not belong to the element they are drawn on: blue rectangular fragments on a Finder Dock icon, and a green traffic-light button that turns from a circle into overlapping fragments and then into a block while it animates. The photographs of the pointer show the arrow with a second, displaced slice of the same arrow next to it.

The pointer was measured on the card itself. The scanout slot that the display engine was confirmed to be reading was sampled in a 48x48 patch around the pointer. The pointer stood still for the whole run, and two different pictures came out of the same slot: the clean arrow, with 114 white, 29 grey and 25 dark grey pixels over the background, and a second variant with 37 pure black pixels and 126 white pixels, changing 221 pixels inside a 16x19 region. The extra pixels are not a second pointer at another place: they are a slice of the arrow that is drawn again, in the wrong colour, where the pointer is not.

The capture read the scanout slot of the driver through the user client, so it is the picture the card scans out, not the picture the window server composes.

## What was wrong with the installation

The fix for the ordering of blended draws, `c616eba`, was committed on another branch and was never part of the bundle that ran. The bundle in `/Library/GPUBundles` was built from a tree that held the colour fix only, so the pass had no framebuffer-local dependency between a blended draw and the writes before it.

## The change set that was taken over

- `903c293`: a clear through the attachment view. A clear-only pass, or a pass that used the transfer clear fallback, called `vkCmdClearColorImage` on the backing image, which converts in the backing format; an sRGB attachment view over UNORM stored linear values into bytes the view reads as sRGB. The single-color graphics fast path applied the red and blue compensation meant for a backing-image clear and reversed red and blue for a BGRA view of RGBA storage. The fix clears a view that reinterprets its backing format with a Vulkan attachment clear and passes logical RGBA to the existing fast path.
- `89fe991`: the ordering of blended draws. A framebuffer-local subpass self-dependency is declared for the colour pipeline of this PCI device, and a dependency that orders the writes before a blended draw against the blend read is issued before that draw.

## The comparison on the card

The offscreen fixture of `tools/ca_dynamic_scene.m` animates four CoreAnimation layers into a persistent BGRA IOSurface and compares every frame against an independent Core Graphics bitmap. Both bundles were run in the same process layout, with the same RADV ICD (`a996126d`) and the same AIR translation cache.

| Bundle | Frames | Wrong pixels | First failure |
| --- | ---: | ---: | ---: |
| Before the ordering fix (`f0a5c9f1`) | 5 of 1200 failed | 4,920 | frame 66 |
| Before the ordering fix, earlier run | 11 of 1200 failed | 14,963 | frame 25 |
| After both fixes (`01a24c19`) | 0 of 1200 failed | 0 | none |
| After both fixes, earlier run | 0 of 1200 failed | 0 | none |

The failure is intermittent in the baseline and never absent from it over 1200 frames. The merged bundle was clean in two independent runs of 1200 frames.

The other suites passed with the merged tree: the Vulkan self-test reported 0 of 256 values wrong, the attachment suite passed (4x MSAA resolve, depth and stencil tests, indirect draws, two passes over one backing image, depth bias, and opaque and blended draws with a clear, a batched load and a separate load), the Metal sRGB clear and the 420v and 420f plane fixtures matched the CPU reference, and the host tests of the compatibility layer passed.


## The icons after the ordering fix

The pointer is fixed; the icons are not. The Dock, the green traffic-light button and Launchpad still show extra fragments. What has been ruled out on the card, with the draw trace of the window server and with the code of the plug-in:

- **The vertex data of the earlier draws of a pass.** The client encodes its draws into one arena and reuses the space; the plug-in copies the arena into its own memory when the command buffer is committed, so a draw would get the data of another draw if the arena were overwritten in between. It is not: the arena is 256 kB, and in the 484 passes of the trace the offsets of the vertex data never wrapped around inside a pass.
- **The cache of the translations.** The key of the cache holds the constants of the function, and it is computed with the constants after the fix for the omitted ones of the QuartzCore generic vertex shader, so a translation made before that fix cannot be mistaken for one made after it.
- **The pixel formats.** The alpha mask of the traffic-light button is `A8Unorm` and the icon itself is `BGRA8Unorm`; both are mapped to their own format.

The Dock icons are drawn through `downsample_blur_vert_lpf` and `narrow_blur_*_frag_lpf` into a 64x64 surface, and then through `fixed_vert_lpf_gen`. The fix for the omitted constants of the QuartzCore vertex shader covers one payload of one entry point; the blur shaders are a different family and have not been checked yet.

### What the trace of the compositor ruled out, one by one

- **The vertex data of the earlier draws of a pass.** The client encodes its draws into one arena of 256 kB and reuses the space; the plug-in copies the arena into its own memory when the command buffer is committed, so a draw would get the data of another draw if the arena were overwritten in between. It is not: in the 484 passes of the trace the offsets of the vertex data never wrapped around inside a pass.
- **The cache of the translations.** The key of the cache holds the constants of the function, and it is computed with the constants after the fix for the omitted ones, so a translation made before that fix cannot be mistaken for one made after it.
- **The pixel formats.** The alpha mask of the traffic-light button is `A8Unorm` and the icon itself is `BGRA8Unorm`; both are mapped to their own format.
- **The constants of the blur shaders.** The Dock's icons are drawn through `downsample_blur_vert_lpf` and `narrow_blur_*_frag_lpf`, and the plug-in now records the constants of every specialization before it looks in the cache of the translations. Those entry points have no function constants at all, so the defect that the fix for the omitted constants of the QuartzCore generic vertex shader addresses cannot be at work in them.
- **The dependencies between the passes.** Every pass of a batch is preceded by a barrier that makes the writes of the earlier passes visible to its shaders, and the blend of a draw on this card has its own dependency (the change `89fe991`). The order of the passes is the order the compositor asked for.

### What is left

The blur of the Dock's icons is a pass that writes a 64x64 image and a pass that reads it. The direction and the step of the blur are not constants: they are in the vertex data of that draw, and the vertex data of the blur draws has been taken out of the trace (the first bytes of the vertex buffer of every draw are in `/Users/Shared/dock-trace.log`, the pass of the blur is the one with the target 1938x42).

The next step is to read the vertex data of that draw as the layout of its pipeline says and to see whether the direction and the step are the ones the blur needs.

## The state on the card on 2026-11-21

The bundle that was running on this day was 0.0.24. The defect is still on the screen, and it can be read out of the card itself.

The three scanout slots were sampled with `build/rn_scanout_dump`. The first slot is the front buffer and is empty; the second and the third hold the live picture. The defect is in both of them, in the same place and with the same pixels, so it is part of the rendered picture and not a torn frame.

- In the search field of the window in front, the button next to the magnifying glass is a grey circle with a solid black square in it. The circle is drawn, the picture inside it is not.
- In the right hand section of the Dock, a blue quad carries a black bar and a small picture under it.

A solid black square is what a BGRA8 texture that was never written looks like: every texel is zero, and zero in a BGRA8 texture is opaque black. The picture that should be there is missing, not moved.

What the comparison against a correct picture cannot be done with: the still capture (`screencapture`) returns an old frame that holds the wallpaper only, without the Dock, and it does not change; ScreenCaptureKit refuses a command line tool (`用户已拒绝应用程序、窗口和显示器截取的TCC`). The only reference is what the user sees.

### What this ruled out

- **Uninitialised memory in the layer's backing store.** Every path that a texture can take wipes its host copy and marks the image for an upload: the heap path in `init_image_contents`, the surface path when the staging copy is realised, the plain path in the same place. The part of a 64x64 texture that the compositor does not draw is therefore transparent black and not the source of a picture.
- **The cache of the translations.** The key of the cache holds the index, the name, the size and the data of every constant that the caller gave, and the translator bakes the constants into the module: the cached modules hold no `OpSpecConstant` at all. Two requests with different constants cannot share a module. The requests that the compositor makes for `fixed_vert_lpf_spc` are three, and the cache holds four different modules for that entry point, so the requests do not collapse into one module either.
- **The constants of the blur shaders.** They have no function constants.

### What is left

The elements that show the defect are small: the masks of the buttons are 25x25, 27x27 and 36x36 `A8Unorm`, the noise texture is 32x32, the backing store of a Dock icon is 64x64. The picture inside the circle is missing, which points at a texture that was never written rather than at a shader that draws the wrong thing.

The next step is to read the content of those small textures on the live desktop: to have the plug-in dump every texture of 25x25, 27x27, 32x32, 36x36 and 64x64 that a draw samples, and to compare the dump with what the compositor drew into it. That needs a window server that runs the instrumented bundle.

## What is not verified yet

The comparison above is offscreen. The physical display has to show the pointer and the icons without the extra fragments before the change is a result. That needs the new bundle in `/Library/GPUBundles` and a window server that runs it.

## Deploying and rolling back

`scripts/rn_install_plugin.sh` replaces the executable of the installed bundle and seals it again. The old executable is kept in `/Library/GPUBundles/RedNaviMTLDriver.bundle` by the backup of the display trials in `/Library/RedNavi/Backups`.

```sh
sudo sh scripts/rn_plan_restart.sh          # the watchdog must not count the restart as a failure
sudo sh /Users/Shared/rn_install_plugin.sh /Users/Shared/rnstage/RedNaviMTLDriver.bin
sudo killall -9 WindowServer
```

The pointer is measured again with the capture of `build/cursor-capture-20261120.HLDbhv`, which samples the slot the display engine is reading and writes one PNG per distinct picture of the pointer.
