#!/usr/bin/env bash
# SPDX-License-Identifier: BSD-3-Clause
# Linux CPU-only packet comparison. Run from the checkout with a native FFmpeg prefix.
set -euo pipefail
cd "$(dirname "$0")/../.."
ff=${RN_FFMPEG_DIR:?Set RN_FFMPEG_DIR to a native FFmpeg installation}
base=${1:-0fa407edcfb10598c534ab5b4701320bd0b3fb31}
dir=build/packet-bench
mkdir -p "$dir/base"
for file in rn_vk_video.c rn_vk_video.h; do
    git show "$base:RedNaviVideo/$file" > "$dir/base/$file"
done
for variant in before after; do
    flags=()
    if [[ $variant == before ]]; then flags=(-DRN_PACKET_BASELINE -I"$dir/base"); fi
    "${CC:-clang}" -std=c11 -O2 -D_GNU_SOURCE -include linux/types.h -DRN_HAVE_FFMPEG_HEADERS=1 \
        "${flags[@]}" -I"$ff/include" -Ibuild/toolchain/vulkan-headers/include -IRedNaviVideo \
        tests/video/rn_packet_bench.c -L"$ff/lib" -lavcodec -lavutil -ldl -pthread -o "$dir/$variant"
done
for codec in h264 hevc vp9 av1; do
    case "$codec" in
        h264) opts=(-c:v libx264 -preset veryfast -bf 3) ;;
        hevc) opts=(-c:v libx265 -preset ultrafast -bf 3 -x265-params pools=2:log-level=error) ;;
        vp9)  opts=(-c:v libvpx-vp9 -deadline realtime -cpu-used 6) ;;
        av1)  opts=(-c:v libaom-av1 -cpu-used 8 -row-mt 1) ;;
    esac
    ffmpeg -nostdin -loglevel error -y -f lavfi -i testsrc2=size=1280x720:rate=30 -frames:v 120 \
        "${opts[@]}" -threads 3 -g 30 -b:v 6M -an "$dir/$codec.mp4"
    ffprobe -v error -select_streams v:0 -show_entries packet=pos,size,flags -of csv=p=0 \
        "$dir/$codec.mp4" > "$dir/$codec.csv"
done
for round in 1 2 3 4 5; do
    order=(before after)
    if (( round % 2 == 0 )); then order=(after before); fi
    for codec in h264 hevc vp9 av1; do
        for variant in "${order[@]}"; do
            printf '%s ' "$variant"
            LD_LIBRARY_PATH="$ff/lib${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}" \
                "$dir/$variant" "$dir/$codec.mp4" < "$dir/$codec.csv"
        done
    done
done

# Optional pixel oracle uses the host's full FFmpeg development package.
# The minimal Vulkan build intentionally omits libavformat and software AV1.
if [[ ${PIXELS:-0} == 1 ]]; then
    for variant in before after; do
        flags=()
        if [[ $variant == before ]]; then flags=(-DRN_PACKET_BASELINE -I"$dir/base"); fi
        "${CC:-clang}" -std=c11 -O2 -D_GNU_SOURCE -include linux/types.h -DRN_HAVE_FFMPEG_HEADERS=1 \
            "${flags[@]}" -Ibuild/toolchain/vulkan-headers/include -IRedNaviVideo -Itests/host/packet_stubs \
            tests/video/rn_packet_pixels.c $(pkg-config --cflags --libs libavformat libavcodec libavutil) \
            -ldl -pthread -o "$dir/pixels-$variant"
    done
    for codec in h264 hevc vp9 av1; do
        file="$dir/$codec.mp4"
        ffmpeg -loglevel error -i "$file" -pix_fmt yuv420p -fps_mode passthrough -f rawvideo - | sha256sum > "$file.ref"
        for variant in before after; do
            "$dir/pixels-$variant" "$file" | sha256sum > "$file.$variant"
            diff -u "$file.ref" "$file.$variant"
        done
    done
fi
