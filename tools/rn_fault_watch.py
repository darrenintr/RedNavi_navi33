#!/usr/bin/env python3
# Samples the state of the card that the probe publishes, and writes down what changed.
#
# The plug-in of the window server dies with the window server, and the latches of the card die with the machine, so the one that
# watches has to be a program of its own that writes to the disk as it goes. This is that program: it runs every few seconds, it appends
# one line to a log, and when the state of the card changes it writes the whole register of the probe to a file of its own.
#
#   python3 tools/rn_fault_watch.py [--once]
#
# The log is /Users/Shared/rednavi-live/fault-watch.log, the snapshots are in the same directory.
import os
import re
import subprocess
import sys
import time

LOG_DIR = "/Users/Shared/rednavi-live"
LOG = os.path.join(LOG_DIR, "fault-watch.log")
STATE = os.path.join(LOG_DIR, "fault-watch.state")

# The properties of the probe that say what the card did: the latches of the hub, of the graphics queue, the counters of the driver and
# the state of the virtual memory.
PROPS = ["navi33-mmhub-vm", "navi33-gfx-queue", "navi33-queue-stall", "navi33-vm", "navi33-dcn-state", "navi33-live-scanout"]
WATCHED = ["gfx_fault_status", "gfx_fault_addr_lo", "gfx_fault_addr_hi", "fault_status", "fault_addr_lo", "fault_addr_hi",
           "fault_clears", "stalls", "lost", "mes_resets", "refused_resets", "map_rollbacks", "map_rollback_pages",
           "vmid", "frame", "flip_pending", "live_valid", "offset_low", "bytes"]


def registry():
    try:
        out = subprocess.run(["/usr/sbin/ioreg", "-rn", "RedNaviProbe", "-d1", "-l", "-w0"],
                             capture_output=True, text=True, timeout=20).stdout
    except Exception:
        return ""
    return out


def props_of(text):
    """The dictionaries of the properties of the probe, one dict per property."""
    found = {}
    for name in PROPS:
        m = re.search(r'"%s" = \{([^}]*)\}' % re.escape(name), text)
        if not m:
            continue
        body = m.group(1)
        found[name] = dict(re.findall(r'"([^"]+)"=([^,}]+)', body))
    return found


def watched_of(props):
    out = {}
    for name, values in props.items():
        for key, value in values.items():
            if key in WATCHED:
                out["%s.%s" % (name, key)] = value
    return out


def main():
    text = registry()
    props = props_of(text)
    watched = watched_of(props)
    signature = " ".join("%s=%s" % (k, watched[k]) for k in sorted(watched))
    os.makedirs(LOG_DIR, exist_ok=True)
    stamp = time.strftime("%Y-%m-%d %H:%M:%S")
    with open(LOG, "a") as f:
        f.write("%s %s\n" % (stamp, signature or "no properties"))
    previous = ""
    if os.path.exists(STATE):
        try:
            previous = open(STATE).read().strip()
        except Exception:
            previous = ""
    if signature != previous:
        name = os.path.join(LOG_DIR, "fault-%s.txt" % time.strftime("%Y%m%d-%H%M%S"))
        with open(name, "w") as f:
            f.write(text)
        with open(STATE, "w") as f:
            f.write(signature + "\n")
        print("%s the state of the card changed: %s" % (stamp, name))
    return 0


if __name__ == "__main__":
    sys.exit(main())
