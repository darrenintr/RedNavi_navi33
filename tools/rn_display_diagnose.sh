#!/bin/sh
# Read-only WindowServer/display transaction diagnosis. No restart or device writes.
# Usage: sudo sh tools/rn_display_diagnose.sh /absolute/output/directory
set -eu
OUT=${1:?usage: rn_display_diagnose.sh /absolute/output/directory}
case "$OUT" in /*) ;; *) echo 'output directory must be absolute' >&2; exit 2;; esac
[ -d "$OUT" ] || { echo 'create the output directory before running' >&2; exit 2; }
[ "$(id -u)" = 0 ] || { echo 'run with sudo to sample WindowServer and trace kernel calls' >&2; exit 1; }
PID=$(pgrep -x WindowServer | head -1)
[ -n "$PID" ] || { echo 'WindowServer is not running' >&2; exit 1; }
date '+%Y-%m-%d %H:%M:%S %z' > "$OUT/time.txt"
kmutil showloaded > "$OUT/kexts.txt" 2>&1
ioreg -rn RedNaviAccel2 -l -x -w0 > "$OUT/accelerator.txt"
ioreg -rn GFX0 -l -x -w0 > "$OUT/driver.txt"
sample "$PID" 3 -file "$OUT/windowserver.sample.txt" > "$OUT/sample-status.txt" 2>&1 || true
# Count the calls and the actual return values, even when transactionEnd fails
# before validateTransaction. No kernel pointer dereferences or function changes.
dtrace -Z -q -o "$OUT/transactions.txt" -n '
fbt::*IOAccelDisplayPipeUserClient2*transactionBegin*:entry,
fbt::*IOAccelDisplayPipeUserClient2*transactionEnd*:entry,
fbt::*IOAccelDisplayPipe*transaction_begin*:entry,
fbt::*IOAccelDisplayPipe*transaction_end*:entry
{ @entered[probefunc] = count(); }
fbt::*IOAccelDisplayPipeUserClient2*transactionBegin*:return,
fbt::*IOAccelDisplayPipeUserClient2*transactionEnd*:return,
fbt::*IOAccelDisplayPipe*transaction_begin*:return,
fbt::*IOAccelDisplayPipe*transaction_end*:return
{ @returned[probefunc, arg1 & 0xffffffff] = count(); }
tick-12s { exit(0); }
END {
 printa("entered %s %@d\n", @entered);
 printa("returned %s 0x%x %@d\n", @returned);
}' > "$OUT/trace-status.txt" 2>&1 || true
dtrace -Z -q -p "$PID" -o "$OUT/compositor.txt" -n '
pid$target:CoreDisplay:*UseIOPresentment*:return,
pid$target:CoreDisplay:*DisplaySurface*GetIOSurface*:return,
pid$target:CoreDisplay:*CoreDisplay_DisplaySurface_GetIOSurface*:return,
pid$target:IOPresentment:*IOPresentmentBegin*:return
{ @result[probefunc, arg1 != 0] = count(); }
pid$target:CoreDisplay:*DisplaySurfacePool*GetNextSurface*:entry,
pid$target:CoreDisplay:*CGXAcquireDisplayDeviceSurface*:entry,
pid$target:CoreDisplay:*Display*GetNextSurface*:entry,
pid$target:SkyLight:*CompositorSW*CompositeLayersToDestination*:entry,
pid$target:SkyLight:*CompositorMetal*CompositeLayersToDestination*:entry,
pid$target:CoreDisplay:*RunFullDisplayPipe*:entry
{ @calls[probefunc] = count(); }
tick-12s { exit(0); }
END {
 printa("result %s nonzero=%d %@d\n", @result);
 printa("called %s %@d\n", @calls);
}' > "$OUT/compositor-trace-status.txt" 2>&1 || true
chmod a+r "$OUT/"*.txt
echo "diagnosis saved in $OUT"
