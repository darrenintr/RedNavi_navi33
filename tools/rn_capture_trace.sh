#!/bin/sh
# Which buffer does the capture path read? The program `screencapture` is run once
# while the window server and the capture itself are traced: the CoreDisplay calls,
# the IOPresentment calls, and the IOSurface calls with the surface they work on.
# Nothing is written to the system and nothing is stopped: the trace only reads.
#
# Run: sudo sh tools/rn_capture_trace.sh /absolute/output/directory
set -eu
OUT=${1:?usage: rn_capture_trace.sh /absolute/output/directory}
case "$OUT" in /*) ;; *) echo 'output directory must be absolute' >&2; exit 2;; esac
[ -d "$OUT" ] || { echo 'create the output directory before running' >&2; exit 2; }
[ "$(id -u)" = 0 ] || { echo 'run with sudo: the trace needs it' >&2; exit 1; }
date '+%Y-%m-%d %H:%M:%S' > "$OUT/time.txt"

# The capture program itself: the surfaces it touches. The command is written into
# a script of its own, because dtrace reads the options after -c as its own.
cat > "$OUT/run-capture.sh" <<EOF
#!/bin/sh
exec /usr/sbin/screencapture -x -t png "$OUT/capture2.png"
EOF
chmod +x "$OUT/run-capture.sh"

# The window server while the capture runs. The trace has to survive the window
# server: if it is restarted while the trace runs, the trace ends with it.
PID=$(pgrep -x WindowServer | head -1)
[ -n "$PID" ] || { echo 'WindowServer is not running' >&2; exit 1; }
echo "window server $PID" >> "$OUT/time.txt"

dtrace -Z -q -p "$PID" -o "$OUT/windowserver.txt" -n '
pid$target:CoreDisplay:*:entry { @cd[probefunc] = count(); }
pid$target:CoreDisplay:*:return { @cdret[probefunc, arg1 != 0] = count(); }
pid$target:IOPresentment:*:entry { @iop[probefunc] = count(); }
pid$target:IOPresentment:*:return { @iopret[probefunc, arg1 != 0] = count(); }
pid$target:IOSurface:IOSurfaceLock:entry { @lock[arg0] = count(); }
pid$target:IOSurface:IOSurfaceGetAllocSize:entry { @alloc[arg0] = count(); }
pid$target:IOSurface:IOSurfaceGetPixelFormat:entry { @fmt[arg0] = count(); }
pid$target:IOSurface:IOSurfaceGetWidth:entry { @w[arg0] = count(); }
pid$target:IOSurface:IOSurfaceGetHeight:entry { @h[arg0] = count(); }
tick-12s { exit(0); }
' 2>"$OUT/windowserver-status.txt" &
TRACE=$!
sleep 3
/usr/sbin/screencapture -x -t png "$OUT/capture.png" || true
sleep 5
kill -INT "$TRACE" 2>/dev/null || true
wait "$TRACE" 2>/dev/null || true

dtrace -Z -q -o "$OUT/capture.txt" -n '
pid$target:IOSurface:*:entry { @io[probefunc, arg0] = count(); }
tick-8s { exit(0); }
' -c "$OUT/run-capture.sh" 2>"$OUT/capture-status.txt" || true

chmod a+r "$OUT"/*.txt 2>/dev/null || true
echo "trace saved in $OUT"
