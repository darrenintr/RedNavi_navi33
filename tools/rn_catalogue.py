#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-3-Clause
# Copyright (c) 2026 Helemen7 and RedNavi contributors
"""Run the conformance catalogue (tests/catalogue/catalogue.json) lane by lane.

Every run captures the environment (commit, OS, machine, kext and artifact
identity), executes the cases of one lane with per-case timeouts, stores one log
per case and writes a results JSON next to the logs.  The results are compared
against the versioned expectations of tests/catalogue/expected/; a deviation is
reported and exits nonzero.

Lanes:
  host                 pure host contract tests (make test binaries, run individually)
  metal-host           plug-in logic on a macOS host, mock/null backend
  software-vulkan      SwiftShader CPU execution of the Vulkan paths and synthetic AIR
  hardware-offscreen   the RX 7600 executing the offscreen preflight (E3)
  hardware-integration manual bench cases only; this runner refuses them without --i-know

Usage:
  python3 tools/rn_catalogue.py list [--lane L] [--area A]
  python3 tools/rn_catalogue.py validate
  python3 tools/rn_catalogue.py run --lane host [--case ID ...] [--out DIR] [--skip-gate]
  python3 tools/rn_catalogue.py metrics --out DIR          # hardware baseline capture
"""

import argparse
import datetime
import hashlib
import json
import os
import re
import shlex
import signal
import subprocess
import sys
import time

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
CATALOGUE = os.path.join(ROOT, "tests", "catalogue", "catalogue.json")
EXPECTED = os.path.join(ROOT, "tests", "catalogue", "expected", "v1.json")


def load_json(path):
    with open(path) as f:
        return json.load(f)


def sh(cmd, cwd=ROOT, env=None, timeout=3600, log=None):
    """Run a shell command line, return (rc, seconds). Output tee'd into log file object."""
    start = time.time()
    proc = subprocess.Popen(cmd, shell=True, cwd=cwd, env=env,
                            stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                            executable="/bin/sh", start_new_session=True)
    try:
        out, _ = proc.communicate(timeout=timeout)
        rc = proc.returncode
    except subprocess.TimeoutExpired:
        try:
            os.killpg(proc.pid, signal.SIGKILL)
        except ProcessLookupError:
            pass
        out, _ = proc.communicate()
        out += f"\nCommand timed out after {timeout} seconds\n".encode()
        rc = 124
    if log is not None and out:
        log.write(out)
    return rc, time.time() - start


def hash_file(path):
    if not os.path.isfile(path):
        return None
    h = hashlib.sha256()
    with open(path, "rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def capture_environment():
    env = {"captured_at": datetime.datetime.now(datetime.timezone.utc).isoformat()}

    def grab(key, cmd, shell=True):
        try:
            out = subprocess.check_output(cmd, shell=shell, cwd=ROOT,
                                          stderr=subprocess.DEVNULL, executable="/bin/sh" if shell else None)
            env[key] = out.decode(errors="replace").strip()
        except Exception:
            env[key] = None

    grab("git_commit", "git rev-parse HEAD")
    grab("git_branch", "git rev-parse --abbrev-ref HEAD")
    try:
        dirty = subprocess.check_output("git status --porcelain", shell=True, cwd=ROOT).decode().strip()
        env["git_dirty"] = bool(dirty)
    except Exception:
        env["git_dirty"] = None
    if sys.platform == "darwin":
        grab("macos", "sw_vers -productVersion")
        grab("macos_build", "sw_vers -buildVersion")
        grab("arch", "uname -m")
        grab("model", "sysctl -n hw.model")
        grab("boot_session", "sysctl -n kern.bootsessionuuid")
        grab("boot_args", "sysctl -n kern.bootargs")
        try:
            loaded = subprocess.check_output(["kmutil", "showloaded"], stderr=subprocess.DEVNULL, text=True)
            pattern = r"\b(org\.rednavi\.[\w.-]+) \(([^)]+)\)\s+([\da-f-]{36})\b"
            env["rednavi_kexts"] = [
                {"identifier": name, "version": version, "uuid": uuid.upper()}
                for name, version, uuid in re.findall(pattern, loaded, re.I)
            ]
        except (OSError, subprocess.SubprocessError):
            env["rednavi_kexts"] = None
        try:
            out = subprocess.check_output(
                "ioreg -rn RedNaviProbe -l -w0 2>/dev/null | grep -E 'navi33-boot-progress|rednavi-version' | head -4 || true",
                shell=True).decode().strip()
            env["probe_state_excerpt"] = out or None
        except Exception:
            env["probe_state_excerpt"] = None
    else:
        grab("kernel", "uname -sr")
        grab("arch", "uname -m")
    return env


def record_artifacts(env, paths):
    for name, path in paths.items():
        path = os.path.abspath(path)
        env[f"{name}_sha256"] = hash_file(path)
        env[f"{name}_sha256_path"] = path


def offscreen_bundle(build_dir):
    return os.path.join(build_dir, "Offscreen", "RedNaviMTLDriver.bundle")


def record_offscreen_artifacts(env, build_dir):
    bundle = offscreen_bundle(build_dir)
    vkdir = os.path.join(bundle, "Contents", "Resources", "vk")
    record_artifacts(env, {
        "harness": os.path.join(build_dir, "mtl_init_harness"),
        "plugin": os.path.join(bundle, "Contents", "MacOS", "RedNaviMTLDriver"),
        "icd": os.path.join(vkdir, "libvulkan_radeon.dylib"),
        "translator": os.path.join(vkdir, "librn_air2spirv.dylib"),
    })


def load_expected():
    if os.path.exists(EXPECTED):
        return load_json(EXPECTED)
    return {"version": 1, "cases": {}}


def compare(case_id, status, expected_map):
    want = expected_map.get(case_id, {})
    want_status = want.get("status", "pass") if isinstance(want, dict) else want
    return status == want_status, want_status


# ---- lanes ---------------------------------------------------------------


def run_host(case, logdir, env, skip_gate):
    """Host binaries are rebuilt by make test as one gate, then re-executed individually
    so every case carries its own result, duration and repro command."""
    logpath = os.path.join(logdir, case["id"] + ".log")
    run = case["run"]
    with open(logpath, "wb") as log:
        if "binary" in run:
            binary = os.path.join(ROOT, run["binary"])
            if not os.path.exists(binary):
                return "error", 0.0, logpath, "binary missing: " + run["binary"]
            rc, dt = sh(run["binary"], timeout=case.get("timeout_seconds", 60), log=log)
        elif "python" in run:
            base = os.path.basename(run["python"])
            rc, dt = sh("python3 -m unittest discover -s tests/host -p " + base,
                        timeout=case.get("timeout_seconds", 60), log=log)
        elif "shell" in run:
            rc, dt = sh(run["shell"], timeout=case.get("timeout_seconds", 120), log=log)
        else:
            return "error", 0.0, logpath, "no runnable invocation"
    return ("pass" if rc == 0 else "fail"), dt, logpath, None


def run_shell(case, logdir, env):
    logpath = os.path.join(logdir, case["id"] + ".log")
    with open(logpath, "wb") as log:
        rc, dt = sh(case["run"]["shell"], timeout=case.get("timeout_seconds", 600), log=log)
    return ("pass" if rc == 0 else "fail"), dt, logpath, None


PASS_RE = re.compile(r"^PASS ([A-Za-z0-9_-]+)\s*$", re.M)
FAIL_RE = re.compile(r"^FAIL ([A-Za-z0-9_-]+)", re.M)


def run_hardware_offscreen(cases, logdir, env, only, build_dir):
    """The offscreen lane is owned by scripts/rn_metal_preflight.sh: one run of the script
    produces the per-case PASS/FAIL lines this function parses back into case results."""
    results = {}
    suitelog = os.path.join(logdir, "preflight-suite.log")
    build_log = os.path.join(logdir, "preflight-build.log")
    production = os.path.join(build_dir, "RedNaviMTLDriver.bundle")
    targets = [offscreen_bundle(build_dir)] + [
        os.path.join(build_dir, target) for target in
        ("mtl_init_harness", "ca_renderer_test", "rn_mtl_selftest", "rn_mtl_attachments_test")
    ]
    with open(build_log, "wb") as log:
        make = ["make", f"OUT={build_dir}"]
        prod_cmd = shlex.join(make + ["RN_MTL_OFFSCREEN_TEST=0", production])
        test_cmd = shlex.join(make + ["RN_MTL_OFFSCREEN_TEST=1"] + targets)
        rc, _ = sh(f"{prod_cmd} && {test_cmd}", timeout=3600, log=log)
    if rc != 0:
        for c in cases:
            results[c["id"]] = {"status": "error", "duration": 0, "log": build_log,
                                "note": "the offscreen build failed"}
        return results, rc
    record_offscreen_artifacts(env, build_dir)
    record_artifacts(env, {"production_plugin": os.path.join(production, "Contents", "MacOS", "RedNaviMTLDriver")})
    start = time.time()
    with open(suitelog, "wb") as log:
        rc, _ = sh(shlex.join(["sh", "scripts/rn_metal_preflight.sh", build_dir]), timeout=3600, log=log)
    suite_dt = time.time() - start
    with open(suitelog, errors="replace") as log:
        text = log.read()
    passes = set(PASS_RE.findall(text))
    fails = set(FAIL_RE.findall(text))
    for c in cases:
        name = c["run"].get("preflight", "")
        if only and c["id"] not in only:
            continue
        if name in fails:
            st = "fail"
        elif name in passes:
            st = "pass"
        else:
            st = "skip"
        results[c["id"]] = {"status": st, "duration": None, "log": suitelog,
                            "note": None if st != "skip" else "no PASS/FAIL line in the suite log",
                            "suite_duration": round(suite_dt, 3)}
    return results, rc


def run_software_vulkan(cases, logdir, env, only):
    results = {}
    missing = [v for v in ("RN_SWIFTSHADER_ICD", "RN_AIR_TRANSLATOR_DIR", "RN_AIR_PINNED_TRANSLATOR_DIR")
               if not os.environ.get(v)]
    if missing:
        for c in cases:
            results[c["id"]] = {"status": "skip", "duration": 0, "log": None,
                                "note": "missing environment: " + ",".join(missing)}
        return results, None
    record_artifacts(env, {
        "icd": os.environ["RN_SWIFTSHADER_ICD"],
        "translator": os.path.join(os.environ["RN_AIR_TRANSLATOR_DIR"], "librn_air2spirv.dylib"),
        "pinned_translator": os.path.join(os.environ["RN_AIR_PINNED_TRANSLATOR_DIR"], "librn_air2spirv.dylib"),
    })
    suitelog = os.path.join(logdir, "software-vulkan-suite.log")
    start = time.time()
    with open(suitelog, "wb") as log:
        rc, _ = sh("sh scripts/test_metal_software_vulkan.sh", timeout=3600, log=log)
    suite_dt = time.time() - start
    with open(suitelog, errors="replace") as log:
        text = log.read()
    # Variants use the same case name with a parenthesized configuration.
    failed = set(re.findall(r"^([A-Za-z0-9_-]+)(?: \([^\n)]*\))?: FAILED\b", text, re.M))
    skipped = dict(re.findall(r"^([A-Za-z0-9_-]+): SKIPPED \(([^\n]+)\)", text, re.M))
    sections = set(re.findall(r"^== ([A-Za-z0-9_-]+)", text, re.M))
    for c in cases:
        name = c["run"].get("software_vulkan", "")
        if name in failed:
            st = "fail"
        elif name in skipped:
            st = "skip"
        elif name in sections:
            st = "pass"
        else:
            st = "skip"
        results[c["id"]] = {"status": st, "duration": None, "log": suitelog,
                            "note": None if st != "skip" else skipped.get(name, "section never ran"),
                            "suite_duration": round(suite_dt, 3)}
    return results, rc


def write_results(lane, outdir, env, results, expected_map, gate_exit_status=None):
    deviations = []
    cases_out = {}
    for cid, r in sorted(results.items()):
        cases_out[cid] = r
        ok, want = compare(cid, r["status"], expected_map)
        r["expected"] = want
        if not ok:
            deviations.append((cid, r["status"], want))
    doc = {
        "schema": "rednavi-conformance-results/1",
        "lane": lane,
        "environment": env,
        "cases": cases_out,
        "deviations": [{"case": c, "got": g, "expected": w} for c, g, w in deviations],
    }
    if gate_exit_status is not None:
        doc["gate_exit_status"] = gate_exit_status
    stamp = datetime.datetime.now().strftime("%Y%m%d-%H%M%S")
    path = os.path.join(outdir, "results-%s-%s.json" % (lane, stamp))
    with open(path, "w") as f:
        json.dump(doc, f, indent=2)
    latest = os.path.join(outdir, "results-%s-latest.json" % lane)
    with open(latest, "w") as f:
        json.dump(doc, f, indent=2)
    return path, deviations


def cmd_validate():
    cat = load_json(CATALOGUE)
    ids = [c["id"] for c in cat["cases"]]
    problems = []
    if len(ids) != len(set(ids)):
        seen, dup = set(), set()
        for i in ids:
            (dup if i in seen else seen).add(i)
        problems.append("duplicate ids: " + ",".join(sorted(dup)))
    for c in cat["cases"]:
        if c["area"] not in cat["areas"]:
            problems.append("%s: unknown area %s" % (c["id"], c["area"]))
        if c["lane"] not in cat["lanes"]:
            problems.append("%s: unknown lane %s" % (c["id"], c["lane"]))
        if c["oracle"] not in cat["oracles"]:
            problems.append("%s: unknown oracle %s" % (c["id"], c["oracle"]))
        for k in c["kinds"]:
            if k not in ("positive", "negative", "boundary", "randomized", "concurrency"):
                problems.append("%s: unknown kind %s" % (c["id"], k))
        if "shell" in c["run"] and re.search(r"WindowServer|SimMetalHost|simctl|Chrome|Geekbench", c["run"]["shell"]):
            problems.append("%s: invocation names an application" % c["id"])
    # The generator's own freshness check keeps the catalogue bound to the Makefile.
    rc, _ = sh("python3 tools/rn_catalogue_gen.py --check")
    if rc != 0:
        problems.append("catalogue.json is stale against tools/rn_catalogue_gen.py")
    if problems:
        for p in problems:
            print("INVALID:", p)
        return 1
    print("catalogue valid: %d cases, %d lanes, %d areas" % (len(ids), len(cat["lanes"]), len(cat["areas"])))
    return 0


def cmd_list(args):
    cat = load_json(CATALOGUE)
    for c in cat["cases"]:
        if args.lane and c["lane"] != args.lane:
            continue
        if args.area and c["area"] != args.area:
            continue
        print("%-44s %-22s %-18s %s" % (c["id"], c["area"], c["lane"], ",".join(c["kinds"])))
    return 0


def cmd_run(args):
    cat = load_json(CATALOGUE)
    cases = [c for c in cat["cases"] if c["lane"] == args.lane]
    if not cases:
        print("no cases in lane", args.lane)
        return 2
    if args.case:
        wanted = set(args.case)
        unknown = wanted - {c["id"] for c in cases}
        if unknown:
            print("unknown cases in %s: %s" % (args.lane, ", ".join(sorted(unknown))))
            return 2
        cases = [c for c in cases if c["id"] in wanted]
    outdir = args.out or os.path.join(ROOT, "build", "conformance")
    logdir = os.path.join(outdir, "logs-" + args.lane + "-" + datetime.datetime.now().strftime("%Y%m%d-%H%M%S"))
    os.makedirs(logdir, exist_ok=True)
    env = capture_environment()
    env["lane"] = args.lane
    expected_map = load_expected().get("cases", {})
    results = {}
    gate_exit_status = None

    if args.lane == "host":
        if not args.skip_gate:
            gate_log = os.path.join(logdir, "make-test-gate.log")
            with open(gate_log, "wb") as log:
                gate_exit_status, dt = sh("make test", timeout=3600, log=log)
            print("make test gate: %s (%.0fs)" % ("pass" if gate_exit_status == 0 else "FAIL", dt))
        for c in cases:
            if gate_exit_status:
                st, dt, logpath, note = "error", 0, gate_log, "make test gate failed"
            else:
                st, dt, logpath, note = run_host(c, logdir, env, args.skip_gate)
            results[c["id"]] = {"status": st, "duration": round(dt, 3), "log": logpath, "note": note}
            print("%-52s %s" % (c["id"], st))
    elif args.lane == "metal-host":
        for c in cases:
            st, dt, logpath, note = run_shell(c, logdir, env)
            results[c["id"]] = {"status": st, "duration": round(dt, 3), "log": logpath, "note": note}
            print("%-52s %s" % (c["id"], st))
    elif args.lane == "software-vulkan":
        results, gate_exit_status = run_software_vulkan(cases, logdir, env, set(args.case or []))
        for c in cases:
            print("%-52s %s" % (c["id"], results[c["id"]]["status"]))
    elif args.lane == "hardware-offscreen":
        results, gate_exit_status = run_hardware_offscreen(cases, logdir, env, set(args.case or []), args.build_dir)
        for c in cases:
            if c["id"] in results:
                print("%-52s %s" % (c["id"], results[c["id"]]["status"]))
    elif args.lane == "hardware-integration":
        if not args.i_know:
            print("hardware-integration cases are manual bench work; rerun with --i-know on the RX 7600 bench")
            return 2
        for c in cases:
            if "shell" not in c["run"]:
                results[c["id"]] = {"status": "skip", "duration": 0, "log": None, "note": c["run"].get("shell", "documentation entry")}
                continue
            st, dt, logpath, note = run_shell(c, logdir, env)
            results[c["id"]] = {"status": st, "duration": round(dt, 3), "log": logpath, "note": note}
    else:
        print("unknown lane", args.lane)
        return 2

    path, deviations = write_results(args.lane, outdir, env, results, expected_map, gate_exit_status)
    counts = {}
    for r in results.values():
        counts[r["status"]] = counts.get(r["status"], 0) + 1
    print("\n%s: %s" % (args.lane, " ".join("%s=%d" % (k, v) for k, v in sorted(counts.items()))))
    print("results: " + path)
    if gate_exit_status:
        print("%s gate exited with status %d" % (args.lane, gate_exit_status))
    if deviations:
        print("deviations from expected/v1.json:")
        for cid, got, want in deviations:
            print("  %-50s got=%s expected=%s" % (cid, got, want))
        return 1
    return 1 if gate_exit_status or counts.get("fail") or counts.get("error") else 0


def percentile(values, q):
    if not values:
        return 0.0
    values = sorted(values)
    return values[min(len(values) - 1, int(len(values) * q))]


def cmd_metrics(args):
    """Hardware baseline: submit/fence latency percentiles from the pipeline trace of
    defined workloads, plus the probe's VM/VRAM/IRQ facts.  RX 7600 only (E3)."""
    outdir = os.path.abspath(args.out or os.path.join(ROOT, "build", "conformance"))
    os.makedirs(outdir, exist_ok=True)
    env = capture_environment()
    env["lane"] = "hardware-offscreen"
    metrics = {"environment": env, "workloads": {}}

    build_dir = os.path.abspath(os.path.join(ROOT, args.build_dir))
    bundle = offscreen_bundle(build_dir)
    vkdir = os.path.join(bundle, "Contents", "Resources", "vk")
    harness = os.path.join(build_dir, "mtl_init_harness")
    record_offscreen_artifacts(env, build_dir)
    for name in ("harness", "plugin", "icd", "translator"):
        if not env[f"{name}_sha256"]:
            print(f"missing {env[f'{name}_sha256_path']}; build the paired offscreen bundle and harness first")
            return 2

    workloads = [
        ("compute-submit", {"RN_COMPUTE_TEST": "1"}, 5),
        ("blit-transfer", {"RN_BLIT_TEST": "1"}, 5),
        ("client-texture-upload", {"RN_CLIENT_TEXTURE_TEST": "1", "RN_MTL_CLIENT_TEXTURE_SAMPLE": "0"}, 3),
    ]
    stamp = datetime.datetime.now().strftime("%Y%m%d-%H%M%S")
    logdir = os.path.join(outdir, f"metrics-{stamp}-logs")
    os.makedirs(logdir)
    cmd = f"{shlex.quote(harness)} {shlex.quote(bundle)}"
    metrics["runs"] = []
    all_samples = {}
    for name, extra, reps in workloads:
        for rep in range(1, reps + 1):
            prefix = os.path.join(logdir, f"{name}-{rep}")
            trace = prefix + ".trace"
            logpath = prefix + ".log"
            e = dict(os.environ, **extra)
            e.update(RN_METAL_COMPUTE="1", RN_PROFILE_PIPELINE="1", RN_PROFILE_TRACE_FILE=trace, RN_VK_DIR=vkdir)
            with open(logpath, "wb") as log:
                rc, dt = sh(cmd, env=e, timeout=120, log=log)
            run = {"workload": name, "iteration": rep, "exit_status": rc, "duration": round(dt, 3),
                   "log": logpath, "trace": trace}
            metrics["runs"].append(run)
            if rc:
                run["error"] = f"workload exited with status {rc}"
                continue
            samples = {}
            if os.path.exists(trace):
                with open(trace, errors="replace") as lines:
                    for line in lines:
                        match = re.match(r"rn_pipeline stage=(\S+) path=(\S+) ns=(\d+)", line)
                        if match:
                            samples.setdefault(match[1], []).append(int(match[3]))
            if not samples:
                run["error"] = "workload emitted no timing samples"
                continue
            for stage, durations in samples.items():
                all_samples.setdefault(name, {}).setdefault(stage, []).extend(durations)
    for name, stages in all_samples.items():
        metrics["workloads"][name] = {
            stage: {
                "count": len(samples),
                "p50_us": round(percentile(samples, 0.50) / 1e3, 1),
                "p95_us": round(percentile(samples, 0.95) / 1e3, 1),
                "p99_us": round(percentile(samples, 0.99) / 1e3, 1),
                "max_us": round(max(samples) / 1e3, 1),
            }
            for stage, samples in sorted(stages.items())
        }
    # Probe facts: VM/VRAM/IRQ counters as the kernel publishes them (read-only).
    try:
        out = subprocess.check_output("ioreg -rn RedNaviProbe -l -w0 2>/dev/null | grep -E 'navi33-vm|navi33-vram|navi33-irq' | head -12 || true", shell=True).decode()
        metrics["probe_facts_excerpt"] = out.strip() or None
    except Exception:
        metrics["probe_facts_excerpt"] = None
    path = os.path.join(outdir, "metrics-%s.json" % stamp)
    with open(path, "w") as f:
        json.dump(metrics, f, indent=2)
    print("metrics: " + path)
    for name, stages in metrics["workloads"].items():
        for stage, s in stages.items():
            print("%-24s %-24s count=%-4d p50=%.1fus p95=%.1fus p99=%.1fus" % (name, stage, s["count"], s["p50_us"], s["p95_us"], s["p99_us"]))
    failures = [run for run in metrics["runs"] if "error" in run]
    for run in failures:
        print(f"{run['workload']} iteration {run['iteration']}: {run['error']} ({run['log']})")
    return int(bool(failures))


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = ap.add_subparsers(dest="cmd", required=True)
    lp = sub.add_parser("list")
    lp.add_argument("--lane")
    lp.add_argument("--area")
    vp = sub.add_parser("validate")
    rp = sub.add_parser("run")
    rp.add_argument("--lane", required=True)
    rp.add_argument("--case", action="append")
    rp.add_argument("--out")
    rp.add_argument("--build-dir", default="build/Release", help="Output directory for hardware-offscreen")
    rp.add_argument("--skip-gate", action="store_true")
    rp.add_argument("--i-know", action="store_true")
    mp = sub.add_parser("metrics")
    mp.add_argument("--build-dir", default="build/Release", help="Path to the offscreen build directory")
    mp.add_argument("--out")
    args = ap.parse_args()
    if args.cmd == "list":
        return cmd_list(args)
    if args.cmd == "validate":
        return cmd_validate()
    if args.cmd == "run":
        return cmd_run(args)
    if args.cmd == "metrics":
        return cmd_metrics(args)
    return 2


if __name__ == "__main__":
    sys.exit(main())
