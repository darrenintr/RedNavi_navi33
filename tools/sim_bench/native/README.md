# Simulator input and LCD timing

These BSD-3-Clause macOS development tools use private CoreSimulator and
SimulatorKit interfaces from Xcode 26.5. Keep them out of shipped apps and
driver bundles. Changed Xcode versions can change the private ABI.

From the repository root, build and check the framework bindings offline.
The input check allocates and frees test packets in memory. Neither check
looks up a simulator or sends input.

```sh
export DEVELOPER_DIR=/Applications/Xcode.app/Contents/Developer
out=build/sim-bench-native
tools/sim_bench/native/build.sh "$out"
"$out/screen_changes" --check
"$out/sim-input" --check
```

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
