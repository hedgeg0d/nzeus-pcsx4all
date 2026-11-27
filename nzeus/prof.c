/* prof.so - a sampling profiler for the console, which has no perf tool.
 *
 *   NZ_PROF=FILE LD_PRELOAD=prof.so PROGRAM...
 *
 * Every 1 ms of the process's CPU time (in practice every kernel tick) it notes
 * the program counter of the main thread. After NZ_PROF_SECONDS (default 60)
 * of samples, or when the program exits, it writes FILE.PID (each program the
 * command starts, such as timeout and its child, has its own): the samples as
 * "pc ra" hex lines, then the process's /proc/self/maps. nzeus/prof.py turns
 * that into a list of functions on the PC.
 *
 *   NZ_PROF_SKIP   seconds of samples to drop first (the game's loading), default 0 */
#define _GNU_SOURCE
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/time.h>
#include <ucontext.h>
#include <unistd.h>

#define MAX_SAMPLES (1 << 18)

static unsigned long pcs[MAX_SAMPLES][2];
static volatile unsigned n, skip, seen;
static unsigned limit;
static char path[256];
static volatile int written;

static void put(int fd, const char *s, size_t len)
{
	while (len) {
		ssize_t w = write(fd, s, len);

		if (w <= 0)
			return;
		s += w;
		len -= w;
	}
}

static void hex(char *p, unsigned long v)
{
	int i;

	for (i = 7; i >= 0; i--, v >>= 4)
		p[i] = "0123456789abcdef"[v & 15];
}

/* async-signal-safe: open, read, write, close only */
static void dump(void)
{
	char line[18], buf[4096];
	unsigned i;
	ssize_t r;
	int fd, m;

	if (written || !path[0])
		return;
	written = 1;
	fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
	if (fd < 0)
		return;
	for (i = 0; i < n; i++) {
		hex(line, pcs[i][0]);
		line[8] = ' ';
		hex(line + 9, pcs[i][1]);
		line[17] = '\n';
		put(fd, line, sizeof line);
	}
	put(fd, "MAPS\n", 5);
	m = open("/proc/self/maps", O_RDONLY);
	if (m >= 0) {
		while ((r = read(m, buf, sizeof buf)) > 0)
			put(fd, buf, r);
		close(m);
	}
	close(fd);
}

static void sample(int sig, siginfo_t *si, void *ucv)
{
	ucontext_t *uc = ucv;

	(void)sig;
	(void)si;
	if (written)
		return;
	if (seen++ < skip)
		return;
	if (n < MAX_SAMPLES) {
		pcs[n][0] = (unsigned long)uc->uc_mcontext.pc;
		pcs[n][1] = (unsigned long)uc->uc_mcontext.gregs[31];
		n++;
	}
	if (n >= limit || n >= MAX_SAMPLES)
		dump();
}

__attribute__((constructor)) static void start(void)
{
	struct sigaction sa;
	struct itimerval it = { { 0, 1000 }, { 0, 1000 } };
	const char *s;

	s = getenv("NZ_PROF");
	if (!s)
		return;
	snprintf(path, sizeof path, "%s.%d", s, (int)getpid());
	/* the samples come at the kernel tick at best; count seconds as 250 Hz */
	s = getenv("NZ_PROF_SECONDS");
	limit = (s ? atoi(s) : 60) * 250;
	s = getenv("NZ_PROF_SKIP");
	skip = (s ? atoi(s) : 0) * 250;
	memset(&sa, 0, sizeof sa);
	sa.sa_sigaction = sample;
	sa.sa_flags = SA_SIGINFO | SA_RESTART;
	sigaction(SIGPROF, &sa, NULL);
	setitimer(ITIMER_PROF, &it, NULL);
}

__attribute__((destructor)) static void stop(void)
{
	dump();
}
