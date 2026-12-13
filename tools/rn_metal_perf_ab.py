#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-3-Clause
"""Isolated Metal cache A/B. See docs/architecture/metal-performance.md."""

import argparse
import bisect
import concurrent.futures
import hashlib
import itertools
import json
import os
from pathlib import Path
import plistlib
import socket
import subprocess
import sys
import tempfile
from typing import NamedTuple


ROOT = Path(__file__).resolve().parents[1]
SWITCHES = ("image_cache", "big_buf_cache", "img_mem_pool", "render_area", "clear_scratch")
VARIANTS = {"defaults": (), **{"no_" + k: (k,) for k in SWITCHES}, "all_off": SWITCHES}
TRANSFER_CASES = ("unrelated", "read4k", "write4k", "both4k", "adjacent", "gapped", "shuffled",
                  "image4k", "image1080", "padded1080", "linear4k", "linear1080") + tuple(
    f"{op}{size}k" for size in (64, 256, 1024, 4096) for op in ("read", "write", "both"))
TRANSFER_SAMPLES = 51
# Only wall intervals: e.g. parallel mirror_copy CPU times and GPU timestamp
# samples are not intervals ending at the time of the diagnostic message.
WALL_STAGES = {"allocation", "map", "pipeline", "queue_wait", "lock_wait", "dependency_wait", "submit", "nocopy",
               "record", "fence_wait", "recovery_wait", "retire", "surface_wall",
               "upload_encode", "readback_encode", "import", "export", "host_sync", "commit_age"}


class Event(NamedTuple):
    stamp: int
    ns: int
    stage: str
    path: str
    size: int
    tid: int


def digest(path):
    sha = hashlib.sha256()
    with path.open("rb") as f:
        for block in iter(lambda: f.read(1 << 20), b""):
            sha.update(block)
    return sha.hexdigest()


def environment(vk, disabled, trace, device):
    # No inherited test selection, trace sinks, cache overrides or layer counts.
    env = {k: v for k, v in os.environ.items() if not k.startswith("RN_")}
    env.update(RN_VK_DIR=str(vk), RN_METAL_COMPUTE="1", RN_VIDEO_DISABLE="1",
               RN_VK_IGNORE_PERF_MARKERS="1", RN_PROFILE_PIPELINE=str(int(trace)),
               RN_PROFILE_GPU_BATCH=str(int(trace)), RN_PERF_EXPECT_DEVICE=device)
    if device == "SwiftShader":
        env.update(RN_VK_DISABLE_PIPELINE_CACHE="1", RN_AIR_NO_CACHE="1")
    for switch in disabled:
        env["RN_VK_DISABLE_" + switch.upper()] = "1"
    return env


def read_log(path, disabled, device, trace, icd_file, cycles=None, layers=None, require_submit=True):
    metadata, cache, frames, events, samples = {}, {}, [], [], []
    found_device = False
    with path.open(errors="replace") as handle:
        for line in handle:
            if line.startswith(("ICD: ", "device ", "name: ")):
                found_device |= device in line
            tag, _, rest = line.partition(" ")
            if tag not in ("rn_perf_config", "rn_perf_icd", "rn_compositor_scene", "rn_compositor_frame",
                           "rn_capture_pressure", "rn_cache", "rn_pipeline", "rn_switch_sample"):
                continue
            row = dict(field.split("=", 1) for field in rest.split())
            if tag in ("rn_perf_config", "rn_perf_icd", "rn_compositor_scene", "rn_capture_pressure"):
                if tag in metadata and row != metadata[tag]:
                    raise ValueError(f"{path}: inconsistent {tag}")
                metadata[tag] = row
            elif tag == "rn_pipeline":
                event = Event(int(row["mono_ns"]), int(row["ns"]), row["stage"], row["path"],
                              int(row["bytes"]), int(row["tid"]))
                events.append((row["pid"], event))
            elif tag == "rn_cache":
                cache = {k: int(v) for k, v in row.items()}
            elif tag == "rn_switch_sample":
                samples.append({k: int(v) for k, v in row.items()})
            else:
                frames.append({k: int(v) for k, v in row.items()})
    config = metadata.get("rn_perf_config", {})
    if not found_device or any(config.get(k) != str(int(k not in disabled)) for k in SWITCHES):
        raise ValueError(f"{path}: unexpected device or effective switches: {config}")
    icd = metadata.get("rn_perf_icd", {})
    if icd.get("file") != icd_file or (device != "SwiftShader" and (icd["vendor"], icd["device"]) != ("1002", "7480")):
        raise ValueError(f"{path}: unexpected ICD: {icd}")
    if any(m["pid"] != config["pid"] for m in metadata.values()) or any(str(f["pid"]) != config["pid"] for f in frames + samples):
        raise ValueError(f"{path}: unexpected child PID")
    scene = {k: int(v) for k, v in metadata.get("rn_compositor_scene", {}).items()}
    if layers is not None and (scene.get("width"), scene.get("height"), scene.get("sublayers"), scene.get("warmup")) != (
            1920, 1080, 4 + layers, 12):
        raise ValueError(f"{path}: unexpected compositor scene: {scene}")
    pressure = metadata.get("rn_capture_pressure")
    if cycles is not None:
        if not pressure or int(pressure["end_ns"]) <= int(pressure["start_ns"]):
            raise ValueError(f"{path}: missing or invalid pressure interval")
        if (pressure["profile"] != "active" or int(pressure["warmup"]) != 36 or
                int(pressure["cycles"]) != cycles or int(pressure["checked"]) != cycles or int(pressure["failures"])):
            raise ValueError(f"{path}: incomplete or failed active pressure workload")
        pressure = (int(pressure["start_ns"]), int(pressure["end_ns"]))
    events = [event for pid, event in events if pid == config["pid"]]
    if bool(events) != trace or (trace and require_submit and not any(e.stage == "submit" for e in events)):
        raise ValueError(f"{path}: unexpected trace or missing submit events (trace={trace})")
    return dict(pressure=pressure, cache=cache, frames=frames, events=events, samples=samples, scene=scene, icd=icd)


def stage_totals(events, start, end):
    # A background pipeline build can start during warmup and finish many
    # frames later. Count only its overlap. GPU/parallel samples are points.
    totals = {}
    for stamp, ns, stage, path, size, _ in events:
        if stage in WALL_STAGES and ns:
            ns = min(end, stamp) - max(start, stamp - ns)
            if ns <= 0:
                continue
        elif not start <= stamp <= end:
            continue
        key = f"{stage}/{path}" if stage in ("cache", "render_area", "pipeline", "allocation") else stage
        stats = totals.setdefault(key, dict(count=0, total_ns=0, max_ns=0, bytes=0))
        stats["count"] += 1
        stats["total_ns"] += ns
        stats["max_ns"] = max(stats["max_ns"], ns)
        stats["bytes"] += size
    return totals


def stage_peaks(events, frames):
    # Keep the emitting thread: a PSO build overlapping a fence wait on a
    # different worker is not evidence that compilation blocked that frame.
    ends = [f["end_ns"] for f in frames]
    peaks = [{} for f in frames]
    tids = [{} for f in frames]
    gpu = [{} for f in frames]
    for hi, ns, stage, path, _, tid in events:
        # These durations come from a different clock and include nested work.
        # Report them where the fence completed, not as intervals on the CPU.
        if stage in ("render_gpu_sample", "readback_gpu_sample") and ns:
            i = bisect.bisect_left(ends, hi)
            if i < len(frames) and frames[i]["start_ns"] <= hi:
                gpu[i][stage] = max(gpu[i].get(stage, 0), ns / 1e6)
            continue
        if stage not in WALL_STAGES or not ns:
            continue
        lo = hi - ns
        i = bisect.bisect_right(ends, lo)
        while i < len(frames) and frames[i]["start_ns"] < hi:
            overlap = min(ends[i], hi) - max(frames[i]["start_ns"], lo)
            name = f"{stage}/{path}"
            if overlap / 1e6 > peaks[i].get(name, 0):
                peaks[i][name] = overlap / 1e6
                tids[i][name] = tid
            i += 1
    return peaks, tids, gpu


def timings(durations):
    count = len(durations)
    stats = {f"p{q}_ms": durations[(count * q + 99) // 100 - 1] / 1e6 for q in (50, 95, 99)}
    stats.update(mean_ms=sum(durations) / count / 1e6, max_ms=durations[-1] / 1e6)
    return stats


def transfer_stats(path):
    """Check every guard-validated sample, not just the number of lines."""
    samples = {case: [] for case in TRANSFER_CASES}
    count = passed = 0
    with path.open() as handle:
        for line in handle:
            if line.strip() == "No-copy transfers, pixels and guards: PASS":
                passed += 1
            if not line.startswith("rn_nocopy_sample "):
                continue
            fields = line.split()[1:]
            row = dict(field.split("=", 1) for field in fields)
            case, seq = divmod(count, TRANSFER_SAMPLES)
            if (passed or len(fields) != 5 or case >= len(TRANSFER_CASES) or
                    row["case"] != TRANSFER_CASES[case] or int(row["sample"]) != seq):
                raise ValueError(f"{path}: corrupt or out-of-order transfer sample {count}")
            values = tuple(int(row[k]) for k in ("encode_ns", "complete_ns", "release_ns"))
            if not 0 <= values[0] <= values[1] <= values[2]:
                raise ValueError(f"{path}: invalid transfer interval {count}")
            samples[row["case"]].append(values)
            count += 1
    if passed != 1 or count != TRANSFER_SAMPLES * len(samples):
        raise ValueError(f"{path}: incomplete transfer run ({count} samples)")
    result = {}
    for case, data in samples.items():
        result[case] = {k: timings(sorted(ns)) for k, ns in zip(("encode", "complete", "release"), zip(*data))}
        result[case]["slowest_sample"] = max(range(len(data)), key=lambda i: data[i][-1])
        result[case]["over_60fps"] = sum(t[-1] * 60 > 10**9 for t in data)
    return result


def switch_stats(log, disabled):
    samples = log["samples"]
    if [s["sample"] for s in samples] != list(range(101)):
        raise ValueError("incomplete switch probe")
    stats = {k: timings(sorted(s[k] for s in samples)) for k in ("buffer", "image", "memory", "pass")}
    if log["events"]:
        stages = stage_totals(log["events"], 0, max(e.stamp for e in log["events"]))
        paths = dict(image_cache="cache/image_hit", big_buf_cache="cache/big_buffer_hit",
                     img_mem_pool="cache/img_mem_pool_hit", render_area="render_area/partial",
                     clear_scratch="cache/clear_scratch_hit")
        for switch, path in paths.items():
            hits = stages.get(path, {}).get("count", 0)
            if (switch in disabled and hits) or (switch not in disabled and hits < len(samples)):
                raise ValueError(f"{switch}: unexpected path count {path}={hits}")
        stats["stages"] = stages
    return stats


def compositor_stats(render, pressure, count):
    frames = render["frames"]
    if [f["frame"] for f in frames] != list(range(count)):
        raise ValueError("incomplete compositor frame series")
    previous = 0
    for f in frames:
        if not previous <= f["start_ns"] <= f["render_end_ns"] <= f["drain_end_ns"] <= f["end_ns"]:
            raise ValueError("invalid compositor frame interval")
        previous = f["end_ns"]
    window = pressure["pressure"] if pressure else None
    durations = sorted(f["end_ns"] - f["start_ns"] for f in frames)
    gaps = [0] + [b["end_ns"] - a["end_ns"] for a, b in zip(frames, frames[1:])]
    stats = timings(durations)
    stats.update({f"over_{fps}fps": sum(d * fps > 10**9 for d in durations) for fps in (60, 100, 120)})
    stats.update({f"over_{ms}ms": sum(d > ms * 10**6 for d in durations) for ms in (40, 60, 100)})
    start_ns, end_ns = frames[0]["start_ns"], frames[-1]["end_ns"]
    stats.update(resolution="1920x1080", frames=count, slow_frames=[], start_ns=start_ns, end_ns=end_ns,
                 max_gap_ms=max(gaps) / 1e6, gaps_over_12ms=sum(g > 12000000 for g in gaps))
    if render["events"]:
        stats["stages"] = stage_totals(render["events"], start_ns, end_ns)
    peaks, tids, gpu = stage_peaks(render["events"], frames)
    if window:
        stats["overlap_frames"] = sum(window[0] <= f["start_ns"] and f["end_ns"] <= window[1] for f in frames)
        if stats["overlap_frames"] != count:
            raise ValueError(f"only {stats['overlap_frames']}/{count} frames under full pressure; "
                             "increase --concurrent-cycles or reduce --frames")
        if pressure["events"]:
            stats["overlap_pressure_stages"] = stage_totals(pressure["events"], start_ns, end_ns)
        competing, _, pressure_gpu = stage_peaks(pressure["events"], frames)
    for i, f in enumerate(frames):
        start, end = f["start_ns"], f["end_ns"]
        if (end - start) * 60 <= 10**9 and end - start != durations[-1] and gaps[i] <= 12000000:
            continue
        detail = dict(frame=i, ms=(end - start) / 1e6, gap_ms=gaps[i] / 1e6, render_ms=(f["render_end_ns"] - start) / 1e6,
                      drain_ms=(f["drain_end_ns"] - f["render_end_ns"]) / 1e6,
                      validation_ms=(end - f["drain_end_ns"]) / 1e6,
                      peaks_ms=peaks[i], peak_tids=tids[i])
        if gpu[i]:
            detail["gpu_samples_ms"] = gpu[i]
        if window:
            detail["pressure_ms"] = max(0, min(end, window[1]) - max(start, window[0])) / 1e6
            detail["pressure_peaks_ms"] = competing[i]
            if pressure_gpu[i]:
                detail["pressure_gpu_samples_ms"] = pressure_gpu[i]
        stats["slow_frames"].append(detail)
    return stats


def run(path, command, env, disabled, sync=None):
    if sync:
        env["RN_PERF_SYNC"] = "1"
    icd = (Path(env["RN_VK_DIR"]) / "libvulkan_radeon.dylib").stat()
    with path.open("xb") as output:
        subprocess.run(command, env=env, stdin=sync, stdout=output, stderr=subprocess.STDOUT, check=True, timeout=120)
    cycles = int(env["RN_PERF_PRESSURE_CYCLES"]) if "RN_PERF_PRESSURE_CYCLES" in env else None
    layers = int(env.get("RN_COMPOSITE_ASSET_LAYERS", 0)) if "RN_COMPOSITE_FRAMES" in env else None
    return read_log(path, disabled, env["RN_PERF_EXPECT_DEVICE"], env["RN_PROFILE_PIPELINE"] == "1",
                    f"{icd.st_dev}:{icd.st_ino}", cycles, layers, require_submit=env.get("RN_MTL_GPU_BLITS") != "0")


def run_scene(capture, render):
    if not render:
        return run(*capture), None
    if not capture:
        return None, run(*render)
    a, b = socket.socketpair()
    with a, b, concurrent.futures.ThreadPoolExecutor(1) as pool:
        worker = pool.submit(run, *capture, a)
        result = run(*render, b)
        return worker.result(), result


def offscreen_bundle(out):
    bundle = out / "Offscreen/RedNaviMTLDriver.bundle"
    with (bundle / "Contents/Info.plist").open("rb") as plist:
        if plistlib.load(plist)["CFBundleIdentifier"] != "org.rednavi.RedNaviMTLPreflight":
            raise ValueError(f"{bundle}: expected the offscreen preflight bundle")
    return bundle


def run_transfers(args, icd):
    out = args.no_copy_transfers.resolve()
    bundles = {"baseline": offscreen_bundle(args.baseline.resolve())} if args.baseline else {}
    bundles["current"] = offscreen_bundle(out)
    client = out / "mtl_init_harness"
    inputs = {"runner": Path(__file__), "icd": icd, "client": client}
    for key, bundle in bundles.items():
        if (bundle / "Contents/Resources/vk/libvulkan_radeon.dylib").exists():
            raise ValueError(f"{bundle}: use a clean SwiftShader output without a bundled ICD")
        inputs[key] = bundle / "Contents/MacOS/RedNaviMTLDriver"
    if Path("/Users/Shared/rednavi-safecopy").exists():
        raise ValueError("rednavi-safecopy overrides the VM cache control; cannot measure both settings")
    hashes = {k: digest(p) for k, p in inputs.items()}
    logs = Path(tempfile.mkdtemp(prefix="nocopy-ab-", dir=out))
    print(f"SwiftShader transfers, trace={args.trace}, logs: {logs}", flush=True)
    vk = logs / "vk"
    vk.mkdir()
    (vk / "libvulkan_radeon.dylib").symlink_to(icd)
    configs = list(itertools.product((1, 0), repeat=4)) if args.transfer_matrix else [(1, 1, 0, 1)]
    manifest = dict(device="SwiftShader", trace=args.trace, rounds=args.rounds, samples=TRANSFER_SAMPLES,
                    cases=TRANSFER_CASES, transfer_matrix=args.transfer_matrix, sha256=hashes)
    (logs / "manifest.json").write_text(json.dumps(manifest, indent=2) + "\n")
    with (logs / "results.jsonl").open("x") as results:
        for i, (async_frames, gpu, host_import, cache) in enumerate(configs):
            env = environment(vk, (), args.trace, "SwiftShader")
            env.update(RN_MTL_ASYNC_FRAMES=str(async_frames), RN_MTL_GPU_BLITS=str(gpu),
                       RN_MTL_NOCOPY_HOST_IMPORT=str(host_import), RN_MTL_NO_VM_REGION_CACHE=str(1 - cache))
            for iteration in range(args.rounds):
                for key in list(bundles)[::(-1 if (iteration + i) % 2 else 1)]:
                    name = f"{iteration + 1}-{key}-async{async_frames}-gpu{gpu}-import{host_import}-cache{cache}"
                    path = logs / (name + ".log")
                    log = run(path, [client, bundles[key], "--no-copy-transfers"], env, ())
                    stats = transfer_stats(path)
                    paths = {}
                    for event in log["events"]:
                        if event.stage == "nocopy":
                            paths[event.path] = paths.get(event.path, 0) + 1
                    if any(digest(p) != hashes[k] for k, p in inputs.items()):
                        raise ValueError(f"{name}: benchmark inputs changed")
                    row = dict(run=name, build=key, async_frames=async_frames, gpu_blits=gpu, host_import=host_import,
                               vm_cache=cache, icd=log["icd"], paths=paths, cases=stats)
                    print(json.dumps(row), file=results, flush=True)
                    print(name, f"{len(stats) * TRANSFER_SAMPLES} samples PASS", flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    mode = parser.add_mutually_exclusive_group(required=True)
    mode.add_argument("--swiftshader", type=Path, metavar="ICD", help="libvk_swiftshader.dylib (host pressure)")
    mode.add_argument("--rx7600", type=Path, metavar="OUT", help="prepared RX 7600 bench: offscreen build directory")
    parser.add_argument("--compositor", type=Path, metavar="OUT", help="also run the offscreen compositor on SwiftShader")
    parser.add_argument("--no-copy-transfers", type=Path, metavar="OUT", help="run the checked SwiftShader transfer client")
    parser.add_argument("--baseline", type=Path, metavar="OUT", help="alternate an earlier bundle with --no-copy-transfers")
    parser.add_argument("--transfer-matrix", action="store_true", help="vary async, GPU blits, host import and VM cache")
    parser.add_argument("--probe-switches", action="store_true",
                        help="instead run a SwiftShader microbenchmark exercising all five paths (101 samples)")
    parser.add_argument("--variants", choices=VARIANTS, nargs="+", default=list(VARIANTS))
    parser.add_argument("--rounds", type=int, default=2, help="reverse the order every other round")
    parser.add_argument("--frames", type=int, help="measured compositor frames (SwiftShader: 32, RX 7600: 240)")
    parser.add_argument("--concurrent-cycles", type=int, help="paired pressure cycles (SwiftShader: 180, RX 7600: 1200)")
    parser.add_argument("--trace", action="store_true", help="enable detailed, higher-overhead pipeline tracing")
    args = parser.parse_args()
    if args.frames is None:
        args.frames = 32 if args.swiftshader else 240
    if args.concurrent_cycles is None:
        args.concurrent_cycles = 180 if args.swiftshader else 1200
    if args.rounds < 1 or not 1 <= args.frames <= 10000 or not 1 <= args.concurrent_cycles <= 10000:
        parser.error("need positive rounds and 1..10000 frames and cycles")
    if len(set(args.variants)) != len(args.variants):
        parser.error("use --rounds instead of repeating a variant")
    if args.compositor and not args.swiftshader:
        parser.error("--compositor is for SwiftShader only; --rx7600 already includes it")
    if args.probe_switches and (not args.swiftshader or args.compositor):
        parser.error("--probe-switches requires --swiftshader without --compositor")
    if (args.baseline or args.transfer_matrix) and not args.no_copy_transfers:
        parser.error("--baseline and --transfer-matrix require --no-copy-transfers")
    if args.no_copy_transfers and (not args.swiftshader or args.compositor or args.probe_switches):
        parser.error("--no-copy-transfers requires --swiftshader without --compositor or --probe-switches")
    out = (args.rx7600 or args.compositor or ROOT / "build").resolve()
    scenes = [(None, True)]
    binaries = {"runner": Path(__file__)}
    if args.rx7600 or args.compositor:
        bundle = offscreen_bundle(out)
        binaries.update(plugin=bundle / "Contents/MacOS/RedNaviMTLDriver", renderer=out / "ca_renderer_test")
        scenes.extend((layers, active) for layers in (0, 16) for active in (False, True))
    if args.rx7600:
        if "org.rednavi.Navi33P4 " not in subprocess.check_output(["kmutil", "showloaded"], text=True):
            parser.error("requires a prepared Navi33P4 bench")
        device = "RX 7600 (RADV NAVI33)"
        vk = bundle / "Contents/Resources/vk"
        capture = [out / "mtl_init_harness", bundle]
        binaries.update(icd=vk / "libvulkan_radeon.dylib", translator=vk / "librn_air2spirv.dylib")
    else:
        icd = args.swiftshader.resolve(strict=True)
        if not icd.is_file() or icd.name != "libvk_swiftshader.dylib":
            parser.error("not a SwiftShader ICD")
        if args.no_copy_transfers:
            return run_transfers(args, icd)
        device = "SwiftShader"
        binaries["icd"] = icd
        if args.compositor:
            translator = os.environ.get("RN_AIR_TRANSLATOR_DIR")
            if not translator or not (Path(translator) / "librn_air2spirv.dylib").is_file():
                parser.error("set RN_AIR_TRANSLATOR_DIR for the SwiftShader compositor")
            binaries["translator"] = Path(translator).resolve() / "librn_air2spirv.dylib"
    logs = Path(tempfile.mkdtemp(prefix="metal-ab-", dir=out))
    print(f"{device}, trace={args.trace}, logs: {logs}", flush=True)
    if args.swiftshader:
        vk = logs / "vk"
        vk.mkdir()
        (vk / "libvulkan_radeon.dylib").symlink_to(icd)
        capture = [ROOT / "build/metal_command_lifecycle_bench", "--capture-pressure", vk]

    binaries["pressure"] = capture[0]
    manifest = dict(device=device, trace=args.trace, variants=args.variants, rounds=args.rounds,
                    probe_switches=args.probe_switches,
                    frames=args.frames, concurrent_cycles=args.concurrent_cycles,
                    sha256={name: digest(path) for name, path in binaries.items()})
    (logs / "manifest.json").write_text(json.dumps(manifest, indent=2) + "\n")
    jobs = [(name, layers, active) for name in args.variants for layers, active in scenes]
    with (logs / "results.jsonl").open("x") as results:
        for iteration in range(args.rounds):
            for name, layers, active in jobs[::(-1 if iteration % 2 else 1)]:
                prefix = f"{iteration + 1}-{name}"
                if layers is not None:
                    prefix += f"-layers{layers}-{'active' if active else 'solo'}"
                print(prefix, end=" ", flush=True)
                disabled = VARIANTS[name]
                row = dict(run=prefix, device=device, trace=args.trace, disabled=disabled, layers=layers, active=active)
                if args.probe_switches:
                    env = environment(vk, disabled, args.trace, device)
                    log = run(logs / (prefix + "-probe.log"), [capture[0], "--probe-switches", vk], env, disabled)
                    stats = switch_stats(log, disabled)
                    row.update(active=False, probe=stats, samples=101, image_cache_mb=8, icd=log["icd"])
                    print("p50 us: " + " ".join(f"{k}={stats[k]['p50_ms'] * 1000:.3f}"
                                                for k in ("buffer", "image", "memory", "pass")), flush=True)
                    print(json.dumps(row), file=results, flush=True)
                    continue
                background = foreground = None
                if active:
                    # Keep the competing workload fixed while varying the renderer.
                    flags = () if layers is not None else disabled
                    env = environment(vk, flags, args.trace, device)
                    cycles = args.concurrent_cycles if layers is not None else 180
                    env.update(RN_CAPTURE_PRESSURE_TEST="1", RN_CAPTURE_PRESSURE_PROFILE="active",
                               RN_PERF_PRESSURE_CYCLES=str(cycles))
                    background = logs / (prefix + "-pressure.log"), capture, env, flags
                if layers is not None:
                    env = environment(vk, disabled, args.trace, device)
                    env.update(RN_COMPOSITE_FRAMES=str(args.frames), RN_COMPOSITE_FRAME_TIMES="1",
                               RN_COMPOSITE_RESOLUTION="1920x1080")
                    if args.swiftshader:
                        env["RN_AIR_TRANSLATOR_DIR"] = str(Path(translator).resolve())
                    if layers:
                        env["RN_COMPOSITE_ASSET_LAYERS"] = str(layers)
                    command = [out / "ca_renderer_test", bundle, logs / (prefix + ".png")]
                    foreground = logs / (prefix + ".log"), command, env, disabled
                pressure, render = run_scene(background, foreground)
                if pressure:
                    start, end = pressure["pressure"]
                    row.update(pressure_ms=(end - start) / 1e6, pressure_disabled=flags, pressure_icd=pressure["icd"],
                               pressure_start_ns=start, pressure_end_ns=end, pressure_warmup=36,
                               pressure_cycles=cycles, **pressure["cache"])
                    if args.trace:
                        row["pressure_stages"] = stage_totals(pressure["events"], start, end)
                if render:
                    row.update(scene=render["scene"], icd=render["icd"], png_sha256=digest(command[-1]))
                    row.update(compositor_stats(render, pressure, args.frames))
                keys = ("pressure_ms", "p50_ms", "p95_ms", "p99_ms", "max_ms", "over_40ms", "overlap_frames")
                print(" ".join(f"{k}={row[k]}" for k in keys if k in row), flush=True)
                print(json.dumps(row), file=results, flush=True)


if __name__ == "__main__":
    try:
        main()
    except (OSError, subprocess.SubprocessError, ValueError, KeyError) as error:
        sys.exit(f"Metal A/B failed: {error}")
