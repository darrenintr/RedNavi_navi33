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
be the permission of the calling process rather than a defect of the path.

The recording made by the user from the interface (Cmd+Shift+5) works, and the picture of it is the live desktop:
that path is the stream of the window server, and it does not go through the legacy capture device of the display.

The same command was run again on 2026-11-21 at 08:05, on a machine that was healthy (the plug-in 0.0.24, no log
spam, 30 flips a second):

```
screencapture: capture error 無法完成操作
type any character (or ctrl-c) to stop screen recording
```

So the failure of the command line is not a consequence of the slow desktop of the day before: the legacy capture
path of this display cannot deliver a video either, while the modern path of the interface does.

## The capture is a fixed picture, and it is none of the buffers of the driver

Measured on 2026-11-20 after the reboot of 20:57 and after the restart of the window server at 21:49:34
(pid 17957, Metal compositor, `rednavi-accel2-display-ready` Yes, `rednavi-dcn-direct-capable` Yes).

The still capture was taken on three window servers, one of them across a reboot of the machine:

| When | mean luma | histogram (16 buckets) |
| --- | --- | --- |
| 20:26, before the reboot | 104.1 | the same picture: wallpaper and menu bar, no window, no Dock |
| 21:27, after the reboot | 104.1 | 0,0,0,0,2,45,27,12,5,2,1,1,0,0,0,0 |
| 21:50, after the restart of the window server | 104.1 | 0,0,0,0,2,45,27,12,5,2,1,1,0,0,0,0 |

The two captures that can be compared pixel by pixel (21:27 and 21:50) are **the same picture**: mean distance 0.0
code values, 0.0 % of the pixels differ. A live picture cannot be the same across a reboot of the machine and a
restart of the window server. The capture returns a **stored picture**, drawn once when the display came up.

The picture holds the wallpaper and the menu bar of the frontmost application, and nothing else: no window, no
Dock, and no clock or status item on the right of the menu bar.

### The capture reads no buffer of the driver

`tools/rn_surface_tag.c` writes a pattern into one of the scanout slots of the card, through the same mapping
the user client hands out, so it is the memory the display engine reads:

```sh
clang -O1 -Wall -arch x86_64 -mmacosx-version-min=12 -framework IOKit tools/rn_surface_tag.c -o build/rn_surface_tag
./build/rn_surface_tag 0 0 300 256 256     # 256 by 256 of magenta and green at (0, 300) of surface 0
/usr/sbin/screencapture -x /tmp/rn-cap-tag.png
```

Surface 0 is the surface the display engine scans out (`createScanoutBo`, `liveSurface.off`) and the buffer the
accelerator copies the composed picture into when it does not use the direct scanout (`fb-scanout-phys`).

* The capture did not change at all: mean distance 0.0 against the capture of 21:50, the same picture as before.
* The pattern was still there when the slot was dumped again: nothing writes that buffer after the takeover. The
  slot holds black and the mouse pointer.

So the capture path reads neither the front buffer of the card nor the slot the display engine reads. It reads a
surface of the system that only the present path fills.

### What the log of the window server says

```
21:49:35.338 IOFBSetDisplayModeAndDepth: Mode has dimensions 1920x1080
21:49:36.014 [com.apple.CoreDisplay:default] [WARN] - Can't run fallback without surface
21:49:36.014 [com.apple.CoreDisplay:default] [WARN] - Can't run fallback without surface
21:49:37.222 Display: 0x5b81c5c0 woke on GPU: AMD
```

The mode is right now (the mode validation that stopped the presentment path in the handoff is past). The fallback
of the display pipe could not run, because it had no surface yet: the display surfaces are only created afterwards
(the plug-in makes the first texture over surface 1 at 21:49:36.875).

The window server composes into a pool of display-sized surfaces that rotates: 1, 2, 3, 4, 5, 7, 8, 12 (all
1920x1080, BGRA, 7680 bytes a row), with the menu bar strips (1920x24) and the windows (1232x1047) apart. The
capture is none of them: it is the picture of the first frame.

### The desktop was slow because of the logging of the plug-in, not because of the card

The window server of 21:15 wrote 1.5 MB a second into `/tmp/rednavi-metal-0.log`:

```
REWRITTEN: draw #71280's vertex data (buffer 0x60000329f6c0 offset 2016) changed before draw #92154 was encoded
```

The diagnostic that produced those lines is switched by `RN_LOG_REWRITE`, and it keeps a snapshot of the vertex
data of every draw to compare it with the later ones: the comparison is against the whole history, so it gets
slower as the history grows. The variable was cleared in the launchd domain, and the window server was restarted
at 21:49:34 (it was started at 21:15 with the variable set). The rate went from 1.5 MB a second to 1.4 KB a
second and the display engine has been making 28.8 flips a second since.

Note that `launchctl unsetenv` does not reach a process that is already running: the environment of a process is
fixed when it is started. The variable has to be cleared before the window server starts.

## The recording works, the still capture does not

The user recorded the screen from the interface on 2026-11-20 at 22:18 (Cmd+Shift+5, the whole screen, five seconds);
the file is on the desktop. A frame of it, taken with `tools/rn_video_frame.swift`, is the whole desktop: the window
of the agent, the Dock with its icons, the menu bar with the clock (11月20日 週五 下午10:18) and the status items on
the right.

| Path | Result |
| --- | --- |
| the recording (the stream of the window server, ScreenCaptureKit) | the live desktop: the window, the Dock, the clock |
| the still capture (`screencapture`) | the frozen picture: the wallpaper and the menu bar of the frontmost application, without the clock |

The two pictures differ by 38.4 code values on average, and 87.5 % of the pixels differ.

So the composed picture of the window server is reachable, and the window server draws it into the surface of the
display as it should. What is broken is the path of the still capture alone, and that is the path that goes through
the virtual framebuffer of CoreDisplay (`Setting offline display 0x00000000 main in CGXConstructVirtualFramebuffer`
in the log of the window server, the same path `docs/M6_DISPLAY_ACCEL.md` names). The virtual framebuffer is filled
by the display pipe of CoreDisplay, and that pipe does not run on this card: its fallback says it has no surface
("Can't run fallback without surface").

That is the narrow statement of the defect: **the still capture reads a surface that nothing updates, because the
present that would update it never happens.** The driver presents its own slot to the display engine instead of
letting the display pipe of CoreDisplay run, and the surface the still capture reads stays with the picture of the
first frame.

## The same after a restart of the machine and the new plug-in (2026-11-21, 07:55)

The machine rebooted at 07:51 and the window server came back as pid 906 with the plug-in 0.0.23. The measurements
of the three paths:

| Path | Result |
| --- | --- |
| the still capture | mean luma 104.1, histogram 0,0,0,0,2,45,27,12,5,2,1,1,0,0,0,0: the same picture as on 2026-11-20, byte for byte |
| the scanout slots 1 and 2 | the live desktop (the picture of 07:54, the light theme of the application, the Dock, the whole menu bar); the two slots differ by 0.9 code values |
| the scanout slot 0 (the front buffer of the card) | not the source of the capture (54.8 code values, 98.0 % of the pixels) |

Against the frame of the recording of the previous evening, the still capture is 38.4 code values and 87.5 % of the
pixels away. So the new plug-in changes nothing here, as expected: it is not the buffer of the plug-in that the
capture reads.

The display is healthy: 30.2 flips a second, the window server at 80 per cent of a core, and the log of the plug-in
is gone (the file of the window server no longer exists, the log of the login session is 52 KB).

## What the still capture reads, in one paragraph

The recording reads the picture that the window server composes, and it is correct. The still capture reads the
virtual framebuffer that CoreDisplay builds for the capture (the log of the window server says
CGXConstructVirtualFramebuffer, and docs/M6_DISPLAY_ACCEL.md names the same path). CoreDisplay fills that
virtual framebuffer with its display pipe, and the display pipe of this card does not run: the driver presents its
own slot to the display engine instead, and the fallback of the pipe says it has no surface ("Can't run fallback
without surface", the moment the display comes up). The virtual framebuffer therefore keeps the picture of the
first frame, which is why the capture is the same picture after a restart of the machine and after a restart of the
window server.

## The gate away: the capture does not read the front buffer (2026-11-21, 08:01)

The other session took the direct scanout gate away for a trial of its own (plug-in 0.0.24, the window server
restarted as pid 15032), and the desktop went to the copy path: the accelerator copies the composed picture into
the front buffer of the card with the CPU, 1245 frames of it (`rednavi-accel2-frames` 0x4dd), and the display
engine scans that buffer. The state was measured before the gate came back.

| Comparison | Result |
| --- | --- |
| the front buffer (slot 0) against the live scanout slot | mean distance 9.3 code values, 13.4 % of the pixels: the front buffer holds the live desktop, the copy path works |
| the front buffer against the still capture | mean distance 198.4 code values, 95.3 % of the pixels |
| the still capture of 08:01 against the one of 07:55 | **mean distance 0.0, 0.0 % of the pixels: the same picture** |

So the still capture does not read the front buffer of the card: the front buffer holds the live desktop, frame
after frame, and the capture is the same fixed picture it was before. Keeping the front buffer up to date does not
bring the capture back.

That leaves one road, and it is the one that needs a restart of the machine:

**The family presents** (`rednavi_accel2_submit=2` at the next boot): the transaction goes to the display machine
of the family, the display pipe of CoreDisplay runs, and the virtual framebuffer is filled again. The display may
stay black if the family does not present, and the way back is a second boot with the default.

## The experiment is ready to run

The configuration of OpenCore is on the stick at `/Volumes/HACKINTOSH/EFI/OC/config.plist`, and it can be written
without administrator privilege. `tools/rn_accel2_submit.sh` puts the argument in and takes it away again, and it
keeps a copy of the configuration beside it before every change:

```sh
sh tools/rn_accel2_submit.sh show      # print the arguments of the accelerator, change nothing
sh tools/rn_accel2_submit.sh 2         # write rednavi_accel2_submit=2
sh tools/rn_accel2_submit.sh default   # take the argument away again
```

The argument is not set today, so the family drives the transaction (`rednavi_accel2_submit=1`).

One warning about the restart of the machine: on 2026-11-20 at 20:57 a `shutdown -r now` on this machine with the
desktop of the card up did not finish, and the machine had to be restarted by hand
(`shutdown_stall_2026-11-20-205706_DarrendeMac-Pro.shutdownStall`, `Previous shutdown cause: 5`). The restart of
the experiment is therefore better done by hand from the menu, not by that command.
## What is not settled

- Which CoreDisplay object the capture reads exactly: the front buffer of the online display or the virtual
  framebuffer that CoreDisplay builds offline. The trace of `docs/M6_DISPLAY_ACCEL.md` mentions both, and the
  difference decides where the fix has to go. It is not a buffer of the driver: the tagging of the scanout slots
  changed nothing in the capture.
- Whether the present of IOPresentment is tried at all on this path and what it answers. The fallback of the
  display pipe says it could not run without a surface, and the mode is right now, so the next step is to let the
  family drive the present (`rednavi_accel2_submit`) and to see whether the capture follows.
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

The scanout slots come from `tools/rn_scanout_dump.c`, the pattern that says which buffer the capture
reads comes from `tools/rn_surface_tag.c`, and the frame of a recording comes from `tools/rn_video_frame.swift`, and the two states of the machine come from `tools/rn_capture_ab.sh`;
the program needs the permission to record the screen, and the ScreenCaptureKit part of the report needs it to be
given to the tool itself.
