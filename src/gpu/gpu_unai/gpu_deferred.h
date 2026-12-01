/* MCPU staging queue for the two-core renderer. Only included with NZ_AVP_SPLIT.
 *
 * The existing SCPU ring contains draw commands only. Feed it ahead of the MCPU up to the next
 * barrier, never across one. The staging queue owns all command/upload/frame data until MCPU
 * execution. The SCPU owns its ring copy independently. No OS thread touches renderer state.
 * Backpressure is bounded (4 MiB and one unpresented frame); all waits pump MCPU drawing.
 */
#include <sched.h>
#include <time.h>

enum nz_job_kind { NZ_DRAW, NZ_MOVE, NZ_UPLOAD, NZ_FRAME };
struct nz_job {
  nz_job *next;
  unsigned kind, bytes, words, published;
  int started;
  int x, y, w, offset;
  void (*show)(void *);
  u32 data[1];
};
static nz_job *nz_first, *nz_last, *nz_feed;
static unsigned nz_queued, nz_frames, nz_peak;
static unsigned long nz_reads, nz_moves, nz_uploads, nz_lead_waits, nz_queue_waits;
static int nz_pumping;
extern int nz_vout_frame_pending(void) __attribute__((weak));
static double nz_lead_s, nz_queue_s, nz_read_s;

static double nz_clock(void)
{
  struct timespec t;
  clock_gettime(CLOCK_MONOTONIC, &t);
  return t.tv_sec + t.tv_nsec * 1e-9;
}

int renderer_deferred_active(void)
{
  if (nz_avp_on()) {
    nz_sim = 0;
    return 1;
  }
  return nz_sim_on();
}

static void nz_deferred_stats(void)
{
  fprintf(stderr, "nz_avp: deferred reads=%lu moves=%lu uploads=%lu "
          "lead_waits=%lu lead_block_ms=%.1f queue_waits=%lu queue_block_ms=%.1f "
          "read_block_ms=%.1f peak_bytes=%u\n",
          nz_reads, nz_moves, nz_uploads, nz_lead_waits, nz_lead_s * 1e3,
          nz_queue_waits, nz_queue_s * 1e3, nz_read_s * 1e3, nz_peak);
}

static nz_job *nz_alloc(unsigned kind, const void *data, unsigned bytes)
{
  static int registered;
  if (!registered) { atexit(nz_deferred_stats); registered = 1; }
  unsigned size = offsetof(nz_job, data) + ((bytes + 3) & ~3u);
  if (nz_queued + size > 4 * 1024 * 1024) {
    double t = nz_clock();
    nz_queue_waits++;
    while (nz_first && nz_queued + size > 4 * 1024 * 1024) {
      renderer_deferred_pump();
      sched_yield();
    }
    nz_queue_s += nz_clock() - t;
  }
  nz_job *j = (nz_job *)malloc(size);
  if (!j) { fprintf(stderr, "nz_avp: deferred allocation failed\n"); abort(); }
  memset(j, 0, offsetof(nz_job, data));
  j->kind = kind;
  j->bytes = bytes;
  if (bytes) memcpy(j->data, data, bytes);
  if (nz_last) nz_last->next = j;
  else nz_first = j;
  nz_last = j;
  if (!nz_feed) nz_feed = j;
  nz_queued += size;
  if (nz_queued > nz_peak) nz_peak = nz_queued;
  return j;
}

/* Drawing changes renderer-local state only. In particular an old E1 or a textured polygon
 * must not roll back the submit-time GPUSTAT/ex_regs visible to the emulated CPU. */
static void nz_draw(nz_job *j)
{
  u32 ex[8];
  int dummy;
  memcpy(ex, gpu.ex_regs, sizeof ex);
  if (j->kind == NZ_MOVE) {
    unsigned char *own = nz_row_skip;
    nz_row_skip = NULL;
    do_cmd_list_core(j->data, j->words, &dummy);
    nz_row_skip = own;
  } else {
    do_cmd_list_core(j->data, j->words, &dummy);
    if (nz_sim) nz_sim_run(j->data, j->words);
  }
  memcpy(gpu.ex_regs, ex, sizeof ex);
}

void renderer_deferred_pump(void)
{
  if (nz_pumping || !nz_first) return;
  nz_pumping = 1;
  unsigned budget = 8192;
  while (nz_first && budget) {
    // Publish as far as possible without a blocking ring wrap or crossing a barrier.
    while (nz_feed && nz_feed->kind == NZ_DRAW) {
      if (!nz_sim && !nz_avp_try_publish(nz_feed->data, nz_feed->words)) break;
      nz_feed->published = 1;
      nz_feed = nz_feed->next;
    }
    nz_job *j = nz_first;
    if (j->kind == NZ_DRAW) {
      if (!j->published) break;
      nz_draw(j);
    } else {
      // Feed cursor is held here, so no SCPU command after this fence can have started.
      if (!j->started) {
        if (nz_sim && j->published++ < nz_sim_delay) break;
        if (!nz_sim && !nz_avp_poll_idle()) break;
        if (!nz_sim) nz_avp_barrier_begin(); // already done: cache flush, never waits
      }
      if (j->kind == NZ_MOVE) {
        nz_draw(j);
        nz_moves++;
        if (!nz_sim) nz_avp_written(j->data[0] >> 24, j->data);
      } else if (j->kind == NZ_UPLOAD) {
        const u16 *src = (const u16 *)j->data;
        unsigned left = j->bytes / 2;
        int y = j->y, offset = j->offset;
        while (left) {
          unsigned n = j->w - offset;
          if (n > left) n = left;
          memcpy(gpu.vram + (y & 511) * FRAME_STRIDE + j->x + offset, src, n * 2);
          left -= n;
          src += n;
          y++;
          offset = 0;
        }
        nz_uploads++;
        if (!nz_sim) nz_avp_rows_written(j->y, 512);
      } else {
        // The current frontend keeps the GE still-copy blocking (its stretch is async).
        // Honor an optional frontend fence too, including the synthetic delayed fence in
        // tests: neither renderer may modify VRAM until presentation has consumed it.
        if (!j->started) {
          j->started = 1;
          j->show(j->data);
        }
        if (nz_vout_frame_pending && nz_vout_frame_pending()) break;
        nz_frames--;
      }
      nz_feed = j->next;
    }
    budget = j->words >= budget ? 0 : budget - (j->words ? j->words : 1);
    nz_first = j->next;
    if (!nz_first) nz_last = NULL;
    nz_queued -= offsetof(nz_job, data) + ((j->bytes + 3) & ~3u);
    free(j);
  }
  nz_pumping = 0;
}

void renderer_deferred_drain(void)
{
  // Frame callbacks can run frontend code which asks for a flush again.
  if (nz_pumping) return;
  while (nz_first) {
    renderer_deferred_pump();
    if (nz_first) sched_yield();
  }
}

void renderer_deferred_read(void)
{
  if (!renderer_deferred_active()) return;
  nz_reads++;
  double t = nz_clock();
  renderer_deferred_drain();
  if (nz_avp_on()) nz_avp_barrier_begin();
  nz_read_s += nz_clock() - t;
}

void renderer_deferred_upload(const u16 *data, int pixels, int x, int y, int w, int offset)
{
  nz_job *j = nz_alloc(NZ_UPLOAD, data, pixels * 2);
  j->x = x; j->y = y; j->w = w; j->offset = offset;
}

void renderer_deferred_frame(void (*show)(void *), const void *data, unsigned bytes)
{
  // At the second boundary emulation would be more than one frame ahead.
  if (nz_frames) {
    double t = nz_clock();
    nz_lead_waits++;
    while (nz_frames) {
      renderer_deferred_pump();
      if (nz_frames) sched_yield();
    }
    nz_lead_s += nz_clock() - t;
  }
  nz_job *j = nz_alloc(NZ_FRAME, data, bytes);
  j->show = show;
  nz_frames++;
  renderer_deferred_pump();
}

// Validate before enqueueing. Polyline terminators are part of the queued command; incomplete
// packets consume nothing, so gpulib can append their remaining words on the next call.
static int nz_packet_words(const u32 *p, int count)
{
  unsigned c = p[0] >> 24;
  int n = 1 + cmd_lengths[c];
  if (n > count) return 0;
  if (c >= 0x48 && c <= 0x4f) {
    for (n = 3; n < count; n++)
      if ((p[n] & 0xf000f000) == 0x50005000) return n + 1;
    return 0;
  }
  if (c >= 0x58 && c <= 0x5f) {
    for (n = 4; n < count; n += 2)
      if ((p[n] & 0xf000f000) == 0x50005000) return n + 1;
    return 0;
  }
  return n;
}

static void nz_submit_settings(const u32 *p)
{
  unsigned c = p[0] >> 24;
  if (c >= 0xe1 && c <= 0xe6) gpu.ex_regs[c & 7] = p[0];
  if ((c >= 0x24 && c <= 0x27) || (c >= 0x2c && c <= 0x2f) ||
      (c >= 0x34 && c <= 0x37) || (c >= 0x3c && c <= 0x3f)) {
    unsigned texpage = p[4 + ((c >> 4) & 1)] >> 16;
    gpu.ex_regs[1] = (gpu.ex_regs[1] & ~0x1ffu) | (texpage & 0x1ff);
  }
}

int do_cmd_list(unsigned int *list, int list_len, int *last_cmd)
{
  if (!renderer_deferred_active()) return do_cmd_list_core(list, list_len, last_cmd);
  renderer_deferred_pump();
  int pos = 0, cmd = 0;
  while (pos < list_len) {
    int start = pos, words = 0;
    unsigned kind = nz_avp_barrier_at(list + pos, list_len - pos) ? NZ_MOVE : NZ_DRAW;
    while (pos < list_len) {
      unsigned c = list[pos] >> 24;
      if (c >= 0xa0 && c <= 0xdf) { cmd = c; break; }
      if ((nz_avp_barrier_at(list + pos, list_len - pos) ? NZ_MOVE : NZ_DRAW) != kind) break;
      int n = nz_packet_words(list + pos, list_len - pos);
      if (!n) { cmd = -1; break; }
      // Ring batches must fit, and a budget must end on a whole command.
      if (words && words + n > 8192) break;
      if (n > 65536) { fprintf(stderr, "nz_avp: oversized polyline\n"); abort(); }
      nz_submit_settings(list + pos);
      cmd = c;
      pos += n; words += n;
      if (kind == NZ_MOVE) break;
    }
    if (words) nz_alloc(kind, list + start, words * 4)->words = words;
    if (cmd == -1 || (cmd >= 0xa0 && cmd <= 0xdf)) break;
  }
  *last_cmd = cmd;
  return pos;
}
