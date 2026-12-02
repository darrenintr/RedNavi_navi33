# RX 7600 v0.1 Preview

**Release decision, 2026-12-02: NO-GO.** The December 25 target is conditional on [release acceptance](https://github.com/darrenintr/RedNavi_navi33/issues/23). The instructions below describe the bench installation and recovery drill. Publish a daily-install package only after the exact build and configuration pass that drill and the remaining hardware gates.

## Tested configuration

| Component | Bench configuration |
| --- | --- |
| macOS | Sequoia 15.8.2, build `24H232`, x86_64 through OpenCore |
| Host | ASUS ROG STRIX Z490-G GAMING, Intel Core i7-10700K |
| GPU | Sapphire Radeon RX 7600, `1002:7480`, subsystem `1DA2:E452`, rev `CF`, 8 GB |
| Display | ASUS VA27EHF connected directly over HDMI, 1920 × 1080 at 60 Hz |
| Desktop | WindowServer direct scanout. Finder and Safari scrolling, Canvas 2D and animation checked. Safari WebGL lost its context during the pixel fixture. |

The running bench uses a development configuration with `rednavi_uc_anyone=1` and `rednavi_host_import=1`. Release qualification must include a boot with the first switch absent, both IOKit routes checked from administrator and standard-user accounts, and a desktop check using the resulting policy. Start with host import off and run the staged-copy and refusal checks. The display started at 100 Hz on the December 2 boot and was switched to 60 Hz for the current login session. Record the selected mode on each acceptance boot.

## Build and verify the installation set

Use a single source revision and record `git rev-parse HEAD`, the MacKernelSDK revision, `xcrun --show-sdk-version` and `clang --version`. Generate the Navi 33 firmware headers and `.firmware-inputs.json` with the pinned inputs in the [native boot ladder](NAVI33_NATIVE_BOOT_LADDER.md). Build the RADV ICD from the [canonical Mesa tree](M5_MESA_BUILD.md#which-tree-to-build-in-since-2026-11-23) with the revision and patch recorded in its manifest. Pair it with the [native AIR translator](M6_AIR_TRANSLATOR_LICENCE.md). Pin the FFmpeg inputs for any build that includes video.

```sh
out=build/preview
make OUT="$out" RN_FW_ASIC='Navi 33' NAVI33_RLC_AUTOLOAD_UNSAFE=1 navi33-p4
make OUT="$out" "$out/RedNaviFB.kext" "$out/RedNaviAccel2.kext"
make OUT="$out" RN_MTL_OFFSCREEN_TEST=0 "$out/RedNaviMTLDriver.bundle"
```

Set `RN_FW_DIR`, `RN_RADV_DYLIB`, `RN_AIR_DIR` and `RN_FFMPEG_DIR` to the prepared inputs when they live outside the Makefile defaults. Verify each kext with `codesign --verify --strict` and the Metal bundle with `codesign --verify --deep --strict`. Record executable SHA-256 digests and Mach-O UUIDs, the embedded `firmware-inputs.json`, the `air-manifest.txt` and `ffmpeg-manifest.txt` under the bundle's `Contents/Resources/vk`, and the output of `scripts/rn_test_display.sh metal-manifest`. Check that the native translator and RADV files are present. The bench artifacts are ad-hoc signed. Distribute the checksums and source inputs alongside any approved Preview package.

## Install on the bench

1. Boot an independent OpenCore rescue USB once with RedNavi injection disabled. Verify a usable console or SSH login. Back up the complete working test EFI and the installed three `/Library` components to separate storage. Record the volume name, partition, previous UUIDs and original launch policy. Keep the rescue EFI available during the drill.
2. Stage the signed FB and Accel2 bundles and install to `/Library/Extensions` using [the kext installer](../scripts/rn_install.sh) with `RN_STAGE` set to the directory containing the two `.kext` bundles. Leave its reboot option off. Rebuild the AuxKC with `sudo kmutil rebuild` and confirm both expected UUIDs in `kmutil inspect -V release --show-kext-uuids --no-header`. Handle any macOS extension approval before continuing.
3. Stage the complete signed production bundle with `sudo sh scripts/rn_stage_mtl_bundle.sh "$out/RedNaviMTLDriver.bundle"`. Check its installed digest against the staging set. Keep the backup path that the script prints.
4. On the **test EFI**, place the matched `RedNaviNavi33P4.kext` under `EFI/OC/Kexts` and enable its `Kernel -> Add` entry in the copied `config.plist`. Validate the plist using `plutil -lint` and `ocvalidate` from that OpenCore version. Verify the EFI copy by digest and record the exact effective boot arguments. Apply the configuration from the candidate's acceptance record. Keep `rednavi_surface_share_lab` absent and leave VCN advertisement bit 7 clear for the Preview profile until those paths pass their separate gates.
5. Reboot from the test EFI. Compare the loaded UUIDs from `kmutil showloaded --list-only` with the deployment record. Verify the desktop, direct HDMI mode, display ownership and basic client admission before running the workload. If the loaded UUIDs differ, resolve the installation before counting the boot.

## Uninstall and recover

1. Boot the independent rescue EFI when the candidate hangs or loses the display. Use its console or SSH to restore the last working test EFI and its configuration together. Check the restored OpenCore configuration and P4 UUID before selecting that EFI again.
2. For the uninstall drill, disable the candidate P4 entry in the test EFI and remove its RedNavi boot arguments. Restore original desktop preferences and stop any Preview-specific boot helper installed during the test. Move `/Library/GPUBundles/RedNaviMTLDriver.bundle`, `/Library/Extensions/RedNaviFB.kext` and `/Library/Extensions/RedNaviAccel2.kext` to the recorded backup area from the rescue boot. Rebuild the AuxKC and confirm the two kext UUIDs are absent. Restore the saved versions as a matched set when the installation replaced an earlier driver.
3. Reboot and check loaded kexts, display or SSH access, and expected fallback. Record the uninstall boot, the independent EFI rollback boot and any failures separately. Keep the backup until both checks pass. Kernel recovery is boot based. Unloading a live driver would require hardware shutdown and DMA retirement to be proved first.

## Acceptance and limits

- Capture six distinct `kern.bootsessionuuid` values across at least three cold power-on cycles and three warm restarts. Record the power action separately. For each boot save `sw_vers`, `sysctl -n kern.bootargs`, loaded kext UUIDs, the display mode and the WindowServer result. Include one actual installation, uninstallation and independent EFI rollback.
- Run the host, Metal host, software Vulkan and hardware offscreen catalogue lanes. Reconcile skips with the approved configuration. Run the live desktop fixture and check WindowServer, Dock, Finder, the selected browser and direct scanout. Include a WindowServer sandbox cold-cache start, framebuffer connection and power state transitions, and failure/fallback handoff.
- Run the mixed-client soak using independently generated software references for the four decode vectors documented in [RX 7600 decode vectors](../tests/video/README.md). Place `h264.mp4`, `hevc.mp4`, `av1.mp4`, `vp9.mp4` and their corresponding `<codec>.reference.yuv` files in one directory. For the video-enabled bench configuration, build `build/rn_decode_vector` and `build/Release/rn_smu_metrics` and run:

  ```sh
  /usr/bin/caffeinate -di python3 tools/rn_preview_soak.py \
      --build-dir "$out" --decoder build/rn_decode_vector \
      --smu-metrics build/Release/rn_smu_metrics --vectors "$vectors" \
      --out build/preview-soak --seconds 3600 --max-hotspot 90
  ```

  Keep the candidate at 1080p60 during this run. The soak records overlap, exact video output, WindowServer continuity, live SMU responses and VM/GART counters. Collect hardware fault, reset and cancellation evidence in separate runs with the recovery EFI present.
- The supported target is the single bench configuration in this document. Other boards, macOS builds, refresh rates and transports, hotplug, broad Metal conformance, Simulator acceleration, MPS graphs and Safari WebGL are outside the verified Preview scope. Standalone VCN vectors verify the Vulkan video path for the tested inputs. VideoToolbox capability publication and browser hardware decode need their own evidence before release claims.
- Shared-VRAM IOSurface transport is a lab path pending authorization and generation/retirement qualification. The kernel defaults it off and requires administrator access when explicitly enabled. Use the ordinary IOSurface fallback in the Preview. On Navi 33, if watchdog retirement cannot be confirmed, the corrected kernel reports a bounded timeout and keeps affected DMA storage out of reuse. Administrator MES diagnostics may remap a drained compute queue. In-flight reset and recovery remain hardware acceptance gates.

See [verification and artifact digests](architecture/VERIFICATION.md) and the [release decision checklist](https://github.com/darrenintr/RedNavi_navi33/issues/23).
