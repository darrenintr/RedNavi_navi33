"""Verify the public trace format and the default-off switch against the mock."""
import os
import subprocess
import sys


def run(profile):
    env = os.environ.copy()
    env.pop("RN_PROFILE_PIPELINE", None)
    if profile:
        env["RN_PROFILE_PIPELINE"] = "1"
    output = subprocess.run([sys.argv[1]], env=env, stderr=subprocess.PIPE, text=True)
    if output.returncode != 0:
        print(f"{sys.argv[1]} exited {output.returncode}; stderr follows:", file=sys.stderr)
        print(output.stderr, file=sys.stderr)
        sys.exit(1)
    return [dict(field.split("=") for field in line.split()[1:])
            for line in output.stderr.splitlines() if line.startswith("rn_pipeline ")]


assert not run(False)
events = run(True)
assert all(int(event["ns"]) >= 0 and int(event["bytes"]) >= 0 for event in events)


def outcomes(stage):
    return [(int(event["result"]), int(event["depth"])) for event in events if event["stage"] == stage and event["path"] != "render_async"]


assert outcomes("submit") == [(0, 1), (0, 2), (0, 1), (-2, 0), (0, 1), (0, 1)]
assert outcomes("fence_wait") == [(0, 0), (0, 0), (2, 1), (0, 0), (0, 0)]
assert outcomes("recovery_wait") == [(0, 0)]
assert outcomes("retire") == [(3, -1), (2, -1), (0, -1), (2, -1), (0, -1)]
assert len(outcomes("record")) == 4
assert [int(e["bytes"]) for e in events if e["stage"] == "readback_encode"] == [28] * 3
assert [(int(e["ns"]), int(e["bytes"])) for e in events if e["stage"] == "readback_gpu_sample"] == [(125, 28)] * 2
async_events = [e for e in events if e["path"] == "render_async"]
assert any(e["stage"] == "submit" and int(e["depth"]) == 2 for e in async_events)
assert any(e["stage"] == "recovery_wait" and int(e["result"]) == -1 for e in async_events)
assert [int(e["bytes"]) for e in events if e["stage"] == "upload_encode"] == [24]
print("opt-in trace, queue depth, fence outcomes and recovery: PASS")
