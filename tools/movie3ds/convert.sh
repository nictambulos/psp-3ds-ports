#!/bin/bash
# convert.sh RUNTIME ENCODER MOVIE.PMF OUTDIR LAMBDA TRACKS [encoder options]
# Makes one movie for the 3DS, named the way runtime/rt_host.c looks for it.
# RUNTIME: a PC build (it decodes the PMF). TRACKS: audio channels to keep, e.g. "0 4" (0 English, 1 French, 2 German,
# 3 Italian, 4 Spanish). LAMBDA: "sound" takes the pictures of an earlier conversion, a directory given as next argument. The temporary files stay in a directory of their own, removed at the end.
set -eu
RT=$1 ENC=$2 PMF=$3 OUT=$4 LAMBDA=$5 TRACKS=$6
shift 6
W=$(mktemp -d -t movie3ds.XXXXXXXX)
[ -n "${W:?}" ] && [ -d "$W" ]
trap 'for p in $(jobs -p); do kill "$p" 2>/dev/null || true; done; rm -r -- "${W:?}"' EXIT  # (a decoder without a reader waits forever)
NAME=$(python3 -I -c "import sys;d=open(sys.argv[1],'rb').read(96);print('%08X_%08X.gmv'%(int.from_bytes(d[12:16],'big'),int.from_bytes(d[0x5a:0x60],'big')&0xffffffff))" "$PMF")
A=()
for t in $TRACKS; do
    mkfifo "$W/$t.yuv"
    cat "$W/$t.yuv" > /dev/null &
    "$RT" --movie-test "$PMF" "$W/$t" "$t" > /dev/null
    [ "$(stat -c %s "$W/$t.wav")" -le 44 ] || A+=("$t=$W/$t.wav")  # (not every movie has every language)
done
if [ "$LAMBDA" = sound ]; then
    R=$("$ENC" "$1/$NAME" "$OUT/$NAME" sound ${A[@]+"${A[@]}"})
    echo "$(basename "$PMF"): $R"
    exit
fi
mkfifo "$W/v.yuv"
"$RT" --movie-test "$PMF" "$W/v" 0 > /dev/null &
R=$("$ENC" "$W/v.yuv" "$OUT/$NAME" "$LAMBDA" ${A[@]+"${A[@]}"} "$@")
echo "$(basename "$PMF"): $R"
