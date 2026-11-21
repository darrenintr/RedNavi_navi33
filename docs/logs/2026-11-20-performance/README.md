# The performance of the desktop of the RX 7600

macOS 15.8.2, x86_64, RX 7600 (Navi 33), the Metal plug-in 0.0.22 and 0.0.23.

## What the desktop asks of the plug-in

The compositor asks for a command buffer and the plug-in answers it. The line
the plug-in writes every five seconds says how many of them there were and
what they cost:

    commit: 380 command buffers in 5 s, 8.80 ms each on average, 20.61 ms at worst;
    textures alive 567 (177 MB), made so far 21989;
    seed audit: 1810 comparisons, 140 with the seed moved, 0 with the content changed and the seed still

The number of surfaces the compositor asks for grows with what is on the
screen. On a desktop with a few windows it was about 4.8 comparisons per
command buffer; with the Dock and its icons, and with a Launchpad and a folder
open, it was about 14. The comparison of every one of those surfaces against
its host copy was the largest cost of the plug-in.

## The comparison is the cost, and the seed says when it is needed

Every import of a surface compared the whole surface against the host copy of
it, row by row, to find the rows that changed. The seed of a surface says
whether its content moved: a writer advances it when it writes. The audit of
the seed counts the case where the content moved and the seed did not, and
that case is rare.

The fast path that skips the comparison of a surface whose seed did not move is
on now. One comparison in sixteen is done anyway, so that the audit keeps
running: a writer that changes the pixels without moving the seed is caught,
and the surface it happened on is compared again from then on. The audit run of
the seed is RN_MTL_SURFACE_SEED=0.

The 1080p offscreen benchmark, 360 frames, ABBA order:

| Run | Mode | FPS | mean | p50 | p95 | max |
| --- | --- | ---: | ---: | ---: | ---: | ---: |
| A1 | the comparison of every surface | 148.27 | 6.74 ms | 6.21 ms | 9.47 ms | 21.46 ms |
| B1 | the fast path | 175.18 | 5.71 ms | 5.59 ms | 6.59 ms | 7.93 ms |
| A2 | the comparison of every surface | 152.83 | 6.54 ms | 6.47 ms | 7.40 ms | 8.22 ms |
| B2 | the fast path | 160.67 | 6.22 ms | 6.12 ms | 7.05 ms | 12.27 ms |

The stages of the traced run, 360 frames of 1080p:

| Stage | the comparison of every surface | the fast path |
| --- | ---: | ---: |
| compare | 372 times, 1889 us each, 3085 MB | 24 times, 1849 us each, 199 MB |
| import | 661 us | 122 us |
| writeback | 2373 us | 2332 us |
| fence_wait | 2132 us | 2186 us |
| record | 1909 us | 1794 us |
| export | 726 us | 753 us |

The readback of the timestamp of the GPU (1854 us) is a measurement that only
the trace asks for, and it is not part of the cost of a frame of the desktop.

## The seed of a surface is written by the plug-in itself

The writeback of a surface ends with IOSurfaceUnlock(surf, 0, &surfSeed): it
puts the seed of the last import into the surface. That is the seed the
accelerator reads when it presents the surface (the flip of the direct scanout
needs the seed of the surface and the seed of the lease to be the same), and
it is also the seed the next import compares against.

So the seed of a surface does not move while the plug-in owns the writing of
it, and the comparison of the surface finds nothing: the host copy and the
surface hold the same pixels. The comparison was work for nothing, and the
seed fast path is what removes it.

The consequence is the other way round: a writer that changes the pixels of a
surface without advancing its seed is not seen by the import, and the fast
path would leave a stale frame on the screen. The audit counts that case, the
sample keeps it counted, and the surface it happens on is compared again.

The surfaces the plug-in writes itself are the ones that break the rule, and
the log says so by name:

    seed audit: the content of surface 177 (1920x1080) moved without the seed: this surface is compared again

A surface the plug-in wrote is not compared at all on its next import: the
writeback takes the host copy of the image out of the mirror, and the import
copies the whole surface in. That is the cold mirror path, and it is the price
of a surface that moves without a seed.

## The watchdog of the GPU desktop and the hard reset of 2026-11-20

At 20:56:59 the watchdog of the GPU desktop rolled the desktop back to the
software path, because the window server had been restarted three times in ten
minutes. The rollback was a reboot of the machine, and the shutdown of a
machine whose display is driven by the card stalls: the report is
shutdown_stall_2026-11-20-205706, and the machine was hard reset at 20:57:44.
The three restarts were the ones the local tooling had asked for.

The watchdog does not reboot the machine any more. It arms the software path
(the off gate and the direct scanout gate are taken away) and leaves the
running desktop alone; the machine comes back on the software desktop at the
next deliberate reboot. The restarts that the tooling asked for are taken out
of the count.

## The desktop of the card presents 33 frames a second

The desktop on the card of this morning (21 November 2026, the machine had been
rebooted at 07:50) does not present sixty frames a second. The counter of the
confirmed flips of the display says thirty-three a second, and the window
server is at eighty percent of a core while it does that.

    300 command buffers in 5 s, 7.29 ms each on average, 13.26 ms at worst
    150 confirmed DCN flips in 5.017 s, 29.90 flips/s

The display itself is at sixty hertz: the DCN is programmed with a frame period
of 16,667,100 ns, the timing of the pipe agrees with it, and the framebuffer
tells the system that the mode is 60 Hz (fb-refresh is 60). The compositor asks
for a presentation thirty-three times a second and gets one every time: the
accelerator's counter of the presentations it has done and the counter of the
flips of the display are the same number.

Opening the Launchpad makes it worse and not better. The animation of the
Launchpad was asked for at 07:57:27 and the rate of the flips fell to twenty
a second while it was on the screen:

    07:57:25 flips/s=33
    07:57:26 flips/s=32
    07:57:28 flips/s=28     <- the Launchpad opens
    07:57:29 flips/s=20
    07:57:30 flips/s=33

The same happened the evening before, when the desktop was taken off the card
and put back (the trial of 21 November, 07:50). The frame rate of the desktop
is not a property of the card but of the time a frame takes: a frame that is
longer than the period of the display (16.67 ms) is presented on the next
period, and a frame that takes twice that is presented thirty times a second.
The plug-in's own part of a frame is 7.3 ms; where the rest of the thirty
milliseconds goes is what the trace of the pipeline answers.

Two places are known to be able to hold the compositor up:

- the flip of the display waits in the kernel. presentNavi33 writes the
  address of the new frame and then polls, up to fifty milliseconds, for the
  hardware to take it, and that wait is in the call of the presentation, in
  the thread of the compositor.
- the import of a surface and the writeback of it are two stages of the frame
  that the offscreen benchmark measured at 2.3 to 2.8 ms each.

## Not measured yet

The numbers above are the offscreen path. The desktop of the card with the new
plug-in, the animations of the Dock and of a Launchpad folder, and the frame
rate of the desktop as a whole are measured by the trial of
scripts/rn_perf_trial.sh.
