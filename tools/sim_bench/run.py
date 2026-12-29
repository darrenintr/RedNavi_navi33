#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-3-Clause
"""Run the benchmark on a dedicated iPhone simulator, preserving per-run samples."""
import argparse
from contextlib import contextmanager
from datetime import datetime
import json
import os
from pathlib import Path
import re
import shutil
import signal
import subprocess
import time
import uuid

HERE = Path(__file__).resolve().parent
BUNDLE = "org.rednavi.SimBench"


def command(*args, **kwargs):
    return subprocess.check_output(args, text=True, **kwargs).strip()


def sim(*args, **kwargs):
    return command("xcrun", "simctl", *args, **kwargs)


def install(device, app, output):
    # The first boot can report Finished while installcoordinationd is
    # still setting up. Retry only the transitory promise lookup failure.
    for attempt in range(2):
        try:
            sim("install", device, app, timeout=120, stderr=subprocess.STDOUT)
            return
        except subprocess.CalledProcessError as exc:
            (output / f"install-error-{attempt + 1}.log").write_text(exc.output)
            if attempt or "IXErrorDomain, code=2" not in exc.output or "Failed to locate promise" not in exc.output:
                raise SystemExit(exc.output) from exc
            time.sleep(3)


def read_result(path, run):
    if path.exists():
        data = json.loads(path.read_text())
        if data.get("run_id") == run:
            return data
    return None


def counters():
    # Host-wide context only. No client FPS is inferred from the display engine.
    registry = command("ioreg", "-rn", "RedNaviProbe", "-d1", "-l", "-w0")
    for line in registry.splitlines():
        if '"navi33-render-targets" =' in line:
            return {k: int(v) for k, v in re.findall(r'"(native_\w+)"=(\d+)', line)}
    return {}


def locked():
    return '"CGSSessionScreenIsLocked"=Yes' in command("ioreg", "-n", "Root", "-d1", "-w0")


@contextmanager
def recording(device, folder, enabled):
    if not enabled:
        yield
        return
    # This is a separate diagnostic run. Only capture the selected simulated display.
    with (folder / "capture.log").open("w") as log:
        proc = subprocess.Popen(["xcrun", "simctl", "io", device, "recordVideo", "--codec=h264",
                                 "--mask=ignored", folder / "capture.mov"], stderr=log, stdout=log)
        try:
            yield
        finally:
            if proc.poll() is None:
                proc.send_signal(signal.SIGINT)
            try:
                proc.wait(timeout=30)
            except subprocess.TimeoutExpired:
                proc.kill()
                proc.wait()
                raise
    if proc.returncode or not (folder / "capture.mov").is_file():
        raise SystemExit("Recording failed. Inspect capture.log")


def validate(result, section):
    sections = ("metal", "scroll") if section == "both" else (section,)
    if result.get("interrupted") or result.get("truncated") or not result.get("csv_written"):
        raise SystemExit("Interrupted or incomplete capture")
    for name in sections:
        data = result.get(name, {})
        if "error" in data or data.get("callbacks", 0) < 2:
            raise SystemExit(f"Missing or failed {name} workload, see summary.json")
        if name == "metal" and not (data.get("completed_ok") == data.get("submitted") == data["callbacks"]):
            raise SystemExit("Missing drawables or incomplete Metal commands, see summary.json")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("udid", type=uuid.UUID)
    parser.add_argument("--section", choices=("metal", "scroll", "both"), default="both")
    parser.add_argument("--draws", type=int, choices=(1, 2, 4, 8, 16, 32, 64, 128, 256), default=256)
    parser.add_argument("--seconds", type=int, choices=range(3, 31), default=12)
    parser.add_argument("--runs", type=int, choices=range(1, 11), default=3)
    parser.add_argument("--record", action="store_true", help="Record a single workload for separate visual analysis")
    parser.add_argument("--require-booted", action="store_true",
                        help="Never boot or restart a device managed by an external crash monitor")
    parser.add_argument("--output", type=Path, default=HERE.parents[1] / "build" / "sim-perf")
    args = parser.parse_args()
    if args.record and (args.section == "both" or args.runs != 1):
        parser.error("--record requires --runs 1 and --section scroll or metal")
    device = str(args.udid).upper()
    inventory = json.loads(sim("list", "devices", "available", "-j"))["devices"]
    matches = [(runtime, dev) for runtime, group in inventory.items() for dev in group
               if dev["udid"] == device and ".iOS-" in runtime and "iPhone" in dev["deviceTypeIdentifier"]]
    if len(matches) != 1:
        raise SystemExit("Expected one available iPhone Simulator UDID")
    runtime, dev = matches[0]
    if args.require_booted and dev["state"] != "Booted":
        raise SystemExit("The selected simulator is not running")
    if locked():
        raise SystemExit("Unlock the host before measuring the simulator")
    out = args.output.resolve() / datetime.now().strftime("%Y%m%d-%H%M%S")
    out.mkdir(parents=True)
    print(out, flush=True)
    app = out / "RNSimBench.app"
    subprocess.run([HERE / "build.sh", app], check=True)
    meta = dict(udid=device, initial_state=dev["state"], model=dev["deviceTypeIdentifier"],
                runtime=runtime, xcode=command("xcodebuild", "-version"), macos=command("sw_vers"),
                section=args.section, recording=args.record, draws=args.draws, runs=args.runs)
    start = time.monotonic()
    boot = sim("bootstatus", device, *([] if args.require_booted else ["-b"]), timeout=360)
    elapsed = time.monotonic() - start
    (out / "boot.log").write_text(boot)
    # bootstatus can also return success when a waiting device shuts down.
    booted = json.loads(sim("list", "devices", "booted", "-j"))["devices"]
    if not any(entry["udid"] == device and entry["state"] == "Booted"
               for entry in booted.get(runtime, [])):
        raise SystemExit("Boot interrupted. Check boot.log and the simulator crash reports")
    if dev["state"] == "Shutdown":
        meta["boot_to_ready_s"] = elapsed
    (out / "host.json").write_text(json.dumps(meta, indent=2))
    install(device, app, out)
    for number in range(1, args.runs + 1):
        if locked():
            raise SystemExit("Session locked before measurement")
        folder = out / str(number)
        folder.mkdir()
        run = str(uuid.uuid4())
        env = dict(os.environ, SIMCTL_CHILD_RN_BENCH_RUN=run, SIMCTL_CHILD_RN_BENCH_SECTION=args.section,
                   SIMCTL_CHILD_RN_BENCH_SECONDS=str(args.seconds), SIMCTL_CHILD_RN_BENCH_DRAWS=str(args.draws))
        begin = datetime.now().strftime("%Y-%m-%d %H:%M:%S")
        host = {"run_id": run, "start": begin, "before": counters()}
        start = time.monotonic()
        host["launch"] = sim("launch", "--terminate-running-process", device, BUNDLE, env=env, timeout=60)
        host["launch_command_s"] = time.monotonic() - start
        (folder / "host.json").write_text(json.dumps(host, indent=2))
        docs = Path(sim("get_app_container", device, BUNDLE, "data")) / "Documents"
        deadline = time.monotonic() + args.seconds * 2 + 90
        with recording(device, folder, args.record):
            while time.monotonic() < deadline:
                result = read_result(docs / "summary.json", run)
                if result:
                    break
                time.sleep(0.5)
            else:
                if read_result(docs / "scroll.json", run):
                    shutil.copyfile(docs / "scroll.json", folder / "scroll.json")
                raise SystemExit(f"Run {run} timed out. Inspect simulator logs")
        host.update(after=counters(), locked_at_end=locked())
        (folder / "host.json").write_text(json.dumps(host, indent=2))
        shutil.copyfile(docs / "summary.json", folder / "summary.json")
        if result.get("csv_written"):
            shutil.copyfile(docs / "frames.csv", folder / "frames.csv")
        print(number, json.dumps(result, sort_keys=True), flush=True)
        if host["locked_at_end"]:
            raise SystemExit("Session locked during capture")
        validate(result, args.section)


if __name__ == "__main__":
    main()
