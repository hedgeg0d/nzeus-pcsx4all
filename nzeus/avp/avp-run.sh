#!/bin/sh
# avp-run.sh SECONDS CMD...: run CMD; if it is still running after SECONDS, hold the SCPU in
# reset, restore its clock and trampoline registers, and kill CMD (it blocks SIGINT/SIGTERM).
T=$1; shift
restore_scpu()
{
  busybox devmem 0x18800220 32 $(( $(busybox devmem 0x18800220 32) & ~2 ))
  busybox devmem 0x1880009c 32 0x18060000; busybox devmem 0x188003b0 32 0x01490900
  busybox devmem 0x18800280 32 0; busybox devmem 0x18800284 32 0
  busybox devmem 0x18800288 32 0x1000fffd; busybox devmem 0x1880028c 32 0
}
"$@" &
P=$!
( sleep "$T"
  if kill -0 $P 2>/dev/null; then
    echo "avp-run: TIMEOUT, stopping the SCPU" >&2
    restore_scpu
    kill -9 $P
  fi ) &
W=$!
wait $P; RC=$?
kill $W 2>/dev/null
# A frontend signal handler can bypass the host's handler and atexit cleanup.
# Never leave the SCPU running after an early child exit.
if [ $(( $(busybox devmem 0x18800220 32) & 2 )) -ne 0 ]; then restore_scpu; fi
echo "rc=$RC 0x220=$(busybox devmem 0x18800220 32) 0x9c=$(busybox devmem 0x1880009c 32) 0x3b0=$(busybox devmem 0x188003b0 32) 0x288=$(busybox devmem 0x18800288 32)"
exit "$RC"
