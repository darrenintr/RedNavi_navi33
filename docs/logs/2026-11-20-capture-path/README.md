# Screen capture and screen recording on the RX 7600

**RX 7600, macOS 15.8.2 (24H232), x86_64.** The desktop runs on the GPU while this was measured: the accelerator
had answered 90123 transactions and made 90113 direct flips, the display engine was at 1920x1080 and 60 Hz with
`live_valid` 1, and the plug-in was composing on the GPU.

The question this answers: what does the capture path of macOS deliver on this machine, and is it the picture the
card scans out? It is not.

## What the three paths deliver, at one moment

| Path | What it is | Result |
| --- | --- | --- |
| `screencapture` (still) | the path of `CGDisplayCreateImage` | a picture: 1920x1080, mean luma 104.1, the wallpaper and the menu bar of the frontmost application, **no window and no Dock** |
| `screencapture -v` (recording) | AVCaptureSession over the CMIO screen device | **fails**: the graph does not start |
| ScreenCaptureKit stream | the path of the screen recording of QuickTime | not measurable here: the tool is refused by the permission of the system (TCC) |
| the scanout slots of the card | `RN_BO_SCANOUT`, the buffers the display engine reads | the whole desktop, with the window, the Dock and the menu bar |

The tool that measures this is `tools/rn_capture_probe.swift`:

```sh
swiftc -O tools/rn_capture_probe.swift -o build/rn_capture_probe
./build/rn_capture_probe --out /tmp/rn-cap-probe --scanout /tmp/rn-scan-1.bmp
```

## The capture does not show what the card scans out

| Comparison | Result |
| --- | --- |
| still capture against the live scanout slot | mean distance **130.0** code values, **93.4 %** of the pixels differ by more than 8 |
| two still captures, six seconds apart, while a video plays on the screen | **pixel identical** (mean distance 0.0) |
| still capture before and after the restart of the window server (20:42:44, plug-in 0.0.22) | mean distance 0.1, 0.2 % of the pixels (the clock of the menu bar) |

So the capture is a **frozen frame**, and it is not the buffer that the window server redraws: it survived the
restart of the window server with the same content.

## Where the picture goes, and where it does not

The window server composes on the GPU into the IOSurface of the display (the plug-in logs the display-sized
surfaces, 1920x1080, as "syncToSurface #N: surface K", and the layers of the windows as "iosurface texture #N",
1913x996). The plug-in then copies that picture into the reserved VRAM scanout slot of the driver, and the
accelerator takes the compositor's surface out of the transaction and asks the probe to flip the display engine
to the driver's own slot (`rednavi-dcn-present-surface`). The picture that reaches the screen is therefore a
private copy in VRAM.

The buffer that the capture path reads is the front buffer of the display surface, and on this path it is never
given the composed picture: the present that would put it there does not happen, because the driver presents its
own slot instead. What the capture returns is the base-layer frame (the wallpaper and the menu bar) that the
software compositor drew before the GPU path took over.

This is the gap the handoff names: "the framebuffer of the card (`RedNaviFB`) publishes no surface of its own, so
there is nothing for the capture path to read" (`docs/M6_ACCEL_HANDOFF.md`, the section "The capture of the screen
reads a frame that is not the one on the screen").

## The recording fails at the start of the graph

```
Fig assert: "status == 0" at (AVCaptureSession.m:1477) - CMIOGraphStart (err=2003329396)
AVErrorFourCharCode='what'
screencapture: recording failed. 無法完成操作
```

`replayd` saw the capture start and stop and no frame. It also logged that it could not copy the entitlement of
the calling process (`checkEntitlementForToken:272 error copying entitlment from SecTaskRef`), so this failure may
be the permission of the calling process rather than a defect of the path. **Not verified**: the recording made by
the user from the interface, which runs under another process with its own permission.

## What is not settled

- Which CoreDisplay object the capture reads exactly: the front buffer of the online display or the virtual
  framebuffer that CoreDisplay builds offline. The trace of `docs/M6_DISPLAY_ACCEL.md` mentions both, and the
  difference decides where the fix has to go.
- Whether the present of IOPresentment is tried at all on this path and what it answers.
- Whether the picture has to reach the front buffer by a present (`IOPresentment`) or by making the IOSurface of
  the display live in VRAM, so that the display engine reads it and the capture reads the same memory. The second
  is the fix the README lists as not done (the zero-copy sharing of the IOSurface) and it also removes the copy of
  the picture.

## The machine rebooted while this was measured

The watchdog of the GPU desktop counts the restarts of the window server: three inside 600 seconds mean that the path
of the card is not to be trusted and the way back to the software path is taken
(`/Users/Shared/rednavi-live/watchdog.log`):

```
20:54:13 the window server changed (was 34570, is none)
20:54:28 the window server changed (was 0, is 37324)
20:56:59 the window server changed (was 37324, is 38513)
20:56:59 the display session on the card did not stay up 3 times in 600 seconds: the software path comes back
```

The way back hung: the shutdown stalled at 20:57:06 (`shutdown_stall_2026-11-20-205706_DarrendeMac-Pro.shutdownStall`)
and the machine had to be restarted by hand at 20:57:44 (`Previous shutdown cause: 5`, no new kernel panic; the panic
files in `/Library/Logs/DiagnosticReports` are from the 16th to the 18th of November). The rollback of the watchdog is
therefore a defect of its own: with the display still on the card it leads to a machine that does not shut down.

The numbers above were measured before that and are written down here; the pictures were in `/tmp` and are gone with
the reboot. The tool is in the repository and reproduces them.

## Reproduce

```sh
swiftc -O tools/rn_capture_probe.swift -o build/rn_capture_probe
./build/rn_capture_probe --out /tmp/rn-cap-probe --scanout /tmp/rn-scan-1.bmp
./build/rn_capture_probe --out /tmp/rn-cap-cmp --compare /tmp/rn-cap-a.png /tmp/rn-cap-b.png
```

The scanout slots come from `tools/rn_scanout_dump.c`; the program needs the permission to record the screen, and
the ScreenCaptureKit part of the report needs it to be given to the tool itself.
