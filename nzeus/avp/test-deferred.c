/* Headless regression stream. Run avp-test without NZ_AVP for the reference hash, then with
 * NZ_AVP_SIM=1..12 and NZ_AVP_SIM_DELAY=3. No console, MMIO, or SCPU image needed.
 * Reuse gpubench's frontend stubs and globals; its unused main is garbage-collected. */
#define main gpubench_unused_main
#include "../gpubench.c"
#undef main
#include <assert.h>

static unsigned snapshots;
static uint16_t expected;
static int pending_polls;
int nz_vout_frame_pending(void)
{
	if (pending_polls) { pending_polls--; return 1; }
	return 0;
}
static void snapshot(void *data)
{
	assert(*(unsigned *)data == 0x12345678);
	assert(gpu.vram[400 * NZ_VRAM_STRIDE + 20] == expected);
	snapshots++;
	pending_polls = 5;
}

static void send(uint32_t *words, int n) { GPU_writeDataMem(words, n); }

int main(int argc, char **argv)
{
	(void)argv;
	assert(GPU_init() == 0);
	gpu_unai_config_ext.ilace_force = 0;
	extern void nz_gpu_set_ilace(int);
	nz_gpu_set_ilace(0);
	uint32_t settings[] = { 0xe1000123, 0xe2000000, 0xe3000000,
		0xe407ffff, 0xe5000000, 0xe6000000 };
	send(settings, 6);
	assert((GPU_readStatus() & 0x7ff) == 0x123);
	renderer_deferred_drain();
	int active = renderer_deferred_active();
	/* An implicit texture-page update is visible at submit time, even for a degenerate
	 * textured triangle. Drawing older settings later must not roll this back. */
	uint32_t texture[] = { 0x24808080, 0, 0, 0, 0x00560000, 0, 0 };
	send(texture, 7);
	assert((GPU_readStatus() & 0x1ff) == 0x56);
	renderer_deferred_drain();
	assert((GPU_readStatus() & 0x1ff) == 0x56);
	if (active) {
		extern int do_cmd_list(unsigned int *, int, int *);
		uint32_t incomplete[] = { 0xe1000123, 0x20010203, 0 };
		int last;
		assert(do_cmd_list(incomplete, 3, &last) == 1 && last == -1);
		uint32_t transfer[] = { 0xa0000000, 0, 0x00010001 };
		assert(do_cmd_list(transfer, 3, &last) == 0 && last == 0xa0);
		renderer_deferred_drain();
	}
	send(settings, 6);

	/* Upload split across GP0 calls, odd width and final odd pixel. Input ownership must
	 * survive immediately overwriting the caller's buffer; transfer state is submit-time. */
	uint32_t begin[] = { 0xa0000000, (400u << 16) | 20, (2u << 16) | 3, 0x22221111 };
	send(begin, 4);
	assert(gpu.dma.h == 2 && gpu.dma.offset == 2);
	begin[3] = 0;
	/* The normal vsync metadata query must not turn into an implicit VRAM drain. */
	GPUScreenInfo_t info;
	GPU_getScreenInfo(&info);
	if (active) assert(gpu.vram[400 * NZ_VRAM_STRIDE + 20] == 0);
	uint32_t rest[] = { 0x44443333, 0x66665555 };
	send(rest, 2);
	memset(rest, 0, sizeof rest);
	assert(gpu.dma.h == 0);
	renderer_deferred_drain();
	assert(gpu.vram[400 * NZ_VRAM_STRIDE + 20] == 0x1111);
	assert(gpu.vram[401 * NZ_VRAM_STRIDE + 22] == 0x6666);

	/* Marker owns its payload and stops later drawing until its snapshot completes. */
	expected = 0x1111;
	unsigned payload = 0x12345678;
	if (active) renderer_deferred_frame(snapshot, &payload, sizeof payload);
	else snapshot(&payload);
	payload = 0;

	/* Cover all line octants, vertical/horizontal/diagonal spans, Gouraud interpolation,
	 * blending, mask reads/writes, and the two variable-length polyline formats. */
	for (unsigned mask = 0; mask < 4; mask++) {
		uint32_t m = 0xe6000000 | mask;
		send(&m, 1);
		for (int dx = -63; dx <= 63; dx += 7)
			for (int dy = -63; dy <= 63; dy += 7) {
				uint32_t line[] = { 0x42098765, (128u << 16) | 128,
					((128 + dy) << 16) | (128 + dx) };
				send(line, 3);
				uint32_t gouraud[] = { 0x52012345, (300u << 16) | 300,
					0x00fedcba, ((300 + dy) << 16) | (300 + dx) };
				send(gouraud, 4);
			}
	}
	uint32_t strips[] = {
		0xe6000000, 0x48010203, (10u << 16) | 10, (40u << 16) | 50,
		(90u << 16) | 35, 0x50005000,
		0x58030201, (110u << 16) | 110, 0x00808080, (140u << 16) | 150,
		0x00abcdef, (190u << 16) | 135, 0x50005000,
		0x80000000, (10u << 16) | 10, (460u << 16) | 700, (32u << 16) | 32 };
	send(strips, sizeof strips / 4);
	renderer_deferred_drain();
	assert(snapshots == 1);
	if (active && argc > 1) {
		/* A deliberately held display fence forces memory backpressure. Drawing continues
		 * inside the allocator's wait, so a queue larger than the bound cannot deadlock. */
		payload = 0x12345678;
		renderer_deferred_frame(snapshot, &payload, sizeof payload);
		for (unsigned i = 0; i < 5; i++) renderer_deferred_pump();
		assert(snapshots == 2);
		pending_polls = 1000;
		unsigned n = 2 * 1024 * 1024;
		uint32_t *nops = calloc(n, sizeof *nops);
		assert(nops);
		send(nops, n);
		free(nops);
		renderer_deferred_frame(snapshot, &payload, sizeof payload);
		renderer_deferred_frame(snapshot, &payload, sizeof payload);
		renderer_deferred_drain();
		assert(snapshots == 4);
	}

	/* Readback must drain queued uploads, and the first GPUREAD word must be ready at
	 * transfer submit, not only when the emulated CPU starts consuming the payload. */
	uint32_t upload[] = { 0xa0000000, (450u << 16) | 40, 0x00010003,
		0x76543210, 0x0000abcd };
	send(upload, 5);
	uint32_t read[] = { 0xc0000000, (450u << 16) | 40, 0x00010003 };
	send(read, 3);
	assert(gpu.gp0 == 0x76543210);
	assert(GPU_readData() == 0x76543210);
	assert((GPU_readData() & 0xffff) == 0xabcd);
	assert(gpu.dma.h == 0);
	static GPUFreeze_t saved;
	uint32_t dot[] = { 0x680000ff, (500u << 16) | 500 };
	GPU_writeData(dot[0]);
	GPU_writeData(dot[1]);
	GPU_freeze(1, &saved);
	assert(((uint16_t *)saved.psxVRam)[500 * 1024 + 500] == 31);
	/* Real screenshot capture, unlike the per-vsync metadata query, must drain pixels. */
	uint32_t shot_dot[] = { 0x680000ff, (20u << 16) | 40 };
	send(shot_dot, 2);
	GPU_getScreenInfo(&pl_data.sinfo);
	static uint16_t shot[160 * 120];
	extern void pl_screenshot_160x120_rgb565(uint16_t *);
	pl_screenshot_160x120_rgb565(shot);
	assert(shot[10 * 160 + 25] == 0xf800);
	uint32_t hash = 2166136261u;
	for (unsigned y = 0; y < 512; y++)
		for (unsigned x = 0; x < 1024; x++)
			hash = (hash ^ gpu.vram[y * NZ_VRAM_STRIDE + x]) * 16777619u;
	printf("deferred-test hash=%08x\n", hash);
	return 0;
}
