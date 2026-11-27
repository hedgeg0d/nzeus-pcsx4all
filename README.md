# PCSX4ALL for the NZEUS console

[PCSX4ALL](https://github.com/gameblabla/pcsx4all), the PlayStation emulator
with a MIPS dynamic recompiler, adapted to the NZEUS console (an R36S clone:
HiChip HC16xx, MIPS 74Kc at 900 MHz, Debian 12 mipsel).

The console's changes are commits on top of upstream `21084ac`; the player
(screen, sound and buttons without SDL), the build with LTO and PGO, and the
profiling tools are in [`nzeus/`](nzeus/README.md).

Licence: GPL version 3 (`gpl.txt`), as upstream.
