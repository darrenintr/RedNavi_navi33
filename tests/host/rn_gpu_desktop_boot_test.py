"""Verify boot GPU switch loginwindow coordination and cold-boot recovery."""
import json
import os
import stat
import subprocess
import sys
import tempfile
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parents[2]
SCRIPT = REPO_ROOT / "scripts" / "rn_gpu_desktop_boot.sh"


STUB_SCRIPT = """#!/usr/bin/env python3
import json
import os
import sys

state_path = os.environ["MOCK_STATE"]
tool = os.path.basename(sys.argv[0])
args = sys.argv[1:]

with open(state_path, "r", encoding="utf-8") as f:
    state = json.load(f)


def save():
    with open(state_path, "w", encoding="utf-8") as f:
        json.dump(state, f)


def apply_events():
    events = state.get("events", [])
    remaining = []
    for ev in events:
        if ev.get("at_sleep") is not None and state["sleep_calls"] >= ev["at_sleep"]:
            for k, v in ev.get("set", {}).items():
                state[k] = v
        else:
            remaining.append(ev)
    state["events"] = remaining


if tool == "ioreg":
    if "RedNaviAccel2" in args:
        if state.get("accel_ready", True):
            flips = state.get("flips")
            if state.get("flips_step_on_read"):
                if flips is not None:
                    state["flips"] = flips + state["flips_step_on_read"]
                    flips = state["flips"]
            lines = [
                '+-o RedNaviAccel2  <class RedNaviAccel2, id 0x1, registered, matched, active, busy 0, retain 7>',
                '    "rednavi-accel2-display-test-requested" = Yes',
            ]
            if flips is not None:
                lines.append(f'    "rednavi-accel2-dcn-flips" = {flips}')
            print("\\n".join(lines))
    elif "RedNaviProbe" in args:
        if state.get("direct_capable", True):
            print('    "rednavi-dcn-direct-capable" = Yes')
    save()
elif tool == "sysctl":
    print("rednavi_accel2_force_ready=1 rednavi_accel2_delay=1")
elif tool == "kmutil":
    print("org.rednavi.RedNavi (1.0)")
elif tool == "defaults":
    state["defaults_calls"].append(args)
    save()
elif tool == "selftest":
    print("rn_mtl_selftest: PASS" if state.get("selftest_rc", 0) == 0 else "rn_mtl_selftest: FAIL")
    sys.exit(state.get("selftest_rc", 0))
elif tool == "pgrep":
    name = args[-1]
    pids = state["procs"].get(name, [])
    if pids:
        print("\\n".join(str(p) for p in pids))
    else:
        sys.exit(1)
elif tool == "ps":
    pid = int(args[-1])
    uid = state["uids"].get(str(pid))
    if uid is None:
        sys.exit(1)
    print(f"  {uid}")
elif tool == "kill":
    sig = args[0]
    pid = int(args[1])
    state["kill_calls"].append([sig, pid])
    alive = any(pid in pids for pids in state["procs"].values())
    if sig == "-0":
        save()
        sys.exit(0 if alive else 1)
    if sig == "-9":
        for name, pids in state["procs"].items():
            if pid in pids:
                state["procs"][name] = [p for p in pids if p != pid]
        on_kill = state.get("on_kill", {}).get(str(pid))
        if on_kill:
            for k, v in on_kill.items():
                state[k] = v
        save()
elif tool == "killall":
    state["killall_calls"].append({"args": args, "sleep_calls": state["sleep_calls"], "procs": dict(state["procs"])})
    on_killall = state.get("on_killall")
    if on_killall:
        for k, v in on_killall.items():
            state[k] = v
    save()
elif tool == "sleep":
    state["sleep_calls"] += 1
    apply_events()
    if state.get("flips_step_on_sleep") and state.get("flips") is not None:
        state["flips"] += state["flips_step_on_sleep"]
    save()
elif tool == "sync":
    pass
else:
    sys.stderr.write(f"unexpected stub {tool}\\n")
    sys.exit(2)
"""


def run_case(initial_state, extra_env=None, setup_fn=None):
    with tempfile.TemporaryDirectory() as td:
        tmp = Path(td)
        bin_dir = tmp / "bin"
        bin_dir.mkdir()
        vk_dir = tmp / "vk"
        vk_dir.mkdir()
        (vk_dir / "libvulkan_radeon.dylib").write_bytes(b"stub")

        stub_names = [
            "ioreg", "sysctl", "kmutil", "defaults", "selftest",
            "pgrep", "ps", "kill", "killall", "sleep", "sync",
        ]
        for name in stub_names:
            p = bin_dir / name
            p.write_text(STUB_SCRIPT, encoding="utf-8")
            p.chmod(0o755)
        (vk_dir / "libvulkan_radeon.dylib").chmod(0o644)

        state = {
            "procs": {"WindowServer": [164], "loginwindow": [169], "SecurityAgent": [250]},
            "uids": {"169": 0, "939": 0},
            "flips": None,
            "flips_step_on_read": 0,
            "flips_step_on_sleep": 0,
            "sleep_calls": 0,
            "events": [],
            "defaults_calls": [],
            "kill_calls": [],
            "killall_calls": [],
        }
        state.update(initial_state)

        state_path = tmp / "state.json"
        state_path.write_text(json.dumps(state), encoding="utf-8")

        log_path = tmp / "boot-gpu.log"
        failed_gate = tmp / "failed-gate"
        direct_gate = tmp / "direct-gate"
        off_gate = tmp / "off-gate"
        state_file = tmp / "state-file"
        requested_log = tmp / "requested.log"
        paths = {
            "tmp": tmp,
            "bin_dir": bin_dir,
            "vk_dir": vk_dir,
            "log": log_path,
            "failed_gate": failed_gate,
            "direct_gate": direct_gate,
            "off_gate": off_gate,
            "state_file": state_file,
            "requested_log": requested_log,
        }
        if setup_fn is not None:
            setup_fn(paths)

        env = os.environ.copy()
        env.update({
            "MOCK_STATE": str(state_path),
            "RN_BOOT_GPU_LOG": str(log_path),
            "RN_BOOT_GPU_DOMAIN": str(tmp / "CoreDisplay"),
            "RN_BOOT_GPU_OFF_GATE": str(off_gate),
            "RN_BOOT_GPU_DIRECT_GATE": str(direct_gate),
            "RN_BOOT_GPU_FAILED_GATE": str(failed_gate),
            "RN_BOOT_GPU_STATE_FILE": str(state_file),
            "RN_BOOT_GPU_REQUESTED_LOG": str(requested_log),
            "RN_BOOT_GPU_SELFTEST": str(bin_dir / "selftest"),
            "RN_BOOT_GPU_RADV": str(vk_dir),
            "RN_BOOT_GPU_LIMIT": "5",
            "RN_BOOT_GPU_POLL": "1",
            "RN_BOOT_GPU_LW_PRE_WAIT": "6",
            "RN_BOOT_GPU_LW_SETTLE": "1",
            "RN_BOOT_GPU_WS_RESPAWN_WAIT": "5",
            "RN_BOOT_GPU_LW_RESTART_WAIT": "3",
            "RN_BOOT_GPU_LW_RESPAWN_WAIT": "4",
            "RN_BOOT_GPU_CONFIRM_ITER": "4",
            "RN_BOOT_GPU_CONFIRM_PRE_SLEEP": "1",
            "RN_BOOT_GPU_CONFIRM_SPAN_SLEEP": "1",
            "RN_BOOT_GPU_DEFAULTS": str(bin_dir / "defaults"),
            "RN_BOOT_GPU_IOREG": str(bin_dir / "ioreg"),
            "RN_BOOT_GPU_SYSCTL": str(bin_dir / "sysctl"),
            "RN_BOOT_GPU_KMUTIL": str(bin_dir / "kmutil"),
            "RN_BOOT_GPU_PGREP": str(bin_dir / "pgrep"),
            "RN_BOOT_GPU_PS": str(bin_dir / "ps"),
            "RN_BOOT_GPU_KILL": str(bin_dir / "kill"),
            "RN_BOOT_GPU_KILLALL": str(bin_dir / "killall"),
            "RN_BOOT_GPU_SYNC": str(bin_dir / "sync"),
            "RN_BOOT_GPU_SLEEP": str(bin_dir / "sleep"),
        })
        if extra_env:
            env.update(extra_env)

        proc = subprocess.run(
            ["/bin/sh", str(SCRIPT)],
            env=env,
            capture_output=True,
            text=True,
            check=False,
        )
        assert proc.returncode == 0, f"rc={proc.returncode}\nstdout={proc.stdout}\nstderr={proc.stderr}"

        final_state = json.loads(state_path.read_text(encoding="utf-8"))
        log_text = log_path.read_text(encoding="utf-8") if log_path.exists() and not log_path.is_symlink() else ""
        modes = {}
        for k, p in [("log", log_path), ("failed_gate", failed_gate), ("direct_gate", direct_gate), ("requested_log", requested_log)]:
            if p.exists() and not p.is_symlink():
                modes[k] = stat.S_IMODE(p.lstat().st_mode)
        extra = {}
        target = tmp / "victim.txt"
        if target.exists():
            extra["victim"] = target.read_text(encoding="utf-8")
        return {
            "state": final_state,
            "log": log_text,
            "failed_gate": failed_gate.exists() or failed_gate.is_symlink(),
            "direct_gate": direct_gate.exists() or direct_gate.is_symlink(),
            "modes": modes,
            "extra": extra,
        }


def test_cold_boot_waits_for_security_agent():
    res = run_case({
        "procs": {"WindowServer": [164], "loginwindow": [169], "SecurityAgent": []},
        "events": [
            {"at_sleep": 3, "set": {"procs": {"WindowServer": [164], "loginwindow": [169], "SecurityAgent": [250]}}},
        ],
        "on_killall": {
            "procs": {"WindowServer": [888], "loginwindow": [939], "SecurityAgent": [950]},
            "flips": 10,
            "flips_step_on_sleep": 15,
        },
    })
    assert not res["failed_gate"], res["log"]
    assert res["direct_gate"], res["log"]
    assert len(res["state"]["killall_calls"]) == 1
    # 3 polls waiting for SecurityAgent + 1 settle sleep = 4 sleeps before killall.
    assert res["state"]["killall_calls"][0]["sleep_calls"] == 4, res["state"]["killall_calls"]
    assert res["state"]["killall_calls"][0]["procs"]["SecurityAgent"] == [250]
    assert not [c for c in res["state"]["kill_calls"] if c[0] == "-9"]
    assert "loginwindow restarted cleanly (169 -> 939)" in res["log"]


def test_cold_boot_recycles_orphaned_loginwindow():
    res = run_case({
        "procs": {"WindowServer": [164], "loginwindow": [169], "SecurityAgent": [250]},
        "on_killall": {
            # Replacement WindowServer starts and advances flips on the black screen,
            # while old loginwindow 169 stays alive with stale SecurityAgent 891.
            "procs": {"WindowServer": [888], "loginwindow": [169], "SecurityAgent": [891]},
            "flips": 40,
            "flips_step_on_sleep": 0,
        },
        "on_kill": {
            "169": {
                "procs": {"WindowServer": [888], "loginwindow": [939], "SecurityAgent": [891]},
                "flips": 75,
            },
        },
    })
    assert not res["failed_gate"], res["log"]
    assert res["direct_gate"], res["log"]
    kills = [c for c in res["state"]["kill_calls"] if c[0] == "-9"]
    assert kills == [["-9", 169], ["-9", 891]], kills
    assert "recycling orphaned loginwindow" in res["log"]
    assert "loginwindow recovered (169 -> 939)" in res["log"]
    assert "the desktop of the card is up" in res["log"]


def test_recycled_loginwindow_requires_post_recycle_flips():
    res = run_case({
        "procs": {"WindowServer": [164], "loginwindow": [169], "SecurityAgent": [250]},
        "on_killall": {
            # Black-screen WindowServer produced 40 flips before recycle.
            "procs": {"WindowServer": [888], "loginwindow": [169], "SecurityAgent": [891]},
            "flips": 40,
            "flips_step_on_sleep": 0,
        },
        "on_kill": {
            "169": {
                # Respawns loginwindow, but WindowServer produces zero new flips afterwards.
                "procs": {"WindowServer": [888], "loginwindow": [939], "SecurityAgent": [891]},
                "flips": 40,
            },
        },
    })
    assert res["failed_gate"], res["log"]
    assert not res["direct_gate"], res["log"]
    assert "the display of the card did not come up" in res["log"]


def test_warm_boot_clean_restart():
    res = run_case({
        "on_killall": {
            "procs": {"WindowServer": [888], "loginwindow": [939], "SecurityAgent": [950]},
            "flips": 20,
            "flips_step_on_sleep": 10,
        },
    })
    assert not res["failed_gate"], res["log"]
    assert res["direct_gate"], res["log"]
    assert not [c for c in res["state"]["kill_calls"] if c[0] == "-9"]
    assert "loginwindow restarted cleanly (169 -> 939)" in res["log"]
    assert "the desktop of the card is up" in res["log"]


def test_static_login_screen_flips_above_baseline():
    res = run_case({
        "on_killall": {
            # Flips jumped to 60 right after switch, then screen stayed idle (a == b == 60).
            "procs": {"WindowServer": [888], "loginwindow": [939], "SecurityAgent": [950]},
            "flips": 60,
            "flips_step_on_sleep": 0,
        },
    })
    assert not res["failed_gate"], res["log"]
    assert res["direct_gate"], res["log"]
    assert "the desktop of the card is up" in res["log"]


def test_missing_loginwindow_blocks_false_positive_even_with_flips():
    res = run_case({
        "on_killall": {
            "procs": {"WindowServer": [888], "loginwindow": [169], "SecurityAgent": [891]},
            "flips": 10,
            "flips_step_on_sleep": 20,
        },
        # Killing 169 does NOT respawn a new loginwindow (procs.loginwindow becomes []).
    })
    assert res["failed_gate"], res["log"]
    assert not res["direct_gate"], res["log"]
    assert "did not respawn" in res["log"]
    assert "the display of the card did not come up" in res["log"]
    # Final defaults writes must turn CoreDisplay switches back off.
    last_writes = [c[-1] for c in res["state"]["defaults_calls"][-5:]]
    assert last_writes == ["false"] * 5, last_writes


def test_non_root_loginwindow_is_never_force_killed():
    res = run_case({
        "uids": {"169": 501},
        "on_killall": {
            "procs": {"WindowServer": [888], "loginwindow": [169], "SecurityAgent": []},
            "flips": 30,
            "flips_step_on_sleep": 5,
        },
    })
    assert not res["failed_gate"], res["log"]
    assert not [c for c in res["state"]["kill_calls"] if c[0] == "-9"]
    assert "owned by uid 501: not force-killing" in res["log"]


def test_already_running_gpu_desktop_untouched():
    res = run_case({
        "flips": 10,
        "flips_step_on_sleep": 15,
    })
    assert not res["failed_gate"], res["log"]
    assert res["state"]["killall_calls"] == []
    assert res["state"]["kill_calls"] == []
    assert "the desktop of the card is already up" in res["log"]


def test_state_files_use_non_writable_0644_modes():
    res = run_case({
        "on_killall": {
            "procs": {"WindowServer": [888], "loginwindow": [939], "SecurityAgent": [950]},
            "flips": 20,
            "flips_step_on_sleep": 10,
        },
    })
    assert not res["failed_gate"], res["log"]
    assert res["direct_gate"], res["log"]
    for key in ("log", "direct_gate", "requested_log"):
        mode = res["modes"][key]
        assert mode == 0o644, f"{key} mode={oct(mode)}"


def test_hostile_symlinks_never_overwrite_targets_and_abort_switch():
    # 1. Symlink at DIRECT_GATE aborts switch before killing WindowServer and leaves victim intact.
    def setup_direct_link(paths):
        victim = paths["tmp"] / "victim.txt"
        victim.write_text("UNTOUCHED", encoding="utf-8")
        paths["direct_gate"].symlink_to(victim)

    res = run_case({}, setup_fn=setup_direct_link)
    assert res["extra"]["victim"] == "UNTOUCHED"
    assert res["state"]["killall_calls"] == []
    assert "refusing unsafe direct-gate path" in res["log"]
    last_writes = [c[-1] for c in res["state"]["defaults_calls"][-5:]]
    assert last_writes == ["false"] * 5, last_writes

    # 2. Symlink at FAILED_GATE stays on software desktop and never leaks target contents.
    def setup_failed_link(paths):
        victim = paths["tmp"] / "victim.txt"
        victim.write_text("SECRET_CONTENT", encoding="utf-8")
        paths["failed_gate"].symlink_to(victim)

    res2 = run_case({}, setup_fn=setup_failed_link)
    assert res2["extra"]["victim"] == "SECRET_CONTENT"
    assert res2["state"]["killall_calls"] == []
    assert "SECRET_CONTENT" not in res2["log"]
    assert "untrusted gate file" in res2["log"]

    # 3. Symlink at LOG and REQUESTED_LOG must never append to victim file.
    def setup_log_links(paths):
        victim = paths["tmp"] / "victim.txt"
        victim.write_text("UNTOUCHED", encoding="utf-8")
        paths["log"].symlink_to(victim)
        paths["requested_log"].symlink_to(victim)

    res3 = run_case({
        "on_killall": {
            "procs": {"WindowServer": [888], "loginwindow": [939], "SecurityAgent": [950]},
            "flips": 20,
            "flips_step_on_sleep": 10,
        },
    }, setup_fn=setup_log_links)
    assert res3["extra"]["victim"] == "UNTOUCHED"


def test_no_candidate_timeout_and_selftest_failure_stay_on_software():
    # Accelerator never registers (no candidate): timeout -> software desktop, no killall.
    res = run_case({"accel_ready": False}, extra_env={"RN_BOOT_GPU_LIMIT": "2"})
    assert res["state"]["killall_calls"] == []
    assert not res["direct_gate"]
    assert "did not register in 2 s" in res["log"]
    last_writes = [c[-1] for c in res["state"]["defaults_calls"][-5:]]
    assert last_writes == ["false"] * 5, last_writes

    # RADV selftest fails -> software desktop, no killall.
    res2 = run_case({"selftest_rc": 1})
    assert res2["state"]["killall_calls"] == []
    assert not res2["direct_gate"]
    assert "did not complete a compute dispatch" in res2["log"]

    # World-writable selftest binary -> rejected as untrusted.
    def make_writable_selftest(paths):
        (paths["bin_dir"] / "selftest").chmod(0o777)

    res3 = run_case({}, setup_fn=make_writable_selftest)
    assert res3["state"]["killall_calls"] == []
    assert "missing or untrusted" in res3["log"]


def test_windowserver_respawn_failure_rolls_back_with_failed_gate():
    res = run_case({
        "on_killall": {
            "procs": {"WindowServer": [], "loginwindow": [939], "SecurityAgent": [950]},
            "flips": 0,
        },
    })
    assert res["failed_gate"], res["log"]
    assert res["modes"]["failed_gate"] == 0o644
    assert not res["direct_gate"], res["log"]
    assert "did not appear" in res["log"]
    assert "the display of the card did not come up" in res["log"]
    last_writes = [c[-1] for c in res["state"]["defaults_calls"][-5:]]
    assert last_writes == ["false"] * 5, last_writes


def test_off_gate_leaves_software_desktop_untouched():
    def create_off_gate(paths):
        paths["off_gate"].write_text("", encoding="utf-8")

    res = run_case({}, setup_fn=create_off_gate)
    assert res["state"]["killall_calls"] == []
    assert not res["direct_gate"]
    assert "the off gate is there" in res["log"]


if __name__ == "__main__":
    tests = [
        test_cold_boot_waits_for_security_agent,
        test_cold_boot_recycles_orphaned_loginwindow,
        test_recycled_loginwindow_requires_post_recycle_flips,
        test_warm_boot_clean_restart,
        test_static_login_screen_flips_above_baseline,
        test_missing_loginwindow_blocks_false_positive_even_with_flips,
        test_non_root_loginwindow_is_never_force_killed,
        test_already_running_gpu_desktop_untouched,
        test_state_files_use_non_writable_0644_modes,
        test_hostile_symlinks_never_overwrite_targets_and_abort_switch,
        test_no_candidate_timeout_and_selftest_failure_stay_on_software,
        test_windowserver_respawn_failure_rolls_back_with_failed_gate,
        test_off_gate_leaves_software_desktop_untouched,
    ]
    for fn in tests:
        fn()
    print(f"boot GPU switch tests ({len(tests)}/{len(tests)}): PASS")
