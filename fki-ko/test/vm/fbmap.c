// SPDX-License-Identifier: GPL-2.0-only
/*
 * fbmap: a viewer's view of zero-copy slot 0 while vmcheck.ko (t=fbzap) registers, replaces and unregisters it.
 * Maps /dev/xnu-fb and a second node of the same device (mknod'ed here, its own inode) and reads them; a read that
 * faults with SIGBUS is reported, not fatal. Prints ok/FAIL lines; exit 0 when all ok.
 *   fbmap [reg|regf]   the sequence below (regf: vmcheck.ko registers from foreign context)
 *   fbmap race N       N replacements/unregisters of slot 0 while two threads map and read it: the memory a slot
 *                      gave up is overwritten with 0xee words right after each call, and no reader may ever see them
 */
#define _GNU_SOURCE
#include <errno.h>
#include <stdarg.h>
#include <fcntl.h>
#include <setjmp.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <pthread.h>
#include <unistd.h>
#include "fki.h"

#define FB_LEN (3UL << 20)
#define SLOT 0
static long pg;
static int bad;
static sigjmp_buf jb;
static volatile int in_read;

static void onbus(int s) { (void)s; if (in_read) siglongjmp(jb, 1); _exit(3); }

#define CHECK(cond, ...) do { int ok_ = !!(cond); printf("  %s: ", ok_ ? "ok" : "FAIL"); printf(__VA_ARGS__); printf("\n"); bad |= !ok_; } while (0)

static int cmd(const char *fmt, ...)
{
	char b[64];
	va_list ap;
	int fd, r;

	va_start(ap, fmt); vsnprintf(b, sizeof b, fmt, ap); va_end(ap);
	fd = open("/proc/vmcheck_fb", O_WRONLY);
	if (fd < 0) { perror("/proc/vmcheck_fb"); exit(2); }
	r = write(fd, b, strlen(b)) < 0 ? -errno : 0;
	close(fd);
	return r;
}

/*
 * What a mapping of len bytes at slot offset soff shows: "pattern P" when every word of page k is P << 24 | (soff/pg+k),
 * "zeros", "SIGBUS", or "mixed"; *p gets P.
 */
static const char *look(const volatile uint32_t *m, unsigned long soff, unsigned long len, unsigned *p)
{
	unsigned long words = len / 4, perpg = pg / 4, zeros = 0, match = 0, i;
	unsigned pat = m ? 0 : 0;

	in_read = 1;
	if (sigsetjmp(jb, 1)) { in_read = 0; return "SIGBUS"; }
	pat = m[0] >> 24;
	for (i = 0; i < words; i++) {
		uint32_t w = m[i];
		if (!w) zeros++;
		else if (w == ((pat << 24) | (uint32_t)(soff / pg + i / perpg))) match++;
	}
	in_read = 0;
	*p = pat;
	if (zeros == words) return "zeros";
	if (match == words) return "pattern";
	return "mixed";
}

static void *map(int fd, unsigned long soff, unsigned long len)
{
	void *m = mmap(NULL, len, PROT_READ, MAP_SHARED, fd, (off_t)(SLOT + 1) * FKI_FB_SLOT_STRIDE + soff);
	return m == MAP_FAILED ? NULL : m;
}

static void expect(const char *what, void *m, unsigned long soff, unsigned long len, const char *want, unsigned wp)
{
	unsigned p = 0;
	const char *r = m ? look(m, soff, len, &p) : "not mapped";
	int ok = !strcmp(r, want) && (strcmp(want, "pattern") || p == wp);

	CHECK(ok, "%s: %s%s%.0x (expected %s%s%.0x)", what, r, strcmp(r, "pattern") ? "" : " ", strcmp(r, "pattern") ? 0 : p,
	      want, strcmp(want, "pattern") ? "" : " ", strcmp(want, "pattern") ? 0 : wp);
}


static volatile int race_stop;
static int race_fd[2];
static unsigned long race_stale[2], race_reads[2], race_maps[2];

static void *race_reader(void *p)
{
	long k = (long)p;
	volatile uint32_t *m;

	while (!race_stop) {
		m = mmap(NULL, FB_LEN, PROT_READ, MAP_SHARED, race_fd[k], (off_t)(SLOT + 1) * FKI_FB_SLOT_STRIDE);
		if (m == MAP_FAILED) { usleep(50); continue; }
		race_maps[k]++;
		for (int pass = 0; pass < 20 && !race_stop; pass++)
			for (unsigned long i = 0; i < FB_LEN / 4; i += pg / 4) {
				uint32_t w = m[i];	/* (no SIGBUS handler here: a SIGBUS kills the test, and is a failure) */
				race_reads[k]++;
				if ((w >> 24) == 0xee) race_stale[k]++;
			}
		munmap((void *)m, FB_LEN);
	}
	return NULL;
}

static int race(int n)
{
	pthread_t th[2];
	int r, errs = 0;

	race_fd[0] = open("/dev/xnu-fb", O_RDONLY);
	race_fd[1] = open("/tmp/xnu-fb2", O_RDONLY);
	if (race_fd[0] < 0 || race_fd[1] < 0) { perror("open"); return 2; }
	signal(SIGBUS, SIG_DFL);
	cmd("fill 0 10"); cmd("reg %d 0", SLOT);
	for (long k = 0; k < 2; k++) pthread_create(&th[k], NULL, race_reader, (void *)k);
	for (int i = 1; i <= n; i++) {
		int b = i & 1;
		if (i % 8 == 0) {
			errs += cmd("unreg %d", SLOT) != 0;
			cmd("fill 0 ee"); cmd("fill 1 ee");
			usleep(200);
		}
		cmd("fill %d %x", b, 0x10 + (i % 64));
		r = cmd("reg %d %d", SLOT, b);	/* replaces the other buffer */
		errs += r != 0;
		cmd("fill %d ee", !b);
	}
	race_stop = 1;
	for (int k = 0; k < 2; k++) pthread_join(th[k], NULL);
	cmd("unreg %d", SLOT);
	CHECK(!errs, "%d registrations/unregistrations: %d refused", n + n / 8, errs);
	CHECK(race_maps[0] && race_maps[1], "the readers mapped the slot %lu and %lu times, read %lu and %lu words",
	      race_maps[0], race_maps[1], race_reads[0], race_reads[1]);
	CHECK(!race_stale[0] && !race_stale[1], "words of memory the slot had given up, seen by the readers: %lu and %lu",
	      race_stale[0], race_stale[1]);
	return bad;
}

int main(int argc, char **argv)
{
	const char *reg = argc > 1 ? argv[1] : "reg";	/* or regf: register from foreign context */
	struct stat st;
	int fd1, fd2, r;
	void *a1, *a2, *part, *b1, *c1;
	unsigned long soff;

	pg = sysconf(_SC_PAGESIZE);
	soff = 3 * pg;	/* an offset into the slot that is not page-window aligned */
	signal(SIGBUS, onbus);
	if (stat("/dev/xnu-fb", &st)) { perror("/dev/xnu-fb"); return 2; }
	unlink("/tmp/xnu-fb2");
	if (mknod("/tmp/xnu-fb2", S_IFCHR | 0600, st.st_rdev)) { perror("mknod"); return 2; }
	if (!strcmp(reg, "race"))
		return race(argc > 2 ? atoi(argv[2]) : 2000);
	fd1 = open("/dev/xnu-fb", O_RDONLY);
	fd2 = open("/tmp/xnu-fb2", O_RDONLY);
	if (fd1 < 0 || fd2 < 0) { perror("open"); return 2; }

	printf("  (registering with '%s'; slot 0 at mmap offset %#lx)\n", reg, (SLOT + 1) * FKI_FB_SLOT_STRIDE);
	cmd("fill 0 a5"); cmd("fill 1 5a"); cmd("fill 2 77");
	r = cmd("%s %d 0", reg, SLOT);
	CHECK(!r, "register slot 0 on buffer 0 (pattern a5): %d", r);
	a1 = map(fd1, 0, FB_LEN);
	a2 = map(fd2, 0, FB_LEN);
	part = map(fd1, soff, pg * 700);	/* 700 pages: more than one 2 MiB fault-around window */
	CHECK(a1 && a2 && part, "mmap of slot 0 through /dev/xnu-fb (whole, and at %#lx) and through a second node", soff);
	expect("read through /dev/xnu-fb", a1, 0, FB_LEN, "pattern", 0xa5);
	expect("read through the second node", a2, 0, FB_LEN, "pattern", 0xa5);
	expect("read at a slot offset not on a window boundary", part, soff, pg * 700, "pattern", 0xa5);
	void *w = mmap(NULL, FB_LEN, PROT_READ | PROT_WRITE, MAP_SHARED, fd1, (off_t)(SLOT + 1) * FKI_FB_SLOT_STRIDE);
	CHECK(w == MAP_FAILED, "a writable mapping of the slot: refused (%s)", w == MAP_FAILED ? strerror(errno) : "MAPPED");
	if (w != MAP_FAILED) munmap(w, FB_LEN);

	r = cmd("unreg %d", SLOT);
	CHECK(!r, "unregister slot 0: %d", r);
	cmd("fill 0 3c");	/* the foreign kernel reuses the memory */
	expect("after unregister + reuse of the memory, /dev/xnu-fb's mapping", a1, 0, FB_LEN, "zeros", 0);
	expect("after unregister + reuse, the second node's mapping", a2, 0, FB_LEN, "zeros", 0);
	expect("after unregister + reuse, the offset mapping", part, soff, pg * 700, "zeros", 0);
	b1 = map(fd1, 0, FB_LEN);
	CHECK(!b1, "a new mmap of the unregistered slot: refused (%s)", b1 ? "MAPPED" : strerror(errno));
	if (b1) munmap(b1, FB_LEN);

	r = cmd("%s %d 1", reg, SLOT);
	CHECK(!r, "register slot 0 again on buffer 1 (pattern 5a): %d", r);
	expect("the old mapping after the new registration (a new generation)", a1, 0, FB_LEN, "zeros", 0);
	b1 = map(fd1, 0, FB_LEN);
	expect("a new mapping through /dev/xnu-fb", b1, 0, FB_LEN, "pattern", 0x5a);
	c1 = map(fd2, soff, pg * 700);
	expect("a new mapping through the second node at the offset", c1, soff, pg * 700, "pattern", 0x5a);

	r = cmd("%s %d 2", reg, SLOT);	/* replaced while mapped and faulted in */
	CHECK(!r, "replace slot 0 with buffer 2 (pattern 77) while mapped: %d", r);
	cmd("fill 1 11");
	expect("the replaced slot's mapping, its memory reused", b1, 0, FB_LEN, "zeros", 0);
	expect("the replaced slot's mapping through the second node", c1, soff, pg * 700, "zeros", 0);
	void *d1 = map(fd2, 0, FB_LEN);
	expect("a mapping after the replacement", d1, 0, FB_LEN, "pattern", 0x77);

	close(fd1); close(fd2);	/* the mappings hold their files: still zapped */
	cmd("fill 1 44");
	r = cmd("%s %d 1", reg, SLOT);
	CHECK(!r, "replace slot 0 with buffer 1 (pattern 44) after both files were closed: %d", r);
	cmd("fill 2 99");
	expect("the mapping of a closed file, after the replacement and reuse", d1, 0, FB_LEN, "zeros", 0);
	r = cmd("unreg %d", SLOT);
	CHECK(!r, "the last unregister: %d", r);
	unlink("/tmp/xnu-fb2");
	return bad;
}
