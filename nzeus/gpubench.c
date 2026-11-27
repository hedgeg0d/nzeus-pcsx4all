/* gpubench - plays a gpurec recording back through gpulib and the Unai
 * renderer only, and says how long the drawing took and what came out.
 *
 *   gpubench FILE [ROUNDS]
 *
 * Every round starts from the recorded state and plays all of it. It prints
 * the time per round and per frame (the best round, and the average), and a
 * hash of the video memory at the end: a change to the renderer that should
 * not change the picture must leave the hash as it was. */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "psxcommon.h"
#include "plugins.h"
#include "plugin_lib.h"
#include "gpu/gpu_unai/gpu.h"
#include "gpu/gpulib/gpu.h"

/* what gpulib wants from the rest of the emulator: nothing is shown here */
int vout_init(void) { return 0; }
int vout_finish(void) { return 0; }
void vout_update(void) {}
void vout_blank(void) {}
void vout_set_config(const struct gpulib_config_t *config) { (void)config; }
void update_window_size(int w, int h) { (void)w; (void)h; }
void pl_clear_borders(void) {}
void *nz_gpu_vram(size_t front, size_t back) { (void)front; (void)back; return NULL; }

PcsxConfig Config;
struct pl_data_t pl_data;
uint32_t hSyncCount, frame_counter;

static long long now_ns(void)
{
	struct timespec t;

	clock_gettime(CLOCK_MONOTONIC, &t);
	return t.tv_sec * 1000000000LL + t.tv_nsec;
}

int main(int argc, char **argv)
{
	static GPUFreeze_t state;
	uint32_t head[3], *rec, h, hash;
	size_t n, i, words;
	unsigned rounds, r, frames = 0;
	long long best = -1, sum = 0;
	FILE *f;

	if (argc < 2) {
		fprintf(stderr, "usage: gpubench FILE [ROUNDS]\n");
		return 2;
	}
	rounds = argc > 2 ? atoi(argv[2]) : 5;
	f = fopen(argv[1], "rb");
	if (!f || fread(head, sizeof head, 1, f) != 1 || head[0] != 0x52475a4e || head[1] != 1 ||
	    head[2] != sizeof gpu_unai_config_ext) {
		fprintf(stderr, "gpubench: %s is not a recording of this version\n", argv[1]);
		return 3;
	}
	if (fread(&gpu_unai_config_ext, sizeof gpu_unai_config_ext, 1, f) != 1 ||
	    fread(&state, sizeof state, 1, f) != 1) {
		fprintf(stderr, "gpubench: %s is cut short\n", argv[1]);
		return 3;
	}
	fseek(f, 0, SEEK_END);
	words = (ftell(f) - sizeof head - sizeof gpu_unai_config_ext - sizeof state) / 4;
	fseek(f, sizeof head + sizeof gpu_unai_config_ext + sizeof state, SEEK_SET);
	rec = malloc(words * 4);
	if (!rec || fread(rec, 4, words, f) != words) {
		fprintf(stderr, "gpubench: cannot read %s\n", argv[1]);
		return 3;
	}
	fclose(f);

	if (GPU_init()) {
		fprintf(stderr, "gpubench: GPU_init failed\n");
		return 3;
	}

	for (r = 0; r < rounds; r++) {
		long long t0, t;

		GPU_freeze(0, &state);
		frames = 0;
		t0 = now_ns();
		for (i = 0; i < words; i += 1 + n) {
			h = rec[i];
			n = h >> 8;
			switch (h & 0xff) {
			case 1:
				GPU_writeDataMem(rec + i + 1, (int)n);
				break;
			case 2:
				GPU_writeStatus(rec[i + 1]);
				break;
			case 3:
				frames++;
				frame_counter++;
				GPU_updateLace();
				break;
			}
		}
		t = now_ns() - t0;
		sum += t;
		if (best < 0 || t < best)
			best = t;
	}

	hash = 2166136261u;
	for (i = 0; i < 1024 * 512; i++)
		hash = (hash ^ ((uint16_t *)gpu.vram)[i]) * 16777619u;
	printf("%u frames x %u rounds: best %.2f ms per frame (%.1f ms), average %.2f ms per frame; vram hash %08x\n",
	       frames, rounds, best / 1e6 / frames, best / 1e6, sum / 1e6 / rounds / frames, hash);
	return 0;
}
