#!/bin/sh
#
# Generate the H.264 elementary streams used by the demo and the tests.
#
# Nothing here is copied from anywhere: the picture is synthesised by ffmpeg's
# testsrc2 filter, and the encoder settings are chosen so the output has the
# properties the server needs to exercise - a fixed frame rate, a short and
# predictable GOP so keyframes keep arriving, and slices large enough to force
# FU-A fragmentation.
#
# Output goes to samples/. Re-running overwrites; the files are byte identical
# for the same ffmpeg build because libx264 is deterministic at a fixed seed.

set -eu

cd "$(dirname "$0")/.."
mkdir -p samples

FFMPEG="${FFMPEG:-ffmpeg}"

# Two resolutions so the SDP can be checked against a stream whose SPS differs.
# 1280x720 at 30 fps with a 30 frame GOP: one keyframe per second, which keeps
# recovery after a lost packet quick enough to watch.
gen() {
    width="$1"
    height="$2"
    out="$3"
    echo "generating $out (${width}x${height})"
    "$FFMPEG" -hide_banner -loglevel error -y \
        -f lavfi -i "testsrc2=size=${width}x${height}:rate=30:duration=10" \
        -vf "hue=H=2*PI*t/8" \
        -c:v libx264 -preset veryfast -tune zerolatency \
        -profile:v main -level 3.1 \
        -pix_fmt yuv420p \
        -x264-params "keyint=30:min-keyint=30:scenecut=0:bframes=0:repeat-headers=1" \
        -b:v 1500k -maxrate 1500k -bufsize 3000k \
        -f h264 "$out"
}

gen 1280 720 samples/clip_720p.h264
gen 1920 1080 samples/clip_1080p.h264

echo "done:"
ls -l samples/*.h264
