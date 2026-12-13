#!/bin/sh
# ALAC encoder round trip: test signals (and any audio files given) are
# converted to s16le 44.1 kHz stereo, encoded by alac_test into CAF, decoded
# by ffmpeg, and compared with the input bit for bit. Also prints the size
# against PCM and the time per 352-frame packet.
#
#   tools/host_sender/alac_roundtrip.sh [build/host_sender] [music files...]
#
# Needs ffmpeg; skips (exit 0) without it.
set -e
BUILD=${1:-build/host_sender}
[ $# -gt 0 ] && shift
if ! command -v ffmpeg > /dev/null; then
    echo "ffmpeg not found: ALAC round trip skipped"
    exit 0
fi
T=$(mktemp -d)
trap 'rm -rf "$T"' EXIT
FAIL=0

check() { # name, raw file
    "$BUILD/alac_test" encode "$2" "$T/x.caf" | sed "s|^|$1 |"
    ffmpeg -loglevel error -y -i "$T/x.caf" -f s16le -acodec pcm_s16le "$T/dec.raw"
    if cmp -s -n "$(wc -c < "$2" | tr -d ' ')" "$2" "$T/dec.raw" &&
        [ "$(wc -c < "$T/dec.raw")" -ge "$(wc -c < "$2")" ]; then
        echo "$1: bit-exact"
    else
        echo "$1: FAILED (decoded audio differs)"
        FAIL=1
    fi
}

gen() { # name, lavfi source
    ffmpeg -loglevel error -y -f lavfi -i "$2" -t 10 -ac 2 -ar 44100 -f s16le "$T/$1.raw"
    check "$1" "$T/$1.raw"
}

gen silence "anullsrc=r=44100:cl=stereo"
# Full-scale white noise, different in each channel: incompressible, so
# every packet is an escape (uncompressed) frame.
ffmpeg -loglevel error -y -f lavfi -i "anoisesrc=r=44100:a=1:seed=1" \
    -f lavfi -i "anoisesrc=r=44100:a=1:seed=2" -filter_complex amerge=inputs=2 -t 10 \
    -ar 44100 -f s16le "$T/noise.raw"
check noise "$T/noise.raw"
# The same noise in both channels: mid/side leaves nothing in the side.
gen noise-mono "anoisesrc=r=44100:a=1:c=white"
gen sine "sine=frequency=997:sample_rate=44100,volume=0.9"
gen sweep "aevalsrc=0.8*sin(2*PI*(100+1000*t)*t)|0.8*sin(2*PI*(150+900*t)*t):s=44100"
# Not a multiple of 352 frames: the last packet is padded.
ffmpeg -loglevel error -y -f lavfi -i "sine=frequency=440:sample_rate=44100" -t 1.003 -ac 2 \
    -f s16le "$T/odd.raw"
check odd-length "$T/odd.raw"

for f in "$@"; do
    ffmpeg -loglevel error -y -i "$f" -vn -ac 2 -ar 44100 -f s16le "$T/music.raw"
    check "$(basename "$f")" "$T/music.raw"
done

[ $FAIL -eq 0 ] && echo "ALAC round trip: all bit-exact" || echo "ALAC round trip FAILED"
exit $FAIL
