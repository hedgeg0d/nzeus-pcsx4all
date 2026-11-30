#!/usr/bin/env python3
"""Generate an instrumented copy of nzeus/sdlshim/sdlshim.c with
NZ_BENCH_RECORD / NZ_BENCH_REPLAY support for deterministic FPS benchmarks.

Usage:
    python3 nzeus/bench_trace.py [OUT_C]
"""
import sys
from pathlib import Path

HERE = Path(__file__).resolve().parent
SRC = HERE / "sdlshim" / "sdlshim.c"
OUT = Path(sys.argv[1]) if len(sys.argv) > 1 else HERE / "out" / "sdlshim_bench.c"

src = SRC.read_text()

bench_helpers = r"""
/* ---- bench record/replay & frame timing ---- */
static FILE *bench_fp;
static int bench_mode; /* 1=record, 2=replay */
static unsigned long long bench_polls, bench_flips, bench_over_16_7;
static long long bench_t0, bench_prev_flip, bench_flip_ns;

static void bench_print_total(void)
{
	long long t1 = mono_ns();
	double elapsed_ms = bench_t0 ? (t1 - bench_t0) / 1e6 : 0.0;
	double avg_fps = (elapsed_ms > 0.0 && bench_flips > 1) ? ((bench_flips - 1) * 1000.0 / elapsed_ms) : 0.0;
	double avg_frame_ms = (bench_flips > 1) ? (elapsed_ms / (double)(bench_flips - 1)) : 0.0;
	double avg_flip_ms = bench_flips ? (bench_flip_ns / 1e6 / (double)bench_flips) : 0.0;
	fprintf(stderr, "BENCH_TOTAL polls=%llu flips=%llu elapsed_ms=%.2f avg_fps=%.2f avg_frame_ms=%.2f avg_flip_ms=%.2f over_16_7ms=%llu\n",
		bench_polls, bench_flips, elapsed_ms, avg_fps, avg_frame_ms, avg_flip_ms, bench_over_16_7);
	fflush(stderr);
}

static void bench_init(void)
{
	static int inited_bench;
	const char *p;
	if (inited_bench) return;
	inited_bench = 1;
	if ((p = getenv("NZ_BENCH_RECORD")) && *p) {
		bench_fp = fopen(p, "wb");
		if (bench_fp) { bench_mode = 1; atexit(bench_print_total); }
	} else if ((p = getenv("NZ_BENCH_REPLAY")) && *p) {
		bench_fp = fopen(p, "rb");
		if (bench_fp) { bench_mode = 2; atexit(bench_print_total); }
	}
}
"""

target_flip = "int SDL_Flip(SDL_Surface *s)\n{"
assert target_flip in src, "SDL_Flip signature not found"
src = src.replace(target_flip, bench_helpers + "\n" + target_flip, 1)

old_flip_tail = """\tt = mono_ns();
\tint r = flip_real(s);

\tst_flip_ns += mono_ns() - t;
\tst_flips++;
\tstats();
\treturn r;"""

new_flip_tail = """\tt = mono_ns();
\tint r = flip_real(s);
\tlong long t_end = mono_ns();
\tlong long flip_dt = t_end - t;

\tst_flip_ns += flip_dt;
\tst_flips++;
\tif (bench_mode) {
\t\tif (bench_flips == 0) {
\t\t\tbench_t0 = t_end;
\t\t} else {
\t\t\tlong long frame_dt = t_end - bench_prev_flip;
\t\t\tif (frame_dt > 16666667LL) bench_over_16_7++;
\t\t}
\t\tbench_prev_flip = t_end;
\t\tbench_flip_ns += flip_dt;
\t\tbench_flips++;
\t}
\tstats();
\treturn r;"""
assert old_flip_tail in src, "SDL_Flip tail not found"
src = src.replace(old_flip_tail, new_flip_tail, 1)

old_keys = """Uint8 *SDL_GetKeyState(int *numkeys)
{
\tfinish_training_if_requested();
\tread_buttons(NULL);
\tif (numkeys) *numkeys = SDLK_LAST + 1;
\treturn keystate;
}"""

new_keys = """Uint8 *SDL_GetKeyState(int *numkeys)
{
\tfinish_training_if_requested();
\tbench_init();
\tif (bench_mode == 2 && bench_fp) {
\t\tuint16_t mask = 0;
\t\tunsigned k;
\t\tread_buttons(NULL);
\t\tif (fread(&mask, sizeof mask, 1, bench_fp) != 1) {
\t\t\tfclose(bench_fp);
\t\t\tbench_fp = NULL;
\t\t\tSDL_Quit();
\t\t\texit(0);
\t\t}
\t\tfor (k = 0; k < sizeof keymap / sizeof *keymap; k++)
\t\t\tkeystate[keymap[k].sym] = (Uint8)((mask >> k) & 1u);
\t\tbench_polls++;
\t} else {
\t\tread_buttons(NULL);
\t\tif (bench_mode == 1 && bench_fp) {
\t\t\tuint16_t mask = 0;
\t\t\tunsigned k;
\t\t\tfor (k = 0; k < sizeof keymap / sizeof *keymap; k++)
\t\t\t\tif (keystate[keymap[k].sym]) mask |= (uint16_t)(1u << k);
\t\t\tfwrite(&mask, sizeof mask, 1, bench_fp);
\t\t\tbench_polls++;
\t\t\tif ((bench_polls % 30) == 0) fflush(bench_fp);
\t\t}
\t}
\tif (numkeys) *numkeys = SDLK_LAST + 1;
\treturn keystate;
}"""
assert old_keys in src, "SDL_GetKeyState not found"
src = src.replace(old_keys, new_keys, 1)

OUT.parent.mkdir(parents=True, exist_ok=True)
OUT.write_text(src)
print(f"wrote {OUT}")
