/***************************************************************************
 * (C) notaz, 2010-2011                                                    *
 * (C) PCSX4ALL team 2016                                                  *
 *                                                                         *
 *   This program is free software; you can redistribute it and/or modify  *
 *   it under the terms of the GNU General Public License as published by  *
 *   the Free Software Foundation; either version 2 of the License, or     *
 *   (at your option) any later version.                                   *
 *                                                                         *
 *   This program is distributed in the hope that it will be useful,       *
 *   but WITHOUT ANY WARRANTY; without even the implied warranty of        *
 *   MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the         *
 *   GNU General Public License for more details.                          *
 *                                                                         *
 *   You should have received a copy of the GNU General Public License     *
 *   along with this program; if not, write to the                         *
 *   Free Software Foundation, Inc.,                                       *
 *   51 Franklin Street, Fifth Floor, Boston, MA 02111-1307 USA.           *
 ***************************************************************************/

/*
 * Plugin library to assist with frameskip, controls, etc.
 * Largely taken/based on Notaz's PCSX Rearmed.
 *
 * Added Dec 2016 by senquack (Daniel Silsby)
 *
 */

#include <unistd.h>

#include "psxcommon.h"
#include "plugin_lib.h"
#include "perfmon.h"
#include "plugins.h"

#ifdef USE_GPULIB
  #include "gpu/gpulib/gpu.h"
#endif

static void pl_frameskip_prepare(s8 frameskip);
static void pl_stats_update(void);

#define MAX_LAG_FRAMES 3

#define tvdiff(tv, tv_old) \
  ((tv.tv_sec - tv_old.tv_sec) * 1000000 + tv.tv_usec - tv_old.tv_usec)

struct pl_data_t pl_data;

void pl_clear_screen()
{
	u16 *dst = SCREEN;
	memset((void*)dst, 0, SCREEN_WIDTH*SCREEN_HEIGHT*2);
}

void pl_clear_borders()
{
  gettimeofday(&pl_data.tv_last_clear, 0);
  pl_clear_screen();

  pl_data.clear_ctr = 4;
}

static void pl_frameskip_prepare(s8 frameskip)
{
  pl_data.fskip_advice = 0;
  pl_data.frameskip = frameskip;
  pl_data.is_pal = (Config.PsxType == PSXTYPE_PAL);
  pl_data.frame_interval = pl_data.is_pal ? 20000 : 16667;
  pl_data.frame_interval1024 = pl_data.is_pal ? 20000*1024 : 17066667;

  struct timeval now;
  gettimeofday(&pl_data.tv_last_clear, 0);
  gettimeofday(&now, 0);
  pl_data.vsync_usec_time = now.tv_usec;
  while (pl_data.vsync_usec_time >= pl_data.frame_interval)
    pl_data.vsync_usec_time -= pl_data.frame_interval;

#ifdef USE_GPULIB
  gpulib_frameskip_prepare(frameskip);
#endif
}

/* called on every vsync */
/* NZ_LIMIT_STATS=1: per emulated frame, how long the work took (from the limiter's wake-up to
 * the next call) and how far the schedule slipped; printed at exit. Integer only (nofpu kernel). */
static int ls_on = -1;
static unsigned long ls_frames, ls_slow, ls_late, ls_resets, ls_hist[41];
static int ls_min_diff = 1 << 30, ls_max_work;
static struct timeval ls_wake;
int nz_limit_last_work;
unsigned long long nz_limit_slept_us;	/* the frame limiter's sleeps (NZ_AVP_BAND=2 leaves them out) */
static unsigned ls_slow_frame[512], ls_slow_us[512];
/* the console's player (nzeus/sdlshim, Frame pacing vsync/queue): moves the sleep onto the display's blank */
extern int nz_vsync_sleep_us(int target_us) __attribute__((weak));

static void ls_print(void)
{
  int i;
  fprintf(stderr, "nz_limit: %lu frames, %lu took over one frame interval (max %d us), %lu behind the schedule "
          "(worst slack %d us), %lu schedule resets\nnz_limit: work ms:", ls_frames, ls_slow, ls_max_work,
          ls_late, ls_min_diff, ls_resets);
  for (i = 10; i <= 40; i++)
    if (ls_hist[i]) fprintf(stderr, " %d%s:%lu", i, i == 40 ? "+" : "", ls_hist[i]);
  fprintf(stderr, "\n");
  for (i = 0; i < (int)ls_slow && i < 512; i++)
    fprintf(stderr, "nz_limit_slow %u %u\n", ls_slow_frame[i], ls_slow_us[i]);
}

void pl_frame_limit(void)
{
  struct timeval now;
  int diff, usadj;

  gettimeofday(&now, 0);
  if (ls_on < 0) {
    ls_on = getenv("NZ_LIMIT_STATS") != NULL;
    if (ls_on) atexit(ls_print);
  }
  if (ls_on && ls_wake.tv_sec) {
    int work = tvdiff(now, ls_wake), ms = work / 1000;
    nz_limit_last_work = work;
    ls_frames++;
    if (work > pl_data.frame_interval) {
      if (ls_slow < 512) { ls_slow_frame[ls_slow] = ls_frames; ls_slow_us[ls_slow] = work; }
      ls_slow++;
    }
    if (work > ls_max_work) ls_max_work = work;
    ls_hist[ms > 40 ? 40 : ms]++;
  }

#ifdef USE_GPULIB
  GPU_getScreenInfo(&pl_data.sinfo);
#endif

  if (pl_data.clear_ctr > 0)
  {
    diff = tvdiff(now, pl_data.tv_last_clear);
    if (diff > 166667)
    {
      pl_data.clear_ctr--;
      pl_data.tv_last_clear = now;
      pl_clear_screen();
    }

  }

  // Update performance monitor
  uint8_t new_stats = pmonUpdate(&now);
  if (new_stats)
  {
    pmonGetStats(&pl_data.fps_cur, &pl_data.cpu_cur);
    pl_stats_update();
  }
  extern boolean use_speedup;
  s8 framskip = use_speedup == 0 ? Config.FrameSkip : 3;
  // If cfg settings change, catch it here
  if (pl_data.frameskip != framskip ||
      pl_data.is_pal != (Config.PsxType == PSXTYPE_PAL))
  {
    pl_frameskip_prepare(framskip);
  }

  // tv_expect uses usec*1024 units instead of usecs for better accuracy
  pl_data.tv_expect.tv_usec += pl_data.frame_interval1024;
  if (pl_data.tv_expect.tv_usec >= (1000000 << 10))
  {
    pl_data.tv_expect.tv_usec -= (1000000 << 10);
    pl_data.tv_expect.tv_sec++;
  }
  diff = (pl_data.tv_expect.tv_sec - now.tv_sec) * 1000000 +
         (pl_data.tv_expect.tv_usec >> 10) - now.tv_usec;

  if (diff > MAX_LAG_FRAMES * pl_data.frame_interval ||
      diff < -MAX_LAG_FRAMES * pl_data.frame_interval)
  {
    //printf("pl_frame_limit reset, diff=%d, iv %d\n", diff, frame_interval);
    ls_resets++;
    pl_data.tv_expect = now;
    diff = 0;
    // try to align with vsync
    usadj = pl_data.vsync_usec_time;
    while (usadj < pl_data.tv_expect.tv_usec - pl_data.frame_interval)
      usadj += pl_data.frame_interval;
    pl_data.tv_expect.tv_usec = usadj << 10;
  }

  if (Config.FrameLimit && !use_speedup)
  {
    int sleep_us = diff - pl_data.frame_interval;	/* (<= 0: behind, no sleep) */
    if (nz_vsync_sleep_us) sleep_us = nz_vsync_sleep_us(sleep_us);
    if (sleep_us > 0) {
      struct timeval woke;
      usleep(sleep_us);
      gettimeofday(&woke, 0);
      nz_limit_slept_us += tvdiff(woke, now);
    }
  }
  if (ls_on) {
    if (diff < 0) ls_late++;
    if (diff < ls_min_diff) ls_min_diff = diff;
    gettimeofday(&ls_wake, 0);
  }

  if (diff < -pl_data.frame_interval)
  {
    pl_data.fskip_advice = 1;
  }
  else if (diff >= 0)
  {
    pl_data.fskip_advice = 0;
  }

  // recompilation is not that fast and may cause frame skip on
  // loading screens and such, resulting in flicker or glitches
  if (pl_data.dynarec_compiled)
  {
    if (pl_data.dynarec_active_vsyncs < 32)
      pl_data.fskip_advice = 0;
    pl_data.dynarec_active_vsyncs++;
  }
  else
  {
    pl_data.dynarec_active_vsyncs = 0;
  }
  pl_data.dynarec_compiled = 0;
}

void pl_init(void)
{
  pl_reset();

#ifdef USE_GPULIB
  gpulib_set_config(&gpulib_config);
#endif
}

void pl_reset(void)
{
  pl_data.clear_ctr = 0;
  pl_data.fps_cur = pl_data.cpu_cur = 0;
  pl_data.dynarec_compiled = 0;
  pl_data.dynarec_active_vsyncs = 0;
  pl_frameskip_prepare(Config.FrameSkip);
  sprintf(pl_data.stats_msg, "000x000x00 CPU=000%% FPS=000/00");
  pmonReset(); // Reset performance monitor (FPS,CPU usage,etc)
}

// Called when emu paused and frontend is active
void pl_pause(void)
{
  pmonPause();
}

// Called when leaving frontend back to emu
void pl_resume(void)
{
  pmonResume();
  pl_frameskip_prepare(Config.FrameSkip);
#ifdef USE_GPULIB
  GPU_requestScreenRedraw(); // GPU plugin should redraw screen
#endif
}

static void pl_stats_update(void)
{
  // TODO: show skipped frames in stats message

  sprintf(pl_data.stats_msg, "%3ux%3ux%s CPU=%3u%% FPS=%3u/%u",
          pl_data.sinfo.hres,
          pl_data.sinfo.vres,
          pl_data.sinfo.depth24 ? "24" : "15",
          (unsigned int)(pl_data.cpu_cur + 0.5f),
          (unsigned int)(pl_data.fps_cur + 0.5f),
          pl_data.sinfo.pal ? 50 : 60);
}
