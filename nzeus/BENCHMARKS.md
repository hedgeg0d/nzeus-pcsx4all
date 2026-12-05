# Benchmarks (MIPS 74Kc 900 MHz, HC16xx GE)

All runs below were measured on the console using deterministic input trace replay (`NZ_BENCH_RECORD` / `NZ_BENCH_REPLAY` in a `make BENCH=1` build; sections 1-3 used the older generated shim `nzeus/bench_trace.py`, now replaced by the `NZ_BENCH` macro).

## 1. Clang PGO+LTO vs GCC 12 PGO (Tekken 3, 368x480x15)

GCC 12 PGO profile was collected across 4 games (3 min each): Pepsiman (Japan), Crash Bandicoot, Castlevania: Symphony of the Night (USA), and Tekken 3 (USA).

Replay (`polls=3000`, `flips=2581`):

| Build | Flags | Elapsed (ms) | Avg FPS | In-game `STATS` | Avg frame (ms) | `flip_ms` | Emu (`frame - flip`) |
| :--- | :--- | ---: | ---: | ---: | ---: | ---: | ---: |
| **Clang PGO + LTO** | `-O3 -flto -march=mips32r2` + Clang PGO | 89636.00 | **28.78** | ~26.8–27.6 | 34.74 | 13.58 | 21.16 |
| **GCC 12 PGO** (no LTO) | `-O3 -march=74kc -mtune=74kc` + GCC PGO | 93987.33 | 27.45 | ~25.7–26.9 | 36.43 | 15.96 | 20.47 |
| **GCC 12 PGO + LTO** | `-O3 -flto -march=74kc -mtune=74kc` + GCC PGO | 99534.82 | 25.92 | ~24.4–25.1 | 38.58 | 18.16 | 20.42 |

Clang PGO + LTO remains faster overall and is kept as the default toolchain.

## 2. Sampling Profile (`PROF=1`) on Tekken 3

`17500` samples (`70.0` s at `250` Hz), `NZ_PROF_SKIP=15`:

- `22.56%` `video_flip` (CPU scaling fallback in `sdlshim.c`)
- `15.35%` `memcpy` (`vout_copy_now`)
- `12.46%` `gpuPolySpanFn<32>`
- `12.09%` `[anon]` (MIPS dynarec)
- `10.49%` `gpuPolySpanFn<161>`
- `3.95%` `gpuDrawPolyFT`
- `3.55%` `loop2`
- `3.30%` `do_cmd_list`

A `368x480` 16-bit frame (`353280` bytes) exceeded `ge_room` (`band_off - src_off = 352256` bytes when `BAND_MAX = 80`) by 1024 bytes, causing GE copy/stretch to fall back to CPU.

## 3. `BAND_MAX = 64` in `hw_ge.c` (`nzeus-emulators` `dd66cbf`)

Shrinking `BAND_MAX` from `80` to `64` frees 40 KiB in `ge_room` (`393216` bytes), enabling hardware GE copy/stretch for `368x480` frames.

### Tekken 3 (`368x480x15`, `polls=3000`, `flips=2581`)

| Variant | Elapsed (ms) | Avg FPS | In-game `STATS` | Avg frame (ms) | `flip_ms` |
| :--- | ---: | ---: | ---: | ---: | ---: |
| Baseline (`BAND_MAX=80`) | 89636.00 | 28.78 | ~26.8–27.6 | 34.74 | 13.58 |
| **`BAND_MAX=64`** | **64260.55** | **40.15 (+39.5%)** | ~39.0–41.1 | **24.91** | **2.18** |
| `BAND_MAX=64` + `-fstrict-aliasing` (`gpu_unai`) | 64107.30 | 40.25 | ~39.1–41.2 | 24.85 | 2.18 |

`-fstrict-aliasing` on `gpu_unai` was not kept (+0.10 fps is within noise).

### Crash Bandicoot (`512x240x15`, `polls=4470`, `flips=1772`)

| Variant | Elapsed (ms) | Avg FPS (whole run) | In-game `STATS` | Avg frame (ms) | `flip_ms` |
| :--- | ---: | ---: | ---: | ---: | ---: |
| Baseline (`BAND_MAX=80`) | 74461.12 | 23.78 | 60/60 (30.0 flips/s) | 42.04 | 1.56 |
| **`BAND_MAX=64`** | 74460.82 | 23.78 | 60/60 (30.0 flips/s) | 42.04 | 1.56 |

No regression in performance or visuals. (`avg_fps` over the whole run includes initial CD loading before gameplay; in-game rendering runs at full 30.0 flips/s, 60/60 VSync.)

## 4. AVP drawing split on the SCPU (Tekken 3, kernel 1188 MHz `nofpu`)

### Pieces

- **`make BENCH=1`** builds the emulator with the benchmark instrumentation (`NZ_BENCH` in
  `sdlshim/sdlshim.c`; a normal build has none of it):
  - `NZ_BENCH_RECORD=FILE` writes the buttons of every input poll, `NZ_BENCH_REPLAY=FILE` plays
    them back and exits at the end of the trace;
  - at exit `BENCH_TOTAL` (flips, time, average fps, frames over 16.7 ms);
  - every 300 flips `BENCH_CRC`, a CRC32 of the picture shown, to prove two runs drew the same.
- **`bench/hc16xx/replay.sh`** runs on the console (HiChip HC16xx: the NZEUS R36S clone,
  HC1600A); other consoles get their own directory next to it. Parameters: the game, the trace,
  `--avp` (draw on the SCPU too), `--avp-rows N`, `--avp-static`, `--record SECONDS`, `--capped`.
  It starts from a fixed emulator HOME (`bench/hc16xx/home/`), waits until the console has been up
  for 5 minutes, stops the Deck GUI for the run and checks afterwards that the SCPU registers are
  back to their reset values.
- **`bench/hc16xx/bench.sh`** runs on the PC: builds, copies everything over ssh, runs
  `replay.sh` and compares the CRCs with the reference.
- **`bench/traces/`**: input traces and their reference CRCs (`# vary:` lists flips whose picture
  depends on timing).

### Reproduce

```sh
G="/sdcard/nzeus/games/roms/psx/Tekken 3/Tekken 3 (USA).cue"   # where the game is on the console
nzeus/bench/hc16xx/bench.sh --game "$G" --avp --runs 3          # with the SCPU
nzeus/bench/hc16xx/bench.sh --game "$G" --skip-build            # main CPU only
```

On the console directly (after a `bench.sh` run copied the files to `/data/nzeus/bench/hc16xx`):

```sh
cd /data/nzeus/bench/hc16xx && sh replay.sh --avp "$G" trace mytag
```

### AVP modes

- `--avp`: the screen is split into two bands, the SCPU draws the upper one, the main CPU the
  lower. After every frame the border moves by the measured drawing times of both CPUs (if the
  main CPU waited for the SCPU at the frame end the border moves up by what the wait is worth in
  rows; if the SCPU left room it moves down by half of it). `--avp-rows N` is only where the
  border starts (N/12 of the rows, default 9); in Tekken 3 it settles around row 300 of 480.
  Also on: the GE picture copy runs in the background, and drawing that arrives while it runs is
  noted down and done when it finished.
  (Environment: `NZ_AVP=N NZ_AVP_BAND=2 NZ_ASYNC_FLIP=1 NZ_AVP_DEFER=1 NZ_AVP_IMG=scpu-gpu.img`.)
- `--avp --avp-static`: no balancing, the SCPU always draws N of every 12 rows (`NZ_AVP_BAND=0`).

### Conditions

- Trace `bench/traces/tekken3-usa-practice.trace` (sha256 `a190cbac…`): practice mode, AI off,
  7140 input polls, 6692 flips. Game: Tekken 3 (USA), `.cue` sha256 `fc231f1b…`, track 1
  `6b660e62…`. HLE BIOS.
- Uncapped (`-noframelimit`), LineSkip 0, sound on, GE scaling on.
- Kernel `#13`, 1188 MHz, `nofpu` (advapi32.dll sha256 `f9385426…`, the kernel of the
  `avp-beta-1` release). The SCPU runs at 900 MHz.
- Wait after a boot: a run started right after a boot measured 64.8 fps instead of 73.5 (3x the
  kernel time, 89 frames over 40 ms). `replay.sh` waits for 5 minutes of uptime.

### Results (2026-12-05, source `852ed65` + this benchmark)

| Mode | Avg FPS | Avg frame (ms) | Frames over 16.7 ms | CRC |
| :--- | ---: | ---: | ---: | :--- |
| main CPU only | 49.97 | 20.01 | 5566 | 23/23 |
| `--avp` run 1 | 73.80 | 13.55 | 139 | 23/23 |
| `--avp` run 2 | 73.96 | 13.52 | 139 | 23/23 |
| `--avp`, the original 2026-12-01 binary | 73.51 | 13.60 | 150 | 23/23 |

Run to run spread is about ±0.2 fps and ±10 slow frames.

### The same binary from the same commit

The build is reproducible: checkout paths are mapped out (`-ffile-prefix-map`) and `__DATE__` /
`__TIME__` come from the last commit (`SOURCE_DATE_EPOCH`), so two checkouts of one commit built
with the same toolchain give byte-identical files, whatever directory they are in:

```sh
make -C nzeus OUT=out/bench BENCH=1 NZ_AVP=1 VRAM_STRIDE=1040 CCACHE= all
VRAM_STRIDE=1040 nzeus/avp/build-scpu.sh nzeus/out/bench/scpu
sha256sum nzeus/out/bench/nzeus-ps1 nzeus/out/bench/scpu/scpu-gpu.img
```

The toolchain the published files were built with:

| part | version |
| :--- | :--- |
| player compiler and linker | clang 23.1.5, LLD 23.1.5 (`TOOLCHAIN=clang`, -O3, LTO, PGO profile `pgo/nzeus-ps1.profdata.gz`) |
| SCPU program | Debian 12 `gcc-12-mipsel-linux-gnu` 12.2.0-14, binutils 2.40 (`avp/build-scpu.sh`, PGO `pgo/scpu-gpu.gcda.gz`) |
| sysroot (`SYSROOT`) | Debian 12 mipsel: libc6-dev 2.36-9+deb12u14, zlib1g-dev 1:1.2.13.dfsg-1, libstdc++-12-dev / libgcc-12-dev 12.2.0-14 |
| `nzeus-emulators` (`NZEUS_EMULATORS`) | branch `nzeus-avp-split` |

A different compiler version gives a different binary (and the bundled PGO profile may not fit
it), but the benchmark results should stay close; the picture CRCs must still match.
