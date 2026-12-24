#!/bin/sh
# Where the window server spends a frame, taken from the running window server: it is not restarted, not
# signalled and its environment is not changed.
#
#   sh scripts/rn_ws_profile.sh [seconds] [--sample] [--dry-run]
#
# Run it as the logged-in user, not with sudo: it asks for the password itself, because spindump needs root
# and the files should stay yours. During the countdown get ready, and for the given seconds (20 by default)
# do what feels slow: minimize and restore windows, switch windows, enter and leave Mission Control.
#
# What it takes:
#   spindump of the window server only, every 2 ms, user and kernel stacks (the kernel takes the stacks; the
#     window server is not suspended);
#   the flip counters of the display for the same seconds, about 20 times a second (registry reads);
#   with --sample, a second window of the same length with sample(1), which suspends the window server for a
#     moment at every sample and makes the desktop slower while it runs. Leave it out unless spindump was not
#     enough.
#
# A pipeline trace (RN_PROFILE_PIPELINE) is a different measurement: the variable only reaches a window server
# that is started after it is set, and logging out does not start a new one here. This script does not do that.
set -eu

SECS=20
SAMPLE=0
DRY=0
for arg in "$@"; do
    case "$arg" in
        --sample) SAMPLE=1 ;;
        --dry-run) DRY=1 ;;
        ''|*[!0-9]*) echo "usage: sh scripts/rn_ws_profile.sh [seconds] [--sample] [--dry-run]" >&2; exit 2 ;;
        *) SECS=$arg ;;
    esac
done
[ "$SECS" -ge 3 ] && [ "$SECS" -le 120 ] || { echo "seconds: 3 to 120" >&2; exit 2; }
[ "$(id -u)" != 0 ] || { echo "run it as the logged-in user, without sudo" >&2; exit 1; }

HERE=$(cd "$(dirname "$0")/.." && pwd)
PID=$(/usr/bin/pgrep -x WindowServer | /usr/bin/head -1 || true)
[ -n "$PID" ] || { echo "no window server" >&2; exit 1; }
OUT=$HERE/build/ws-profile-$(date '+%Y%m%d-%H%M%S')
mkdir -p "$OUT"

# What was measured: the reports mean nothing without the build they came from.
{
    echo "date $(date '+%Y-%m-%d %H:%M:%S %z')"
    echo "os $(/usr/bin/sw_vers -productVersion) $(/usr/bin/sw_vers -buildVersion)"
    echo "windowserver_pid $PID"
    echo "seconds $SECS"
    echo "plugin_sha256 $(/usr/bin/shasum -a 256 /Library/GPUBundles/RedNaviMTLDriver.bundle/Contents/MacOS/RedNaviMTLDriver 2>/dev/null | /usr/bin/cut -d' ' -f1)"
    echo "boot_args $(/usr/sbin/sysctl -n kern.bootargs 2>/dev/null)"
    /usr/sbin/kextstat 2>/dev/null | /usr/bin/awk '/rednavi/ {print "kext", $6, $7, $8}'
    /usr/sbin/ioreg -r -c RedNaviProbe -d1 -w0 2>/dev/null \
        | /usr/bin/grep -o -E '"navi33-(smu-gov|shared-surfaces|scan-takeover|present-pacing)" = \{[^}]*\}' || true
} > "$OUT/manifest.txt"

pacing() {      # $1 seconds, $2 file
    /usr/bin/python3 - "$1" "$2" <<'PY'
import json, re, subprocess, sys, time
H = ['anim_le_10_5ms', 'anim_10_5_12ms', 'anim_12_16_7ms', 'anim_16_7_25ms', 'anim_gt_25ms']
def group(text, name):
    m = re.search(r'"%s" = \{([^}]*)\}' % name, text)
    out = {}
    if m:
        for pair in m.group(1).split(','):
            key, _, value = pair.partition('=')
            try:
                out[key.strip('"')] = int(value)
            except ValueError:
                pass
    return out
end = time.time() + float(sys.argv[1])
with open(sys.argv[2], 'w') as f:
    while time.time() < end:
        text = subprocess.run(['/usr/sbin/ioreg', '-r', '-c', 'RedNaviProbe', '-d1', '-w0'], capture_output=True, text=True).stdout
        sc, pp, gv = group(text, 'navi33-scan-takeover'), group(text, 'navi33-present-pacing'), group(text, 'navi33-smu-gov')
        f.write(json.dumps({'t': time.time(), 'h': [sc.get(k, 0) for k in H], 'frames': pp.get('new_frames', 0),
                            'vbl': pp.get('vblanks', 0), 'mhz': gv.get('target_mhz'), 'busy': gv.get('busy_pct'),
                            'bad': sc.get('present_misses', 0) + sc.get('lease_misses', 0) + sc.get('superseded', 0)}) + '\n')
        f.flush()
        time.sleep(0.01)
PY
}

countdown() {
    echo
    echo "In 5 seconds, for $SECS seconds: minimize and restore windows, switch windows, Mission Control."
    for n in 5 4 3 2 1; do printf '%s ' "$n"; sleep 1; done
    echo "go"
}

if [ "$DRY" = 1 ]; then
    echo "dry run: no spindump, no sample; only the flip counters for $SECS seconds"
    pacing "$SECS" "$OUT/pacing.jsonl"
    echo "the files are in $OUT"
    exit 0
fi

echo "spindump needs root; the password is asked for once."
/usr/bin/sudo -v

countdown
pacing "$SECS" "$OUT/pacing.jsonl" &
PACING=$!
# The directory form of -o: spindump names the file itself.
/usr/bin/sudo /usr/sbin/spindump "$PID" "$SECS" 2 -onlyTarget -aggregateCallTreesByThread \
    -noProcessingWhileSampling -o "$OUT" || echo "spindump failed"
wait "$PACING" 2>/dev/null || true
echo "done sampling; you can stop."

HEAVY=$(/bin/ls -t "$OUT"/*.spindump.txt 2>/dev/null | /usr/bin/head -1 || true)
if [ -n "$HEAVY" ]; then
    /usr/bin/sudo /bin/mv "$HEAVY" "$OUT/spindump-heavy.txt"
    # The same samples in the order they happened: which frames a slow refresh was made of. It is re-reported
    # from the binary part of the first report; a failure here loses nothing.
    mkdir -p "$OUT/timeline"
    /usr/bin/sudo /usr/sbin/spindump -i "$OUT/spindump-heavy.txt" -timeline -timelimit 180 -o "$OUT/timeline" >/dev/null 2>&1 \
        || echo "the timeline report could not be made (the heavy report is enough to start with)"
fi

if [ "$SAMPLE" = 1 ]; then
    echo
    echo "Second window, with sample(1): the desktop is slower while it runs."
    countdown
    pacing "$SECS" "$OUT/pacing-sample.jsonl" &
    PACING=$!
    /usr/bin/sudo /usr/bin/sample "$PID" "$SECS" 1 -mayDie -file "$OUT/sample.txt" >/dev/null 2>&1 || echo "sample failed"
    wait "$PACING" 2>/dev/null || true
fi

/usr/bin/sudo /usr/sbin/chown -R "$(id -u):$(id -g)" "$OUT"
/bin/chmod -R u+rw "$OUT"

if [ -f "$OUT/spindump-heavy.txt" ]; then
    /usr/bin/python3 "$HERE/tools/rn_ws_profile_summary.py" "$OUT/spindump-heavy.txt" --pacing "$OUT/pacing.jsonl" \
        > "$OUT/summary.txt" 2>&1 || true
    /usr/bin/sed -n 1,40p "$OUT/summary.txt"
fi
echo
echo "the files are in $OUT"
