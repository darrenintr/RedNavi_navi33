#!/bin/sh
# SPDX-License-Identifier: BSD-3-Clause
set -eu
here=$(CDPATH='' cd "$(dirname "$0")" && pwd)
if [ "$#" -gt 1 ]; then
    echo "usage: $0 [output-directory]" >&2
    exit 2
fi
out=${1:-"$here/../../../build/sim-bench-native"}
dev=${DEVELOPER_DIR:-$(xcode-select -p)}
case "$dev" in *.app) dev="$dev/Contents/Developer" ;; esac
if [ ! -f "$dev/Library/PrivateFrameworks/SimulatorKit.framework/SimulatorKit" ]; then
    echo "Set DEVELOPER_DIR to the full Xcode developer directory." >&2
    exit 2
fi
export DEVELOPER_DIR="$dev"
mkdir -p "$out"
for tool in sim-input screen_changes; do
    xcrun --sdk macosx clang -O2 -Wall -Wextra -Werror -fobjc-arc -fblocks \
        "-DSIM_DEVELOPER_DIR=\"$dev\"" -framework Foundation -framework IOSurface \
        "$here/$tool.m" -o "$out/$tool"
done
echo "$out"
