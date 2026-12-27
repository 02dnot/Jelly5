#!/usr/bin/env bash
# Jelly5 — Jellyfin for PS5
# SPDX-License-Identifier: GPL-3.0-or-later
#
# Host test of the frame times the player gets from AVI (avi_pts_test.c), at the
# film's own speed. No console or server needed, only FFmpeg with its libraries.
# Makes its own clips; give it files to test those instead.
set -euo pipefail
app=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/../.." && pwd)
build=$(mktemp -d "${TMPDIR:-/tmp}/jelly5-avipts.XXXXXX")
trap 'rm -rf -- "$build"' EXIT
# shellcheck disable=SC2046
"${CC:-cc}" -std=gnu11 -O1 -g -Wall -I "$app/engine/media/include" -I "$app/engine/pp/include" \
    -I "$app/engine/include" "$app/tests/host/avi_pts_test.c" \
    "$app/engine/media/src/evo_vdec_ffmpeg.c" "$app/engine/media/src/evo_vdec_native.c" \
    "$app/engine/pp/src/pp_playback.c" "$app/engine/pp/src/pp_clock.c" \
    "$app/engine/pp/src/pp_stage_breadcrumb.c" "$app/engine/src/evo_boot_log.c" \
    $(pkg-config --cflags --libs libavformat libavcodec libavutil) -lpthread -o "$build/avi_pts_test"
if [[ $# -eq 0 ]]; then
    src=(-nostdin -v error -f lavfi -i "testsrc2=s=640x360:r=25:d=4")
    ffmpeg "${src[@]}" -c:v mpeg4 -bf 2 -vtag XVID "$build/bframes.avi"
    ffmpeg "${src[@]}" -c:v mpeg4 -bf 0 -vtag XVID "$build/plain.avi"
    ffmpeg "${src[@]}" -c:v mpeg4 -bf 2 "$build/bframes.mkv"
    set -- "$build/bframes.avi" "$build/plain.avi" "$build/bframes.mkv"
fi
"$build/avi_pts_test" "$@"
