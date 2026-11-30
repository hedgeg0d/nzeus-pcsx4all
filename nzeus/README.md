# nzeus-ps1

PlayStation games on the NZEUS console (an R36S clone: HiChip HC16xx, MIPS
74Kc at 900 MHz, single core, Debian 12 mipsel). This is
[PCSX4ALL](https://github.com/gameblabla/pcsx4all) (the version with a MIPS
dynamic recompiler, made for the Dingoo A320 and later OpenDingux handhelds),
branch `nzeus` on top of upstream `21084ac`: the console's changes to the
emulator are commits on that branch, and the player around it lives in this
folder.

PCSX4ALL draws, plays sound and reads buttons through SDL; the console has no
SDL. `sdlshim/` provides exactly the SDL calls PCSX4ALL makes:

| | |
|---|---|
| Screen | the console's 2D engine (GE) reads the PS1 video memory, converts its 15-bit colours and stretches the picture over the 640x480 screen; without the GE driver the processor does it (`/dev/fb0`, same checks as `nzeus-retro`) |
| Sound | a thread asks the emulator for 44100 Hz stereo and writes it to the ALSA card through nzeus-emulators' `common/hw_sound.c` |
| Buttons | same keys as `nzeus-retro`; **SELECT + START** leaves (memory cards are flushed first), Vol+/Vol- change the volume |

Key map (PCSX4ALL's own, as on the Dingoo/GCW): D-pad = D-pad, A(ctrl) = Circle,
B(alt) = Cross, X(space) = Triangle, Y(shift) = Square, L/R = L1/R1,
PgUp/PgDn = L2/R2.

On NZEUS Deck it is the App Store package `nzeus-ps1` (packed by
[nzeus-emulators](https://github.com/hedgeg0d/nzeus-emulators)), started as
`nzeus-ps1 -iso GAME` with `HOME` = the Deck's PlayStation saves folder: memory
cards, save states and settings go to `$HOME/.pcsx4all`. BIOS files are looked
for in `NZ_GAMES_BIOS` (the Deck's BIOS folder on the SD card): an original
BIOS found there (`scph1001.bin`, `scph5501.bin`, `scph7001.bin`, ..., any case)
is used, otherwise PCSX4ALL's HLE BIOS.

## Building

```
make -C nzeus                   # out/nzeus-ps1: -O3, LTO and the profile in pgo/
make -C nzeus TOOLCHAIN=gcc     # out-gcc/nzeus-ps1: GCC, -mtune=74kc, LTO
make -C nzeus PGO=0 LTO=0 OPT=-O2
```

The default build uses clang + lld. The GCC build uses the mipsel-linux-gnu
cross C and C++ compilers and GNU binutils (set GCC_SUFFIX=-12 for versioned
compiler names). It targets MIPS32r2 with 74Kc scheduling. The bundled LLVM
profile is specific to Clang, so GCC builds default to PGO=0.

Both builds need a Debian 12 mipsel sysroot (`SYSROOT`, with `zlib1g-dev`
unpacked into it) and the nzeus-emulators tree (`NZEUS_EMULATORS`, default
`~/Projects/nzeus-emulators`): the screen, sound, GE and menu code is shared
with the other players and lives in its `common/`.

The recompiler writes absolute addresses, so everything is built without
position-independent code, and the program is linked **statically** (a
non-PIC program cannot call Debian's `libc_nonshared` pieces such as `atexit`).
Debian's mipsel C library lacks the `.note.GNU-stack` marker, so lld links with
`-z execstack` and `fix-gnu-stack.py` clears the flag again afterwards.

## The PGO profile

`pgo/nzeus-ps1.profdata.gz` contains the profile recording how often code
runs while games are played. The compiler uses it to lay out and inline the
program. To take a new
one (after changes to the emulator, or with other games):

1. `nzeus/profrt.sh` once: builds compiler-rt's profile runtime for mipsel
   (needs the compiler-rt sources, see the script).
2. `make -C nzeus pgo-gen`: `out-pgo-gen/nzeus-ps1`, slower, counts as it runs.
3. On the console, play with it:
   `env HOME=... LLVM_PROFILE_FILE=/data/somewhere/%p.profraw nzeus-ps1 -iso GAME.cue`;
   leaving the game (or SIGTERM) writes the file.
4. `make -C nzeus pgo-merge RAW="a.profraw b.profraw"`, then `make -C nzeus`.

Measured on the console (Crash Bandicoot, heavy scenes, the player's own
statistics): -O2 53.5 fps on average, -O3 + LTO + PGO 57.0.

## Profiling on the console

The console has no perf tool. `prof.c` is a small sampling profiler:

```
make -C nzeus PROF=1 OUT=$PWD/nzeus/out-prof    # nzeus-ps1 with the profiler built in
NZ_PROF=/data/x.prof NZ_PROF_SECONDS=600 nzeus-ps1 ...   (writes /data/x.prof.PID on exit)
nzeus/prof.py x.prof.PID nzeus/out-prof/nzeus-ps1
```

## Running

```
env HOME=/data/nzeus/deck/nzeus/games/ps1 nzeus-ps1 -iso GAME.cue
```

(The Games app does that for `.cue`, `.iso` and `.pbp` files.) Settings, memory
cards (`memcards/`) and an optional BIOS (`bios/scph1001.bin`) live in
`$HOME/.pcsx4all`; without a BIOS the emulator uses its built-in one (HLE),
which is enough for most games.

`NZ_SHIM_STATS=1` prints a line every 2 s: pictures/s, flip time, the
emulator's own numbers and the CPU share of its thread.
