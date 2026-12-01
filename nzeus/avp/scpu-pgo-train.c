/* PGO training driver for the SCPU image (build-scpu.sh with SCPU_PGO=FILE.gpurec).
 *
 * The SCPU cannot write profile files, so the SCPU's renderer object is built once more with
 * -fprofile-generate, linked with this driver as a static mipsel Linux program and run under
 * qemu-mipsel on a gpubench recording. The driver plays the SCPU's part: it sees only the GP0
 * drawing commands (VRAM transfers are skipped, as the MCPU does them) and draws the rows given
 * by SCPU_PGO_SHARE (default 8 of every 12). The .gcda it writes feeds -fprofile-use. */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "gpu/gpulib/gpu.h"
#include "gpu/gpu_unai/gpu.h"

struct psx_gpu gpu;
extern unsigned char *nz_row_skip;
int renderer_init(void);
int do_cmd_list(unsigned int *list, int list_len, int *last_cmd);

#include "cmd_lengths.inc"

static unsigned char row_skip[512];
static uint32_t buf[1 << 16];
static int len, skip;	/* words held back, transfer data words still to drop */

static void feed(const uint32_t *w, int n)
{
	while (n > 0) {
		if (skip) {
			int k = n < skip ? n : skip;
			w += k; n -= k; skip -= k;
			continue;
		}
		int k = n < (int)(sizeof buf / 4) - len ? n : (int)(sizeof buf / 4) - len;
		memcpy(buf + len, w, k * 4);
		len += k; w += k; n -= k;
		int pos = 0;
		while (pos < len) {
			int last;
			pos += do_cmd_list(buf + pos, len - pos, &last);
			if (pos >= len) break;
			unsigned c = buf[pos] >> 24;
			if (c != 0xa0 && c != 0xc0) break;	/* incomplete command */
			/* VRAM transfer (gpu_unai stops at exactly 0xa0/0xc0): header, then data for 0xa0 */
			if (pos + 3 > len) break;
			if (c == 0xa0) {
				uint32_t s = buf[pos + 2];
				uint32_t ww = ((s & 0x3ff) - 1) % 1024 + 1, hh = (((s >> 16) & 0x1ff) - 1) % 512 + 1;
				skip = (ww * hh + 1) / 2;
			}
			pos += 3;
			int d = len - pos < skip ? len - pos : skip;
			pos += d; skip -= d;
		}
		memmove(buf, buf + pos, (len - pos) * 4);
		len -= pos;
		if (len == (int)(sizeof buf / 4)) {	/* stuck on a broken command: drop a word */
			fprintf(stderr, "scpu-pgo-train: dropping %08x\n", buf[0]);
			memmove(buf, buf + 1, --len * 4);
		}
	}
}

int main(int argc, char **argv)
{
	if (argc < 2) { fprintf(stderr, "usage: %s FILE.gpurec\n", argv[0]); return 1; }
	FILE *f = fopen(argv[1], "rb");
	if (!f) { perror(argv[1]); return 1; }
	uint32_t head[3];
	if (fread(head, 4, 3, f) != 3 || head[0] != 0x52475a4e || head[2] != sizeof gpu_unai_config_ext) {
		fprintf(stderr, "%s: not a matching gpurec\n", argv[1]); return 1; }
	if (fread(&gpu_unai_config_ext, head[2], 1, f) != 1) return 1;
	/* GPUFreeze_t: version, status, 256 control words, then 1024x512 pixels */
	static uint8_t st[8 + 1024 + 1024 * 512 * 2];
	if (fread(st, sizeof st, 1, f) != 1) return 1;

	gpu.vram = calloc(NZ_VRAM_STRIDE * 512 + 4096, 2);
	for (int y = 0; y < 512; y++)
		memcpy(gpu.vram + y * NZ_VRAM_STRIDE, st + 8 + 1024 + y * 2048, 2048);
	renderer_init();
	const char *e = getenv("SCPU_PGO_SHARE");
	int share = e ? atoi(e) : 8;
	for (int y = 0; y < 512; y++) row_skip[y] = !((y % 12) < share);
	nz_row_skip = row_skip;

	static uint32_t w[1 << 16];
	uint32_t h;
	unsigned frames = 0;
	while (fread(&h, 4, 1, f) == 1) {
		uint32_t n = h >> 8;
		if (n > sizeof w / 4 || fread(w, 4, n, f) != n) break;
		if ((h & 0xff) == 1) feed(w, n);
		else if ((h & 0xff) == 3) frames++;
	}
	fclose(f);
	uint32_t sum = 0;
	for (int y = 0; y < 512; y++)
		for (int x = 0; x < 1024; x++) sum = sum * 31 + gpu.vram[y * NZ_VRAM_STRIDE + x];
	printf("scpu-pgo-train: %u frames, share %d/12, vram sum %08x\n", frames, share, sum);
	return 0;
}
