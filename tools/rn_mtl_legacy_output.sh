#!/bin/sh
# SPDX-License-Identifier: BSD-3-Clause
# A legacy packaging tool must consume the selection for its own configuration.
set -eu
op=${1:?expected record or check}
cd "${2:?expected legacy bundle}"
binary=Contents/MacOS/RedNaviMTLDriver
stamp=../.mtl-legacy-ready
if [ ! -s "$binary" ] || [ -e Contents/MacOS/librn_m2v.dylib ]; then
    echo "Expected an in-tree Metal bundle" >&2
    exit 1
fi
# Compare a fresh digest rather than letting an unchecked stamp supply filenames.
digest=$(shasum -a 256 Contents/Info.plist "$binary")
case "$op" in
    record)
        tmp=$(mktemp ../.mtl-legacy-ready.XXXXXXXX)
        printf '%s\n' "$digest" > "$tmp"
        mv -f "$tmp" "$stamp"
        ;;
    check)
        [ -f "$stamp" ] && [ "$digest" = "$(cat "$stamp")" ] || exit 1
        ;;
    *) exit 2 ;;
esac
