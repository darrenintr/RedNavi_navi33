#!/bin/sh
# A restart of the window server that the machine asked for.
#
# The watchdog of the GPU desktop counts the restarts of the window server that it did not ask for: a restart that a trial asked for is
# not a failure of the display session. The display trial starts the window server with the card driving the display, the daemon of the
# boot switches the desktop to the card, and a measurement restarts the window server between its rounds. Each of them announces the
# restart here, before it kills the window server, and the watchdog takes the marker away when it sees the restart.
#
#   sudo sh scripts/rn_plan_restart.sh
#
# The marker holds the epoch at which it stops being valid: a trial that dies before its restart leaves the marker behind, and the
# watchdog takes it away when it is old, so that a planned restart cannot hide a failure that comes later.
set -eu

MARKER=${RN_PLANNED_RESTART:-/Users/Shared/rednavi-planned-restart}
LIFE=${RN_PLANNED_RESTART_LIFE:-180}

now=$(date +%s)
echo $((now + LIFE)) > "$MARKER"
