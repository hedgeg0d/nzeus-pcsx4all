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
static double wait_s;
static unsigned long waits, barriers;

int nz_avp_on(void) { return on; }

static double now(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return ts.tv_sec + ts.tv_nsec * 1e-9;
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
	extern void renderer_deferred_drain(void);
	renderer_deferred_drain();
	if (!on) return;
	uint32_t h = head_gen << 20 | head_idx;
	if (ctl->done == h) return;
	ctl->want = h;
	double t0 = now();
	while (ctl->done != h) {
		if (ctl->magic != NZ_AVP_MAGIC || ctl->state != 1) {
			fprintf(stderr, "nz_avp: SCPU stopped (state %u)\n", ctl->state);
			abort();
		}
	}
	wait_s += now() - t0;
	waits++;
}

/* Nonblocking producer for the deferred queue. Generation changes still require a drained
 * ring: the worker deliberately interprets a new generation as starting at word zero. */
int nz_avp_poll_idle(void)
{
	if (!on) return 1;
	uint32_t h = head_gen << 20 | head_idx;
	ctl->want = h;
	if (ctl->magic != NZ_AVP_MAGIC || ctl->state != 1) {
		fprintf(stderr, "nz_avp: SCPU stopped (state %u)\n", ctl->state);
		abort();
	}
	return ctl->done == h;
}

int nz_avp_try_publish(const uint32_t *w, int n)
{
	if (n <= 0) return 1;
	if ((uint32_t)n > ring_words) { fprintf(stderr, "nz_avp: batch too big\n"); abort(); }
	if (head_idx + n > ring_words) {
		if (!nz_avp_poll_idle()) return 0;
		head_gen = (head_gen + 1) & 0xfff;
		head_idx = 0;
	}
	memcpy(ring + head_idx, w, n * 4);
	writeback(ring + head_idx, n * 4);
	head_idx += n;
	ctl->head = head_gen << 20 | head_idx;
	return 1;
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
	fprintf(stderr, "nz_avp: SCPU busy %.1f ms over %u batches (%u words), %u cache drops; "
		"MCPU waited %.1f ms in %lu waits, %lu barrier writebacks\n",
		((uint64_t)ctl->busy_hi << 32 | ctl->busy) / 399.6e3, ctl->batches, ctl->words, ctl->invals, wait_s * 1e3, waits, barriers);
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
	fprintf(stderr, "nz_avp: SCPU busy %.1f ms, %u batches, %u words; MCPU waited %.1f ms (%lu)\n",
		((uint64_t)ctl->busy_hi << 32 | ctl->busy) / 399.6e3, ctl->batches, ctl->words, wait_s * 1e3, waits);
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

	if (!find_region(lay->region, &phys_base)) { regs = NULL; return NULL; }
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
	static unsigned char mcpu_skip[512];
	extern unsigned char *nz_row_skip;
	for (int y = 0; y < 512; y++) {
		int scpu = (y % 12) < share;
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

	R(0x3b0) = 0x80000000u | (332u << 16) | (r3b0 & 0xffff);	/* 799.2 MHz */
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
