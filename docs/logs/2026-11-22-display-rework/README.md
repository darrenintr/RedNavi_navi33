# The display-path rework on the card: what was measured

**RX 7600 (Navi 33), 22 November 2026, booted 17:07.** Kexts: `RedNaviNavi33P4 0.0.118`,
`RedNaviFB 0.0.5`, `RedNaviAccel2 0.0.13`; Metal bundle sha256 `75b154d5…`.
Boot args include `rednavi_dcn_async_flip=1`, `rednavi_navi33_live_scanout=1`,
`rednavi_navi33_fb=1`, `rednavi_fb_exp=24` (bits 3+4: power events and the
interrupt table of `rn_fb_interrupts.h`), `rednavi_dcn_lab=2`.

This is the first on-card measurement of commit `94c3b65` (non-blocking flips,
three scanout slots, hybrid fence wait, framebuffer interrupt table). The
baseline it is compared with is `docs/logs/2026-11-20-performance` (21 November,
before the rework, `RedNaviFB 0.0.4`).

## The vertical blank reaches the window server now

Before the rework the shared memory of the framebuffer kept `vblCount 0` and
`vblDelta 0`, and the display link ran at 30 Hz on a 60 Hz panel (half rate,
`tools/rn_display_rate.m` header). The cause was recorded in `kern_fb.cpp`:
the second VBL registration replaced the first, so `IOFramebuffer::handleVBL`
was never called.

Measured now (`build/Release/rn_display_rate 5`, `RN_MIN_DISPLAY_HZ=90
RN_REQUIRE_FB_VBL=1`, exit 0):

    AMDRedNaviFB: vblCount advanced 502 in 5.009 s (100.22 Hz), vblDelta 10.5549 ms,
                  vblDeltaReal 10.5549 ms
    CoreGraphics mode: 1920x1080, refresh 0.00 Hz (the mode list hides it)
    NSScreen: maximumFramesPerSecond 93
    display link: nominal period 10.0468 ms (99.53 Hz), 501 callbacks in 5.009 s (100.02 Hz)

The framebuffer node publishes the mechanism working (`ioreg -rn AMDRedNaviFB`):

    rednavi-vbl-enabled          = 1
    rednavi-vbl-registrations    = 2        <- both clients are served now
    rednavi-vbl-callbacks        = 237794
    rednavi-vbl-hardware-samples = 237793    <- 99.9996 % of ticks re-read the OTG position
    rednavi-vbl-deliveries       = 475588

The VBL is a timer of `RedNaviFB`, not a DCN interrupt. Each wake calls
`rednavi-dcn-vblank-phase` on the probe, which reads the live
`OTG0_STATUS_POSITION` register and returns the nanoseconds to the next blank
edge; `rn_dcn_scanout::nextVBlankDeadline` then picks between the nominal
schedule and the measured edge. The hardware sample count shows the phase lock
is effectively always acquired, so the 100 Hz the display link sees is the
panel's rate, not a free-running timer.

The live pipe timing agrees: `navi33-lab-retime` reports `refresh_hz=100`,
`frame_period_ns=9995418`, `timing_agrees=1`, `h_total=2080`, `v_total=1099`,
`pixel_clock_khz=228697`. (`navi33-dcn-state` still shows the 60 Hz values it
was published with at modeset; it is a snapshot, not a live read.)

## The flips are asynchronous and there are three slots

`navi33-scan-takeover` on the probe:

    async=1  latched=182187  requests=182215  takes=182210  own_count=3
    own1/2/3 = three 8,294,400-byte surfaces  8,294,400 apart in VRAM
    async_fallbacks=0  present_misses=10  superseded=18  lease_misses=0  reused_flips=0

`own_count=3` is the triple buffering; `async_fallbacks=0` across every
measurement window below means the synchronous path was never needed.
`RedNaviAccel2` shows `frames=8` scanout copies against ~187,800 DCN flips —
effectively 100 % of presentation goes through confirmed flips, none through
the CPU copy path.

## Frame rate under the same kind of load

`tools/rn_frame_rate.sh` counts `dcn-latched` — flips the hardware confirmed —
with `RN_REQUIRE_DCN_ASYNC=1` (which also requires 3 slots, async on, VBL
callbacks and hardware samples all nonzero; every run exited 0).

    idle desktop, settled:      0.79 - 2.5 flips/s   (event driven: no damage, no composite)
    Launchpad open:            73 - 88 flips/s       (four 3 s samples: 85.8, 88.7, 79.7, 76.9;
                                                     later 81.5, 79.4, 73.2)
    Launchpad close animation: 93.7 flips/s peak

The baseline on 21 November, same machine, before the rework, 60 Hz panel:

    desktop: ~33 flips/s, window server ~80 % of a core
    Launchpad animation: the rate FELL to ~20 flips/s

So under animation the card now presents roughly four times the frames, on a
panel that is also 1.67x faster (100 Hz vs 60 Hz). The window server idles at
~60-65 % of a core during the Launchpad animation (it was ~80 % at a third of
the frame rate); the non-blocking flip removed the poll inside the presentation
call that the baseline notes named as a suspect.

What is not measured: the per-stage cost of a frame. The pipeline trace
(`RN_PROFILE_TRACE_FILE` + `tools/rn_pipeline_report.py`) was not armed — it
needs `launchctl setenv` and a window server restart, which logs the user out.
The 7.29 ms average command buffer of the baseline has no counterpart yet.

## The scanout slots hold the same picture

`build/Release/rn_scanout_dump` was run twice. Surface 0 is the unused front
buffer (96 %+ near-black, as documented). The two live slots agree:

    first dump (17:41):  s1 vs s2 differed 58 % — the slots held frames from
                         different moments while the desktop was changing
    second dump (17:56):  s1 vs s2 differ 1.4 % sampled pixels (cursor and
                         small animation only); s0 vs live ~97 % (empty buffer)

A scan for solid black rectangles >= 14 px over both live slots found none
outside the bottom screen edge (window/Dock borders). The defect recorded in
`dd97f8c` — a black square inside a search-field button and a black bar in the
right section of the Dock — is a ~25-64 px element; whether it is gone needs
the elements to be on screen and a look at them. Automated pixel scans cannot
identify "a grey circle with a black square in it" without knowing where the
window is.

## Status of the rework

Verified on the RX 7600 this boot:

- the interrupt table delivers VBL to both registrations; `vblCount`/`vblDelta`
  live; the display link runs at the panel's 100 Hz instead of 30 Hz;
- non-blocking flips with three scanout slots are active (`async=1`,
  `own_count=3`, `async_fallbacks=0`, no CPU-copy fallback);
- confirmed flip rate under animation ~4x the pre-rework number.

Not yet shown:

- per-frame GPU cost (pipeline trace not armed);
- whether the `dd97f8c` scanout defect is visually gone (needs the elements on
  screen);
- behaviour at the 60 Hz mode — all numbers above are at 100 Hz, the panel's
  negotiated mode this boot. The baseline was 60 Hz, so part of the flip-rate
  gain is the faster period; the VBL fix and the async path are independent of
  it.
