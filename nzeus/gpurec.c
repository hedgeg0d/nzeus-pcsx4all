/* gpurec.c - records what the emulator tells the PS1 GPU, for gpubench.
 *
 *   NZ_GPU_REC=FILE nzeus-ps1 ...
 *
 * Nothing happens until the file FILE.go appears (touch it while the game is
 * at the scene to record). Then the GPU's state (video memory and registers)
 * is saved, and every GP0 command, GP1 write and shown frame is noted for
 * NZ_GPU_REC_FRAMES frames (default 300); FILE is written and the recording
 * stops. gpubench plays it back without the rest of the emulator.
 *
 * FILE: "NZGR", version 1, sizeof(gpu_unai_config_t), the config,
 * GPUFreeze_t, then records: u32 tag | n << 8, n words (tag 1 = GP0 words,
 * 2 = a GP1 write, 3 = a frame shown). */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "plugins.h"
#include "gpu/gpu_unai/gpu.h"

extern void (*nz_gpu_rec)(int tag, const uint32_t *words, int n);

static const char *path;
static uint32_t *buf;
static size_t len, cap;
static unsigned frames, frames_max;
static int failed;
static GPUFreeze_t *state;

static void put(const uint32_t *w, size_t n)
{
	if (failed)
		return;
	if (len + n > cap) {
		size_t ncap = cap ? cap * 2 : 1 << 20;
		uint32_t *nb;

		while (ncap < len + n)
			ncap *= 2;
		nb = realloc(buf, ncap * 4);
		if (!nb) {
			failed = 1;
			return;
		}
		buf = nb;
		cap = ncap;
	}
	memcpy(buf + len, w, n * 4);
	len += n;
}

static void finish(void)
{
	uint32_t head[3] = { 0x52475a4e, 1, sizeof(gpu_unai_config_ext) };	/* "NZGR" */
	FILE *f;

	nz_gpu_rec = NULL;
	if (failed) {
		fprintf(stderr, "gpurec: out of memory, nothing written\n");
	} else if ((f = fopen(path, "wb"))) {
		fwrite(head, sizeof head, 1, f);
		fwrite(&gpu_unai_config_ext, sizeof gpu_unai_config_ext, 1, f);
		fwrite(state, sizeof *state, 1, f);
		fwrite(buf, 4, len, f);
		fclose(f);
		fprintf(stderr, "gpurec: %u frames, %zu words in %s\n", frames, len, path);
	} else {
		perror(path);
	}
	free(buf);
	free(state);
	buf = NULL;
	state = NULL;
	path = NULL;	/* once per run */
}

static void rec(int tag, const uint32_t *words, int n)
{
	uint32_t h = tag | (uint32_t)n << 8;

	put(&h, 1);
	if (n)
		put(words, n);
	if (tag == 3 && ++frames >= frames_max)
		finish();
}

/* called by the player once per shown picture */
void nz_gpurec_frame(void)
{
	static unsigned tick;
	char go[512];
	const char *s;

	if (!path) {
		if (tick)
			return;
		tick = 1;
		path = getenv("NZ_GPU_REC");
		if (!path)
			return;
		s = getenv("NZ_GPU_REC_FRAMES");
		frames_max = s ? atoi(s) : 300;
	}
	if (nz_gpu_rec || ++tick % 30)
		return;
	snprintf(go, sizeof go, "%s.go", path);
	if (access(go, F_OK))
		return;
	unlink(go);
	state = malloc(sizeof *state);
	if (!state)
		return;
	state->ulFreezeVersion = 1;
	GPU_freeze(1, state);
	fprintf(stderr, "gpurec: recording %u frames\n", frames_max);
	nz_gpu_rec = rec;
}
