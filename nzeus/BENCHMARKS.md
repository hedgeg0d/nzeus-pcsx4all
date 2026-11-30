# Benchmarks (MIPS 74Kc 900 MHz, HC16xx GE)

All runs below were measured on the console using deterministic input trace replay (`NZ_BENCH_RECORD` / `NZ_BENCH_REPLAY`, generated with `nzeus/bench_trace.py`).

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
