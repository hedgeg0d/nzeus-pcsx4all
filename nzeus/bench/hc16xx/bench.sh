#!/bin/bash
# Benchmark from the PC on a HiChip HC16xx console (NZEUS R36S clone, HC1600A) over ssh:
# builds the benchmark emulator (make BENCH=1) and the SCPU program from this checkout,
# copies them with replay.sh to the console, replays an input trace there and checks the
# picture CRCs against a reference.
#
#   nzeus/bench/hc16xx/bench.sh --game PATH [options]
#
#   --game PATH      the game on the console (required), e.g.
#                    "/sdcard/nzeus/games/roms/psx/Tekken 3/Tekken 3 (USA).cue"
#   --trace FILE     input trace on the PC (default bench/traces/tekken3-usa-practice.trace)
#   --crc FILE       reference CRCs (default: the .crc next to the trace; "none" = no check)
#   --avp            draw on the second CPU too (AVP / SCPU), two bands with the border moved
#                    every frame by measured times (dynamic balance). Default: main CPU only
#   --avp-rows N     where the border starts, N/12 of the rows on the SCPU (default 9)
#   --avp-static     no balancing: the SCPU always draws N of every 12 rows
#   --runs N         runs (default 1)
#   --capped         keep the 60 fps limiter (default: uncapped)
#   --host HOST      ssh target (default root@192.168.77.1)
#   --dir DIR        working directory on the console (default /data/nzeus/bench/hc16xx)
#   --out DIR        build directory (default nzeus/out/bench)
#   --skip-build     use what is in --out
#
# A CRC is taken every 300 flips. Allowed to differ: the flips listed in the .crc file's
# "# vary:" line (frames whose content depends on timing, e.g. a title screen animation).
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
NZ=$(cd "$HERE/../.." && pwd)
GAME=; TRACE=$NZ/bench/traces/tekken3-usa-practice.trace; CRC=; AVP=; RUNS=1; CAPPED=
HOST=root@192.168.77.1; DIR=/data/nzeus/bench/hc16xx; OUT=$NZ/out/bench; BUILD=1
while [ $# -gt 0 ]; do
	case $1 in
	--game) GAME=$2; shift ;;
	--trace) TRACE=$2; shift ;;
	--crc) CRC=$2; shift ;;
	--avp) AVP="$AVP --avp" ;;
	--avp-rows) AVP="$AVP --avp-rows $2"; shift ;;
	--avp-static) AVP="$AVP --avp-static" ;;
	--runs) RUNS=$2; shift ;;
	--capped) CAPPED=--capped ;;
	--host) HOST=$2; shift ;;
	--dir) DIR=$2; shift ;;
	--out) OUT=$2; shift ;;
	--skip-build) BUILD=0 ;;
	*) sed -n '2,27p' "$0"; exit 2 ;;
	esac
	shift
done
[ -n "$GAME" ] || { sed -n '2,27p' "$0"; exit 2; }
[ -n "$CRC" ] || CRC=${TRACE%.trace}.crc
r() { ssh -o BatchMode=yes -o LogLevel=ERROR "$HOST" "$@"; }
q() { printf "'%s'" "${1//\'/\'\\\'\'}"; }	# quote for the remote shell

if [ $BUILD = 1 ]; then
	make -C "$NZ" -s -j"$(nproc)" OUT="$OUT" BENCH=1 NZ_AVP=1 VRAM_STRIDE=1040 CCACHE= all
	VRAM_STRIDE=1040 "$NZ/avp/build-scpu.sh" "$OUT/scpu" | tail -1
fi
echo "source $(git -C "$NZ" rev-parse --short HEAD)$(git -C "$NZ" diff --quiet HEAD -- . || echo -dirty)"
sha256sum "$OUT/nzeus-ps1" "$OUT/scpu/scpu-gpu.img" | sed "s|$OUT/||"
echo "console $(r 'uname -v; cat /proc/cmdline' | tr '\n' ' ')"

r "mkdir -p $(q "$DIR/home/.pcsx4all")"
put() { r "cat > $(q "$DIR/$2.tmp") && mv $(q "$DIR/$2.tmp") $(q "$DIR/$2")" < "$1"; }
put "$OUT/nzeus-ps1" nzeus-ps1
put "$OUT/scpu/scpu-gpu.img" scpu-gpu.img
put "$HERE/replay.sh" replay.sh
put "$TRACE" trace
for f in "$HERE"/home/.pcsx4all/*; do put "$f" "home/.pcsx4all/$(basename "$f")"; done
r "chmod +x $(q "$DIR/nzeus-ps1") $(q "$DIR/replay.sh")"

fail=0
for i in $(seq 1 "$RUNS"); do
	TAG=$(case "$AVP" in *--avp\ *|*--avp) echo avp ;; *) echo noavp ;; esac)$(echo $AVP | tr -dc '0-9')$(case "$AVP" in *static*) echo s ;; esac)-$(date +%m%d-%H%M%S)
	echo "== $TAG"
	out=$(r "sh $(q "$DIR/replay.sh") $AVP $CAPPED $(q "$GAME") $(q "$DIR/trace") $TAG")
	grep -v '^crcs ' <<< "$out"
	grep -qE '^SCPU NOT RESTORED|^EMULATOR STILL RUNNING|^ABORT' <<< "$out" && fail=1
	if [ "$CRC" != none ]; then
		r "cat $(q "$DIR/results/$TAG/crc.txt")" > "$OUT/$TAG.crc"
		vary=$(sed -n 's/^# vary: *//p' "$CRC")
		bad=$(diff <(grep -v '^#' "$CRC") "$OUT/$TAG.crc" | sed -n 's/^> //p' | while read -r f c; do
			case " $vary " in *" $f "*) ;; *) echo -n "$f "; esac; done)
		if [ -z "$bad" ] && [ "$(wc -l < "$OUT/$TAG.crc")" = "$(grep -vc '^#' "$CRC")" ]; then
			echo "picture: all $(wc -l < "$OUT/$TAG.crc") CRCs match"
		else
			echo "PICTURE DIFFERS at flips: ${bad:-(count differs)}"; fail=1
		fi
	fi
done
exit $fail
