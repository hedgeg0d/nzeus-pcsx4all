#!/bin/sh
# Benchmark run on the console itself: HiChip HC16xx consoles (NZEUS R36S clone, HC1600A).
# Plays a game with the buttons of a recorded input trace and prints the timing.
# The emulator must be a benchmark build (make BENCH=1).
#
#   replay.sh [options] GAME TRACE TAG
#
#   GAME   the game to start (.cue/.bin/.iso on the console)
#   TRACE  the input trace (written instead of read with --record)
#   TAG    name of the results directory
#
# Options:
#   --bin PATH        the emulator (default: nzeus-ps1 next to this script)
#   --avp             draw on the second CPU too (AVP / SCPU). The screen is split into two
#                     bands, the SCPU draws the upper one; the border moves every frame by the
#                     measured drawing times of both CPUs (dynamic balance, NZ_AVP_BAND=2).
#                     With the async picture copy and drawing deferred while it runs.
#                     Default: everything on the main CPU.
#   --avp-rows N      where the border starts: N/12 of the rows on the SCPU (default 9)
#   --avp-static      no balancing: the SCPU draws N of every 12 rows, always the same rows
#   --scpu-img PATH   the SCPU program for --avp (default: scpu-gpu.img next to this script)
#   --record SECONDS  play yourself for SECONDS and write TRACE
#   --capped          keep the 60 fps limiter (default: uncapped, -noframelimit)
#   --min-uptime S    wait until the console has been up for S seconds (default 300: right
#                     after a boot the system is still busy and a run loses ~10 fps)
#   --results DIR     where results/TAG goes (default: results next to this script)
#   --crc FILE        compare the picture CRCs with FILE (lines "flip crc"; the flips on its
#                     "# vary:" line may differ: their picture depends on timing)
#
# Every run starts from a fresh HOME copied from home/ next to this script (same emulator
# settings, no memory cards, the GE scaling on for the game). The Deck GUI is stopped during
# the run and started again afterwards. Nothing else runs while the game does except one
# memory snapshot 60 s in. Results: results/TAG/{info,log,mem,stat0,stat1}.txt.
set -u
B=$(cd "$(dirname "$0")" && pwd)
BIN=$B/nzeus-ps1; AVP=0; ROWS=9; BAL=2; IMG=$B/scpu-gpu.img; RECORD=; LIMIT=-noframelimit; MINUP=300; RES=$B/results; REF=
while [ $# -gt 3 ]; do
	case $1 in
	--bin) BIN=$2; shift ;;
	--avp) AVP=1 ;;
	--avp-rows) ROWS=$2; shift ;;
	--avp-static) BAL=0 ;;
	--scpu-img) IMG=$2; shift ;;
	--record) RECORD=$2; shift ;;
	--capped) LIMIT= ;;
	--min-uptime) MINUP=$2; shift ;;
	--results) RES=$2; shift ;;
	--crc) REF=$2; shift ;;
	*) echo "unknown option $1"; exit 2 ;;
	esac
	shift
done
[ $# -eq 3 ] || { sed -n '5,13p' "$0"; exit 2; }
GAME=$1; TRACE=$2; TAG=$3
# the game runs in its own directory: make every path absolute first
abs() { case $1 in /*) echo "$1" ;; *) echo "$PWD/$1" ;; esac; }
GAME=$(abs "$GAME"); TRACE=$(abs "$TRACE"); BIN=$(abs "$BIN"); IMG=$(abs "$IMG"); RES=$(abs "$RES")
[ -n "$REF" ] && REF=$(abs "$REF")

[ -f "$GAME" ] || { echo "ABORT: no game $GAME"; exit 1; }
[ -x "$BIN" ] || { echo "ABORT: no emulator $BIN"; exit 1; }
[ -n "$RECORD" ] || [ -s "$TRACE" ] || { echo "ABORT: no trace $TRACE"; exit 1; }
if [ "$AVP" != 0 ]; then
	[ -f "$IMG" ] || { echo "ABORT: no SCPU program $IMG"; exit 1; }
	set -- NZ_AVP="$ROWS" NZ_AVP_IMG="$IMG" NZ_AVP_BAND=$BAL NZ_AVP_DEFER=1 NZ_ASYNC_FLIP=1
else
	set --
fi
if ps -eo comm | grep -qE '^nzeus-(ps1|pcsx|retro|qpsx)'; then echo "ABORT: an emulator is already running"; exit 1; fi
while [ "$(cut -d. -f1 /proc/uptime)" -lt "$MINUP" ]; do sleep 5; done

R=$RES/$TAG; rm -rf "$R"; mkdir -p "$R"
H=$R/home; cp -a "$B/home" "$H"
NAME=$(basename "$GAME"); NAME=${NAME%.*}
mkdir -p "$H/.pcsx4all/games"; echo "ScaleWithGE 1" > "$H/.pcsx4all/games/$NAME.cfg"
{ echo "game $GAME"; echo "trace $TRACE"; echo "avp $AVP $*"; sha256sum "$BIN" "$TRACE" 2>/dev/null
  [ "$AVP" != 0 ] && sha256sum "$IMG"; cat /proc/cmdline; uname -v; grep BogoMIPS /proc/cpuinfo; uptime
  sha256sum /sdcard/cubegm/advapi32.dll; } > "$R/info.txt"
amixer -q cset name='Master Playback Volume' 3 2>/dev/null
nzeus-deck stop >/dev/null 2>&1; sleep 3; sync; echo 3 > /proc/sys/vm/drop_caches
head -1 /proc/stat > "$R/stat0.txt"
cd "$(dirname "$GAME")"
if [ -n "$RECORD" ]; then
	env "$@" HOME="$H" NZ_SHIM_STATS=1 NZ_BENCH_RECORD="$TRACE.tmp" timeout -s TERM "$RECORD" "$BIN" -iso "$GAME" > "$R/log.txt" 2>&1
	echo "rc=$?" >> "$R/log.txt"
	mv "$TRACE.tmp" "$TRACE"
else
	( sleep 60; P=$(ps -eo pid,comm | awk '$2 ~ /^nzeus-ps1/ {print $1; exit}')
	  [ -n "$P" ] && grep -E 'VmPeak|VmHWM|VmRSS|RssAnon|RssFile|RssShmem|VmData' /proc/$P/status
	  grep -E 'MemTotal|MemFree|MemAvailable|^Cached|Shmem:|SwapTotal|SwapFree|Mlocked|Unevictable' /proc/meminfo ) > "$R/mem.txt" 2>&1 &
	env "$@" HOME="$H" NZ_SHIM_STATS=1 NZ_LIMIT_STATS=1 NZ_BENCH_REPLAY="$TRACE" timeout -s TERM 900 "$BIN" -iso "$GAME" $LIMIT > "$R/log.txt" 2>&1
	echo "rc=$?" >> "$R/log.txt"
fi
head -1 /proc/stat > "$R/stat1.txt"
rm -rf "$H"
nzeus-deck start

grep -E '^BENCH_TOTAL|^nz_avp: SCPU busy|^nz_avp: band border|^rc=' "$R/log.txt"
grep '^BENCH_CRC' "$R/log.txt" | sed 's/.*flip=\([0-9]*\).*crc=\([0-9a-f]*\).*/\1 \2/' > "$R/crc.txt"
echo "crcs $(wc -l < "$R/crc.txt")"
if [ -n "$REF" ]; then
	VARY=" $(sed -n 's/^# vary: *//p' "$REF") "
	BAD=$(grep -v '^#' "$REF" | while read -r f c; do
		case "$VARY" in *" $f "*) continue ;; esac
		grep -qx "$f $c" "$R/crc.txt" || printf '%s ' "$f"; done)
	N=$(grep -vc '^#' "$REF")
	if [ -z "$BAD" ] && [ "$(wc -l < "$R/crc.txt")" = "$N" ]; then echo "picture: all $N CRCs match"
	else echo "PICTURE DIFFERS at flips: ${BAD:-(count differs)}"; fi
fi
if [ "$AVP" != 0 ]; then
	# the SCPU must be stopped and its clock and reset registers back to their reset values
	REGS=$(for a in 0x18800220 0x1880009c 0x188003b0 0x18800288; do busybox devmem $a; done | tr '\n' ' ')
	if [ "$REGS" = "0x01000010 0x18060000 0x01490900 0x1000FFFD " ]; then echo "scpu restored"
	else echo "SCPU NOT RESTORED: $REGS"; fi
fi
if ps -eo comm | grep -q '^nzeus-ps1'; then echo "EMULATOR STILL RUNNING"; fi
echo "results $R"
