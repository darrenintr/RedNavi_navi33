# CPU scanout on Navi 33

On an RX 7600 at 1920×1080 and 100 Hz, the existing Accel2 log contained
103 pairs of BGRA surface and streaming copy samples. The median map time
was 98 µs (p95 147 µs). Copy and drain took 3,569 µs (p95 5,068 µs), about
36% of a 10 ms refresh period at the median. Each tightly packed frame
contains 8,294,400 bytes. These are sparse observations from the previous
driver, which logs the first six transactions and every 600th thereafter.
They cannot establish a frame rate or predict the cost of a partial update.

## Buffer ownership

Accel2 maps and copies outside the probe's mode lock. A generation change
can reject a stale flip while the CPU is still writing the slot. P4 now
keeps that slot unavailable to direct GPU leases and new mappings until
Accel2 flips or cancels it. An intervening mode, depth, power or owner
change invalidates the flip. A failed source or destination map releases
the reservation. Accel2 checks its geometry against the live layout on
acquire and suppresses publication after a rejected flip or restore.

The slot structure is unchanged. A separate optional layout argument
signals support for explicit cancellation. Older clients retain the old
replace-on-acquire behavior. An older probe leaves the exclusive flag
clear, so new Accel2 always copies the whole frame with that probe.

## Copy paths

* The x86_64 streaming converter handles two ARGB2101010 pixels per
  64-bit integer operation. It takes the high eight bits of each channel
  and expands each two-bit alpha by multiplying by 85. On Intel CPUs with
  BMI2, Accel2 selects `PEXT` once at startup to gather both 26-bit groups.
  Other processors use shifts and masks. This only affects `l10r` to BGRA.
* When the source rectangle differs from the output size, the streaming
  path samples two pixels per store and converts them inline if necessary.
  A 32.32 horizontal step rounded up gives the same nearest-neighbor index
  as `floor(x * sourceWidth / width)`. For widths up to 65,536 the rounding
  error stays below one divided by the output width at every column.
  Vertical-only scaling reuses the packed row loop. Wider outputs and
  layouts unsuitable for complete 64-byte stores use the scalar fallback.
  Unscaled BGRA frames continue through the existing packed copy loop.
  For exact 3:2 horizontal enlargement, four pixels ABCD map to AABCCD.
  Two packed loads and three integer stores replace six indexed loads.
  This also works for a padded 1280×720 source with a 7680-byte pitch.
  At exactly 3:2 on both axes the converted path streams one conversion
  of row A to both copies of A in AAB. BGRA uses one row at a time.
  When the source is exactly twice as wide as the destination, each
  16-byte group supplies the first and third pixels for one 64-bit store.
  The vertical ratio is independent. Source rows can be unaligned and
  padded. Scaling remains ineligible for a native in-place DCN target.
* `rednavi_accel2_delta=1` opts into partial writes. The default is off.
  It requires the RX 7600 streaming path, matching P4 and Accel2 support,
  exclusive CPU slots, identical packed formats and tightly packed 1:1
  geometry. Exporting a reserved scanout buffer disables reuse for the
  rest of the probe's lifetime because a mapping may outlive its handle.
* One host image and one slot mask byte per 64-byte line cost 8,424,000
  bytes at 1080p. The 1080p allocation also holds up to 256 offsets and
  exact 64-byte lines for each of three slots, for a total of 8,476,224
  bytes. The cap remains 16 MiB. Unsupported sizes or allocation failure
  use full copies. A line can be skipped when it matches the reference
  exactly and the destination slot's bit is set, or when its offset and
  all 64 bytes match that slot's retained line. The first recurring line
  enables the remaining history entries. Every visit replaces the list,
  including after bulk overwrites. Eight clean lines can be checked together.
  A change to both end words refreshes all eight. Edges and partly populated
  slots are handled line by line. Replacing a line resets its mask.
  No comparison reads the write-combined BAR.
  A generation or address change, conversion, scaling or rejected flip
  discards prior matches.
* Changes in at least 16 of 32 sampled words force a full copy and invalidate
  the reference. At 1080p each band uses a different horizontal position.
  The old spacing hit only four columns. Sampling can never authorize a
  skipped write. Both paths finish their integer streaming stores with
  a single fence before the flip.
* Only a successful tracked CPU flip can return an optional publication
  number. For exact native-sized BGRA, Accel2 may compare the full host
  source with the shadow before asking for another slot. A changed line
  can rule out a match cheaply. A moving edit or a failed full comparison
  suppresses the precheck until the copy loop sees an unchanged image.
  After the fence P4 must still confirm the same publication, live layout
  and pending or scanned address with no conflicting writer. A confirmed
  repeat takes no lease and issues no flip. An older P4 returns no number.
  No content check reads WC memory or relies on the IOSurface unlock seed.

See [Navi 33 display replay](navi33-display-replay.md) for the newer Linux
traffic and scheduler experiment. The measurements below predate it.

## Host measurements

Run from the project root on x86_64.

```sh
make test
make build/rn_scanout_bench
build/rn_scanout_bench
```

The host was a Core i5-13490F running macOS 26.7.4 and Apple clang
21.0.0 at `-Os`. Each run alternated which path went first on the same
input, using three rotating RAM destinations per path. After 12 warmups,
the benchmark timed 120 frames including the store fence and checked the
complete output outside the timer. Times are medians of four runs' p50
and p95 in microseconds. CPU scheduling varied across runs.

### Scaling and conversion

For these full overwrites, the paths exchange destination sets every six
frames, after each slot has run in both orders. The percentage uses the
median per-frame ratio of optimized time to reference time within each
run, then the median across runs. All outputs are 1920×1080. Scaling uses
the original nearest-neighbor fallback as the reference. The unscaled
conversion compares paired shift masks with paired PEXT packing.

| Source | Reference µs p50/p95 | Optimized µs p50/p95 | Paired time saved |
| --- | ---: | ---: | ---: |
| 1280×720 BGRA | 2,126/2,150 | 671/716 | 68.4% |
| 1920×900 BGRA | 2,129/3,679 | 291/456 | 86.3% |
| 2560×1440 BGRA | 2,147/3,708 | 737/1,250 | 65.5% |
| 3840×2160 BGRA | 2,216/2,280 | 862/965 | 61.2% |
| 1280×720 l10r to BGRA | 3,757/9,301 | 1,285/3,215 | 65.8% |
| 1920×1080 l10r to BGRA | 1,025/2,523 | 655/1,634 | 27.3% |

The PEXT result is sensitive to the test setup. In eight earlier runs
with destination sets fixed to each path, paired time saved was 16.2%
and p95 increased from 2,011 to 2,170 µs. The rebuilt benchmark with
exchanged destinations showed lower p95. The cause of this difference
is unresolved. Neither test predicts tail latency on the BAR.

### Exact 2:1 horizontal reduction

Run `build/rn_scanout_bench --padded-4k` after building the benchmark above.
The control is the general 32.32 streaming loop. Both paths read the same
3840×2160 image at a three-byte offset with a 15,401-byte source pitch.
They write 1920×1080 at a 7,744-byte pitch. The harness compares both
frames and checks the 64 padding bytes per row after the store fence.

On 2026-12-29, five runs on the same CPU model and OS, using Apple clang
21.0.0 at `-Os -fno-builtin`, gave these medians. Each run used the same
12 warmups, 120 paired frames and rotating RAM destinations as above.

| Input and conversion | General µs p50/p95 | Fixed stride µs p50/p95 | Paired time saved |
| --- | ---: | ---: | ---: |
| BGRA | 768/962 | 629/798 | 17.8% |
| l10r with shifts | 1,275/1,487 | 911/1,137 | 28.9% |
| l10r with PEXT | 1,211/1,335 | 859/995 | 27.7% |

An earlier five-run series before adding the benchmark's pitch guard
measured 14.0%, 20.1% and 19.5% respectively. Absolute times varied
between series. The output payload stays at 8,294,400 bytes per frame.
These RAM measurements exclude BAR access and display timing.

### Partial writes

The partial copy has persistent slot state, so each path keeps its own
destinations throughout a run. Static edits use a centered rectangle.
The moving rectangle advances 11 columns and 7 rows per frame, restoring
the previous background. Bytes are the mean payload written per frame.
The previous mask implementation was checked separately on identical
edits using the same warmup and slot rotation.

| Edit | Full copy µs p50/p95 | Partial µs p50/p95 | Previous bytes | Current bytes | Skipped vs full |
| --- | ---: | ---: | ---: | ---: | ---: |
| Unchanged | 283/473 | 387/660 | 0 | 0 | 100% |
| 1 pixel | 288/673 | 413/852 | 512 | 64 | 99.9992% |
| 64×64 | 286/723 | 367/937 | 32,768 | 16,384 | 99.80% |
| Moving 32×32 | 283/696 | 399/982 | 37,108 | 13,214 | 99.84% |
| 960×540 | 500/722 | 828/1,191 | 2,488,320 | 2,073,600 | 75.00% |
| 1280×720 | 284/655 | 541/1,232 | 4,055,040 | 3,686,400 | 55.56% |
| 1920×1080 | 274/498 | 275/500 | 8,294,400 | 8,294,400 | 0% |

Comparing BGRA blocks adds time in ordinary RAM even when it saves most
writes. In four direct comparisons with the previous 512-byte masks,
the median of the per-run p50 increases was 23 µs for 960×540 and 43 µs
for 1280×720. PCIe traffic, BAR timings with the new driver and displayed
frame rate remain unmeasured.

## Interpreting a bench run

The default P4 test build has RLC autoload disabled and is unsuitable for
a Metal desktop. On a prepared bench with matching drivers, compare the
same desktop workload with partial writes off and on. Keep SSH, a separate
display and recovery EFI available. Use the Accel2 copy samples alongside
`rn_anim_pacing` and inspect the following IORegistry entries.

* `navi33-scan-takeover` counts intervals up to 50 ms between accepted
  non-reused CPU and direct flip submissions. Observing a destination with
  no direct owner no longer adds a `present_misses` event. Use `latched`
  for confirmed flips and `superseded` for replaced pending requests.
* `navi33-present-pacing` reports `cpu_flips`, `cpu_written_bytes` and
  `cpu_skipped_bytes` for accepted CPU requests. They exclude padding,
  rejected frames and copies into the system framebuffer. At fixed 1080p,
  written plus skipped bytes should increase by 8,294,400 per CPU request.
  VBlank generation changes can include requests that never latched.
* In `rednavi-accel2-log`, sampled copy timings include `scaled` and
  `pext` flags. Compare like formats, dimensions and paths. A 1:1 BGRA
  copy should have both flags clear.

Keep partial writes experimental until repeated hardware tests show a
reduction in copy time without more missed refreshes or stale pixels
during slot rotation, mode changes and GPU handoffs.
