#!/bin/sh
# The rate of successful copies into scanout. The accelerator counts copied frames and publishes
# the count (the property rednavi-accel2-frames of the node RedNaviAccel2); this script takes two samples of it with the
# clock of the machine between them and prints the rate. The display itself runs at 60 Hz (the timing generator of the
# card: rednavi_navi33_dcn_state=45000 reads the period of a frame), so a rate near 60 means the display is served a new
# frame at every refresh.
# usage: sh tools/rn_frame_rate.sh [seconds]
set -e
SECS=${1:-3}
count() {
    # the last grep fails when the property is not there; that must not kill the script under set -e
    # Without -x OSNumbers are decimal. With -x, the old regex read 0x40
    # as 0 and reported a stopped pipe even when frames were advancing.
    ioreg -rn RedNaviAccel2 -l -w0 2>/dev/null |
        grep -o '"rednavi-accel2-frames" = [0-9]*' | head -1 | grep -o '[0-9]*$' || true
}
C1=$(count)
if [ -z "$C1" ]; then
    echo "no successful scanout copy is published (this alone does not prove no transaction began)"
    ioreg -rn RedNaviAccel2 -l -w0 2>/dev/null |
        grep -E '"rednavi-accel2-(begun|validated|submitted|performed)"' || true
    exit 1
fi
T1=$(date +%s)
sleep "$SECS"
C2=$(count)
T2=$(date +%s)
if [ -z "$C2" ] || [ "$C2" = "$C1" ]; then
    echo "the successful scanout copy count did not move in $SECS s ($C1 -> $C2)"
    exit 1
fi
echo "$((C2 - C1)) frames copied to scanout in $((T2 - T1)) s"
if [ "$T2" -gt "$T1" ]; then
    awk "BEGIN { printf \"%.1f frames per second\n\", ($C2 - $C1) / ($T2 - $T1) }"
fi
