# RX 7600 screen recording, 29 December 2026

## What changed

The standalone [recorder](../../../tools/rn_record.m) takes full-display SDR
NV12 frames from ScreenCaptureKit and submits them to the RADV VCN H.264
queue. Two outstanding frames bound the capture backlog. If they are both
busy, the recorder skips input before encoding so it keeps every encoded
reference picture. AVAssetWriter muxes the compressed samples with the
capture timestamps. A static desktop holds the last picture until stop.

This path does a host upload. It leaves Apple's toolbar and encoder selection
alone. It includes all visible windows on the main screen, with no audio and
an optional pointer. Use an appropriate capture filter in another tool when
windows must stay private.

## Built-in recording

The bench ran macOS 26.7.4 (25G429) at 1920×1080, 100 Hz, with the RX 7600,
Navi33P4 0.0.131 and Accel2 0.0.23. The WindowServer image UUID matched the
installed 0.0.71 RedNavi desktop bundle. Its VCN library exported decoder
registration. A separate VideoToolbox probe enumerated Apple software H.264
and HEVC encoders. The installed RADV driver exposed hardware encoding on
queue family 3.

The built-in test used `/usr/sbin/screencapture -x -v -V 8 -D 1` with a
private temporary movie. The system log linked replayd to VTEncoderXPCService.
This exercised the command-line entry point without opening the Shift–Command–5
toolbar. The temporary files were removed after reading track metadata and
sample times.

| Workload | Native updates/s before capture | Native updates/s during capture | Movie fps | Encoder service CPU |
| --- | ---: | ---: | ---: | ---: |
| 352×208 Core Animation window, 10 layers | 100.6 | 99.5 | 49.59 | 136% |
| 720×404 scrolling IOSurface and 36 animated layers | 96.0 | 98.1 | 49.46 | 213% |

The CPU column is the median of 13 samples in the middle six seconds of each
recording, with 100% representing one logical core. The desktop rates use
five-second intervals of `navi33-render-targets.native_latched`. The registry
publishes counters in batches, so short samples can exceed the refresh rate.
Neither run showed CPU flips or queue stalls during the measured interval.

In the scrolling test a temporary instrumented version of
[`rn_anim_pacing`](../../../tools/rn_anim_pacing.m) polled IOSurfaceIsInUse
about every millisecond. The 99th percentile from commit flush until an
observed surface became unused rose from 22.71 ms (501 releases) to 32.63 ms
(499 releases). The median rose from 20.54 to 21.65 ms. Two busy surfaces
reached the eight-slot reuse limit during the capture interval. The release
sample thus omits some waits. This measurement indicates a longer tail in
surface occupancy. It cannot measure physical input latency or identify a
single cause.

A following VCN run with `--cursor` wrote a valid 7.992 s, 1080p H.264 movie
with 373/373 frames and no input skips. The median recorder CPU was 3.1%
over 13 samples. This excludes WindowServer and replayd, as does the service
CPU column. The scene changed during the comparison. Native updates dropped
to 81.6/s and then to 56.0/s with recording off. Exclude this pair from any
claim of a measured latency improvement.

## Separate composition checks

With an existing StarDesk stream and the small animation, six-second
in-memory VCN runs gave the following results. The display counts came from
a five-second window inside each run.

| Pointer in capture | Native updates/s | VCN frames completed/submitted | Skipped before encoding |
| --- | ---: | ---: | ---: |
| Yes | 46.8 | 284/284 | 0 |
| No | 98.7 | 301/301 | 0 |
| No | 98.3 | 300/300 | 0 |

A final pointer-on run lost its display and was excluded. Source interruption
now drains the queued images and VCN packets before closing a partial movie.
The opt-in test covers this case with two queued synthetic frames.

Without StarDesk or encoding, a full-display BGRA stream gave 97.7 and
98.0 native updates/s. Excluding Dock in the same capture filter gave 51.3
and 51.4 updates/s. These controls show why the recorder defaults to a full
display without the pointer. The result depends on stream configuration and
does not explain every instance of delayed input during built-in recording.

## Recheck

Use the same moving scene for all samples, keep the display mode fixed and
avoid overlapping unrelated capture sessions or builds.

```sh
make build/Release/rn_record
build/Release/rn_record --seconds 10 --monitor
build/Release/rn_record --seconds 10 --benchmark
build/Release/rn_record --seconds 10 --benchmark --cursor
make test-vcn-record
```

Run `--monitor` once with recording off and again while the built-in recorder
is running. It opens no capture stream. The interval counts cover successful
display submissions between 16.7 and 50 ms. Superseded requests may be
included. Longer idle gaps are excluded by the driver. The benchmark reports
the encoded rate separately and never writes a movie. A 60 fps ceiling yielded
about 50 fps on this 100 Hz desktop during steady motion.

`make test-vcn-record` encodes and decodes generated 1-, 2- and 73-frame
movies. It checks image geometry, moving pixels, frame count, an irregular
timestamp gap, an idle tail, source loss and a second keyframe interval.

## Native VideoToolbox encoder

The goal is to keep the system recording UI and let macOS supply frames to
the GPU. At 13:05:45 HKT, during the built-in test, the kernel logged a
`replayd` sandbox denial for `file-map-executable` on the main executable in
`/Library/GPUBundles/RedNaviMTLDriver.bundle`. The corresponding CFBundle
load failed. Registering an encoder only from that Metal driver would depend
on a load that failed in the observed process. The Accel2 HEVC capability
keys cannot supply the missing H.264 encoder implementation.

The [native encoder](../../../RedNaviVideo/rn_vt_encoder.m) is a separate
VideoToolbox codec bundle. It exports the factory `RedNaviVCNEncoderCreate`
and, since 0.2.0, the process-local entry `RedNaviVTRegisterEncoders`.
It does not start a recording, replace VT calls or register on load.
It uses a private Intel macOS class interface
tested on 26.7.4, so verify compatibility again after OS updates. The bundle
opens its own packaged RADV library and uses VCN for low-latency H.264 Main
with no B pictures. Input is SDR 420v or BGRA when GPU colour conversion is
available. Every accepted input produces an AVCC sample synchronously. This
keeps source frame ownership and the client's timing inside VideoToolbox.

### Build and verify

```sh
make vt-encoder-signed
make test-vt-encoder
make test-vt-encoder-directory
make test-vt-encoder-system
```

The signed build uses the project CA, first signing the RADV library and
then the outer bundle, both with the three-certificate chain. Without a local
CA, `make vt-encoder` builds a test candidate with ad hoc signing. The default
ICD source is the installed RedNavi Metal bundle. Set `RN_RADV_DYLIB` to
choose a different build. The [build script](../../../tools/rn_build_vt_encoder.sh)
stages the result under `build/vt-native`. No target installs the bundle.

The [independent client](../../../tests/video/rn_vt_encoder_test.m) runs in a
new process for each mode. The last two targets currently fail when the
client exits 3 because RedNavi is absent from the encoder list.

| Test | Result on the RX 7600 |
| --- | --- |
| Direct registration in the test process | Passed with an explicit encoder ID, a required GPU registry ID and default H.264 selection. Repeated registration produced one entry. A nonexistent GPU was rejected. |
| 1080p encode and decode, 0.2.0 | Passed 36/36 synthetic frames across three NV12 sessions and one BGRA session. Checked pixels, dimensions, timestamps, duration, a forced keyframe and periodic keyframes. |
| Disabled provider in the direct test | The explicit request failed. Default selection fell back to Apple's H.264 encoder. |
| Directory registration | A successful directory call did not guarantee a search. A signed app read its embedded manifest but still listed no RedNavi encoder. |
| Fresh system client with no registration | Listed only Apple software H.264 before, during and after temporary installation. |
| Shift–Command–5 with the signed candidate installed | The active encoder service loaded AppleH264SW. No RedNavi first packet appeared. |

The ordinary test client read both `/System/Library/Video/Plug-Ins` and
`/Library/Video/Plug-Ins`. This establishes directory access only. Apple's
[professional encoder API](https://developer.apple.com/documentation/videotoolbox/vtregisterprofessionalvideoworkflowvideoencoders%28%29)
requires participation by the client. [MediaExtension](https://developer.apple.com/documentation/mediaextension)
documents format readers, decoders and RAW processors.

### Shift–Command–5 installation test

On macOS 26.7.4 (25G429), the signed candidate was temporarily installed at
`/Library/Video/Plug-Ins/RedNaviVCNEncoder.bundle`. Signature verification
and comparison against the staged bundle passed. A fresh client read the
installed `Contents/Info.plist` but listed only Apple's software AVC encoder.
The locally signed client gave the same result. This trial used 0.1.0.

The toolbar recording started at 13:46:45 HKT. The system log connected
`replayd` (75295) to `VTEncoderXPCService` (77551). All nine samples of that
service's loaded images during recording showed `AppleH264SW`. None showed
the RedNavi encoder. The encoder's first packet message was absent. A
separate sandbox denial in `replayd` named the Metal driver executable.
It does not establish why the codec was absent from the encoder list.
The MOV held 943 H.264 samples at 1920×1080 over 19.390 seconds. Only sample
timings and track metadata were inspected before deleting the test movie.

The same 512×288 scrolling IOSurface window with 28 animated layers ran
through all three intervals. Each interval covered about 19.4 seconds,
aligned to the recorder's start and stop times using the nearest driver
samples, taken roughly every 200 ms. Display updates per second are
`100 × Δnative_latched / Δvblanks` at 100 Hz. The final column counts
successful, non-reused display submission intervals over 16.7 ms and up to
50 ms divided by all counted intervals. Gaps over 50 ms are excluded.

| Interval | Native latches / vblanks | Updates/s | Slower submissions |
| --- | ---: | ---: | ---: |
| Immediately before | 1920 / 1953 | 98.3 | 27 / 1919 (1.4%) |
| Recording | 1593 / 1930 | 82.5 | 222 / 1594 (13.9%) |
| Immediately after | 1874 / 1955 | 95.9 | 47 / 1872 (2.5%) |

The encoder service used a median 143% CPU across 42 samples, where 100%
represents one logical core. No CPU flips or queue stalls were counted.
The user still felt a slight delay. Desktop activity varied and these
system-wide counts cannot quantify input latency, measure game FPS or
attribute all of the change to encoding.

After capture, the direct test registered the installed factory in its own
process. All 27 generated frames passed encode and decode checks. Three
first packet messages at 13:49:54 HKT identified the RX 7600 on RADV NAVI33
queue 3. The trial bundle was then removed and the original empty plug-in
directory verified. The next gate is enumeration by a fresh client without
explicit registration, followed by a first packet from the actual recording
service during a new toolbar capture.

### System encoder discovery

On build 25G429, a diagnostic client traced its own VideoToolbox calls.
CoreMedia added both standard plug-in directories with search option 1.
For an isolated scan of the staged encoder class using that option, the
registry read the manifest and returned zero implementations. The signature
requirement seen for the staged bundle matched the requirement observed
during ordinary enumeration of `AppleH264SW.bundle`.

The requirement accepts Apple-signed code or specific Apple-issued signing
identities with an Apple bundle identifier. Apple's
[code signing requirements](https://developer.apple.com/documentation/technotes/tn3127-inside-code-signing-requirements/)
describe how an explicit requirement differs from normal signature validation.
The checks below used the same requirement on both bundles.

| Bundle | Strict signature check | Registry requirement |
| --- | --- | --- |
| System AppleH264SW | Passed | Passed |
| Staged RedNaviVCNEncoder 0.2.0, project CA | Passed | Failed |

The result applies to the measured OS build and search mode. The revised
candidate stayed in `build/vt-native`. There was no second installation,
toolbar capture or latency measurement.

#### GPU selection

The new registration entry checks RADV's H.264 capability and locates the
unique RedNavi accelerator and probe on the same PCI device. It supplies the
live Metal registry ID to VideoToolbox. The previous direct test registered
the factory itself and omitted this field, so a request for that specific
GPU failed with `kVTCouldNotFindVideoEncoderErr` (−12908).

The signed 0.2.0 test at 14:21:34 HKT produced an RX 7600 first packet on
RADV NAVI33 queue 3 in all four sessions. The logged accelerator ID matched
the ID independently read via Metal. VideoToolbox reported hardware use
but returned a null `UsingGPURegistryID` for the dynamic provider. The
required-device round trip and negative control test selection directly.
In a fresh unregistered client, default session creation still chose Apple
software AVC. Requiring that same GPU returned −12908.

#### AppleGVA experiment

An isolated test app could enumerate the real RX 7600 Metal device. With a
synthetic `IOGVACodec` property visible only to that app, the Apple H.264
GVA encoder appeared in its list. A hardware-only request failed in the
unmodified encoder service with −12908 and returned `kVTInvalidSessionErr`
(−12903) to the app. No frames were submitted in this experiment. This
identifies a separate dependency on the encoder service. It does not
establish support for VCN through Apple's video driver interface. No
capabilities were added to the running IORegistry or kext.
