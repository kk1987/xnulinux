// SPDX-License-Identifier: GPL-2.0-only
/*
 * fbctl: /dev/xnu-fb following XnuDisplay's control words while vmcheck.ko (t=fbzap) plays XnuDisplay: surfaces named
 * there go into slots (a new one into the least recently shown, whose old mapping then reads zeros), the framebuffer
 * frame sets the mode, and FKI_FB_BEAT counts present_beat only while no other file maps the framebuffer and the last
 * surface could be mapped. Prints ok/FAIL lines; exit 0 when all ok.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>
#include "fki.h"

#define FB_LEN (3UL << 20)
#define FKI_FB_BEAT _IO('F', FKI_FB_BEAT_IOCTL)
static long pg;
static int bad;

#define CHECK(cond, ...) do { int ok_ = !!(cond); printf("  %s: ", ok_ ? "ok" : "FAIL"); printf(__VA_ARGS__); printf("\n"); bad |= !ok_; } while (0)

static void cmd(const char *fmt, ...)
{
	char b[64];
	va_list ap;
	int fd;

	va_start(ap, fmt); vsnprintf(b, sizeof b, fmt, ap); va_end(ap);
	fd = open("/proc/vmcheck_fb", O_WRONLY);
	if (fd < 0 || write(fd, b, strlen(b)) < 0) { perror(b); exit(2); }
	close(fd);
}

static unsigned beat(void)
{
	char b[32] = "";
	int fd = open("/proc/vmcheck_fb", O_RDONLY);
	unsigned n = ~0u;

	if (fd < 0 || read(fd, b, sizeof b - 1) < 0 || sscanf(b, "beat %u", &n) != 1) { perror("beat"); exit(2); }
	close(fd);
	return n;
}

static struct fki_fb_info info(int fd)
{
	struct fki_fb_info i;

	memset(&i, 0, sizeof i);
	if (pread(fd, &i, sizeof i, 0) != (ssize_t)sizeof i) { perror("read /dev/xnu-fb"); exit(2); }
	return i;
}

/* the pattern of buffer b's fill (vmcheck: every word of page k is p << 24 | k) the mapping shows; 0 zeros, -1 neither */
static int pattern(const volatile uint32_t *m)
{
	unsigned long k, n = FB_LEN / pg;
	unsigned p = m[0] >> 24;

	for (k = 0; k < n; k++) {
		uint32_t w = m[k * pg / 4];

		if (w != (p ? (p << 24 | k) : 0))
			return -1;
	}
	return (int)p;
}

static volatile uint32_t *map_slot(int fd, int slot)
{
	void *m = mmap(NULL, FB_LEN, PROT_READ, MAP_SHARED, fd, (off_t)(slot + 1) * FKI_FB_SLOT_STRIDE);

	return m == MAP_FAILED ? NULL : m;
}

static int hup(int fd)
{
	struct pollfd p = { .fd = fd, .events = POLLIN };

	return poll(&p, 1, 0) == 1 && (p.revents & POLLHUP);
}

int main(void)
{
	pg = sysconf(_SC_PAGESIZE);
	for (int b = 0; b < 4; b++)
		cmd("fill %d %x", b, 0xa1 + b);
	cmd("ctl");
	int fd = open("/dev/xnu-fb", O_RDONLY), fd2 = open("/dev/xnu-fb", O_RDONLY);
	if (fd < 0 || fd2 < 0) { perror("/dev/xnu-fb"); return 2; }
	struct fki_fb_info i = info(fd);
	CHECK(i.active_slot == -1 && i.width == 1024 && i.height == 768 && i.stride == 4096,
	      "exported: the framebuffer, 1024x768 (slot %d, %ux%u row %u)", i.active_slot, i.width, i.height, i.stride);

	unsigned b0 = beat();
	int r = ioctl(fd, FKI_FB_BEAT);
	CHECK(r == 1 && beat() == b0 + 1, "a beat with no framebuffer mapping is counted (%d, %u -> %u)", r, b0, beat());

	cmd("name 11 0");
	i = info(fd);
	int s11 = i.active_slot;
	unsigned long long g11 = i.active_gen;
	volatile uint32_t *m11 = s11 >= 0 ? map_slot(fd, s11) : NULL;
	CHECK(s11 >= 0 && i.width == 256 && i.height == FB_LEN / 1024 && m11 && pattern(m11) == 0xa1,
	      "surface 11 (buffer 0) is mapped into slot %d (%ux%u, shows %#x)", s11, i.width, i.height, m11 ? pattern(m11) : 0);
	cmd("name 12 1");
	i = info(fd);
	int s12 = i.active_slot;
	volatile uint32_t *m12 = s12 >= 0 ? map_slot(fd, s12) : NULL;
	CHECK(s12 >= 0 && s12 != s11 && m12 && pattern(m12) == 0xa2, "surface 12 (buffer 1) in another slot, %d", s12);
	cmd("name 11 0");
	i = info(fd);
	CHECK(i.active_slot == s11 && i.active_gen == g11, "surface 11 named again: slot %d as it was (gen %llu -> %llu)",
	      i.active_slot, g11, i.active_gen);
	cmd("name 13 2");
	int s13 = info(fd).active_slot;
	cmd("name 14 3");
	int s14 = info(fd).active_slot;
	CHECK(s13 >= 0 && s14 >= 0 && s13 != s14 && s13 != s11 && s13 != s12 && s14 != s11 && s14 != s12,
	      "surfaces 13 and 14 in two more slots (%d, %d)", s13, s14);
	(void)info(fd2);	/* clears fd2's poll state */
	cmd("name 15 0");	/* the least recently shown is 12 (11 came again after it) */
	i = info(fd);
	CHECK(i.active_slot == s12, "surface 15 takes the least recently shown slot, 12's (%d, expected %d)", i.active_slot, s12);
	CHECK(pattern(m12) == 0, "the old mapping of that slot reads zeros now (shows %d)", pattern(m12));
	volatile uint32_t *m15 = map_slot(fd, i.active_slot);
	CHECK(m15 && pattern(m15) == 0xa1, "a new mapping shows surface 15 (buffer 0: %#x)", m15 ? pattern(m15) : 0);
	cmd("name 11 0");
	CHECK(info(fd).active_slot == s11 && pattern(m11) == 0xa1, "surface 11 still in slot %d", s11);

	void *legacy = mmap(NULL, 1024 * 768 * 4, PROT_READ, MAP_SHARED, fd2, 0);
	CHECK(legacy != MAP_FAILED, "the framebuffer mapped through a second file");
	(void)info(fd2);
	b0 = beat();
	r = ioctl(fd, FKI_FB_BEAT);
	CHECK(r == 0 && beat() == b0, "a beat while another file maps the framebuffer is not counted (%d)", r);
	r = ioctl(fd2, FKI_FB_BEAT);
	CHECK(r == 1 && beat() == b0 + 1, "the file that maps it counts its own beat (%d)", r);

	cmd("scan 800 600");
	i = info(fd);
	CHECK(i.active_slot == -1 && i.width == 800 && i.height == 600 && i.stride == 3200,
	      "the framebuffer as the frame in mode 800x600 (slot %d, %ux%u row %u)", i.active_slot, i.width, i.height, i.stride);
	CHECK(hup(fd2), "the file mapping the framebuffer gets POLLHUP for the new mode");
	munmap(legacy, 1024 * 768 * 4);
	b0 = beat();
	r = ioctl(fd, FKI_FB_BEAT);
	CHECK(r == 1 && beat() == b0 + 1, "with that mapping gone a beat is counted again (%d)", r);

	cmd("nameb 16");
	i = info(fd);
	b0 = beat();
	r = ioctl(fd, FKI_FB_BEAT);
	CHECK(i.active_slot == -1 && r == 0 && beat() == b0,
	      "a surface that cannot be mapped: the framebuffer is the frame and beats stop (slot %d, %d)", i.active_slot, r);

	cmd("unctl");
	r = ioctl(fd, FKI_FB_BEAT);
	CHECK(r == -1 && errno == ENODEV, "after unexport a beat is refused (%d, %s)", r, strerror(errno));
	CHECK(pattern(m11) == 0, "and slot mappings read zeros (%d)", pattern(m11));
	printf("fbctl: %s\n", bad ? "FAIL" : "ok");
	return bad;
}
