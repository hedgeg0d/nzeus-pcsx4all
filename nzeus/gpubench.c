/* gpubench - plays a gpurec recording back through gpulib and the Unai
 * renderer only, and says how long the drawing took and what came out.
 *
 *   gpubench FILE [ROUNDS]
 *
 * Every round starts from the recorded state and plays all of it. It prints
 * the time per round and per frame (the best round, and the average), and a
 * hash of the video memory at the end: a change to the renderer that should
 * not change the picture must leave the hash as it was.
 *
 * NZ_PERF=1: also the processor's own counters over all rounds (cycles,
 * instructions, L1 data cache reads and misses). */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <linux/perf_event.h>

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
#ifdef NZ_AVP_SPLIT
/* NZ_AVP=N: the AVP (SCPU) draws N of every 12 rows; NZ_AVP_IMG = its image (scpu-gpu.img) */
void *nz_avp_setup(const char *image, int share, size_t front, size_t size);
void nz_avp_wait_idle(void);
void nz_avp_sync_for_read(void);
void nz_avp_check(const char *when);
void nz_avp_trace_dump(FILE *f);
int nz_avp_on(void);
void *nz_gpu_vram(size_t front, size_t back)
{
	const char *n = getenv("NZ_AVP");
	if (!n || atoi(n) <= 0) return NULL;
	void *v = nz_avp_setup(getenv("NZ_AVP_IMG") ? getenv("NZ_AVP_IMG") : "scpu-gpu.img", atoi(n), front, back);
	if (!v) exit(4);
	return v;
}
#else
void *nz_gpu_vram(size_t front, size_t back) { (void)front; (void)back; return NULL; }
#define nz_avp_wait_idle() do {} while (0)
#define nz_avp_sync_for_read() do {} while (0)
#define nz_avp_check(w) do {} while (0)
#define nz_avp_trace_dump(f) do {} while (0)
#define nz_avp_on() 0
#endif

PcsxConfig Config;
struct pl_data_t pl_data;
uint32_t hSyncCount, frame_counter;

static const struct { const char *name; uint32_t type; uint64_t config; } counters[] = {
	{ "cycles", PERF_TYPE_HARDWARE, PERF_COUNT_HW_CPU_CYCLES },
	{ "instructions", PERF_TYPE_HARDWARE, PERF_COUNT_HW_INSTRUCTIONS },
	{ "L1D reads", PERF_TYPE_HW_CACHE, PERF_COUNT_HW_CACHE_L1D | PERF_COUNT_HW_CACHE_OP_READ << 8 |
		PERF_COUNT_HW_CACHE_RESULT_ACCESS << 16 },
	{ "L1D read misses", PERF_TYPE_HW_CACHE, PERF_COUNT_HW_CACHE_L1D | PERF_COUNT_HW_CACHE_OP_READ << 8 |
		PERF_COUNT_HW_CACHE_RESULT_MISS << 16 },
	{ "L1D write misses", PERF_TYPE_HW_CACHE, PERF_COUNT_HW_CACHE_L1D | PERF_COUNT_HW_CACHE_OP_WRITE << 8 |
		PERF_COUNT_HW_CACHE_RESULT_MISS << 16 },
};
#define NCOUNTERS (sizeof counters / sizeof *counters)
static int perf_fd[NCOUNTERS];

static void perf_open(void)
{
	unsigned i;

	for (i = 0; i < NCOUNTERS; i++) {
		struct perf_event_attr a;

		memset(&a, 0, sizeof a);
		a.size = sizeof a;
		a.type = counters[i].type;
		a.config = counters[i].config;
		a.disabled = 1;
		a.exclude_kernel = 1;
		/* the 74Kc has 4 counters: with more events the kernel takes turns, so scale */
		a.read_format = PERF_FORMAT_TOTAL_TIME_ENABLED | PERF_FORMAT_TOTAL_TIME_RUNNING;
		perf_fd[i] = syscall(SYS_perf_event_open, &a, 0, -1, -1, 0);
		if (perf_fd[i] < 0)
			perror(counters[i].name);
	}
}

static void perf_switch(int on)
{
	unsigned i;

	for (i = 0; i < NCOUNTERS; i++)
		if (perf_fd[i] >= 0)
			ioctl(perf_fd[i], on ? PERF_EVENT_IOC_ENABLE : PERF_EVENT_IOC_DISABLE, 0);
}

static void perf_print(unsigned frames)
{
	unsigned i;

	for (i = 0; i < NCOUNTERS; i++) {
		uint64_t v[3];

		if (perf_fd[i] >= 0 && read(perf_fd[i], v, sizeof v) == sizeof v && v[2])
			printf("  %-17s %12.0f per frame (counted %.0f%% of the time)\n", counters[i].name,
			       (double)v[0] * v[1] / v[2] / frames, 100.0 * v[2] / v[1]);
	}
}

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
	unsigned max_frames = getenv("NZ_FRAMES") ? atoi(getenv("NZ_FRAMES")) : 0;	/* debugging */
	unsigned long max_recs = getenv("NZ_RECS") ? atol(getenv("NZ_RECS")) : 0, recs = 0;	/* debugging */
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

	if (getenv("NZ_GUARD")) {	/* debugging: does anything touch VRAM past row 511? */
		uintptr_t a = ((uintptr_t)(gpu.vram + 512 * NZ_VRAM_STRIDE) + 4095) & ~(uintptr_t)4095;
		if (mprotect((void *)a, atoi(getenv("NZ_GUARD")) << 12, PROT_NONE)) perror("mprotect");
		fprintf(stderr, "guard: %d pages from %p (vram %p)\n", atoi(getenv("NZ_GUARD")), (void *)a, (void *)gpu.vram);
	}
	extern unsigned int *nz_trace_buf, nz_trace_n, nz_gt_count, nz_trace_target;
	static unsigned int tbuf[512];
	if (getenv("NZ_TRACE") && !nz_avp_on()) { nz_trace_target = atoi(getenv("NZ_TRACE")); nz_trace_buf = tbuf; }
	if (getenv("NZ_PERF"))
		perf_open();
	for (r = 0; r < rounds; r++) {
		long long t0, t;

		nz_avp_wait_idle();
		GPU_freeze(0, &state);
		if (getenv("NZ_AVP_CHECK")) nz_avp_check("after load");
		frames = 0;
		t0 = now_ns();
		perf_switch(1);
		for (i = 0; i < words; i += 1 + n) {
			if (max_recs && recs++ >= max_recs) break;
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
				if (max_frames && frames >= max_frames) { i = words; continue; }
				frames++;
				frame_counter++;
				GPU_updateLace();
				break;
			}
		}
		nz_avp_wait_idle();	/* the round ends when both cores are done */
		perf_switch(0);
		t = now_ns() - t0;
		sum += t;
		if (best < 0 || t < best)
			best = t;
	}

	if (getenv("NZ_AVP_CHECK")) nz_avp_check("at the end");
	nz_avp_sync_for_read();
	hash = 2166136261u;
	for (i = 0; i < 1024 * 512; i++)	/* (as the PS1 lays it out, whatever the row stride) */
		hash = (hash ^ gpu.vram[i / 1024 * NZ_VRAM_STRIDE + i % 1024]) * 16777619u;
	if (getenv("NZ_TRACE_OUT")) {	/* debugging: the traced poly, one word per line */
		FILE *t = fopen(getenv("NZ_TRACE_OUT"), "w");
		if (t) {
			if (nz_avp_on()) nz_avp_trace_dump(t);
			else for (i = 0; i < nz_trace_n && i < 512; i++) fprintf(t, "%08x\n", tbuf[i]);
			fclose(t);
		}
	}
	fprintf(stderr, "gt polys: %u\n", nz_gt_count);
	if (getenv("NZ_DUMP")) {	/* debugging: the VRAM as the PS1 lays it out */
		FILE *d = fopen(getenv("NZ_DUMP"), "wb");
		for (i = 0; d && i < 512; i++) fwrite(gpu.vram + i * NZ_VRAM_STRIDE, 2, 1024, d);
		if (d) fclose(d);
	}
	printf("%u frames x %u rounds: best %.2f ms per frame (%.1f ms), average %.2f ms per frame; vram hash %08x\n",
	       frames, rounds, best / 1e6 / frames, best / 1e6, sum / 1e6 / rounds / frames, hash);
	if (getenv("NZ_PERF"))
		perf_print(frames * rounds);
	return 0;
}
