/* NZEUS: MCPU side of the drawing split with the AVP (SCPU). See nz_avp.h.
 *
 * nz_avp_setup(image, share, front, size) - gpubench: VRAM, SCPU image, ctl and ring all in one
 *   2 MiB physically contiguous region found among locked pages (stride 1024).
 * nz_avp_setup_vram(image, share, vram, vram_phys) - the emulator: VRAM is the GE picture buffer
 *   (1 MiB, physically contiguous, stride 1024); image, ctl and ring in a 1 MiB region.
 *   share = how many of every 12 rows the SCPU draws.
 * nz_avp_shutdown() - stops the SCPU (reset), restores its clock and the trampoline registers.
 *
 * Safety: fatal and terminating signals stop the SCPU first (then act as usual); a heartbeat
 * thread bumps ctl->beat, and the SCPU parks itself in the MMIO loop when the beat stops for a
 * second or ctl->host changes, so it never writes into pages Linux took back after a kill -9. */
#define _GNU_SOURCE
#include <fcntl.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/cachectl.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>
#include "nz_avp.h"

extern unsigned char *nz_row_skip;	/* gpu_unai: this core's rows */
void nz_band_from_skip(void);

#include <pthread.h>

/* gpubench layout (2 MiB): VRAM front page + VRAM, image, ctl, ring */
#define OFF_VRAM	0x001000u
static const struct layout { uint32_t region, img, ctl, ring; } L_BENCH = { 0x200000u, 0x110000u, 0x1b0000u, 0x1c0000u },
	L_GAME = { 0x100000u, 0x000000u, 0x0a0000u, 0x0b0000u };	/* VRAM elsewhere (GE buffer) */
#define RING_BYTES	0x40000u
#ifndef NZ_VRAM_STRIDE
#define NZ_VRAM_STRIDE 1024
#endif
#define VRAM_BYTES	(512u * NZ_VRAM_STRIDE * 2)	/* 1040: 1,064,960 */
#define IMG_MAX		0xa0000u
#define REGS_PHYS	0x18800000u
#define R(off) (*(volatile uint32_t *)((volatile uint8_t *)regs + (off)))

static int on, mem = -1;
static volatile uint32_t *regs;
static volatile struct nz_avp_ctl *ctl;
static uint32_t *ring;			/* cached view */
static uint32_t ring_words, head_gen, head_idx;
static uint8_t *vram_va;		/* cached MCPU view of VRAM (VRAM_BYTES) */
static uint32_t vram_phys;
static uint32_t phys_base, orig280[4], r9c, r3b0;
/* No floating point on the hot path: the kernel runs without the FPU (nofpu), so every FP
 * instruction traps and is emulated, and a function that keeps a double in FP registers saves
 * and restores them on each call. With LTO this code is inlined into the GPU command loop. */
static uint64_t wait_ns;
static unsigned scpu_khz2 = 399600;	/* SCPU Count rate in kHz (the core clock / 2) */
static unsigned long waits, barriers;
static uint64_t last_wait_ns;		/* the last nz_avp_wait_idle (0: the SCPU was idle) */
/* NZ_AVP_BAND=1: the SCPU draws the rows above the border, the MCPU the rows below; the border
 * moves after each frame by how long the MCPU waited for the SCPU at the frame end. */
static int band, border;
static unsigned char mcpu_skip[512];
static uint64_t border_sum;
static unsigned long border_frames;
static int pub_mark;			/* NZ_AVP_BAND=2: note the time of the first publish of a frame */
static uint64_t pub_first;

int nz_avp_on(void) { return on; }

/* for the on-screen mark: the SCPU is ready and has not parked itself */
int nz_avp_alive(void) { return on && ctl->magic == NZ_AVP_MAGIC && ctl->state == 1; }

uint64_t nz_avp_now(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000000000u + (uint64_t)ts.tv_nsec;
}

/* synci writes a data cache line back (and drops the instruction cache line): user mode */
static void writeback(const void *p, size_t bytes)
{
	uintptr_t a = (uintptr_t)p & ~31u, e = (uintptr_t)p + bytes;
	for (; a < e; a += 32)
		__asm__ volatile("synci 0(%0)" :: "r"(a) : "memory");
	__asm__ volatile("sync" ::: "memory");
}

void nz_avp_wait_idle(void)
{
	if (!on) return;
	uint32_t h = head_gen << 20 | head_idx;
	last_wait_ns = 0;
	if (ctl->done == h) return;
	ctl->want = h;
	uint64_t t0 = nz_avp_now();
	while (ctl->done != h) {
		if (ctl->magic != NZ_AVP_MAGIC || ctl->state != 1) {
			fprintf(stderr, "nz_avp: SCPU stopped (state %u)\n", ctl->state);
			abort();
		}
	}
	last_wait_ns = nz_avp_now() - t0;
	wait_ns += last_wait_ns;
	waits++;
}

void nz_avp_publish(const uint32_t *w, int n)
{
	if (n <= 0) return;
	if ((uint32_t)n > ring_words) { fprintf(stderr, "nz_avp: batch too big\n"); abort(); }
	if (head_idx + n > ring_words) {
		nz_avp_wait_idle();
		head_gen = (head_gen + 1) & 0xfff;
		head_idx = 0;
	}
	if (__builtin_expect(pub_mark, 0)) { pub_mark = 0; pub_first = nz_avp_now(); }
	memcpy(ring + head_idx, w, n * 4);
	writeback(ring + head_idx, n * 4);
	head_idx += n;
	ctl->head = head_gen << 20 | head_idx;
}

/* Whole MCPU data cache written back and dropped: a range bigger than the cache makes the
 * kernel walk the cache by index (a few microseconds), cheaper than walking the rows. */
static void mcpu_dcache_flush(void)
{
	cacheflush(vram_va, VRAM_BYTES, DCACHE);
}

/* Before the MCPU reads or writes rows that are not its own: the SCPU idle, and no stale or
 * dirty MCPU lines of those rows (a stale line written back would undo SCPU pixels). */
void nz_avp_barrier_begin(void)
{
	if (!on) return;
	nz_avp_wait_idle();
	mcpu_dcache_flush();
}

/* After the MCPU wrote VRAM rows on its own (upload, move, line): out to memory, and the SCPU
 * drops its cache before its next batch. */
void nz_avp_rows_written(int y, int h)
{
	(void)y; (void)h;
	if (!on) return;
	barriers++;
	mcpu_dcache_flush();
	ctl->epoch++;
	__asm__ volatile("sync" ::: "memory");
}

/* NZ_AVP_BAND: after the frame-end wait (both cores idle, MCPU cache just dropped) move the
 * border by a couple of rows: towards the MCPU when it waited for the SCPU, towards the SCPU
 * when the SCPU was already done. The steps are small and the same both ways, so the border
 * settles where the two bands take about as long (a big step on one rare long wait pushed it
 * far off: Tekken 3 ended with 44% of the rows on the SCPU and the MCPU as the bottleneck). */
int nz_flog, nz_draw_time;
extern unsigned long long nz_limit_slept_us __attribute__((weak));
uint64_t nz_mcpu_draw_ns;
extern int nz_limit_last_work __attribute__((weak));		/* plugin_lib (NZ_LIMIT_STATS): the last frame's work, us */
static struct flog { uint16_t mcpu, scpu, wait, border, work; } *flog;
static unsigned flog_n, flog_cap;
static uint64_t flog_busy;

static void flog_frame(void)
{
	uint64_t busy = (uint64_t)ctl->busy_hi << 32 | ctl->busy;
	if (flog_n < flog_cap) {
		struct flog *f = &flog[flog_n++];
		uint64_t sc = (busy - flog_busy) * 1000u / scpu_khz2;	/* us */
		f->mcpu = nz_mcpu_draw_ns / 1000u > 65535 ? 65535 : nz_mcpu_draw_ns / 1000u;
		f->scpu = sc > 65535 ? 65535 : sc;
		f->wait = last_wait_ns / 1000u > 65535 ? 65535 : last_wait_ns / 1000u;
		f->border = border;
		int w = &nz_limit_last_work ? nz_limit_last_work : 0;
		f->work = w > 65535 ? 65535 : w;
	}
	flog_busy = busy;
}

/* NZ_AVP_BAND=2: the border from what each core did this frame. The SCPU's path through a frame is
 * the lead (from the frame start to the first words it gets: in Tekken 3 the picture copy, while
 * the drawing is noted down) plus its drawing S. When the MCPU waited for it at the frame end,
 * the border moves up by as many rows as that wait is worth (cs + cm per row moved: the SCPU
 * gives a row away, the MCPU takes it); when the SCPU's path left room, it moves down by half
 * of what the room is worth. (NZ_AVP_BAND=1 moved 2-4 rows a frame by whether the MCPU waited:
 * with the frame limiter on it never waits in light scenes, the border crept to the bottom, and
 * the next heavy scene left nearly all rows to the SCPU for dozens of frames.) */
static void flog_write(void)
{
	FILE *f = fopen(getenv("NZ_AVP_FLOG"), "w");
	if (!f) return;
	fprintf(f, "frame mcpu_us scpu_us wait_us border work_us\n");
	for (unsigned i = 0; i < flog_n; i++)
		fprintf(f, "%u %u %u %u %u %u\n", i, flog[i].mcpu, flog[i].scpu, flog[i].wait, flog[i].border, flog[i].work);
	fclose(f);
}

static int border_measured(int b)
{
	static uint64_t t_prev, busy_prev, slept_prev;
	uint64_t t = nz_avp_now(), busy = (uint64_t)ctl->busy_hi << 32 | ctl->busy;
	uint64_t slept = &nz_limit_slept_us ? nz_limit_slept_us : 0;
	int64_t wall = t_prev ? (int64_t)(t - t_prev) : 0;
	int64_t S = (int64_t)((busy - busy_prev) * 1000000u / scpu_khz2);
	int64_t M = (int64_t)nz_mcpu_draw_ns;
	int64_t lead = pub_first > t_prev ? (int64_t)(pub_first - t_prev) : 0;
	int64_t dur = wall - (int64_t)(slept - slept_prev) * 1000;	/* the frame without limiter sleeps */
	int64_t W = (int64_t)last_wait_ns;
	int first = !t_prev;
	t_prev = t; busy_prev = busy; slept_prev = slept;
	pub_mark = 1; pub_first = 0;
	if (first || S + M < 500000) return b;		/* first frame, or hardly any drawing */
	int rs = b - 2, rm = 482 - b;
	if (rs < 8) rs = 8;
	if (rm < 8) rm = 8;
	int64_t cs = S / rs, cm = M / rm;
	if (cm < cs / 4) cm = cs / 4;
	if (cs < cm / 4) cs = cm / 4;
	if (cs + cm <= 0) return b;
	int step;
	if (W > 100000)
		step = -(int)(W / (cs + cm) / 2);	/* the full step overshot: the next frame was the MCPU's */
	else {
		int64_t room = dur - lead - S - 500000;	/* keep half a millisecond */
		step = room > 0 ? (int)(room / (cs + cm) / 2) : 0;
		if (step > 16) step = 16;
	}
	if (step < -64) step = -64;
	return b + step;
}

void nz_avp_frame_done(void)
{
	if (!on) return;
	if (nz_flog) flog_frame();
	if (!band) { nz_mcpu_draw_ns = 0; return; }
	int b = border;
	if (band == 2)
		b = border_measured(b);
	else if (last_wait_ns > 1000000) b -= 4;
	else if (last_wait_ns > 100000) b -= 2;
	else b += 2;
	nz_mcpu_draw_ns = 0;
	if (b < 40) b = 40;
	if (b > 500) b = 500;
	border_sum += (uint64_t)b; border_frames++;
	if (b == border) return;
	int lo = b < border ? b : border, hi = b < border ? border : b;
	for (int y = lo; y < hi; y++) {
		int scpu = y < b;
		ctl->row_skip[y] = !scpu;
		mcpu_skip[y] = scpu;
	}
	border = b;
	__sync_synchronize();
	ctl->skip_gen++;
	__sync_synchronize();
	nz_band_from_skip();
}

/* The region's pages are locked, but locked pages may still be moved by memory compaction
 * (vm.compact_unevictable_allowed = 1, the default; kcompactd compacts proactively): the SCPU
 * would go on using the old physical pages, which Linux gives to others (the ctl block
 * overwritten, the SCPU drawing into foreign memory). So compaction leaves locked pages alone
 * while the SCPU runs; the old setting comes back when it stops. */
static char compact_old = 0;			/* '0' or '1' while changed */

static void compact_locked(int allow)
{
	int fd = open("/proc/sys/vm/compact_unevictable_allowed", allow ? O_WRONLY : O_RDWR);
	char c;

	if (fd < 0) return;
	if (!allow) {
		if (read(fd, &c, 1) == 1 && (c == '0' || c == '1') && lseek(fd, 0, SEEK_SET) == 0 &&
		    write(fd, "0", 1) == 1)
			compact_old = c;
	} else if (compact_old) {
		if (write(fd, &compact_old, 1) == 1) compact_old = 0;
	}
	close(fd);
}

static void stop_scpu(void)
{
	if (!regs) return;
	R(0x220) = R(0x220) & ~2u;
	__sync_synchronize();
	R(0x9c) = r9c;
	__sync_synchronize();
	R(0x3b0) = r3b0;
	for (int i = 0; i < 4; i++) R(0x280 + 4 * i) = orig280[i];
	__sync_synchronize();
	compact_locked(1);			/* (open/write: signal-safe) */
}

/* Signal-safe MMIO cleanup for frontends which install their own fatal handlers after setup. */
void nz_avp_emergency_stop(void)
{
	stop_scpu();
	if (ctl) ctl->host = 0;
	on = 0;
}

void nz_avp_shutdown(void)
{
	if (!on) return;
	nz_avp_wait_idle();
	fprintf(stderr, "nz_avp: SCPU busy %llu ms over %u batches (%u words), %u cache drops; "
		"MCPU waited %llu ms in %lu waits, %lu barrier writebacks\n",
		(unsigned long long)(((uint64_t)ctl->busy_hi << 32 | ctl->busy) / scpu_khz2), ctl->batches, ctl->words,
		ctl->invals, (unsigned long long)(wait_ns / 1000000u), waits, barriers);
	if (nz_flog) flog_write();
	if (band && border_frames)
		fprintf(stderr, "nz_avp: band border average row %llu, last %d\n",
			(unsigned long long)(border_sum / border_frames), border);
	ctl->cmd = NZ_AVP_STOP;
	usleep(2000);
	stop_scpu();
	ctl->host = 0;
	on = 0;
}

static void fatal_signal(int sig)
{
	stop_scpu();
	if (ctl) ctl->host = 0;
	signal(sig, SIG_DFL);
	raise(sig);
}

static void *heartbeat(void *arg)
{
	(void)arg;
	for (;;) {
		ctl->beat++;
		usleep(50000);
	}
	return NULL;
}

void nz_avp_print_stats(void)
{
	if (!on) return;
	fprintf(stderr, "nz_avp: SCPU busy %llu ms, %u batches, %u words; MCPU waited %llu ms (%lu)\n",
		(unsigned long long)(((uint64_t)ctl->busy_hi << 32 | ctl->busy) / scpu_khz2), ctl->batches, ctl->words,
		(unsigned long long)(wait_ns / 1000000u), waits);
}

/* A physically contiguous, 64 KiB aligned run of REGION bytes among locked anonymous pages.
 * Freshly compacted memory hands out ascending pages, so compact first; try a few pool sizes. */
static uint8_t *find_region_once(uint32_t REGION, uint32_t *phys_out, size_t pool)
{
	const size_t n = pool / 4096;
	uint8_t *a = mmap(0, pool, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_POPULATE | MAP_LOCKED, -1, 0);
	if (a == MAP_FAILED) return NULL;
	int pm = open("/proc/self/pagemap", O_RDONLY);
	uint64_t *e = malloc(n * 8);
	if (pm < 0 || !e || pread(pm, e, n * 8, ((uintptr_t)a / 4096) * 8) != (ssize_t)(n * 8)) {
		if (pm >= 0) close(pm);
		free(e); munmap(a, pool); return NULL; }
	close(pm);
	size_t need = REGION / 4096, found = n;
	for (size_t i = 0; i + need <= n && found == n; i++) {
		uint64_t p0 = e[i] & ((1ull << 55) - 1);
		if (!(e[i] >> 63) || p0 % 16 || p0 * 4096 >= 0x08000000u) continue;
		size_t k = 1;
		while (k < need && (e[i + k] >> 63) && (e[i + k] & ((1ull << 55) - 1)) == p0 + k) k++;
		if (k == need) found = i;
	}
	if (found == n) { free(e); munmap(a, pool); return NULL; }
	*phys_out = (uint32_t)(e[found] & ((1ull << 55) - 1)) * 4096u;
	free(e);
	/* give back what we do not use; keep the run locked and never touch it through this view */
	uint8_t *run = a + found * 4096;
	if (found) munmap(a, found * 4096);
	if (run + REGION < a + pool) munmap(run + REGION, a + pool - (run + REGION));
	cacheflush(run, REGION, BCACHE);
	return run;
}

static uint8_t *find_region(uint32_t REGION, uint32_t *phys_out)
{
	static const size_t pools[] = { 16u << 20, 32u << 20, 48u << 20 };
	for (unsigned t = 0; t < 3; t++) {
		int fd = open("/proc/sys/vm/compact_memory", O_WRONLY);
		if (fd >= 0) { if (write(fd, "1", 1) != 1) {} close(fd); }
		uint8_t *r = find_region_once(REGION, phys_out, pools[t]);
		if (r) return r;
	}
	fprintf(stderr, "nz_avp: no %u KiB contiguous run\n", REGION >> 10);
	return NULL;
}

static void *map_phys(uint32_t phys, size_t size, int cached, void *at)
{
	static int fd_c = -1, fd_u = -1;
	int *fd = cached ? &fd_c : &fd_u;
	if (*fd < 0) *fd = open("/dev/mem", cached ? O_RDWR : O_RDWR | O_SYNC);
	if (*fd < 0) { perror("nz_avp: /dev/mem"); return NULL; }
	void *p = mmap(at, size, PROT_READ | PROT_WRITE, MAP_SHARED | (at ? MAP_FIXED : 0), *fd, phys);
	return p == MAP_FAILED ? NULL : p;
}

static void *avp_start(const char *image, int share, const struct layout *lay, uint8_t *vram_ext,
		       uint32_t vram_phys_ext, size_t front, size_t size)
{
	FILE *f = fopen(image, "rb");
	uint32_t hdr[5];
	if (!f || fread(hdr, 4, 5, f) != 5 || hdr[0] != 0x49415a4e || hdr[2] > IMG_MAX) {
		fprintf(stderr, "nz_avp: bad image %s\n", image); return NULL; }
	uint8_t *img = calloc(1, hdr[2]);
	uint32_t *rel = malloc(hdr[3] * 4 + 4);
	if (fread(img, 1, hdr[1], f) != hdr[1] || fread(rel, 4, hdr[3], f) != hdr[3]) {
		fprintf(stderr, "nz_avp: short image\n"); return NULL; }
	fclose(f);

	regs = map_phys(REGS_PHYS, 4096, 0, NULL);
	if (!regs) return NULL;
	if (R(0x220) & 2) { fprintf(stderr, "nz_avp: SCPU already running\n"); regs = NULL; return NULL; }
	for (int i = 0; i < 4; i++) orig280[i] = R(0x280 + 4 * i);
	r9c = R(0x9c); r3b0 = R(0x3b0);

	compact_locked(0);			/* before the region is found: it must not move */
	if (!find_region(lay->region, &phys_base)) { regs = NULL; compact_locked(1); return NULL; }
	uint32_t k0 = 0x80000000u | phys_base, vram_k0;
	if (vram_ext) {
		vram_va = vram_ext;
		vram_k0 = 0x80000000u | vram_phys_ext;
	} else {
		/* gpulib's area: [front page + 1 MiB VRAM] shared (cached /dev/mem), the rest private */
		uint8_t *area = mmap(0, front + size + 0x10000, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
		if (area == MAP_FAILED) return NULL;
		uint8_t *at = (uint8_t *)(((uintptr_t)area + 0xffff) & ~(uintptr_t)0xffff);	/* colour of B */
		uint8_t *v = map_phys(phys_base, OFF_VRAM + VRAM_BYTES, 1, at);
		if (!v) return NULL;
		vram_va = v + OFF_VRAM;
		vram_k0 = k0 + OFF_VRAM;
	}
	vram_phys = vram_k0 & 0x1fffffffu;
	if (!vram_ext && OFF_VRAM + VRAM_BYTES > lay->img) { fprintf(stderr, "nz_avp: VRAM overlaps the image\n"); return NULL; }
	uint8_t *ring_c = map_phys(phys_base + lay->ring, RING_BYTES, 1, NULL);
	uint8_t *img_u = map_phys(phys_base + lay->img, IMG_MAX, 0, NULL);
	ctl = map_phys(phys_base + lay->ctl, 4096, 0, NULL);
	if (!ring_c || !img_u || !ctl) { fprintf(stderr, "nz_avp: map failed\n"); return NULL; }
	ring = (uint32_t *)ring_c;
	ring_words = RING_BYTES / 4;

	/* relocate and load the image (uncached) */
	uint32_t base = k0 + lay->img, ctl_k1 = 0xa0000000u | (phys_base + lay->ctl);
	for (uint32_t i = 0; i < hdr[3]; i++) {
		uint32_t off = rel[i] & 0x0fffffff, t = rel[i] >> 28, w;
		if (off + 4 > hdr[1] || off % 4 || t < 1 || t > 3) {
			fprintf(stderr, "nz_avp: bad relocation %08x\n", rel[i]); return NULL; }
		memcpy(&w, img + off, 4);
		if (t == 1 && w >= hdr[2]) { fprintf(stderr, "nz_avp: pointer out of image at %x\n", off); return NULL; }
		if (t == 1) w += base;
		else if (t == 2) w = (w & 0xfc000000u) | (((w & 0x03ffffffu) + (base >> 2)) & 0x03ffffffu);
		else if (t == 3) w = (w & 0xffff0000u) | ((w + (base >> 16)) & 0xffffu);
		memcpy(img + off, &w, 4);
	}
	((uint32_t *)img)[2] = ctl_k1;
	for (uint32_t i = 0; i < hdr[2] / 4; i++) ((volatile uint32_t *)img_u)[i] = ((uint32_t *)img)[i];
	for (uint32_t i = 0; i < hdr[2] / 4; i++)
		if (((volatile uint32_t *)img_u)[i] != ((uint32_t *)img)[i]) {
			fprintf(stderr, "nz_avp: image verify failed\n"); return NULL; }
	free(img); free(rel);

	/* ctl */
	memset((void *)ctl, 0, 4096);
	extern unsigned char gpu_unai_config_ext[] __asm__("gpu_unai_config_ext");
	memcpy((void *)ctl->config, gpu_unai_config_ext, sizeof ctl->config);
	band = getenv("NZ_AVP_BAND") ? atoi(getenv("NZ_AVP_BAND")) : 0;
	if (band < 0) band = 0;
	nz_draw_time = band == 2;
	if (getenv("NZ_AVP_FLOG")) {
		flog_cap = 20000;
		flog = calloc(flog_cap, sizeof *flog);
		nz_flog = flog != NULL;
		nz_draw_time |= nz_flog;
	}
	border = 2 + 480 * share / 12;		/* Tekken 3 shows rows 2..481 */
	for (int y = 0; y < 512; y++) {
		int scpu = band ? y < border : (y % 12) < share;
		ctl->row_skip[y] = !scpu;
		mcpu_skip[y] = scpu;
	}
	ctl->vram = getenv("NZ_AVP_UNCACHED") ? (vram_k0 | 0x20000000u) : vram_k0;	/* debugging: KSEG1 */
	ctl->ring = k0 + lay->ring;
	ctl->ring_words = ring_words;
	ctl->idle_limit = 399600000u;		/* Count ticks (1 s) without a heartbeat: park */
	ctl->host = NZ_AVP_HOST;
	if (getenv("NZ_TRACE")) ctl->trace_target = atoi(getenv("NZ_TRACE"));
	head_gen = head_idx = 0;

	/* from here on the SCPU may run */
	static const int sigs[] = { SIGSEGV, SIGBUS, SIGILL, SIGFPE, SIGABRT, SIGTERM, SIGINT, SIGHUP,
				    SIGQUIT, SIGPIPE, SIGALRM, SIGUSR1, SIGUSR2 };
	for (unsigned i = 0; i < sizeof sigs / sizeof *sigs; i++) {
		struct sigaction old;
		if (sigaction(sigs[i], NULL, &old) == 0 && old.sa_handler == SIG_DFL)
			signal(sigs[i], fatal_signal);
	}
	atexit(nz_avp_shutdown);
	pthread_t hb;
	if (pthread_create(&hb, NULL, heartbeat, NULL)) { fprintf(stderr, "nz_avp: no heartbeat thread\n"); return NULL; }
	pthread_detach(hb);

	/* SCPU clock: PLL M = (MHz * 10 - 24) / 24. The vendor runs it at 800 MHz (M 332); 900 MHz
	 * (M 374) measured stable and faster (Tekken 3: 9/12 rows 58.75 fps against 55.85).
	 * NZ_AVP_MHZ=600..1000 asks for another clock. The old one comes back when the SCPU stops. */
	unsigned pll = 374;
	{
		const char *e = getenv("NZ_AVP_MHZ");
		int mhz = e ? atoi(e) : 0;
		if (mhz >= 600 && mhz <= 1000) pll = (unsigned)(mhz * 10 - 24) / 24;
		if (e) fprintf(stderr, "nz_avp: SCPU PLL M=%u, %u MHz\n", pll, (pll * 24 + 24) / 10);
		scpu_khz2 = (pll * 24 + 24) * 50;	/* MHz * 1000 / 2 */
	}
	R(0x3b0) = 0x80000000u | (pll << 16) | (r3b0 & 0xffff);
	__sync_synchronize(); usleep(5000);
	R(0x9c) = (r9c & ~0x700u) | 0x700u | 0x80000u;
	__sync_synchronize(); usleep(1000);
	uint32_t E = 0xa0000000u | (phys_base + lay->img + hdr[4]);
	R(0x280) = 0x3c080000u | (E >> 16);
	R(0x284) = 0x35080000u | (E & 0xffff);
	R(0x288) = 0x01000008u;
	R(0x28c) = 0;
	__sync_synchronize();
	R(0x220) = R(0x220) | 2;
	__sync_synchronize();
	for (int i = 0; i < 1000 && ctl->magic != NZ_AVP_MAGIC; i++) usleep(1000);
	for (int i = 0; i < 4; i++) R(0x280 + 4 * i) = orig280[i];	/* parking loop back */
	__sync_synchronize();
	if (ctl->magic != NZ_AVP_MAGIC) {
		fprintf(stderr, "nz_avp: SCPU did not start (state %u)\n", ctl->state);
		stop_scpu();
		return NULL;
	}
	on = 1;
	nz_row_skip = mcpu_skip;
	nz_band_from_skip();
	fprintf(stderr, "nz_avp: region %08x, VRAM %08x, SCPU draws %d/12 rows, image %u bytes, %u relocations\n",
		phys_base, vram_k0 & 0x1fffffff, share, hdr[2], hdr[3]);
	return vram_va;
}

/* gpubench: returns the VRAM pointer for gpulib (front bytes before it, size after it), or NULL */
void *nz_avp_setup(const char *image, int share, size_t front, size_t size)
{
	if (front != OFF_VRAM) { fprintf(stderr, "nz_avp: front %zu unsupported\n", front); return NULL; }
	return avp_start(image, share, &L_BENCH, NULL, 0, front, size);
}

uint32_t nz_avp_vram_phys(void) { return on ? vram_phys : 0; }

/* the emulator: VRAM already in the GE picture buffer (cached view, physical address) */
int nz_avp_setup_vram(const char *image, int share, void *vram, uint32_t vram_phys)
{
	if (!vram || !vram_phys || vram_phys % 4096) return -1;
	return avp_start(image, share, &L_GAME, vram, vram_phys, 0, 0) ? 0 : -1;
}

/* MCPU reads of rows the SCPU drew (end of a benchmark): drop stale lines */
void nz_avp_sync_for_read(void)
{
	if (!on) return;
	nz_avp_wait_idle();
	cacheflush(vram_va, VRAM_BYTES, DCACHE);
}

/* debugging: compare per-row VRAM sums as both cores see them */
void nz_avp_check(const char *when)
{
	if (!on) return;
	nz_avp_wait_idle();
	mcpu_dcache_flush();
	ctl->cmd = NZ_AVP_SUMS;
	while (ctl->cmd == NZ_AVP_SUMS) ;
	volatile uint32_t *sc = (volatile uint32_t *)((volatile uint8_t *)ctl + 0x800);
	const uint16_t *v = (const uint16_t *)vram_va;
	int bad = 0, first = -1;
	for (unsigned y = 0; y < 512; y++) {
		uint32_t sum = 0;
		for (unsigned x = 0; x < 1024; x++) sum = sum * 31 + v[y * 1024 + x];
		if (sum != sc[y]) { if (first < 0) first = y; bad++; }
	}
	fprintf(stderr, "nz_avp check %s: %d rows differ (first %d)\n", when, bad, first);
	ctl->cmd = NZ_AVP_WTST;
	while (ctl->cmd == NZ_AVP_WTST) ;
	fprintf(stderr, "nz_avp store test: word %08x -> stored ^5a5a5a5a, read back %08x (%s); "
		"half %04x -> ^8001, read back %04x (%s), word now %08x\n",
		sc[0], sc[1], sc[1] == (sc[0] ^ 0x5a5a5a5au) ? "ok" : "STALE",
		sc[2], sc[3], sc[3] == (sc[2] ^ 0x8001u) ? "ok" : "STALE", sc[4]);
}

void nz_avp_trace_dump(FILE *f)
{
	if (!on) return;
	nz_avp_wait_idle();
	volatile uint32_t *t = (volatile uint32_t *)((volatile uint8_t *)ctl + 0x800);
	for (uint32_t i = 0; i < ctl->trace_n && i < 512; i++) fprintf(f, "%08x\n", t[i]);
}
