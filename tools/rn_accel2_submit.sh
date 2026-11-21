#!/bin/sh
# The boot-argument that decides who drives the present of the display.
#
# rednavi_accel2_submit:
#   0 - the driver has done the work itself, the family only retires the transaction
#   1 - the family drives the transaction (the default): the family calls performTransaction
#   2 - the family's own value: the family asks its display machine, and the display pipe of
#       CoreDisplay runs. That is the only path that fills the virtual framebuffer that the
#       still capture of macOS reads.
#
#     sh tools/rn_accel2_submit.sh show     # print the boot-args, change nothing
#     sh tools/rn_accel2_submit.sh 2        # write rednavi_accel2_submit=2
#     sh tools/rn_accel2_submit.sh default  # take the argument away again
#
# The file is the configuration of OpenCore on the stick. A copy of it is kept beside it before
# every change. The change needs a restart of the machine to take effect.
set -eu
CFG=${RN_OC_CONFIG:-/Volumes/HACKINTOSH/EFI/OC/config.plist}
KEY='NVRAM.Add.7C436110-AB2A-4BBB-A880-FE41995C9F82.boot-args'
MODE=${1:-show}
[ -f "$CFG" ] || { echo "no configuration at $CFG" >&2; exit 1; }
ARGS=$(plutil -extract "$KEY" raw -o - "$CFG")
case "$MODE" in
    show)
        echo "$ARGS" | tr ' ' '\n' | grep -E 'rednavi_accel2' || echo "(no rednavi_accel2 argument)"
        exit 0
        ;;
esac
case "$MODE" in
    2)      ADD='rednavi_accel2_submit=2' ;;
    default) ADD='' ;;
    *) echo "usage: rn_accel2_submit.sh show|2|default" >&2; exit 1 ;;
esac
BACKUP="$CFG.rn-backup-$(date +%Y%m%d-%H%M%S)"
cp -p "$CFG" "$BACKUP"
echo "the configuration is copied to $BACKUP"
NEW=$(printf '%s\n' "$ARGS" | tr ' ' '\n' | grep -v '^rednavi_accel2_submit=' | grep -v '^$' | tr '\n' ' ')
[ -n "$ADD" ] && NEW="$NEW $ADD"
plutil -replace "$KEY" -string "$NEW" "$CFG"
echo "the boot-arguments now:"
plutil -extract "$KEY" raw -o - "$CFG" | tr ' ' '\n' | grep -E 'rednavi_accel2_submit' || echo "(no rednavi_accel2_submit argument)"
