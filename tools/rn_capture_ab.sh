#!/bin/sh
# The A/B of the capture path.
#
# The still capture of macOS does not read any buffer of this driver: it reads
# the virtual framebuffer that CoreDisplay builds for the capture, and that
# framebuffer is filled by the display pipe of CoreDisplay. This driver
# presents its own slot to the display engine instead of letting that pipe
# run, so the virtual framebuffer keeps the picture of the first frame.
#
# The two states of the machine:
#   direct  - the plug-in takes the display over and the display engine scans
#             the slot of the driver (the fast path, 30 fps).
#   copy    - the plug-in does not take the display over, the accelerator
#             copies the composed picture into the front buffer of the card
#             with the CPU, and the display engine scans that buffer.
#
# Both states answer the same question: does the still capture follow the
# picture that reaches the front buffer?
#
#     sudo sh tools/rn_capture_ab.sh copy     # remove the gate, restart the window server
#     sudo sh tools/rn_capture_ab.sh direct   # put the gate back, restart the window server
#
# The gate is written by scripts/rn_gpu_desktop_boot.sh at every boot, so the
# state also returns on its own after a restart of the machine. The window
# server is restarted with killall -9, which logs the session out.
set -eu
STATE=${1:?usage: rn_capture_ab.sh copy|direct}
GATE=/Users/Shared/rednavi-dcn-direct
DIRECT_GATE=/Users/Shared/rednavi-gpu-desktop-state
[ "$(id -u)" = 0 ] || { echo "run with sudo" >&2; exit 1; }
case "$STATE" in
    copy)
        # The gate holds the path of the state directory of the display test.
        if [ -e "$GATE" ]; then
            saved=$(cat "$GATE" 2>/dev/null || true)
            printf '%s\n' "$saved" > /Users/Shared/rednavi-dcn-direct.saved
            rm -f "$GATE"
            echo "the direct scanout gate is away (the content is in /Users/Shared/rednavi-dcn-direct.saved)"
        else
            echo "the gate is already away"
        fi
        ;;
    direct)
        if [ -e /Users/Shared/rednavi-dcn-direct.saved ]; then
            cp /Users/Shared/rednavi-dcn-direct.saved "$GATE"
            rm -f /Users/Shared/rednavi-dcn-direct.saved
            echo "the gate is back"
        else
            printf '%s\n' "$DIRECT_GATE" > "$GATE"
            echo "the gate points at $DIRECT_GATE"
        fi
        ;;
    *) echo "usage: rn_capture_ab.sh copy|direct" >&2; exit 1 ;;
esac
/bin/killall -9 WindowServer
echo "the window server is restarting"
