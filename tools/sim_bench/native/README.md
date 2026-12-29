# Simulator input and LCD timing

These BSD-3-Clause macOS development tools use private CoreSimulator and
SimulatorKit interfaces from Xcode 26.5. Keep them out of shipped apps and
driver bundles. Changed Xcode versions can change the private ABI.

## Offline analysis on Linux or macOS

Run the Python regressions from the repository root with the standard
library alone. They use synthetic LCD, input and log records and mock
the launcher commands. No compiled helper or device is needed.

```sh
python3 -B -m unittest discover -s tools/sim_bench/native -p 'test_*.py'
```

Keep separate captures for the first SpringBoard swipe and the first
Settings drag. Record the foreground app and cache state independently.
A changed grid is an observation of simulator output. These files cannot
identify app commits, input-to-display latency or physical display frames.

## Native helpers on macOS

From the repository root, build and check the framework bindings offline.
The input check allocates and frees test packets in memory. Neither check
looks up a simulator or sends input.

```sh
export DEVELOPER_DIR=/Applications/Xcode.app/Contents/Developer
out=build/sim-bench-native
tools/sim_bench/native/build.sh "$out"
"$out/screen_changes" --check
"$out/sim-input" --check
python3 -B tools/sim_bench/native/check_timing.py "$out"
```

The Python check runs both offline checks and validates the swipe JSON.
The LCD check also exercises the polling threshold with synthetic timestamps.

Both live commands require an explicit UDID for an already booted iPhone 16e
with one matching 1170 × 2532 LCD. Neither starts a simulator or launches
an app. Set `udid` to the dedicated device in each shell. With a scrollable
test view in the foreground, start the observer first.

```sh
build/sim-bench-native/screen_changes --udid "$udid" 12 >lcd.json
```

After `READY` appears on stderr, send the following actions from another
shell. They affect the simulator's foreground UI and leave the Mac cursor
alone. Coordinates are fractions from the upper left. Durations are in
milliseconds. The helper also accepts `tap x y`.

```sh
build/sim-bench-native/sim-input --udid "$udid" \
    swipe .51 .75 .51 .28 360 wait 1450 \
    swipe .51 .28 .51 .75 360 wait 1450 home >input.jsonl
```

Align each action's `epoch_s` with `start_epoch_s + events_ms / 1000`.
`damage` tracks LCD callbacks, `seed` tracks observed surface changes and
`fingerprint` tracks changes to a 40 × 40 grid. `duplicates` counts matching
grids on successive stable samples. A change between grid points can go
undetected. No pixels, images or digests are saved. Check `grid.skipped`,
`max_poll_ms`, `truncated` and exit status before comparing runs. These
timestamps describe simulator output and cannot measure physical display
refresh or confirm that a frame reached the monitor.

Each swipe adds `planned_ms`, `down_done_ms`, `up_send_ms` and `moves`.
Times use milliseconds from the action start. Each move records its target
(`due_ms`), wake time (`wake_ms`), packet construction start (`send_ms`) and
helper return (`done_ms`). The last two are null for skipped moves. The
status is `sent`, `failed`, `spacing` (16.1 ms guard) or `late` (past
release time). Completion reports the host HID call only. In offline
checks packets are freed locally. Serialization happens after release.

For complete traces the swipe analysis checks the sender's schedule,
packet timing and skipped moves. The sender divides the planned duration
into `floor(planned_ms / 20)` equal steps. One step remains for release.
The three-decimal `actual_ms` can round down by 0.0005 ms relative to
`up_send_ms`. Keep actions in order in a single input stream.

`poll_gaps_ms` lists [begin, end] times for run-loop wake intervals longer
than `poll_gap_threshold_ms` (8 ms). `seed_poll_gaps_ms` and
`max_seed_poll_ms` measure the intervals between actual seed reads, which
include time checking the device and surface. Both arrays use milliseconds
from LCD start. Flag any overlap with a suspected stall before attributing
an unchanged grid to rendering. An observation gap can hide updates.

To correlate each swipe with the observed LCD stream, run

```sh
python3 -B tools/sim_bench/native/swipes.py lcd.json input.jsonl >swipes.json
python3 -B tools/sim_bench/native/test_swipes.py
```

The held interval includes the swipe start and excludes `up_send_ms`
(`actual_ms` on older traces). Compare the recorded epoch seconds and
relative milliseconds before rounding the report. This preserves exact
ties but cannot correct clock drift or prove when the app handled input.

With a seed stream, the initial seed plus all seed changes must account
for every stable or skipped sample. The first stable grid serves as the
baseline. Only later stable grids produce changes or repeats. A final
seed read can follow the last wake by up to `max_seed_poll_ms`. The swipe
report ignores such trailing events beyond `duration_ms`. Skipped samples
are a capture total. Their individual times are unknown.

The report keeps initial delay, gaps between changed samples, the interval
up to release and entirely unchanged swipes separate. Each interval over
25 ms includes repeated samples, damage callbacks, sent moves and overlap
with recorded seed polling gaps. Older traces lack some fields and return
null for unknown counts. Check time alignment and foreground app readiness
separately. The first changed grid may reflect an unrelated animation.

`across_release` reports the whole interval from the last changed grid
during the drag to the next change after lift-off. It is null without both
endpoints or if a change lands exactly at release. The next change must
be at most 130 ms later, within the recording and strictly before the
next non-wait action. The interval overlaps the held-touch measurement.
Never add them together. A gap across first presentation also needs the
app's launch and drag signposts to distinguish startup from scrolling.

## Optional widget startup experiment

Start with a shut down iOS simulator. The launcher opens Simulator and
leaves the device booted. Use one command per boot. The second version
asks the guest to start `chronod` as soon as `simctl boot` returns, in
parallel with opening the window and monitoring startup.
The third version schedules the request from the start of the boot command.

```sh
python3 -B tools/sim_bench/native/boot_ui.py --udid "$udid"
python3 -B tools/sim_bench/native/boot_ui.py --udid "$udid" --early-widgets
python3 -B tools/sim_bench/native/boot_ui.py --udid "$udid" --widgets-at-ms 620
```

The request uses the guest's foreground launchd domain without restarting
a running service. A missing service or timeout falls back to on-demand
launch. This only affects the selected boot. It leaves caches, accessibility
settings and task priorities alone. Cache isolation for a cold run is a
separate operation.

The last output line reports monotonic seconds through bootstatus. A
bootstatus timeout produces no successful timing record. A widget request
timeout can still leave a valid boot time with a null PID. `early_request`
records the selected mode. A null `widget_request_ms` means no request
was sent. A returned
PID alone cannot establish an earlier start. In the simulator log, compare
the time of the chronod spawn against SpringBoard's first synchronous
widget request and the first extension list. Check the extension count
and the time since boot as well as the duration of the wait. A delayed
request can shorten that wait without improving readiness.

The 620 ms offset is a measurement on one Intel host. A different host
may still be starting the guest at that point. The launcher sends a single
request, cancels a pending timer on boot failure or completion and logs
`widget_request_ms` separately from the guest PID. An unavailable service
uses the usual on-demand path. Check the guest's actual spawn timestamp.

On an RX 7600 with 0.0.71 and iOS 26.5, three cold boots per mode gave
a median synchronous wait of 3.866 s with normal startup and 3.278 s
with early startup. Median boot time increased from 13.186 s to 14.212 s.
Early startup stays off by default. Measure the first Home screen swipe
and the first Settings drag separately from startup.

## Check concurrent wallpaper descriptor reloads

After the measurement, export the guest log for a single boot. Keep the
original timestamps and process IDs. Use local times with the date.

```sh
archive="$HOME/Library/Developer/CoreSimulator/Devices/$udid/data/var/db/diagnostics"
/usr/bin/log show --directory "$archive" --start "$start" --end "$end" \
  --style ndjson --info --debug \
  --predicate 'process == "PosterBoard" AND category == "ReloadDescriptors"' >poster.ndjson
python3 -B tools/sim_bench/native/poster_reload.py poster.ndjson
```

The default target is the Pride wallpaper extension. The report pairs each
operation within a PosterBoard PID and counts new requests while another
is active. Exit 0 requires complete successful pairs, 1 indicates a failed
reload and 2 indicates missing or invalid evidence. Check the extension's
crash report against the simulator's UDID and the capture time separately.
Two requests can overlap and both succeed.

## Calendar snapshot regression

Export the guest's SpringBoard log in compact format on the recording Mac.
Use the actual local start and end times around a recording.

```sh
xcrun simctl spawn "$udid" log show --style compact --info --debug \
  --start "$start" --end "$end" \
  --predicate 'process == "SpringBoard" AND category == "SceneSnapshots"' >guest.log
python3 -B tools/sim_bench/native/snapshot.py lcd.json guest.log
python3 -B tools/sim_bench/native/test_snapshot.py
```

The script pairs successful Calendar requests by PID, scene and request ID.
It includes the entire gap crossing either endpoint, even when an 816 ms gap
contains the entire request. Missing event pairs or updates on either side
produce exit 2. A measurement exiting 0 still needs motion during the sample.
Check the touch timeline, launch state and observation delays before
attributing a gap to rendering. A stationary page can produce a long gap.
Record shader cache state and driver version independently.
