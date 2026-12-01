/* NZEUS: MCPU side of the drawing split with the AVP (SCPU). See nz_avp.h.
 *
 * nz_avp_setup(image, share) - finds 2 MiB of physically contiguous memory among locked pages,
 *   maps it, loads and relocates the SCPU image, starts the SCPU (PLL 799 MHz), and returns the
 *   VRAM pointer (front page + 1 MiB in shared memory, the rest of gpulib's area private).
 *   share = how many of every 12 rows the SCPU draws.
 * nz_avp_shutdown() - stops the SCPU (reset), restores its clock and the trampoline registers.
 *
 * Layout of the shared region (base B, 64 KiB aligned):
 *   B+0x000000  VRAM front page, B+0x001000 VRAM (1024 x 512 x 2, stride 1024)
 *   B+0x110000  SCPU image (code, data, bss, stack)
 *   B+0x1b0000  ctl block (uncached on both sides)
 *   B+0x1c0000  ring, 256 KiB
 * Safety: signals that would end the process are blocked while the SCPU may run; SIGSEGV and
 * friends stop the SCPU first; the SCPU parks itself when ctl->host changes or after
 * idle_limit without work, so it never writes into pages Linux took back. */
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

#define REGION		0x200000u
#define OFF_VRAM	0x001000u
#define OFF_IMG		0x110000u
#define IMG_MAX		(0x1b0000u - OFF_IMG)
#define OFF_CTL		0x1b0000u
#define OFF_RING	0x1c0000u
#define RING_BYTES	0x40000u
#define REGS_PHYS	0x18800000u
#define R(off) (*(volatile uint32_t *)((volatile uint8_t *)regs + (off)))

static int on, mem = -1;
static volatile uint32_t *regs;
static volatile struct nz_avp_ctl *ctl;
static uint32_t *ring;			/* cached view */
static uint32_t ring_words, head_gen, head_idx;
static uint8_t *vram_area;		/* cached view of the whole region start (VRAM front page) */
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
	cacheflush(vram_area, OFF_VRAM + 0x100000, DCACHE);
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

void nz_avp_shutdown(void)
{
	if (!on) return;
	nz_avp_wait_idle();
	fprintf(stderr, "nz_avp: SCPU busy %.1f ms over %u batches (%u words), %u cache drops; "
		"MCPU waited %.1f ms in %lu waits, %lu barrier writebacks\n",
		ctl->busy / 399.6e3, ctl->batches, ctl->words, ctl->invals, wait_s * 1e3, waits, barriers);
	ctl->cmd = NZ_AVP_STOP;
	usleep(2000);
	stop_scpu();
	ctl->host = 0;
	on = 0;
}

static void fatal_signal(int sig)
{
	stop_scpu();
	signal(sig, SIG_DFL);
	raise(sig);
}

void nz_avp_print_stats(void)
{
	if (!on) return;
	fprintf(stderr, "nz_avp: SCPU busy %.1f ms, %u batches, %u words; MCPU waited %.1f ms (%lu)\n",
		ctl->busy / 399.6e3, ctl->batches, ctl->words, wait_s * 1e3, waits);
}

/* longest run of physically ascending pages, 64 KiB aligned start, >= REGION */
static uint8_t *find_region(uint32_t *phys_out)
{
	const size_t pool = 48u << 20, n = pool / 4096;
	uint8_t *a = mmap(0, pool, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_POPULATE | MAP_LOCKED, -1, 0);
	if (a == MAP_FAILED) { perror("nz_avp: mmap pool"); return NULL; }
	int pm = open("/proc/self/pagemap", O_RDONLY);
	uint64_t *e = malloc(n * 8);
	if (pm < 0 || !e || pread(pm, e, n * 8, ((uintptr_t)a / 4096) * 8) != (ssize_t)(n * 8)) {
		perror("nz_avp: pagemap"); return NULL; }
	close(pm);
	size_t need = REGION / 4096, found = n;
	for (size_t i = 0; i + need <= n && found == n; i++) {
		uint64_t p0 = e[i] & ((1ull << 55) - 1);
		if (!(e[i] >> 63) || p0 % 16 || p0 * 4096 >= 0x08000000u) continue;
		size_t k = 1;
		while (k < need && (e[i + k] >> 63) && (e[i + k] & ((1ull << 55) - 1)) == p0 + k) k++;
		if (k == need) found = i;
	}
	if (found == n) { fprintf(stderr, "nz_avp: no 2 MiB contiguous run\n"); return NULL; }
	*phys_out = (uint32_t)(e[found] & ((1ull << 55) - 1)) * 4096u;
	free(e);
	/* give back what we do not use; keep the run locked and never touch it through this view */
	uint8_t *run = a + found * 4096;
	if (found) munmap(a, found * 4096);
	if (run + REGION < a + pool) munmap(run + REGION, a + pool - (run + REGION));
	cacheflush(run, REGION, BCACHE);
	return run;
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

/* Returns the VRAM pointer for gpulib (front bytes before it, size after it), or NULL. */
void *nz_avp_setup(const char *image, int share, size_t front, size_t size)
{
	if (front != OFF_VRAM) { fprintf(stderr, "nz_avp: front %zu unsupported\n", front); return NULL; }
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

	if (!find_region(&phys_base)) return NULL;
	uint32_t k0 = 0x80000000u | phys_base;

	/* virtual layout for gpulib: [front page + 1 MiB VRAM] shared (cached /dev/mem), rest private */
	size_t total = front + size;
	uint8_t *area = mmap(0, total + 0x10000, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	if (area == MAP_FAILED) return NULL;
	uint8_t *at = (uint8_t *)(((uintptr_t)area + 0xffff) & ~(uintptr_t)0xffff);	/* same colour as B */
	vram_area = map_phys(phys_base, OFF_VRAM + 0x100000, 1, at);
	uint8_t *ring_c = map_phys(phys_base + OFF_RING, RING_BYTES, 1, NULL);
	uint8_t *img_u = map_phys(phys_base + OFF_IMG, IMG_MAX, 0, NULL);
	ctl = map_phys(phys_base + OFF_CTL, 4096, 0, NULL);
	if (!vram_area || !ring_c || !img_u || !ctl) { fprintf(stderr, "nz_avp: map failed\n"); return NULL; }
	ring = (uint32_t *)ring_c;
	ring_words = RING_BYTES / 4;

	/* relocate and load the image (uncached) */
	uint32_t base = k0 + OFF_IMG;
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
	for (uint32_t i = 0; i < hdr[2] / 4; i++) ((volatile uint32_t *)img_u)[i] = ((uint32_t *)img)[i];
	((volatile uint32_t *)img_u)[2] = 0xa0000000u | (phys_base + OFF_CTL);
	for (uint32_t i = 0; i < hdr[2] / 4; i++)
		if (((volatile uint32_t *)img_u)[i] != (i == 2 ? (0xa0000000u | (phys_base + OFF_CTL)) : ((uint32_t *)img)[i])) {
			fprintf(stderr, "nz_avp: image verify failed\n"); return NULL; }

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
	ctl->vram = (getenv("NZ_AVP_UNCACHED") ? (k0 | 0x20000000u) : k0) + OFF_VRAM;	/* debugging: KSEG1 */
	ctl->ring = k0 + OFF_RING;
	ctl->ring_words = ring_words;
	ctl->idle_limit = 3u * 399600000u;
	ctl->host = NZ_AVP_HOST;
	if (getenv("NZ_TRACE")) ctl->trace_target = atoi(getenv("NZ_TRACE"));
	head_gen = head_idx = 0;

	/* from here on the SCPU may run: no signal may end us without stopping it */
	sigset_t s; sigemptyset(&s);
	sigaddset(&s, SIGINT); sigaddset(&s, SIGTERM); sigaddset(&s, SIGHUP); sigaddset(&s, SIGQUIT);
	sigaddset(&s, SIGPIPE); sigaddset(&s, SIGALRM);
	sigprocmask(SIG_BLOCK, &s, NULL);
	signal(SIGSEGV, fatal_signal); signal(SIGBUS, fatal_signal); signal(SIGILL, fatal_signal);
	signal(SIGFPE, fatal_signal); signal(SIGABRT, fatal_signal);
	atexit(nz_avp_shutdown);

	R(0x3b0) = 0x80000000u | (332u << 16) | (r3b0 & 0xffff);	/* 799.2 MHz */
	__sync_synchronize(); usleep(5000);
	R(0x9c) = (r9c & ~0x700u) | 0x700u | 0x80000u;
	__sync_synchronize(); usleep(1000);
	uint32_t E = 0xa0000000u | (phys_base + OFF_IMG) + hdr[4];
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
	fprintf(stderr, "nz_avp: config MCPU %02x %02x %02x %02x, SCPU word %08x\n",
		gpu_unai_config_ext[0], gpu_unai_config_ext[1], gpu_unai_config_ext[2], gpu_unai_config_ext[3], ctl->pad[0]);
	fprintf(stderr, "nz_avp: region %08x, SCPU draws %d/12 rows, image %u bytes, %u relocations\n",
		phys_base, share, hdr[2], hdr[3]);
	return vram_area + OFF_VRAM;
}

/* MCPU reads of rows the SCPU drew (end of a benchmark): drop stale lines */
void nz_avp_sync_for_read(void)
{
	if (!on) return;
	nz_avp_wait_idle();
	cacheflush(vram_area, OFF_VRAM + 0x100000, DCACHE);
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
	const uint16_t *v = (const uint16_t *)(vram_area + OFF_VRAM);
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
