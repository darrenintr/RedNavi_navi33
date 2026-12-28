# iOS Simulator benchmark

This small UIKit app runs on an iPhone Simulator with iOS 17 or later. It targets 60 Hz, warms up each workload for two seconds, then by default measures at least 12 seconds between the first and last sampled callback. It uses the simulator's default Metal device and compiles the shader at startup of the Metal section. The app stays open on its last frame when finished.

* **Scroll** moves a UIScrollView containing 120 rows of text, colored shapes and bars. Position follows a 12-second cosine cycle. The work timer covers setting the offset and calling `layoutIfNeeded`. Core Animation rendering happens separately.
* **Metal** animates a 16 × 16 grid at the view's backing resolution. The static vertex buffer contains 256 tiles, each made of two triangles. A two-float uniform changes every frame. The default is 256 draws per command buffer. Use `--draws 1` to batch the same 1,536 vertices into a single draw. Powers of two between 1 and 256 are supported.

## Running

From the repository root, select full Xcode for this shell and use an available iPhone Simulator UDID. Use a dedicated device, since the runner installs its own app and relaunches that app between samples. Run with an unlocked desktop. The runner boots the selected device if needed and leaves it booted. It does not open the Simulator window. Keep Simulator.app consistently open or closed across samples.

```sh
export DEVELOPER_DIR=/Applications/Xcode.app/Contents/Developer
xcrun simctl list devices available
python3 tools/sim_bench/run.py '<iPhone Simulator UDID>' --runs 3
```

Each batch creates a timestamped directory under `build/sim-perf` with boot status, machine and runtime versions, and separate JSON and CSV results for each run. `boot_to_ready_s` includes the entire `bootstatus -b` command for a device initially shut down. `launch_command_s` includes termination of any previous instance and ends at command return, before the first rendered frame. The optional host display counters cover all clients. Missing or failed sections flag a run as incomplete. Use `--section scroll` or `--section metal` for a single workload. Compare only batches captured with the same window state, resolution and runtime.

For a manual single run, use the following commands.

```sh
export DEVELOPER_DIR=/Applications/Xcode.app/Contents/Developer
xcrun simctl list devices available
udid='<iPhone Simulator UDID>'
app=build/Release/RNSimBench.app
bundle=org.rednavi.SimBench
tools/sim_bench/build.sh "$app"
xcrun simctl bootstatus "$udid" -b
xcrun simctl install "$udid" "$app"
run=$(uuidgen)
SIMCTL_CHILD_RN_BENCH_RUN="$run" xcrun simctl launch --terminate-running-process "$udid" "$bundle"
docs=$(xcrun simctl get_app_container "$udid" "$bundle" data)/Documents
echo "Waiting for $run in $docs"
for i in $(seq 1 90); do
    [ "$(plutil -extract run_id raw -o - "$docs/summary.json" 2>/dev/null)" = "$run" ] && break
    sleep 1
done
if [ "$(plutil -extract run_id raw -o - "$docs/summary.json" 2>/dev/null)" = "$run" ]; then
    cat "$docs/summary.json"
else
    echo "No final result for $run. Check scroll.json and the simulator logs." >&2
fi
```

The build script targets the current machine architecture. Set `ARCH=x86_64` or `ARCH=arm64` for a different simulator architecture. For batching, set `SIMCTL_CHILD_RN_BENCH_DRAWS=1`. Add `SIMCTL_CHILD_RN_BENCH_SECTION=scroll` or `SIMCTL_CHILD_RN_BENCH_SECTION=metal` to the launch command to isolate one workload. Set `SIMCTL_CHILD_RN_BENCH_SECONDS` to an integer from 3 to 30 for a different measurement duration. Keep the app active and the simulator orientation and visibility consistent across runs. Capture screenshots outside the timed window.

## Reading the output

`Documents/summary.json` is the completion marker. Verify the run ID before reading any files, as each run replaces the previous results. `scroll.json` is a checkpoint written before the Metal section when scrolling is selected. `frames.csv` contains individual samples with main-thread callback arrival time, display link timestamp, timings and command status. Check `csv_written`, section errors, `interrupted` and `truncated` before comparing runs. An interrupted or truncated run should be repeated.

* `callback_hz` divides the number of callback intervals by elapsed time. `callback_interval_ms` measures wall time between starts of CADisplayLink callbacks. `intervals_over_25ms` counts intervals exceeding 1.5 target frame periods. `link_interval_ms` tracks the display link's own timestamps. `time_to_target_ms` is the link target timestamp minus the callback arrival time. These describe app pacing. They cannot establish how many frames reached the physical display.
* `callback_work_ms` includes blocking and scheduling delays inside the timed work. `main_thread_cpu_ms` counts CPU time charged to that thread while doing the work. Neither covers the whole simulator or render services.
* `drawable_wait_ms` times `nextDrawable`, `encode_ms` covers command-buffer and pass creation through `endEncoding`, and `commit_ms` covers the `commit` call. All three are wall times. Encoding and commit statistics use submitted frames only.
* `completed_s` timestamps successful or failed command completion handlers. `callback_to_completion_ms` includes encoding, submission, waiting and callback delivery. `completion_hz` and `completion_interval_ms` require all commands to have completed successfully with unique positive timestamps by the end of a two-second drain. `gpu_ms` includes only positive time spans supplied by the driver. Missing and inapplicable timings are zero in the CSV. Simulator does not expose Metal drawable presentation timestamps through this SDK.

## Separate recording

Record only the selected simulator during one diagnostic run. The encoder can change the pacing, so keep the results separate from clean runs. For the default duration, inspect a central segment after startup. Verify the motion and timing in the movie before interpreting the result.

```sh
python3 tools/sim_bench/run.py "$udid" --runs 1 --section scroll --record
xcrun --sdk macosx clang -O2 -fobjc-arc tools/sim_bench/recording.m \
  -framework Foundation -framework AVFoundation -framework CoreMedia -framework CoreVideo \
  -o build/sim-perf/recording
build/sim-perf/recording 'build/sim-perf/<timestamp>/1/capture.mov' 3 10
```

`pts_hz` measures video sample cadence. `visual_changes_hz` counts adjacent samples with visible changes in at least 0.25% of 2 × 2 blocks in the central 60% of the image on each axis. A block must change by at least 12 luma levels on average. Counts at 0.1% and 0.5% show threshold sensitivity. Compression, motion speed and recording limits affect the counts. Neither rate establishes physical display FPS.

The script and app never modify the host driver, overlays, launch settings or system developer directory.

Use `python3 tools/sim_bench/analyze.py 'build/sim-perf/<timestamp>'` to pool the batch's raw intervals without counting gaps between runs. It checks the recorded run IDs, statuses and frame counts. Two overlapping counts describe how often a gap over 25 ms follows more than one frame budget of work or coincides with a display link timestamp jump over 25 ms. These correlations can guide profiling but do not identify a particular process by themselves.

On RedNavi 0.0.63 with Xcode 26.5, use `--section scroll` for UIKit measurements. SimRenderServer can use the host GPU even when the guest reports `No Metal device`. A failed Metal section is never counted as a rendered frame. The runtime can need extra time for data migration and preparation of the shared cache on first boot.

If a separate recorder was started during a normal run, mark that run's numbered `host.json` with an `external_recording` string identifying the capture. The analyzer excludes marked runs from normal batches. Dedicated `--record` runs remain available for comparison within the recorded workload.

### Aligning a run with a guest scene snapshot

Use a dedicated device, keep the app in the foreground, and record from the first run after boot. Add `--require-booted` when a separate crash monitor controls boot and shutdown. This also prevents the runner from starting a device again if it shuts down during the build. A 30-second scroll beginning shortly after boot can include the Calendar snapshot on a provisioned iOS 26.5 simulator. Confirm the guest actually performed the snapshot before interpreting the result.

The app pairs its media clock with the guest clock at entry and exit. The analyzer reports UTC windows and any callback gaps above 25 ms, including the preceding callback's work. For older captures, `windows` is empty. If the absolute clock drift plus sampling span reaches 1 ms, the analyzer leaves the UTC fields null and retains the timing data. Match against the simulated device's diagnostic archive in the same time zone. Inspect SpringBoard's SceneSnapshots requests, the associated completion, and backboardd's Metal connections. A snapshot occurring during a gap establishes timing alone.

### RedNavi 0.0.65 compatibility

Identify the tested build by driver UUID `5EBEA1B8-2AC0-34F2-9F54-FB392D2282D0`. The first 0.0.65 build still rejected compact CGImage rows during SpringBoard icon rendering. The corrected build was tested with Xcode 26.5 and iOS 26.5 on the RX 7600. A simulator-specific driver build and opt-in for CoreSimulator discovery are required. The app should report `Apple iOS simulator GPU` on that configuration. Verify host attribution independently in the loaded driver and SimMetalHost logs.

Preserve the first sample after a build or cache change separately from later trials. Cold shader creation can stall the display callback while the guest is taking a background snapshot. On this device one first-use trial had a gap above 800 ms while a subsequent boot with the caches populated stayed below 18 ms. Record shader compilation events and background load alongside the maximum and percentile timings. A successful command callback does not prove the intended pixels were visible. Inspect the simulator display outside the sample window.

## Cold scroll regression

For the simulator compositor stall, use a single unrecorded 30-second scroll. Keep boot conditions consistent across drivers and preserve separate evidence that the translator and Mesa caches were empty before boot. Let the guest take its normal Calendar snapshot. Export the guest SpringBoard SceneSnapshots category in compact format for the same run, including its start and completion events. Run the checker in the host time zone used to export the log.

```sh
python3 tools/sim_bench/analyze.py "$batch" > "$out/scroll.json"
python3 tools/sim_bench/check_cold_scroll.py "$out/scroll.json" "$out/guest.log"
python3 -B -m unittest tools.sim_bench.test_cold_scroll
```

Exit 0 requires a complete run with a successful Calendar snapshot and no callback interval over 25 ms. Exit 1 detects a measured hitch with that trigger. Exit 2 means the evidence is inconclusive, including missing clock anchors, a missing snapshot or excessive clock drift. Report inconclusive runs separately. The checker measures callback pacing. Use the separate cache inventories, process UUIDs and crash logs to verify the tested configuration.
