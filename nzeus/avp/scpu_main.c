/* SCPU (AVP) drawing worker: runs gpu_unai's do_cmd_list on the words the MCPU publishes in the
 * ring, drawing only the rows in its row_skip table. Freestanding, no exceptions allowed. */
#include <stddef.h>
#include <stdint.h>
#include "nz_avp.h"
#include "gpu/gpulib/gpu.h"
#include "gpu/gpu_unai/gpu.h"

struct psx_gpu gpu;
extern unsigned char *nz_row_skip;
void nz_band_from_skip(void);
extern unsigned int *nz_trace_buf, nz_trace_target, nz_trace_n;
int renderer_init(void);
int do_cmd_list(unsigned int *list, int list_len, int *last_cmd);
void scpu_park(void) __attribute__((noreturn));

#include "cmd_lengths.inc"

void *memset(void *d, int c, size_t n)
{
	unsigned char *p = d;
	while (n--) *p++ = (unsigned char)c;
	return d;
}

void *memcpy(void *d, const void *s, size_t n)
{
	unsigned char *p = d;
	const unsigned char *q = s;
	while (n--) *p++ = *q++;
	return d;
}

int printf(const char *fmt, ...) { (void)fmt; return 0; }
int puts(const char *s) { (void)s; return 0; }

static unsigned char row_skip[512];

static inline uint32_t count(void)
{
	uint32_t c;
	__asm__ volatile("mfc0 %0, $9" : "=r"(c));
	return c;
}

static void dcache_drop_all(void)
{
	__asm__ volatile(
		".set push\n\t.set noreorder\n\t"
		"mtc0 $zero, $28, 2\n\tmtc0 $zero, $29, 2\n\tssnop\n\tssnop\n\tssnop\n\t"
		".set pop" ::: "memory");
	/* Index_Writeback_Inv_D: the cache is write-back, dirty lines must reach memory first */
	for (uintptr_t a = 0x80000000u; a < 0x80004000u; a += 16)
		__asm__ volatile("cache 0x1, 0(%0)" :: "r"(a) : "memory");
	__asm__ volatile("sync" ::: "memory");
}

static void dcache_drop(const void *p, uint32_t bytes)
{
	uintptr_t a = (uintptr_t)p & ~15u, e = (uintptr_t)p + bytes;
	for (; a < e; a += 16)
		__asm__ volatile("cache 0x11, 0(%0)" :: "r"(a) : "memory");
	__asm__ volatile("sync" ::: "memory");
}

void scpu_main(volatile struct nz_avp_ctl *c)
{
	unsigned i;

	for (i = 0; i < sizeof gpu_unai_config_ext; i++)
		((unsigned char *)&gpu_unai_config_ext)[i] = c->config[i];
	for (i = 0; i < 512; i++)
		row_skip[i] = c->row_skip[i];
	gpu.vram = (uint16_t *)c->vram;
	renderer_init();
	nz_row_skip = row_skip;
	nz_band_from_skip();
	uint32_t skip_gen = c->skip_gen;
	nz_trace_target = c->trace_target;
	nz_trace_buf = (unsigned int *)((uintptr_t)c + 0x800);

	uint32_t *ring = (uint32_t *)c->ring, rw = c->ring_words, limit = c->idle_limit;
	uint32_t gen = 0, tail = 0, epoch = c->epoch, last = count(), dirty = 0, beat = c->beat;

	c->tail = 0;
	c->done = 0;
	__asm__ volatile("sync" ::: "memory");
	c->magic = NZ_AVP_MAGIC;
	c->state = 1;
	for (;;) {
		if (c->cmd == NZ_AVP_STOP)
			scpu_park();
		if (c->cmd == NZ_AVP_WTST) {	/* debugging: load, store, load again through the cache */
			volatile uint32_t *out = (volatile uint32_t *)((volatile uint8_t *)c + 0x800);
			volatile uint32_t *w32 = (volatile uint32_t *)(c->vram + 0x80000);	/* row 256 */
			volatile uint16_t *w16 = (volatile uint16_t *)(c->vram + 0x80040);
			dcache_drop_all();
			uint32_t a = w32[0];
			w32[0] = a ^ 0x5a5a5a5a;
			uint32_t b = w32[0];
			uint16_t h0 = w16[1];
			w16[1] = h0 ^ 0x8001;
			uint16_t h1 = w16[1];
			uint32_t word = *(volatile uint32_t *)w16;
			out[0] = a; out[1] = b; out[2] = h0; out[3] = h1; out[4] = word;
			w32[0] = a; w16[1] = h0;
			__asm__ volatile("sync" ::: "memory");
			c->cmd = 0;
			continue;
		}
		if (c->cmd == NZ_AVP_SUMS) {	/* debugging: per-row sums of VRAM as this core sees it */
			volatile uint32_t *out = (volatile uint32_t *)((volatile uint8_t *)c + 0x800);
			const uint16_t *v = (const uint16_t *)c->vram;
			dcache_drop_all();
			for (unsigned y = 0; y < 512; y++) {
				uint32_t sum = 0;
				for (unsigned x = 0; x < 1024; x++) sum = sum * 31 + v[y * 1024 + x];
				out[y] = sum;
			}
			__asm__ volatile("sync" ::: "memory");
			c->cmd = 0;
			continue;
		}
		if (c->host != NZ_AVP_HOST)	/* the MCPU side is gone: write nothing more */
			scpu_park();
		uint32_t h = c->head;
		if (NZ_AVP_GEN(h) != gen) {
			gen = NZ_AVP_GEN(h);
			tail = 0;
		}
		uint32_t idx = NZ_AVP_IDX(h);
		if (idx == tail) {
			uint32_t here = gen << 20 | tail;
			if (c->want == here && c->done != here) {	/* asked: drawn pixels out to memory */
				if (dirty) dcache_drop_all();
				dirty = 0;
				__asm__ volatile("sync" ::: "memory");
				c->done = here;
			}
			uint32_t b = c->beat;	/* the MCPU process alive? (it might have been killed) */
			if (b != beat) {
				beat = b;
				last = count();
			}
			if (count() - last > limit) {
				c->state = 2;
				scpu_park();
			}
			continue;
		}
		if (idx > rw || idx < tail) {
			c->state = 4;
			scpu_park();
		}
		uint32_t e = c->epoch;		/* read after head: the MCPU bumps it before head */
#ifdef NZ_DROP_EVERY
		epoch = e + 1;			/* debugging: drop the cache before every batch */
#endif
		if (e != epoch) {
			epoch = e;
			dcache_drop_all();
			c->invals++;
		}
		if (c->skip_gen != skip_gen) {	/* the rows changed hands (NZ_AVP_BAND, between frames) */
			skip_gen = c->skip_gen;
			for (i = 0; i < 512; i++)
				row_skip[i] = c->row_skip[i];
			nz_band_from_skip();
			dcache_drop_all();	/* lines of rows that were the MCPU's may be stale */
		}
		dcache_drop(ring + tail, (idx - tail) * 4);
		uint32_t t0 = count();
		int last_cmd;
		do_cmd_list(ring + tail, idx - tail, &last_cmd);
		uint32_t b = c->busy, d = count() - t0;
		c->busy = b + d;
		if (b + d < b) c->busy_hi++;
		c->words += idx - tail;
		c->batches++;
		c->trace_n = nz_trace_n;
		tail = idx;
		__asm__ volatile("sync" ::: "memory");
		c->tail = gen << 20 | tail;
		dirty = 1;
		last = count();
	}
}
