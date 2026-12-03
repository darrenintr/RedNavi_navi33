# RX 7600 graphics queue hang on 2026-11-19

This incident record describes the driver and bench configuration on 2026-11-19.
The recorder was subsequently implemented in `RedNaviMTL/rn_hang.c` and has a
host test at `make test-metal-hang`.

## Failure timeline

The desktop of the card ran from 19:52:37 in the window server 911. The plug-in logged
its work every five seconds. At 19:58:06.513 it wrote:

    command buffer failed: render submission failed (7)
    commit: 195 command buffers in 5 s, 54.08 ms each on average, 9046.61 ms at worst

One command buffer took **9046 ms**. That number is the bounded wait of the plug-in: an
eight second fence wait (`submit_timeout_ns`) and a one second recovery wait
(`recovery_timeout_ns`) in `resolve_fence_wait` (`RedNaviMTL/rn_vk.c`). When the second
wait also fails, `resolve_fence_wait` sets `vk->deviceFailed` and answers
`RN_VK_UNCONFIRMED`, which is the 7 of the message. The command buffer that took nine
seconds was one the GPU never finished.

From that moment every command buffer of the window server failed at once:

    19:58:06.513 command buffer failed: RADV is not available
    19:58:06.530 command buffer failed: RADV is not available
    19:58:06.553 command buffer failed: RADV is not available

`commitBodyWithFrame:` checks `rn_vk_device_failed(vk)` before it does anything else
(`RedNaviMTL/compute.m`), so every frame from then on failed in 0.01 ms and the picture
on the screen stayed where it was. The compositor never got another frame.

The window server died at 19:59:24 and the machine rebooted. The launch daemon
`com.rednavi.gpu-desktop-boot` started the window server again at 20:00:21 with the card
driving the display, and that one died eleven seconds later, at 20:00:32. The watchdog
counted three window server changes inside ten minutes, wrote `/Users/Shared/rednavi-off`,
put the switches of CoreDisplay back to false and asked for a reboot, which happened at
20:00:38.

## Causes ruled out during the investigation

* **Cross-client interleaving.** The empty frame of the concurrent run
  (`docs/M6_ACCEL_HANDOFF.md`, the section "The empty frame of the concurrent run") was
  caused by a job of another client coming between the preamble and the command stream of
  a frame. That was fixed in `957280b` by carrying the whole chain of the job in one
  submission, which raised `RN_UAPI_VERSION` to 15. The plug-in in
  `/Library/GPUBundles/RedNaviMTLDriver.bundle` carries the bridge rebuilt on 2026-11-19
  19:14 (it has the `ib_begin` / `ib_end` tracing), and the handshake of the bridge
  refuses a different version, so the kext and the bridge on the card both speak 15. The
  fix is on the card.
* **Bindless descriptors.** The translator's bindless-all mode puts the textures
  of a shader in a heap in descriptor set 2, which the plug-in does not bind; the shader
  then reads its descriptor at address zero, the first hub reports a read of page zero by
  the data cache of the shader (`0x10153c`), and no reset brings the queue back
  (`RedNaviMTL/rn_air.c`). That mode is closed: `RN_AIR_NO_BINDLESS_ALL` is set in the
  environment of the translator before its entry points are published, and the mode is in
  the key of the cache, so the modules of the other mode are not used.

## Trigger

The trigger was unknown. The desktop was idle at 19:57:57 with only the wallpaper
and menu bar visible.

## Evidence lost during reboot

The state of the card is published in the IORegistry of the probe: `navi33-mmhub-vm`
carries `gfx_fault_status` and `gfx_fault_addr_lo/hi`, `navi33-gfx-queue` carries
`fault_status` and `fault_lo/hi`, `navi33-queue-stall` carries `stalls`, `lost`,
`mes_resets` and `refused_resets`, and `navi33-vm` carries `map_rollbacks`. **All of that
died with the reboot at 20:00:38.** A snapshot taken after the crash cannot be attributed
to the frame that hung. The recorder has to take the snapshot at the moment of the
timeout, before the process dies.
