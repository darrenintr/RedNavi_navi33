#!/bin/sh
# SPDX-License-Identifier: BSD-3-Clause
# Write the FFmpeg input manifest of the Metal bundle (ADA-036).
#
# The optional video path is compiled and staged from whatever FFmpeg
# install RN_FFMPEG_DIR points at. Without a manifest the bundle does not
# record which inputs produced it, so two builds of the same commit can
# differ in video availability with no way to tell after the fact. The
# manifest travels inside the bundle and names exactly what went in.
#
# usage: rn_ffmpeg_manifest.sh <ffmpeg-dir> <have-headers:0|1> <out-file>
set -eu

dir=$1
have=$2
out=$3

tmp="$out.tmp"
{
    echo "# RedNavi Metal bundle FFmpeg input manifest (ADA-036)"
    echo "ffmpeg_headers=$have"
    echo "ffmpeg_dir=$dir"
    if [ "$have" = 1 ]; then
        for lib in "$dir"/lib/libavutil.*.dylib "$dir"/lib/libavcodec.*.dylib; do
            [ -f "$lib" ] || continue
            base=$(basename "$lib")
            # cp -L resolves the symlink, so the sha of the staged bytes is
            # the sha of the resolved target, not of the link.
            sha=$(/usr/bin/shasum -a 256 "$lib" | cut -d' ' -f1)
            major=$(echo "$base" | sed -E -n 's/^lib(avutil|avcodec)\.([0-9]+)\.dylib$/\2/p')
            echo "lib name=$base major=$major sha256=$sha"
        done
        for h in libavcodec/avcodec.h libavutil/avutil.h; do
            if [ -f "$dir/include/$h" ]; then
                sha=$(/usr/bin/shasum -a 256 "$dir/include/$h" | cut -d' ' -f1)
                echo "header name=$h sha256=$sha"
            fi
        done
    else
        echo "video=unavailable (built without FFmpeg headers)"
    fi
} > "$tmp"
mv "$tmp" "$out"
