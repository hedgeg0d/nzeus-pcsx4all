/* sdlshim.c - SDL 1.2 calls used by PCSX4ALL, on the NZEUS console's own
 * screen, sound card and buttons (see SDL.h).
 *
 *   screen  the picture the emulator draws (15-bit, red in the low bits) is
 *           stretched over the whole 640x480 RGB565 screen on SDL_Flip
 *   sound   SDL_OpenAudio starts a thread that asks the emulator for sound and
 *           writes it to the ALSA card through hw_modern.c
 *   buttons the same keys as nzeus-retro; SELECT + START leaves, Vol+/Vol- change the volume
 */
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/fb.h>
#include <linux/input.h>
#include <pthread.h>
#include <semaphore.h>
#include <signal.h>
#include <ucontext.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/resource.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>
#include "SDL.h"
#ifdef NZ_BENCH
#include <zlib.h>
#endif
#include "hw.h"
#include "hw_ge.h"
#include "select_hold.h"
#include "gameui.h"
#include <sys/stat.h>
#include "psxcommon.h"
#include "plugin_lib.h"

extern void config_save(void);
extern int nz_spu_mute;				/* (patched SPU) 1: voices only move on, nothing is mixed */
extern void nz_gpu_set_ilace(int v);		/* (patched GPU) forced line skip */
extern int nz_gpu_get_ilace(void);
extern int nz_ilace_parity, nz_ilace_fill_skip;	/* (patched GPU) */

/* line skip modes ("Interlace" in the menu): the GPU draws half the lines */
enum { IL_OFF, IL_DOUBLE, IL_ALTERNATE, IL_PLAIN, IL_COUNT };
static const char *const ilace_names[IL_COUNT] = { "off", "double", "alternate", "plain" };
static int ilace_mode;			/* double: each drawn line shown twice; alternate: even and
					 * odd lines by turns, the rest kept from before; plain: as PCSX4ALL */
static volatile int menu_active;

static void ilace_apply(void)
{
	nz_gpu_set_ilace(ilace_mode != IL_OFF);
	nz_ilace_fill_skip = ilace_mode == IL_ALTERNATE;
	nz_ilace_parity = 0;
}

#define SCR_W 640
#define SCR_H 480

static uint32_t inited;
static int fb_fd = -1;
static uint16_t *fb;
static size_t fb_size;
static SDL_Surface surface;
static SDL_PixelFormat pixfmt;

/* ---------- time ---------- */
Uint32 SDL_GetTicks(void)
{
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return (Uint32)(t.tv_sec * 1000u + t.tv_nsec / 1000000u);
}

void SDL_Delay(Uint32 ms)
{
	struct timespec t = { ms / 1000, (long)(ms % 1000) * 1000000L };
	nanosleep(&t, NULL);
}

/* ---------- screen ---------- */
#define FB_ROOM (2u << 20)
static int set_depth(int fd, unsigned bpp)
{
	struct fb_var_screeninfo var;
	struct fb_fix_screeninfo fix;

	if (ioctl(fd, FBIOGET_VSCREENINFO, &var)) return -1;
	var.bits_per_pixel = bpp;
	if (ioctl(fd, FBIOPUT_VSCREENINFO, &var)) return -1;
	if (ioctl(fd, FBIOGET_VSCREENINFO, &var) || ioctl(fd, FBIOGET_FSCREENINFO, &fix)) return -1;
	if (var.bits_per_pixel != bpp || fix.line_length != SCR_W * (bpp / 8)) return -1;
	if (bpp == 16 && (var.red.offset != 11 || var.green.offset != 5 || var.blue.offset != 0)) return -1;
	return 0;
}

static void ge_open(void);
static void ge_close(void);
static void vs_init(void);
static void pacing_init(void);

static int open_screen(void)
{
	struct fb_fix_screeninfo fix;
	struct fb_var_screeninfo var;
	void *p;
	int fd = open("/dev/fb0", O_RDWR | O_CLOEXEC);

	if (fd < 0) { perror("nzeus-ps1: /dev/fb0"); return -1; }
	if (ioctl(fd, FBIOGET_FSCREENINFO, &fix) || ioctl(fd, FBIOGET_VSCREENINFO, &var) ||
	    strncmp(fix.id, "hc16xx-gma-argb", sizeof fix.id) || var.xres != SCR_W || var.yres != SCR_H) {
		fputs("nzeus-ps1: refusing unexpected framebuffer\n", stderr);
		close(fd);
		return -1;
	}
	if (set_depth(fd, 16)) {
		set_depth(fd, 32);
		fputs("nzeus-ps1: the 16-bit screen was refused\n", stderr);
		close(fd);
		return -1;
	}
	ioctl(fd, FBIOGET_FSCREENINFO, &fix);
	/* the display driver may give more than smem_len: room for the GE's pictures (two of them:
	 * the vsync queue); an older one refuses, then smem_len */
	fb_size = FB_ROOM > fix.smem_len ? FB_ROOM : fix.smem_len;
	p = mmap(NULL, fb_size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	if (p == MAP_FAILED && fb_size != fix.smem_len) {
		fb_size = fix.smem_len;
		p = mmap(NULL, fb_size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	}
	if (p == MAP_FAILED) { perror("nzeus-ps1: mmap"); set_depth(fd, 32); close(fd); return -1; }
	fb = p;
	fb_fd = fd;
	memset(fb, 0, (size_t)SCR_W * SCR_H * 2);
	if (ioctl(fd, FBIOBLANK, FB_BLANK_UNBLANK)) perror("nzeus-ps1: unblank");
	ge_open();
	return 0;
}

static void close_screen(void)
{
	if (fb_fd < 0) return;
	ge_close();
	memset(fb, 0, (size_t)SCR_W * SCR_H * 2);
	set_depth(fb_fd, 32);
	munmap(fb, fb_size);
	close(fb_fd);
	fb_fd = -1;
}

/* killed or crashed: the screen must go back to the Deck's 32-bit mode, or the Deck refuses to start */
extern int __llvm_profile_write_file(void) __attribute__((weak));	/* in a PGO training build only */

extern void __gcov_dump(void) __attribute__((weak));
static volatile sig_atomic_t finish_gcc_training;

static void finish_training_if_requested(void)
{
	if (!finish_gcc_training) return;
	__gcov_dump();
	SDL_Quit();
	_exit(0);
}

static void on_fatal(int sig)
{
	if (__gcov_dump && (sig == SIGTERM || sig == SIGINT || sig == SIGHUP)) {
		finish_gcc_training = 1;
		return;
	}
#ifdef NZ_AVP_SPLIT
	extern void nz_avp_emergency_stop(void);
	nz_avp_emergency_stop();
#endif
	close_screen();
	if (__llvm_profile_write_file && (sig == SIGTERM || sig == SIGINT || sig == SIGHUP)) __llvm_profile_write_file();
	if (sig == SIGTERM || sig == SIGINT || sig == SIGHUP) _exit(0);
	signal(sig, SIG_DFL);
	raise(sig);
}

/* a crash: say where (the program is static, so the addresses are those of
 * the file: llvm-symbolizer --obj=nzeus-ps1 ADDRESS on the PC), then as above */
static void on_crash(int sig, siginfo_t *si, void *ucv)
{
	const ucontext_t *uc = ucv;
	char line[224];
	int n = snprintf(line, sizeof line, "nzeus-ps1: signal %d at pc=%08lx ra=%08lx sp=%08lx address=%p"
			 " a0-a3=%08lx %08lx %08lx %08lx\n", sig,
			 (unsigned long)uc->uc_mcontext.pc, (unsigned long)uc->uc_mcontext.gregs[31],
			 (unsigned long)uc->uc_mcontext.gregs[29], si->si_addr,
			 (unsigned long)uc->uc_mcontext.gregs[4], (unsigned long)uc->uc_mcontext.gregs[5],
			 (unsigned long)uc->uc_mcontext.gregs[6], (unsigned long)uc->uc_mcontext.gregs[7]);

	if (n > 0) write(2, line, (size_t)n < sizeof line ? (size_t)n : sizeof line - 1);
	on_fatal(sig);
}

SDL_Surface *SDL_SetVideoMode(int w, int h, int bpp, Uint32 flags)
{
	(void)bpp; (void)flags;
	if (w < 1 || h < 1 || w > 1024 || h > 512) return NULL;
	if (fb_fd < 0 && !getenv("NZ_SHIM_NOFB") && open_screen()) return NULL;
	if (fb_fd >= 0) {
		static int hooked;
		if (!hooked) {
			hooked = 1;
			signal(SIGTERM, on_fatal); signal(SIGINT, on_fatal); signal(SIGHUP, on_fatal);
			struct sigaction sa;

			memset(&sa, 0, sizeof sa);
			sa.sa_sigaction = on_crash;
			sa.sa_flags = SA_SIGINFO;
			sigaction(SIGSEGV, &sa, NULL); sigaction(SIGBUS, &sa, NULL); sigaction(SIGILL, &sa, NULL);
			signal(SIGABRT, on_fatal);
		}
	}	/* (NZ_SHIM_NOFB: PC tests, no screen) */
	free(surface.pixels);
	surface.pixels = calloc((size_t)w * h, 2);
	if (!surface.pixels) return NULL;
	surface.w = w;
	surface.h = h;
	surface.pitch = (Uint16)(w * 2);
	surface.format = &pixfmt;
	return &surface;
}

int SDL_LockSurface(SDL_Surface *s) { (void)s; return 0; }
void SDL_UnlockSurface(SDL_Surface *s) { (void)s; }

/* PCSX4ALL draws red in bits 0-4, green 5-9, blue 10-14; the screen wants RGB565 */
static inline uint16_t px(uint16_t v)
{
	return (uint16_t)(((v & 0x1f) << 11) | ((v & 0x3e0) << 1) | ((v >> 10) & 0x1f));
}

static volatile unsigned st_flips, st_cb, st_blank;
static long long st_flip_ns;

static long long mono_ns(void)
{
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return t.tv_sec * 1000000000LL + t.tv_nsec;
}

#define STATS_FILE "/tmp/nzeus-ps1.stats"	/* create it to get a line there every 2 s */

static void stats(void)				/* one line on stderr every 2 s: pictures/s, sound blocks/s, ms per picture */
{
	static long long last;
	long long now = mono_ns();

	char line[256];
	FILE *f;
	static double last_cpu;		/* the CPU time of this (the emulator's) thread */
	double cpu;
	struct rusage ru;

	if (!last) last = now;
	if (now - last < 2000000000LL) return;
	snprintf(line, sizeof line, "STATS fps=%.1f audio_blocks/s=%.1f flip_ms=%.2f emu=%s main=%.0f%%\n",
		 st_flips * 1e9 / (now - last), st_cb * 1e9 / (now - last),
		 st_flips ? st_flip_ns / 1e6 / st_flips : 0.0, pl_data.stats_msg,
		 (getrusage(RUSAGE_THREAD, &ru), cpu = ru.ru_utime.tv_sec + ru.ru_stime.tv_sec + (ru.ru_utime.tv_usec + ru.ru_stime.tv_usec) / 1e6,
		  (cpu - last_cpu) * 1e11 / (now - last)));
	last_cpu = cpu;
	if (getenv("NZ_SHIM_STATS")) fputs(line, stderr);
	if (access(STATS_FILE, F_OK) == 0 && (f = fopen(STATS_FILE, "w"))) { fputs(line, f); fclose(f); }
	st_flips = st_cb = 0; st_flip_ns = 0; last = now;
}

/* ---------- 2D engine (GE): hw_ge.c ----------
 * The picture is written once at its own size into the unused upper half of
 * the 16-bit screen memory, and the GE stretches it over the visible 640x480.
 * On or off: the Deck's setting comes in NZ_GE (0/1, on when not given); a game
 * of its own can say otherwise (the menu writes $HOME/.pcsx4all/games/NAME.cfg).
 * NZ_SHIM_NOGE=1 forces it off (tests). */
static int ge_enabled = 1;
static int show_fps;				/* the counter (gameui.c), in nzeus.cfg */

/* the game's name: the -iso file without its folder and extension */
static void game_name(char *out, size_t n)
{
	char buf[4096], *p, *end, *iso = NULL;
	ssize_t len;
	int fd = open("/proc/self/cmdline", O_RDONLY | O_CLOEXEC);

	snprintf(out, n, "game");
	if (fd < 0) return;
	len = read(fd, buf, sizeof buf - 1);
	close(fd);
	if (len <= 0) return;
	buf[len] = 0;
	for (p = buf, end = buf + len; p < end; p += strlen(p) + 1)
		if (!strcmp(p, "-iso") && p + strlen(p) + 1 < end) { iso = p + strlen(p) + 1; break; }
	if (!iso) return;
	p = strrchr(iso, '/');
	snprintf(out, n, "%s", p ? p + 1 : iso);
	if ((p = strrchr(out, '.'))) *p = 0;
}

/* our own settings next to PCSX4ALL's pcsx4all.cfg: $HOME/.pcsx4all/nzeus.cfg (for all
 * games: the line skip) and $HOME/.pcsx4all/games/NAME.cfg (this game: the GE) */
static void nz_cfg_path(char *buf, size_t n, int this_game)
{
	const char *home = getenv("HOME");
	char name[256];

	if (!this_game) { snprintf(buf, n, "%s/.pcsx4all/nzeus.cfg", home ? home : "."); return; }
	game_name(name, sizeof name);
	snprintf(buf, n, "%s/.pcsx4all/games/%s.cfg", home ? home : ".", name);
}

static int cfg_ge = -1, cfg_fps = -1;
/* Frame pacing (select menu): off = no speed limit; timer = the frame limiter alone (pictures
 * go to the screen when ready); vsync = at the display's blank (no tearing); queue = one blank
 * later (no tearing, and a late frame does not show; one frame more latency). vsync and queue
 * need a kernel that tells the blank (FBIO_WAITFORVSYNC); without it: timer. */
enum { PACE_OFF, PACE_TIMER, PACE_VSYNC, PACE_QUEUE, PACE_COUNT };
static int pacing = PACE_TIMER, cfg_pacing = -1;

static void nz_cfg_load(void)
{
	char path[512], key[32];
	const char *env = getenv("NZ_GE");
	const char *fps_env = getenv("NZ_SHOW_FPS");
	int v;
	FILE *f;

	ge_enabled = !env || atoi(env) != 0;
	show_fps = fps_env && atoi(fps_env) != 0;
	nz_cfg_path(path, sizeof path, 0);
	if ((f = fopen(path, "r"))) {
		while (fscanf(f, "%31s %d", key, &v) == 2)
			if (!strcmp(key, "LineSkip") && v >= 0 && v < IL_COUNT) ilace_mode = v;
			else if (!strcmp(key, "Pacing") && v >= 0 && v < PACE_COUNT) cfg_pacing = v;
			else if (!strcmp(key, "ShowFps") && !fps_env) show_fps = v != 0;
		fclose(f);
	}
	nz_cfg_path(path, sizeof path, 1);
	if ((f = fopen(path, "r"))) {
		while (fscanf(f, "%31s %d", key, &v) == 2)
			if (!strcmp(key, "ScaleWithGE")) ge_enabled = cfg_ge = (v != 0);
			else if (!strcmp(key, "ShowFps")) show_fps = cfg_fps = (v != 0);
		fclose(f);
	}
}

static void nz_cfg_save(int ge_changed, int fps_changed)
{
	char path[512];
	FILE *f;

	nz_cfg_path(path, sizeof path, 0);
	if ((f = fopen(path, "w"))) {
		fprintf(f, "LineSkip %d\n", ilace_mode);
		if (cfg_pacing >= 0) fprintf(f, "Pacing %d\n", cfg_pacing);
		fclose(f);
	}
	if (!ge_changed && !fps_changed) return;
	if (ge_changed) cfg_ge = ge_enabled;
	if (fps_changed) cfg_fps = show_fps;
	nz_cfg_path(path, sizeof path, 1);
	{
		char dir[512], *slash;
		snprintf(dir, sizeof dir, "%s", path);
		if ((slash = strrchr(dir, '/'))) { *slash = 0; mkdir(dir, 0755); }
	}
	if ((f = fopen(path, "w"))) {
		if (cfg_ge >= 0) fprintf(f, "ScaleWithGE %d\n", cfg_ge);
		if (cfg_fps >= 0) fprintf(f, "ShowFps %d\n", cfg_fps);
		fclose(f);
	}
}

static void ge_open(void)
{
	nz_cfg_load();
	ilace_apply();
	gameui_init();
	Config.ShowFps = 0;			/* (PCSX4ALL's own counter: ours is drawn instead, see overlays()) */
	if (getenv("NZ_SHIM_NOGE")) ge_enabled = 0;
	if (hw_ge_open(fb_fd, fb, fb_size)) fputs("nzeus-ps1: no GE, the processor stretches\n", stderr);
	else hw_ge_src_bgr555(1);
	vs_init();
	pacing_init();
}

/* ---------- vertical blank (NZ_VSYNC=1) ----------
 * The screen is scanned out from line 1 to vtotal; the blank starts at line vend (the driver's
 * FBIO_WAITFORVSYNC returns there). The GE stretch writes the screen about 4 times faster than
 * the scan-out, so it shows no tear when it starts between about 3.8 ms before the blank and
 * 1.2 ms after it (the window; a margin is kept).
 * - The stretch of a finished picture (its copy out of VRAM done) is started only inside the
 *   window (vs_try_present): at once if it is, else from GPU_readStatus (nz_vout_poll), the
 *   next drawing, or the frame limiter's sleep. A newer picture before that replaces it (that
 *   one is not shown: never a torn one).
 * - The frame limiter (pl_frame_limit) asks nz_vsync_sleep_us for its sleep: the wake-up is moved
 *   to the blank minus NZ_VSYNC_LEAD_US (default 3400: the copy, about 2.1 ms, comes first): the
 *   last one not after its own target, so the game keeps the PS1 speed (59.94) and a late
 *   frame catches up freely.
 * The phase comes from the line counter (FBIOGET_VBLANK, once a frame) and the clock. */
static int vs_on, vs_vend, vs_vtotal, vs_lead_us;
static int vs_avail;				/* the blank is known: vsync and queue can be chosen */
static int vs_queue;				/* NZ_VSYNC=2: a picture is shown one blank later (queue) */
static long long vs_last_ws;			/* the window the last picture was started in */
static unsigned long vs_q_single;
static int vs_qn;				/* pictures waiting for a window (vs_q) */
static int vs_kernel;				/* the GE driver starts the pictures at the blank */
static unsigned vs_k_next;			/* its slot for the next queued picture */
static long long vs_period_ns;
static unsigned long vs_kick_early, vs_kick_ok, vs_kick_late, vs_moved, vs_free, vs_hist[19];
static long long vs_kick_min = 1LL << 40, vs_kick_max = -(1LL << 40);
static long long vs_ref;			/* a blank's start (mono_ns) */
static unsigned long vs_dropped, vs_waited_sleep;
#define VS_EARLY_US 3500			/* the window, with a margin */
#define VS_LATE_US 1000
static void vs_try_present(void);
static int vs_ready(void);

static int vs_line(void)
{
	struct fb_vblank vb;

	if (fb_fd < 0 || ioctl(fb_fd, FBIOGET_VBLANK, &vb) || !(vb.flags & FB_VBLANK_HAVE_VCOUNT)) return -1;
	return (int)vb.vcount;
}

static void vs_init(void)
{
	const char *e = getenv("NZ_VSYNC");
	__u32 crtc = 0;
	long long t[5];
	int i, l, top = 0, vend = 1 << 30;

	if (fb_fd < 0 || (e && atoi(e) < 0)) return;	/* (NZ_VSYNC=-1: not even measured) */
	for (i = 0; i < 5; i++) {		/* the blank starts at the line a wait returns on (the lowest) */
		if (ioctl(fb_fd, FBIO_WAITFORVSYNC, &crtc) || (l = vs_line()) < 0) {
			fputs("nzeus-ps1: no vsync from the display driver\n", stderr);
			return;
		}
		t[i] = mono_ns();
		if (l < vend) vend = l;
	}
	{					/* the last line: the highest seen over three frames */
		long long t0 = mono_ns();

		while (mono_ns() - t0 < t[4] - t[1])
			if ((l = vs_line()) > top) top = l;
	}
	vs_period_ns = (t[4] - t[1]) / 3;
	if (top < 480 || top > 4096 || vend < 400 || vend > top || vs_period_ns < 14000000 || vs_period_ns > 21000000) {
		fprintf(stderr, "nzeus-ps1: odd vsync timing (%d lines, blank at %d, %lld ns): off\n", top, vend, vs_period_ns);
		return;
	}
	vs_vtotal = top;
	vs_vend = vend;
	vs_ref = t[4];
	vs_avail = 1;
	vs_kernel = hw_ge_present_ok() && !getenv("NZ_VSYNC_USER");
	fprintf(stderr, "nz_vsync: %d lines, blank at line %d, %lld ns a frame%s\n",
		vs_vtotal, vs_vend, vs_period_ns, vs_kernel ? ", pictures started by the GE driver" : "");
}

static void vs_flush(void);

/* the pacing in effect: the frame limiter on or off, the blank used or not */
static void pacing_apply(void)
{
	const char *e = getenv("NZ_VSYNC_LEAD_US");

	if (pacing >= PACE_VSYNC && !vs_avail) pacing = PACE_TIMER;
	vs_flush();				/* (a picture waiting goes to the screen) */
	Config.FrameLimit = pacing != PACE_OFF;
	vs_on = pacing >= PACE_VSYNC;
	vs_queue = pacing == PACE_QUEUE;
	/* when the frame limiter wakes, against the blank (the copy of the picture starts then):
	 * vsync 3.4 ms before it (the copy, ~2.1 ms, then the stretch in the window); the queue 3 ms
	 * after it (the stretch of the picture before, ~4 ms of the GE, runs in the window during
	 * the limiter's sleep; a copy started with it would wait for it) */
	vs_lead_us = e ? atoi(e) : vs_queue ? -3000 : 3400;
}

/* At the start: NZ_VSYNC (0 timer, 1 vsync, 2 queue; tests) or the saved choice, else queue
 * (timer without vsync), or off when the frame limiter is off (pcsx4all.cfg, -noframelimit). */
static void pacing_init(void)
{
	const char *e = getenv("NZ_VSYNC");

	if (e && atoi(e) >= 0)
		pacing = !Config.FrameLimit ? PACE_OFF : atoi(e) >= 2 ? PACE_QUEUE : atoi(e) == 1 ? PACE_VSYNC : PACE_TIMER;
	else if (cfg_pacing >= 0)
		pacing = cfg_pacing;
	else
		pacing = Config.FrameLimit ? PACE_QUEUE : PACE_OFF;
	pacing_apply();
	fprintf(stderr, "nz_pacing: %s\n", (const char *[]){ "off", "timer", "vsync", "queue" }[pacing]);
}

/* ns from now to the start of the next blank (0 when unknown); the phase is kept in vs_ref */
static long long vs_to_blank(void)
{
	int l = vs_line();
	long long d;

	if (l < 0) return 0;
	d = (long long)((vs_vend - l + vs_vtotal) % vs_vtotal) * vs_period_ns / vs_vtotal;
	vs_ref = mono_ns() + d;
	return d;
}

/* us from the last blank's start, 0..period */
static long long vs_phase_us(long long now)
{
	long long d = (now - vs_ref) % vs_period_ns;

	if (d < 0) d += vs_period_ns;
	return d / 1000;
}

static int vs_in_window(long long now)
{
	long long d = vs_phase_us(now);

	return d <= VS_LATE_US || d >= vs_period_ns / 1000 - VS_EARLY_US;
}

/* the start of the window now is in (call only inside one) */
static long long vs_window_start(long long now)
{
	long long d = vs_phase_us(now), p = vs_period_ns / 1000;

	return now - (d >= p - VS_EARLY_US ? d - (p - VS_EARLY_US) : d + VS_EARLY_US) * 1000;
}

/* us from now to the next window's start (0 inside one) */
static long long vs_to_window(long long now)
{
	long long d = vs_phase_us(now), p = vs_period_ns / 1000;

	return d <= VS_LATE_US || d >= p - VS_EARLY_US ? 0 : p - VS_EARLY_US - d;
}

/* plugin_lib's frame limiter: it wants to sleep target_us (negative: it is that late); sleep
 * this long instead: to the grid point (blank minus the lead) nearest the target, never one
 * already past. More than half a frame late: no sleep, the limiter catches up. */
int nz_vsync_sleep_us(int target_us)
{
	long long p, c, k;

	if (!vs_on) return target_us;
	p = vs_period_ns / 1000;
	c = vs_to_blank() / 1000 - vs_lead_us;		/* a wake-up time on the blank grid */
	if (target_us <= 0) { vs_free++; c = 0; }	/* late: catch up, no sleep */
	else {
		while (c < 0) c += p;			/* the first one still to come */
		/* the last one not after the target: waking early only adds sleep to the next
		 * frame, waking late would make it late (none before the target: now) */
		k = target_us >= c ? (target_us - c) / p : -1;
		c += k * p;
		if (c < 0) c = 0;
		vs_moved++;
	}
	if (vs_qn && c > 0) {				/* a picture waits: start it in its window */
		long long t0 = mono_ns(), to_win = 0, skip = VS_LATE_US + VS_EARLY_US + 100;

		if (!vs_ready()) {			/* not in this window: the next one */
			to_win = vs_to_window(t0);
			if (!to_win) to_win = skip + vs_to_window(t0 + skip * 1000);
		}
		if (to_win < c) {
			if (to_win > 0) usleep((useconds_t)to_win);
			vs_waited_sleep++;
			vs_try_present();
			c -= (mono_ns() - t0) / 1000;
			if (c < 0) c = 0;
		}
	}
	return (int)c;
}

/* where a stretch onto the screen starts, against the blank (statistics) */
static void vs_note_kick(void)
{
	long long d;
	int l;

	if (!vs_on || (l = vs_line()) < 0) return;
	d = (l - vs_vend + vs_vtotal) % vs_vtotal;
	if (d > vs_vtotal / 2) d -= vs_vtotal;
	d = d * vs_period_ns / vs_vtotal / 1000;	/* us after the blank's start */
	if (d < vs_kick_min) vs_kick_min = d;
	if (d > vs_kick_max) vs_kick_max = d;
	vs_hist[d < -9000 ? 0 : d >= 9000 ? 18 : (d + 9000) / 1000]++;
	if (d < -3800) vs_kick_early++;
	else if (d > 1200) vs_kick_late++;
	else vs_kick_ok++;
}

static void ge_close(void) { hw_ge_close(); }
static void ge_wait(void) { hw_ge_wait(); }

/* With the kernel driver the PS1's video memory lives in the GE's picture
 * buffer (gpulib asks for it in allocate_vram), and the GE takes each frame
 * straight out of it: vout_update() copies nothing and the CPU only has the
 * caches written back. The GE first copies the frame 1:1 (the whole flip takes
 * 1.7 ms for 512x240, against 2.1 ms copying with the CPU), waited for: the emulator draws on at once, and a stretch out of VRAM itself showed
 * half-drawn frames in Castlevania), then stretches that copy while the
 * emulator runs. A frame that does not fit (24-bit video,
 * letterboxed, or wrapping around VRAM) is copied the old way.
 * NZ_GE_DIRECT=0 keeps VRAM in ordinary memory (comparisons). */
static uint16_t *vram_ge;
static struct { int on; unsigned offs, w, h; } direct;

/* VRAM rows are VS pixels apart in memory (the Makefile's VRAM_STRIDE, see
 * src/gpu/gpulib/gpu.h); the GE's buffer is 1 MiB, so with VS > 1024 the
 * last rows of VRAM lie past it, and a picture there is copied as before */
#ifndef NZ_VRAM_STRIDE
#define NZ_VRAM_STRIDE 1024
#endif
#define VS NZ_VRAM_STRIDE
#define GE_BUF_BYTES 0x100000u
static unsigned ge_buf_bytes = GE_BUF_BYTES;	/* the picture buffer the GE copies from */

/* VRAM for gpulib: `size` bytes from its start, the first 1 MiB of them in
 * the GE's buffer and the rest (the last rows, with VS > 1024, and the room
 * for drawing past row 511) in ordinary memory right after it */
static int avp_mark;				/* NZ_AVP asked: 1 the SCPU draws, -1 it did not start */

void *nz_gpu_vram(size_t front, size_t size)
{
	const char *env = getenv("NZ_GE_DIRECT");

	if (getenv("NZ_SHIM_NOFB") || (env && !atoi(env))) return NULL;
#if defined(NZ_AVP_SPLIT)
	/* NZ_AVP=N: the AVP draws N of every 12 rows (nzeus/avp/). VRAM then lives in our own
	 * physically contiguous memory (any row stride), and the GE copies the picture out of it. */
	if (getenv("NZ_AVP") && atoi(getenv("NZ_AVP")) > 0) {
		avp_mark = -1;
		extern void *nz_avp_setup(const char *image, int share, size_t front, size_t size);
		extern uint32_t nz_avp_vram_phys(void);
		const char *img = getenv("NZ_AVP_IMG") ? getenv("NZ_AVP_IMG") : "scpu-gpu.img";
		void *v = nz_avp_setup(img, atoi(getenv("NZ_AVP")), front, size);
		if (v && !hw_ge_use_buffer(v, nz_avp_vram_phys(), 512 * VS * 2)) {
			vram_ge = v;
			ge_buf_bytes = 512 * VS * 2;
			fprintf(stderr, "nzeus-ps1: VRAM shared with the AVP (%p, %zu bytes)\n", v, size);
			avp_mark = 1;
			return v;
		}
		fprintf(stderr, "nzeus-ps1: AVP drawing split not started\n");
		if (v) exit(4);		/* the SCPU runs on that memory: do not go on without it */
	}
#endif
	vram_ge = hw_ge_buffer(front, size > GE_BUF_BYTES ? size - GE_BUF_BYTES : 0);
	fprintf(stderr, "nzeus-ps1: VRAM %s (%p, %zu bytes)\n", vram_ge ? "in the GE's buffer" : "in ordinary memory",
		vram_ge, size);
	return vram_ge;
}

int nz_vout_direct(unsigned offs, int w, int h_vres, int h_disp, int rgb24)
{
	unsigned x, y, h = (unsigned)h_disp;

	if (!vram_ge || !ge_enabled || !hw_ge_ready() || menu_active || rgb24 || w <= 0 || h_vres <= 0) return 0;
	if (h_disp > h_vres) {		/* as vout_update: the middle rows */
		offs = ((offs / VS + ((unsigned)(h_disp - h_vres) >> 1)) & 511) * VS + offs % VS;
		h = (unsigned)h_vres;
	} else if (h_disp < h_vres)
		return 0;
	offs &= ~1u;
	x = offs % VS;
	y = offs / VS;
	if (x + (unsigned)w > 1024 || y + h > 512) return 0;
	if ((offs + (h - 1) * VS + (unsigned)w) * 2 > ge_buf_bytes) return 0;
	direct.on = 1;
	direct.offs = offs;
	direct.w = (unsigned)w;
	direct.h = h;
	return 1;
}

/* the copy vout_update() left out, when the GE could not take the picture after all */
static void vout_copy_now(SDL_Surface *s)
{
	unsigned y, w = direct.w < (unsigned)s->w ? direct.w : (unsigned)s->w;
	unsigned h = direct.h < (unsigned)s->h ? direct.h : (unsigned)s->h;

	for (y = 0; y < h; y++)
		memcpy((uint8_t *)s->pixels + (size_t)y * s->pitch, vram_ge + direct.offs + (size_t)y * VS, w * 2);
}

static int flip_real(SDL_Surface *s);
void nz_vout_settle(void);
extern int nz_vout_pending;	/* gpulib: call nz_vout_settle before VRAM changes */

static volatile int menu_wanted, audio_paused;
static int cur_vol = -1;
static unsigned osd_until;
static void run_menu(SDL_Surface *s);

/* over the stretched picture, at the screen's own size: the counter, the volume pop-up.
 * With the GE they go to the screen together with the picture (no flicker). */
static const char *ovl_fps;			/* this picture's counter text, NULL = off */
static int ovl_vol = -1;			/* this picture's pop-up, -1 = none */

static void overlays_prepare(void)
{
	static unsigned count, shown;
	static unsigned long since;
	static char t[48];
	unsigned long now = SDL_GetTicks();

	count++;
	if (!since) since = now;
	if (now - since >= 1000) { shown = count * 1000 / (now - since); count = 0; since = now; }
	if (osd_until && (int)(now - osd_until) >= 0) osd_until = 0;
	{
		const char *src = getenv("NZ_FPS");

		if (src && !strcmp(src, "emu")) {	/* PCSX4ALL's own numbers: emulated frames per second, its load */
			const char *m = pl_data.stats_msg;
			unsigned i = 0;

			for (; *m && i < sizeof t - 1; m++)	/* "320x240x15 CPU= 97% FPS= 60/60", without the padding */
				if (!(*m == ' ' && (m[1] == ' ' || (i && t[i - 1] == '=')))) t[i++] = *m;
			t[i] = 0;
		} else
			snprintf(t, sizeof t, "FPS %u", shown);	/* pictures put on the screen */
#if defined(NZ_AVP_SPLIT)
		if (avp_mark) {		/* "AVP" while the SCPU draws, "NO AVP" when it did not start or stopped */
			extern int nz_avp_alive(void);
			size_t l = strlen(t);
			snprintf(t + l, sizeof t - l, avp_mark > 0 && nz_avp_alive() ? " AVP" : " NO AVP");
		}
#endif
	}
	ovl_fps = show_fps ? t : NULL;
	ovl_vol = osd_until ? (cur_vol < 0 ? 0 : cur_vol) : -1;
}

void nz_gpurec_frame(void);	/* gpurec.c */

#ifdef NZ_BENCH
/* ---- NZ_BENCH (make BENCH=1): input record/replay, frame timing and picture CRCs ----
 *   NZ_BENCH_RECORD=FILE  writes the buttons of every input poll to FILE
 *   NZ_BENCH_REPLAY=FILE  plays them back instead of the buttons and exits at the end
 * At exit: BENCH_TOTAL (frames, time, average fps, frames over 16.7 ms). Every 300
 * flips: BENCH_CRC, a CRC32 of the picture shown, to prove two runs drew the same. */
static FILE *bench_fp;
static int bench_mode; /* 1=record, 2=replay */
static unsigned long long bench_polls, bench_flips, bench_over_16_7;
static long long bench_t0, bench_prev_flip, bench_flip_ns;

static void bench_print_total(void)
{
	long long t1 = mono_ns();
	double elapsed_ms = bench_t0 ? (t1 - bench_t0) / 1e6 : 0.0;
	double avg_fps = (elapsed_ms > 0.0 && bench_flips > 1) ? ((bench_flips - 1) * 1000.0 / elapsed_ms) : 0.0;
	double avg_frame_ms = (bench_flips > 1) ? (elapsed_ms / (double)(bench_flips - 1)) : 0.0;
	double avg_flip_ms = bench_flips ? (bench_flip_ns / 1e6 / (double)bench_flips) : 0.0;
	fprintf(stderr, "BENCH_TOTAL polls=%llu flips=%llu elapsed_ms=%.2f avg_fps=%.2f avg_frame_ms=%.2f avg_flip_ms=%.2f over_16_7ms=%llu\n",
		bench_polls, bench_flips, elapsed_ms, avg_fps, avg_frame_ms, avg_flip_ms, bench_over_16_7);
	fflush(stderr);
}

static void bench_init(void)
{
	static int inited_bench;
	const char *p;
	if (inited_bench) return;
	inited_bench = 1;
	if ((p = getenv("NZ_BENCH_RECORD")) && *p) {
		bench_fp = fopen(p, "wb");
		if (!bench_fp) { fprintf(stderr, "BENCH: cannot write NZ_BENCH_RECORD=%s\n", p); exit(1); }
		bench_mode = 1; atexit(bench_print_total);
	} else if ((p = getenv("NZ_BENCH_REPLAY")) && *p) {
		bench_fp = fopen(p, "rb");
		if (!bench_fp) { fprintf(stderr, "BENCH: cannot read NZ_BENCH_REPLAY=%s\n", p); exit(1); }
		bench_mode = 2; atexit(bench_print_total);
	}
}
#endif

int SDL_Flip(SDL_Surface *s)
{
	nz_vout_settle();			/* a picture still waiting (nothing drawn since) */
	finish_training_if_requested();
	long long t;

	if (menu_wanted) { menu_wanted = 0; run_menu(s); }
	{
		static unsigned frame;			/* PS1 games draw into two buffers by turns: */
		frame++;				/* change the half every second picture */
		nz_ilace_parity = ilace_mode == IL_ALTERNATE ? (frame >> 1) & 1 : 0;
	}
	nz_gpurec_frame();
	overlays_prepare();
#ifdef NZ_BENCH
	if (bench_mode && (bench_flips % 300) == 0) {	/* determinism check: CRC of the picture shown */
		unsigned long c = 0;
		unsigned y;
		if (direct.on && vram_ge)
			for (y = 0; y < direct.h; y++) c = crc32(c, (const Bytef *)(vram_ge + direct.offs + (size_t)y * VS), direct.w * 2);
		else if (s->pixels)
			c = crc32(c, (const Bytef *)s->pixels, (uInt)(s->pitch * s->h));
		fprintf(stderr, "BENCH_CRC flip=%llu poll=%llu crc=%08lx\n", bench_flips, bench_polls, c);
	}
#endif
	t = mono_ns();
	int r = flip_real(s);
	long long t_end = mono_ns();
	long long flip_dt = t_end - t;

	st_flip_ns += flip_dt;
	st_flips++;
#ifdef NZ_BENCH
	if (bench_mode) {
		if (bench_flips == 0) {
			bench_t0 = t_end;
		} else {
			long long frame_dt = t_end - bench_prev_flip;
			if (frame_dt > 16666667LL) bench_over_16_7++;
		}
		bench_prev_flip = t_end;
		bench_flip_ns += flip_dt;
		bench_flips++;
	}
#endif
	stats();
	return r;
}

/* Asynchronous still copy (NZ_ASYNC_FLIP=1): the GE copies the picture out of VRAM while the
 * emulator goes on with the next frame's game logic; the copy is waited for, and the stretch
 * onto the screen started, only when the emulator is about to change VRAM (nz_vout_settle,
 * called by gpulib before any drawing command, VRAM transfer or save state). */
static struct { int on; unsigned w, h, n, queued, slot; size_t at; HwGeOverlay ov[HW_GE_OVL_SLOTS]; } pend;
static long long st_settle_ns;
static unsigned long st_settles;

static int async_flip(void)
{
	static int on = -1;
	if (on < 0) on = getenv("NZ_ASYNC_FLIP") && atoi(getenv("NZ_ASYNC_FLIP")) > 0;
	return on || vs_on;			/* (vsync and queue: the copy must not be waited for) */
}

/* vsync: copied pictures, their stretch waiting for a window; q[0] the oldest. Without the
 * queue at most one; with it two (two places in hw_ge_src's room, hw_ge_src_at). */
typedef struct { unsigned w, h, n, queued; size_t at; long long done; HwGeOverlay ov[HW_GE_OVL_SLOTS]; } VsPic;
static VsPic vs_q[2];
extern int nz_vout_present;			/* gpulib: call nz_vout_poll */

static void vs_kick_head(long long ws)
{
	VsPic *h = &vs_q[0];

	hw_ge_src_at(h->at);
	hw_ge_src_bgr555(0);			/* the still copy is RGB565 */
	vs_note_kick();
	hw_ge_stretch_with(h->w, h->h, h->w, 0, 0, SCR_W, SCR_H, h->ov, h->n);
	hw_ge_src_bgr555(1);
	vs_last_ws = ws;
	if (--vs_qn) vs_q[0] = vs_q[1];
	nz_vout_present = vs_qn > 0;
}

/* the oldest picture may start now: inside a window, one picture a window, and with the queue
 * not in the window it was finished in (it waits for the next blank) */
static int vs_can_start(long long now, long long *ws)
{
	if (!vs_qn || !vs_in_window(now)) return 0;
	*ws = vs_window_start(now);
	if (vs_last_ws && *ws - vs_last_ws < vs_period_ns / 2) return 0;
	if (vs_q[0].queued && vs_q[0].done >= *ws) return 0;
	return 1;
}

/* a picture that can be started now */
static int vs_ready(void)
{
	long long ws;

	return vs_can_start(mono_ns(), &ws);
}

static void vs_try_present(void)
{
	long long ws;

	if (vs_can_start(mono_ns(), &ws)) vs_kick_head(ws);
}

void nz_vout_poll(void)			/* (games poll the status very often: look at the clock 1 in 16) */
{
	static unsigned n;

	if (!(++n & 15)) vs_try_present();
}

/* the newest waiting picture goes to the screen now, older ones are not shown (the menu, the end) */
static void vs_flush(void)
{
	if (vs_kernel) {			/* (a picture stretched now follows) */
		if (!hw_ge_present_cancel(0)) vs_dropped++;
		if (!hw_ge_present_cancel(1)) vs_dropped++;
		return;
	}
	while (vs_qn > 1) { vs_q[0] = vs_q[1]; vs_qn--; vs_dropped++; }
	if (vs_qn) vs_kick_head(mono_ns());
}

/* A new picture of bytes is about to be copied: where to (hw_ge_src_at). Without the queue, or
 * when two do not fit, the one place: a picture still waiting there is not shown. With it, the
 * place the newest waiting one is not in; a full queue loses its oldest. */
static int vs_placed_queued;			/* vs_place: the picture goes through the queue */
static unsigned vs_placed_slot;			/* and its slot (hw_ge_present_with) */

static size_t vs_place(size_t bytes)
{
	size_t room = 0, slot = (bytes + 63) & ~(size_t)63;

	hw_ge_src(&room);
	vs_placed_queued = 0;
	vs_placed_slot = 0;
	if (vs_kernel) {			/* the driver holds the waiting pictures */
		unsigned k = 0;

		if (bytes && 2 * slot <= room) {	/* two places: a copy never waits for a stretch */
			k = vs_k_next;
			vs_k_next ^= 1;
			vs_placed_queued = vs_queue;
		} else if (vs_queue && bytes)
			vs_q_single++;
		if (!hw_ge_present_cancel(k)) vs_dropped++;	/* its place is copied over now */
		vs_placed_slot = k;
		return k ? slot : 0;
	}
	if (!vs_queue || 2 * slot > room) {
		if (vs_queue && bytes) vs_q_single++;
		vs_dropped += vs_qn;
		vs_qn = 0;
		nz_vout_present = 0;
		return 0;
	}
	if (vs_qn == 2) { vs_q[0] = vs_q[1]; vs_qn = 1; vs_dropped++; }
	vs_placed_queued = 1;
	return vs_qn && vs_q[vs_qn - 1].at == 0 ? slot : 0;
}

void nz_vout_settle(void)
{
	if (!pend.on) return;
	pend.on = 0;
	nz_vout_pending = 0;
	long long t = mono_ns();
	hw_ge_wait();				/* the copy: VRAM may change from now on */
	st_settle_ns += mono_ns() - t;
	st_settles++;
	if (vs_on && vs_kernel) {
		int r;

		if (!pend.queued && !hw_ge_present_cancel(pend.slot ^ 1))
			vs_dropped++;		/* (vsync: the newest picture only) */
		hw_ge_src_at(pend.at);
		hw_ge_src_bgr555(0);		/* the still copy is RGB565 */
		r = hw_ge_present_with(pend.slot, pend.queued, pend.w, pend.h, pend.w, 0, 0, SCR_W, SCR_H,
				       pend.ov, pend.n);
		if (r) hw_ge_stretch_with(pend.w, pend.h, pend.w, 0, 0, SCR_W, SCR_H, pend.ov, pend.n);
		hw_ge_src_bgr555(1);
		return;
	}
	{
		VsPic *q = &vs_q[vs_qn < 2 ? vs_qn++ : 1];	/* (vs_place left room) */

		q->w = pend.w; q->h = pend.h; q->n = pend.n; q->at = pend.at; q->queued = pend.queued;
		q->done = mono_ns();
		memcpy(q->ov, pend.ov, sizeof q->ov);
	}
	if (!vs_on) { vs_kick_head(0); return; }
	nz_vout_present = 1;
	vs_try_present();
}

/* gpulib (NZ_AVP_DEFER): has the copy finished? Then nz_vout_settle will not wait. */
int nz_vout_done(void)
{
	return !pend.on || hw_ge_idle();
}

static int flip_real(SDL_Surface *s)
{
	static uint16_t row[SCR_W];
	static unsigned short xmap[SCR_W];
	static int mapw;
	unsigned w = (unsigned)s->w, h = (unsigned)s->h, dx, dy, prev = ~0u;

	if (getenv("NZ_SHIM_NOFB")) {			/* PC tests: every 100th picture goes to $NZ_SHIM_SHOT as a PPM */
		static unsigned n;
		const char *path = getenv("NZ_SHIM_SHOT");
		FILE *f;

		if (path && s->pixels && ++n % 100 == 1 && (f = fopen(path, "wb"))) {
			unsigned x, y;

			fprintf(f, "P6\n%d %d\n255\n", s->w, s->h);
			for (y = 0; y < h; y++)
				for (x = 0; x < w; x++) {
					uint16_t v = ((const uint16_t *)((const uint8_t *)s->pixels + (size_t)y * s->pitch))[x];
					fputc((v & 31) << 3, f); fputc(((v >> 5) & 31) << 3, f); fputc(((v >> 10) & 31) << 3, f);
				}
			fclose(f);
			fprintf(stderr, "shim: picture %u (%dx%d) written\n", n, s->w, s->h);
		}
		return 0;
	}
	if (!fb || !s->pixels) return -1;
	if (direct.on) {			/* straight out of VRAM (nz_vout_direct) */
		direct.on = 0;
		if (ge_enabled && hw_ge_ready()) {
			int dbl = ilace_mode == IL_DOUBLE && !menu_active;	/* the even rows only */
			HwGeOverlay ov[HW_GE_OVL_SLOTS];
			unsigned n = gameui_overlays_ge(ovl_fps, ovl_vol, ov);

			unsigned h = dbl ? direct.h / 2 : direct.h;

			hw_ge_buffer_sync(direct.offs * 2, ((direct.h - 1) * VS + direct.w) * 2);
			size_t at = 0;

			if (menu_active || !async_flip()) { vs_flush(); vs_place(0); }	/* (one place, empty) */
			else at = vs_place((size_t)direct.w * h * 2);
			hw_ge_src_at(at);
			if (async_flip() && !menu_active &&
			    !hw_ge_copy_from_buffer_async(direct.offs * 2, direct.w, h, dbl ? 2 * VS : VS)) {
				pend.w = direct.w; pend.h = h; pend.n = n; pend.at = at; pend.queued = vs_placed_queued;
				pend.slot = vs_placed_slot;	/* the stretch: nz_vout_settle */
				memcpy(pend.ov, ov, sizeof ov);
				pend.on = 1;
				nz_vout_pending = 1;
				return 0;
			}
			if (!hw_ge_copy_from_buffer(direct.offs * 2, direct.w, h, dbl ? 2 * VS : VS)) {
				hw_ge_src_bgr555(0);	/* the still copy is RGB565 */
				vs_note_kick();
				hw_ge_stretch_with(direct.w, h, direct.w, 0, 0, SCR_W, SCR_H, ov, n);
				hw_ge_src_bgr555(1);
				return 0;
			}
		}
		/* (could not: the picture is in VRAM only, so copy it the old way) */
		vout_copy_now(s);
	}
	size_t ge_room = 0;
	uint16_t *ge_dst = hw_ge_src(&ge_room);

	vs_flush();
	vs_place(0);
	hw_ge_src_at(0);			/* (the processor writes the one place) */

	if (ge_dst && ge_enabled && w <= SCR_W && w * h * 2 <= ge_room) {
		uint16_t *dst = ge_dst;

		ge_wait();				/* the engine may still read the last picture */
		int dbl = ilace_mode == IL_DOUBLE && !menu_active;

		/* the PS1's own pixels: the GE turns them into RGB565 (hw_ge_src_bgr555) */
		for (dy = 0; dy < h; dy++) {
			/* double: an odd line repeats the even one above */
			unsigned sy = dbl ? dy & ~1u : dy;

			memcpy(dst + (size_t)dy * w, (const uint8_t *)s->pixels + (size_t)sy * s->pitch, w * 2);
		}
		{
			HwGeOverlay ov[HW_GE_OVL_SLOTS];
			unsigned n = gameui_overlays_ge(ovl_fps, ovl_vol, ov);

			hw_ge_stretch_with(w, h, w, 0, 0, SCR_W, SCR_H, ov, n);
		}
		return 0;
	}
	ge_wait();
	gameui_rows_begin(ovl_fps, ovl_vol);	/* rows under the counter / pop-up go to the screen finished */
	if ((int)w != mapw) {
		for (dx = 0; dx < SCR_W; dx++) xmap[dx] = (unsigned short)(dx * w / SCR_W);
		mapw = (int)w;
	}
	for (dy = 0; dy < SCR_H; dy++) {
		unsigned sy = dy * h / SCR_H;

		if (ilace_mode == IL_DOUBLE && !menu_active && h <= 256) sy &= ~1u;

		if (sy != prev) {
			const uint16_t *src = (const uint16_t *)((const uint8_t *)s->pixels + (size_t)sy * s->pitch);

			for (dx = 0; dx < SCR_W; dx++) row[dx] = px(src[xmap[dx]]);
			prev = sy;
		}
		gameui_row(fb, row, (int)dy);
	}
	return 0;
}

/* ---------- init ---------- */
int SDL_Init(Uint32 flags) { inited |= flags; return 0; }
int SDL_InitSubSystem(Uint32 flags) { inited |= flags; return 0; }
void SDL_QuitSubSystem(Uint32 flags) { inited &= ~flags; }
Uint32 SDL_WasInit(Uint32 flags) { return inited & flags; }
void SDL_WM_SetCaption(const char *t, const char *i) { (void)t; (void)i; }

void SDL_Quit(void)
{
	static int done;
	if (done) return;
	done = 1;
	nz_vout_settle();
	vs_flush();
	if (st_settles) fprintf(stderr, "nz_flip: async copy waited %llu us in %lu settles\n",
		(unsigned long long)(st_settle_ns / 1000), st_settles);
	if (vs_on) fprintf(stderr, "nz_vsync: stretch started %lu in time, %lu early, %lu late (%lld..%lld us from the blank), "
		"%lu limiter sleeps moved, %lu frames too late to wait; %lu pictures not shown (a newer one came), "
		"%lu started from the limiter's sleep, %lu without the queue (no room)\n", vs_kick_ok, vs_kick_early,
		vs_kick_late, vs_kick_min, vs_kick_max, vs_moved, vs_free, vs_dropped, vs_waited_sleep, vs_q_single);
	if (vs_on && vs_kernel) {
		unsigned sh, dr, ca, bw;
		int mn, mx;

		if (!hw_ge_present_stats(&sh, &dr, &ca, &bw, &mn, &mx))
			fprintf(stderr, "nz_vsync: GE driver: %u pictures started (%d..%d us from the blank), %u dropped, "
				"%u cancelled, %u windows the engine was busy\n", sh, mn, mx, dr, ca, bw);
	}
	if (vs_on && !vs_kernel) {
		int i;

		fputs("nz_vsync: stretch start, ms from the blank:", stderr);
		for (i = 0; i < 19; i++)
			if (vs_hist[i]) fprintf(stderr, " %s%d:%lu", i == 0 ? "<" : i == 18 ? ">" : "", i - 9, vs_hist[i]);
		fputc('\n', stderr);
	}
	SDL_CloseAudio();
	close_screen();
}

/* ---------- buttons ---------- */
static const struct { int key; SDLKey sym; } keymap[] = {
	{ KEY_UP, SDLK_UP }, { KEY_DOWN, SDLK_DOWN }, { KEY_LEFT, SDLK_LEFT }, { KEY_RIGHT, SDLK_RIGHT },
	{ KEY_LEFTCTRL, SDLK_LCTRL }, { KEY_LEFTALT, SDLK_LALT }, { KEY_SPACE, SDLK_SPACE },
	{ KEY_LEFTSHIFT, SDLK_LSHIFT }, { KEY_TAB, SDLK_TAB }, { KEY_BACKSPACE, SDLK_BACKSPACE },
	{ KEY_ESC, SDLK_ESCAPE }, { KEY_ENTER, SDLK_RETURN }, { KEY_PAGEUP, SDLK_PAGEUP },
	{ KEY_PAGEDOWN, SDLK_PAGEDOWN },
};
static int devfd[4], ndev;
static Uint8 keystate[SDLK_LAST + 1];
#define MENU_HOLD_MS 2000
static SelectHold sel_hold;
static unsigned sel_tap_until;
static int sel_swallow;

static void open_buttons(void)
{
	static const char *const names[] = { "r36s-keys", "serializer-keys", "r36s-power-button" };
	char path[64], name[64];
	unsigned n, i;

	for (n = 0; n < 32 && ndev < 4; n++) {
		int fd;

		snprintf(path, sizeof path, "/dev/input/event%u", n);
		fd = open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
		if (fd < 0) continue;
		memset(name, 0, sizeof name);
		ioctl(fd, EVIOCGNAME(sizeof name - 1), name);
		for (i = 0; i < sizeof names / sizeof *names; i++)
			if (!strcmp(name, names[i])) { devfd[ndev++] = fd; fd = -1; break; }
		if (fd >= 0) close(fd);
	}
}


static void volume_known(int v)
{
	cur_vol = v;
	nz_spu_mute = v == 0;			/* nothing to hear: save the processor the sound work */
}

static void volume_step(int d)
{
	int v = cur_vol >= 0 ? cur_vol : hw_get_volume();

	if (v < 0) return;
	v += d;
	v = v < 0 ? 0 : v > 100 ? 100 : v;
	hw_set_volume(v);
	volume_known(v);
	osd_until = SDL_GetTicks() + 1500;
}

extern void sioSyncMcds(void) __attribute__((weak));

/* reads the button devices: key changes go to keystate and (when asked) to *e */
static int read_buttons(SDL_Event *e)
{
	struct input_event ev;
	int i;
	unsigned k;

	if (!ndev) open_buttons();
	if (getenv("NZ_SHIM_AUTO")) {			/* PC/console tests: after 10 s press START and Cross by turns */
		static unsigned start_ms;
		unsigned t = SDL_GetTicks();

		if (!start_ms) start_ms = t;
		if (t - start_ms > 10000) {
			unsigned phase = (t - start_ms) / 400 % 6;

			keystate[SDLK_RETURN] = phase == 0;
			keystate[SDLK_LALT] = phase == 3;
		}
	}
	{	/* SELECT is held back: kept 2 s alone it opens the menu, a short press reaches the game late */
		unsigned t = SDL_GetTicks();

		if (sel_tap_until && (int)(t - sel_tap_until) >= 0) { keystate[SDLK_ESCAPE] = 0; sel_tap_until = 0; }
	}
	for (i = 0; i < ndev; i++)
		while (read(devfd[i], &ev, sizeof ev) == (ssize_t)sizeof ev) {
			if (ev.type != EV_KEY || ev.value == 2) continue;
			if (ev.value == 1 && ev.code == KEY_VOLUMEUP) volume_step(10);
			if (ev.value == 1 && ev.code == KEY_VOLUMEDOWN) volume_step(-10);
			if (ev.code == KEY_ESC) {
				if (ev.value == 1) { select_hold_start(&sel_hold, SDL_GetTicks()); sel_swallow = 0; continue; }
				if (sel_swallow) { sel_swallow = 0; continue; }
				if (sel_hold.active) {			/* a short press: give the game a press now and a release soon */
					select_hold_cancel(&sel_hold);
					keystate[SDLK_ESCAPE] = 1;
					sel_tap_until = SDL_GetTicks() + 100;
					continue;
				}
			} else if (ev.value == 1 && sel_hold.active) {	/* SELECT + another button: a combination for the game */
				select_hold_cancel(&sel_hold);
				keystate[SDLK_ESCAPE] = 1;
			}
			for (k = 0; k < sizeof keymap / sizeof *keymap; k++)
				if (keymap[k].key == ev.code) keystate[keymap[k].sym] = (Uint8)ev.value;
			if (keystate[SDLK_ESCAPE] && keystate[SDLK_RETURN]) {	/* SELECT + START */
				if (sioSyncMcds) sioSyncMcds();
				exit(0);					/* (PCSX4ALL's atexit handler cleans up) */
			}
		}
	if (select_hold_due(&sel_hold, SDL_GetTicks(), MENU_HOLD_MS)) {
		select_hold_cancel(&sel_hold); sel_swallow = 1; menu_wanted = 1;
	}
	(void)e;
	return 0;
}

Uint8 *SDL_GetKeyState(int *numkeys)
{
	finish_training_if_requested();
#ifdef NZ_BENCH
	bench_init();
	if (bench_mode == 2 && bench_fp) {
		uint16_t mask = 0;
		unsigned k;
		read_buttons(NULL);
		if (fread(&mask, sizeof mask, 1, bench_fp) != 1) {
			fclose(bench_fp);
			bench_fp = NULL;
			SDL_Quit();
			exit(0);
		}
		for (k = 0; k < sizeof keymap / sizeof *keymap; k++)
			keystate[keymap[k].sym] = (Uint8)((mask >> k) & 1u);
		bench_polls++;
	} else {
		read_buttons(NULL);
		if (bench_mode == 1 && bench_fp) {
			uint16_t mask = 0;
			unsigned k;
			for (k = 0; k < sizeof keymap / sizeof *keymap; k++)
				if (keystate[keymap[k].sym]) mask |= (uint16_t)(1u << k);
			fwrite(&mask, sizeof mask, 1, bench_fp);
			bench_polls++;
			if ((bench_polls % 30) == 0) fflush(bench_fp);
		}
	}
#else
	read_buttons(NULL);
#endif
	if (numkeys) *numkeys = SDLK_LAST + 1;
	return keystate;
}

int SDL_PollEvent(SDL_Event *e)
{
	(void)e;
	read_buttons(NULL);
	return 0;						/* the emulator reads the key state itself */
}

SDL_Joystick *SDL_JoystickOpen(int index) { (void)index; return NULL; }
int SDL_JoystickEventState(int state) { return state; }

/* ---------- settings menu (hold SELECT 2 s) ----------
 * Drawn by gameui.c over the darkened picture, straight into the screen. The
 * emulator stands still while it is open. */
/* ---------- save states ----------
 * $HOME/.pcsx4all/sstates/NAME.st1 .. .st4, written by PCSX4ALL's own SaveState (the whole machine:
 * memory, CPU, GPU, SPU, cards...). Written through a temporary file. PCSX4ALL's own menu does the
 * same from inside the emulation, so doing it from the menu here (the frame flip) is the same place. */
extern int SaveState(const char *file);			/* PCSX4ALL (misc.c): 0 = done */
extern int LoadState(const char *file);
#define STATE_SLOTS 4
static int state_slot = 1;
static char state_msg[48];				/* shown in the menu's bottom line until a key is pressed */

static void state_path(int slot, char *out, size_t n)
{
	char name[256];
	const char *home = getenv("HOME");

	game_name(name, sizeof name);
	snprintf(out, n, "%s/.pcsx4all/sstates/%s.st%d", home ? home : ".", name, slot);
}

static int state_exists(int slot)
{
	char path[600];
	struct stat st;

	state_path(slot, path, sizeof path);
	return stat(path, &st) == 0 && st.st_size > 0;
}

static void nz_state_save(void)
{
	char path[600], tmp[610], dir[600], *p;
	int ok;

	state_path(state_slot, path, sizeof path);
	snprintf(dir, sizeof dir, "%s", path);
	if ((p = strrchr(dir, '/'))) { *p = 0; mkdir(dir, 0755); }	/* ($HOME/.pcsx4all is there already) */
	snprintf(tmp, sizeof tmp, "%s.tmp", path);
	ok = SaveState(tmp) == 0 && rename(tmp, path) == 0;
	if (!ok) unlink(tmp);
	fprintf(stderr, "STATE save slot %d: %s\n", state_slot, ok ? "ok" : "failed");
	if (ok) snprintf(state_msg, sizeof state_msg, "Saved to slot %d", state_slot);
	else snprintf(state_msg, sizeof state_msg, "Could not write the state");
}

/* The state is not loaded from the menu itself: PCSX4ALL's LoadState has to be called from EmuUpdate (psxcommon.c,
 * once a frame, before the root counters are updated): psxRcntUpdate sees rcntFreezeLoaded and returns without
 * touching the counters it just had reloaded. The menu only asks; EmuUpdate calls nz_state_pending(). */
static char pending_load[600];

static int nz_state_load(void)
{
	if (!state_exists(state_slot)) { snprintf(state_msg, sizeof state_msg, "Slot %d is empty", state_slot); return 0; }
	state_path(state_slot, pending_load, sizeof pending_load);
	return 1;
}

int nz_state_pending(void)
{
	char path[600];

	if (!pending_load[0]) return 0;
	snprintf(path, sizeof path, "%s", pending_load);
	pending_load[0] = 0;
	fprintf(stderr, "STATE load: %s\n", LoadState(path) == 0 ? "ok" : "failed");
	return 1;
}

enum { M_FPS, M_SKIP, M_PACE, M_ILACE, M_GE, M_VOL, M_SLOT, M_SAVE, M_LOAD, M_RESUME, M_QUIT, M_COUNT };
static uint16_t *menu_back, *menu_buf;		/* the darkened picture behind the menu; the menu drawn over it */

static void menu_draw(int sel)
{
	static const char *const skip_names[] = { "auto", "off", "1", "2", "3" };
	char vol[8], slot[16];
	GameMenuItem it[M_COUNT];

	snprintf(vol, sizeof vol, "%d%%", cur_vol < 0 ? 0 : cur_vol);
	it[M_FPS] = (GameMenuItem){ "Show FPS", show_fps ? "on" : "off" };
	it[M_SKIP] = (GameMenuItem){ "Frame skip", skip_names[Config.FrameSkip + 1] };
	it[M_PACE] = (GameMenuItem){ "Frame pacing", (const char *[]){ "off", "timer", "vsync", "queue" }[pacing] };
	it[M_ILACE] = (GameMenuItem){ "Line skip", ilace_names[ilace_mode] };
	it[M_GE] = (GameMenuItem){ "GE scaling", !hw_ge_ready() ? "n/a" : ge_enabled ? "on" : "off" };
	it[M_VOL] = (GameMenuItem){ "Volume", vol };
	snprintf(slot, sizeof slot, "%d: %s", state_slot, state_exists(state_slot) ? "used" : "empty");
	it[M_SLOT] = (GameMenuItem){ "State slot", slot };
	it[M_SAVE] = (GameMenuItem){ "Save state", NULL };
	it[M_LOAD] = (GameMenuItem){ "Load state", NULL };
	it[M_RESUME] = (GameMenuItem){ "Back to game", NULL };
	it[M_QUIT] = (GameMenuItem){ "Save and quit", NULL };
	{
		int bx, by, bw, bh;

		gameui_menu_box(M_COUNT, &bx, &by, &bw, &bh);
		gameui_copy_rect(menu_buf, menu_back, bx, by, bw, bh);	/* (in ordinary memory) */
		gameui_menu(menu_buf, "PlayStation settings", it, M_COUNT, sel, state_msg[0] ? state_msg : "LEFT / RIGHT change     SELECT back");
		gameui_copy_rect(fb, menu_buf, bx, by, bw, bh);		/* only the menu's rectangle goes to the screen */
	}
}

static void run_menu(SDL_Surface *s)
{
	int sel = M_RESUME, open = 1, redraw = 0, k, ge_changed = 0, fps_changed = 0;
	struct input_event ev;

	size_t bytes = (size_t)SCR_W * SCR_H * 2;

	(void)s;
	if (!fb) return;
	vs_flush();
	hw_ge_wait();
	menu_back = malloc(bytes);
	menu_buf = malloc(bytes);
	if (!menu_back || !menu_buf) { free(menu_back); free(menu_buf); menu_back = menu_buf = NULL; return; }
	memcpy(menu_back, fb, bytes);		/* the picture, darkened in ordinary memory */
	gameui_dim(menu_back);
	memcpy(menu_buf, menu_back, bytes);
	memcpy(fb, menu_back, bytes);		/* (one pass over the screen) */
	menu_active = 1;
	audio_paused = 1;
	pl_pause();
	memset(keystate, 0, sizeof keystate);
	menu_draw(sel);
	while (open) {
		for (k = 0; k < ndev; k++)
			while (read(devfd[k], &ev, sizeof ev) == (ssize_t)sizeof ev) {
				int step = 0;

				if (ev.type != EV_KEY || ev.value == 0) continue;
				if (ev.value == 2 && ev.code != KEY_UP && ev.code != KEY_DOWN &&
				    ev.code != KEY_LEFT && ev.code != KEY_RIGHT) continue;	/* (a held key repeats: only the arrows) */
				redraw = 1;
				state_msg[0] = 0;
				switch (ev.code) {
				case KEY_UP: sel = (sel + M_COUNT - 1) % M_COUNT; break;
				case KEY_DOWN: sel = (sel + 1) % M_COUNT; break;
				case KEY_LEFT: step = -1; break;
				case KEY_RIGHT: step = 1; break;
				case KEY_LEFTALT: case KEY_LEFTCTRL: case KEY_ENTER:	/* Cross, Circle, START */
					if (ev.value != 1) break;
					if (sel == M_RESUME) open = 0;
					else if (sel == M_QUIT) {
						config_save(); nz_cfg_save(ge_changed, fps_changed);
						if (sioSyncMcds) sioSyncMcds();
						exit(0);
					}
					else if (sel == M_SAVE) nz_state_save();
					else if (sel == M_LOAD) { if (nz_state_load()) open = 0; }
					else step = 1;
					break;
				case KEY_ESC: if (ev.value == 1) open = 0; break;	/* SELECT again: back to the game */
				case KEY_VOLUMEUP: if (ev.value == 1) volume_step(10); break;
				case KEY_VOLUMEDOWN: if (ev.value == 1) volume_step(-10); break;
				}
				if (!step) continue;
				switch (sel) {
				case M_FPS: show_fps = !show_fps; fps_changed = 1; break;
				case M_SKIP:				/* AUTO(-1) .. 3 */
					Config.FrameSkip += step;
					if (Config.FrameSkip > FRAMESKIP_MAX) Config.FrameSkip = FRAMESKIP_MIN;
					if (Config.FrameSkip < FRAMESKIP_MIN) Config.FrameSkip = FRAMESKIP_MAX;
					break;
				case M_PACE:				/* (vsync, queue: only with the blank known) */
					do pacing = (pacing + PACE_COUNT + step) % PACE_COUNT;
					while (pacing >= PACE_VSYNC && !vs_avail);
					cfg_pacing = pacing;
					pacing_apply();
					break;
				case M_ILACE: ilace_mode = (ilace_mode + IL_COUNT + step) % IL_COUNT; ilace_apply(); break;
				case M_GE: if (hw_ge_ready()) { ge_wait(); ge_enabled = !ge_enabled; ge_changed = 1; } break;
				case M_VOL: volume_step(10 * step); break;
				case M_SLOT: state_slot = (state_slot - 1 + STATE_SLOTS + step) % STATE_SLOTS + 1; break;
				}
			}
		if (redraw) { menu_draw(sel); redraw = 0; }
		SDL_Delay(16);
	}
	free(menu_back);
	free(menu_buf);
	menu_back = menu_buf = NULL;
	osd_until = 0;				/* (the menu showed the volume itself) */
	config_save();
	nz_cfg_save(ge_changed, fps_changed);
	memset(keystate, 0, sizeof keystate);
	select_hold_cancel(&sel_hold);
	sel_tap_until = 0;
	sel_swallow = 0;
	pl_resume();
	audio_paused = 0;
	menu_active = 0;
}

/* ---------- sound ---------- */
static SDL_AudioSpec spec;
static pthread_t audio_thread;
static volatile int audio_on, audio_run;
static int audio_started;

static void *audio_main(void *arg)
{
	size_t bytes = (size_t)spec.samples * 4;
	Uint8 *buf = malloc(bytes);

	(void)arg;
	long long block_ns = 1000000000LL * spec.samples / (spec.freq ? spec.freq : 44100), next = 0;

	while (audio_run && buf) {
		if (!audio_on) { SDL_Delay(5); continue; }
		{							/* the card may take sound without waiting (it is idle, or closed
									 * while the game is quiet): keep to the sound's own speed instead of spinning */
			long long now = mono_ns();

			if (!next || now - next > 4 * block_ns) next = now;
			else if (next > now) {
				struct timespec ts = { (time_t)((next - now) / 1000000000LL), (long)((next - now) % 1000000000LL) };
				nanosleep(&ts, NULL);
			}
			next += block_ns;
		}
		if (audio_paused) memset(buf, 0, bytes);	/* the menu is open: the emulator stands still */
		else { spec.callback(spec.userdata, buf, (int)bytes); st_cb++; }
		{
			const int16_t *f = (const int16_t *)(const void *)buf;
			size_t done = 0;

			while (audio_run && done < spec.samples)	/* (blocks while the card is full) */
				done += hw_pcm_write(f + done * 2, spec.samples - done);
		}
	}
	free(buf);
	return NULL;
}

int SDL_OpenAudio(SDL_AudioSpec *wanted, SDL_AudioSpec *obtained)
{
	if (audio_started) return -1;
	spec = *wanted;
	if (spec.samples < 128) spec.samples = 1024;
	hw_pcm_set_rate((unsigned)spec.freq);
	volume_known(hw_get_volume());
	if (getenv("NZ_SHIM_STATS")) fprintf(stderr, "volume=%d\n", hw_get_volume());
	audio_run = 1;
	if (pthread_create(&audio_thread, NULL, audio_main, NULL)) return -1;
	audio_started = 1;
	if (obtained) *obtained = spec;
	return 0;
}

void SDL_PauseAudio(int pause_on) { audio_on = !pause_on; }

void SDL_CloseAudio(void)
{
	if (!audio_started) return;
	audio_run = 0;
	pthread_join(audio_thread, NULL);
	audio_started = 0;
}

/* ---------- semaphores ---------- */
struct SDL_sem { sem_t s; };

SDL_sem *SDL_CreateSemaphore(Uint32 initial)
{
	SDL_sem *s = malloc(sizeof *s);
	if (s && sem_init(&s->s, 0, initial)) { free(s); return NULL; }
	return s;
}

void SDL_DestroySemaphore(SDL_sem *s) { if (s) { sem_destroy(&s->s); free(s); } }
int SDL_SemWait(SDL_sem *s) { while (sem_wait(&s->s) && errno == EINTR) ; return 0; }
int SDL_SemPost(SDL_sem *s) { return sem_post(&s->s); }
