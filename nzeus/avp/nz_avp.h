/* NZEUS: drawing split between the main core (MCPU) and the AVP (SCPU, a MIPS 24KE).
 *
 * Both cores run gpu_unai on the same command stream; each one draws only its own VRAM rows
 * (nz_row_skip). The MCPU sends the commands through a ring in shared memory; commands that may
 * touch any row (lines, VRAM moves, uploads) run on the MCPU alone while the SCPU is idle.
 *
 * Shared memory is one physically contiguous region found among locked user pages (see
 * nz_avp_host.c); the SCPU has no TLB and uses KSEG0 (cached) addresses into it.
 * The SCPU data cache is write-back, without store-miss allocation. The MCPU writes the ring
 * cached and pushes it out with synci; after an MCPU-only write to VRAM it pushes the rows out
 * with cacheflush and bumps the epoch, and the SCPU writes back and drops its whole data cache
 * before going on. Both cores must be idle before an MCPU-only write to shared rows. */
#ifndef NZ_AVP_H
#define NZ_AVP_H

#include <stdint.h>

#define NZ_AVP_MAGIC	0x5641414eu	/* 'NAAV' written by the SCPU when ready */
#define NZ_AVP_HOST	0x54534f48u	/* 'HOST' kept by the MCPU while it is alive */
#define NZ_AVP_STOP	0x504f5453u
#define NZ_AVP_WTST	0x54535457u	/* debugging: store-then-load test */
#define NZ_AVP_SUMS	0x534d5553u	/* debugging: per-row VRAM sums into ctl + 0x800 */

/* ring head/tail words: generation << 20 | index (in words) */
#define NZ_AVP_IDX(w)	((w) & 0xfffffu)
#define NZ_AVP_GEN(w)	((w) >> 20)

struct nz_avp_ctl {		/* uncached on both sides */
	uint32_t magic;		/* SCPU: NZ_AVP_MAGIC when ready */
	uint32_t host;		/* MCPU: NZ_AVP_HOST; anything else and the SCPU parks itself */
	uint32_t head;		/* MCPU: end of published words */
	uint32_t tail;		/* SCPU: end of processed words */
	uint32_t done;		/* SCPU: end of words whose pixels are in memory (cache written back) */
	uint32_t want;		/* MCPU: "write your cache back once you reach this head" */
	uint32_t epoch;		/* MCPU: bumped after MCPU-only VRAM writes */
	uint32_t cmd;		/* MCPU: NZ_AVP_STOP = leave the shared memory and spin in MMIO */
	uint32_t vram;		/* KSEG0 address of gpu.vram */
	uint32_t ring;		/* KSEG0 address of the ring */
	uint32_t ring_words;
	uint32_t idle_limit;	/* SCPU Count ticks without a heartbeat before it parks itself */
	uint32_t beat;		/* MCPU: heartbeat thread bumps it every 50 ms */
	uint32_t busy;		/* SCPU: Count ticks spent drawing */
	uint32_t words;		/* SCPU: words processed */
	uint32_t batches;	/* SCPU: batches processed */
	uint32_t invals;	/* SCPU: full data cache drops */
	uint32_t state;		/* SCPU: 1 ready, 2 parked: no heartbeat, 3 parked: host loss, 4 bad ring */
	uint32_t busy_hi;	/* SCPU: high word of busy (32 bits wrap after ~10.7 s) */
	uint32_t trace_target;	/* debugging: trace the Nth Gouraud-textured poly into ctl + 0x800 */
	uint32_t trace_n;
	uint8_t config[16];	/* gpu_unai_config_ext */
	uint8_t row_skip[512];	/* the SCPU's rows: 1 = leave to the MCPU */
	uint32_t skip_gen;	/* MCPU: bumped after row_skip changed (before the next head) */
};

#ifdef __cplusplus
extern "C" {
#endif
/* MCPU side (nz_avp_host.c) */
int nz_avp_on(void);
int nz_avp_alive(void);
void nz_avp_emergency_stop(void);
void nz_avp_publish(const uint32_t *words, int n);
void nz_avp_wait_idle(void);
void nz_avp_barrier_begin(void);
void nz_avp_rows_written(int y, int h);
void nz_avp_frame_done(void);
/* NZ_AVP_FLOG=file: per-frame log (MCPU drawing time, SCPU busy, frame-end wait, border, frame work) */
extern int nz_flog, nz_draw_time;
extern uint64_t nz_mcpu_draw_ns;
uint64_t nz_avp_now(void);	/* after the frame-end wait: NZ_AVP_BAND moves the band border */
#ifdef __cplusplus
}
#endif

#endif
