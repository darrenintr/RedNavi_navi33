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
