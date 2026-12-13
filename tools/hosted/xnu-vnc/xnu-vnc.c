// SPDX-License-Identifier: GPL-2.0-only
/*
 * A VNC server for the hosted macOS, on the host: the screen from /dev/xnu-fb (fki_fb.c: the pixels XnuDisplay copies
 * each frame into, mapped read-only where they are), the keyboard and pointer to xnu.ko's input_in (XnuInput reads it
 * every 4 ms). macOS's own Screen Sharing is not in the way: its capture misses frames (a key typed in Terminal shows
 * only with the next one), and it encodes on the guest's CPUs.
 *
 *   xnu-vnc [-listen ADDR] [-port N] [-passwd-file FILE] [-input FILE] [-fps N] [-swap-alt-cmd]
 *
 * Changes are found by comparing the mapping with a shadow copy while a client is connected, a whole row at a time and
 * then 64x64 tiles where a row differs; only changed tiles are copied and sent. The pointer is drawn by the viewer
 * (a cursor shape is sent): the guest's cursor is a separate layer that is not in the framebuffer.
 */
#include <errno.h>
#include <fcntl.h>
#include <getopt.h>
#include <arpa/inet.h>
#include <rfb/keysym.h>
#include <rfb/rfb.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

struct fki_fb_info {	/* fki-ko/fki.h */
	uint32_t magic, width, height, stride, format, reserved;
	uint64_t size;
	uint64_t seq;
	uint64_t cursor_seq;
	uint64_t cursor_pos_seq;
	int32_t  cursor_x;
	int32_t  cursor_y;
	uint32_t cursor_visible;
	uint32_t cursor_pad;
	int32_t  active_slot;
	uint32_t active_offset;
	uint64_t active_gen;
};
#define FKI_FB_MAGIC 0x62664b46u
#define FKI_FB_BGRA8888 1
#define FKI_FB_SLOTS 8
#define FKI_FB_SLOT_STRIDE (64ULL * 1024 * 1024)
#define FKI_FB_BEAT _IO('F', 2)	/* fki-ko/fki.h: XnuDisplay names its surfaces while this is counted */

struct fb_state {
	int fd;
	const uint8_t *legacy;
	size_t legacy_size;
	const uint8_t *slot[FKI_FB_SLOTS];
	size_t slot_size[FKI_FB_SLOTS];
	uint64_t slot_gen[FKI_FB_SLOTS];
};

static int fb_read_info(int fd, struct fki_fb_info *info)
{
	memset(info, 0, sizeof(*info));
	info->active_slot = -1;
	ssize_t n = pread(fd, info, sizeof(*info), 0);
	if (n < 32)
		return -1;
	return 0;
}

static void fb_unmap_legacy(struct fb_state *st)
{
	if (st->legacy) {
		munmap((void *)st->legacy, st->legacy_size);
		st->legacy = NULL;
		st->legacy_size = 0;
	}
}

static void fb_unmap_all(struct fb_state *st)
{
	fb_unmap_legacy(st);
	for (int i = 0; i < FKI_FB_SLOTS; i++) {
		if (st->slot[i]) {
			munmap((void *)st->slot[i], st->slot_size[i]);
			st->slot[i] = NULL;
			st->slot_size[i] = 0;
			st->slot_gen[i] = 0;
		}
	}
}

/*
 * Return a pointer to the current frame's pixels for the given fki_fb_info.
 * Prefers the active zero-copy slot so fb_legacy_vmas stays 0 and XnuDisplay
 * skips its 16 MB per-frame memcpy. Falls back to offset 0 only when no slot
 * is active yet.
 */
static const uint8_t *fb_map_current(struct fb_state *st, const struct fki_fb_info *info)
{
	if (info->active_slot >= 0 && info->active_slot < FKI_FB_SLOTS && info->active_gen) {
		int s = info->active_slot;
		/* info->size is the slot's whole mapping, plane 0's offset included (fki_fb.c: fb_read, fb_mmap). */
		size_t need = (size_t)info->size;

		if (info->active_offset >= need)
			return NULL;

		fb_unmap_legacy(st);
		if (!st->slot[s] || st->slot_gen[s] != info->active_gen || st->slot_size[s] < need) {
			if (st->slot[s]) {
				munmap((void *)st->slot[s], st->slot_size[s]);
				st->slot[s] = NULL;
				st->slot_size[s] = 0;
				st->slot_gen[s] = 0;
			}
			void *p = mmap(NULL, need, PROT_READ, MAP_SHARED, st->fd,
				       (off_t)(s + 1) * (off_t)FKI_FB_SLOT_STRIDE);
			if (p != MAP_FAILED) {
				st->slot[s] = p;
				st->slot_size[s] = need;
				st->slot_gen[s] = info->active_gen;
			}
		}
		if (st->slot[s])
			return st->slot[s] + info->active_offset;
	}
	if (!st->legacy || st->legacy_size < info->size) {
		fb_unmap_legacy(st);
		void *p = mmap(NULL, info->size, PROT_READ, MAP_SHARED, st->fd, 0);
		if (p == MAP_FAILED)
			return NULL;
		st->legacy = p;
		st->legacy_size = info->size;
	}
	return st->legacy;
}

#define TILE 64
#define EV_SYN 0
#define EV_KEY 1
#define EV_REL 2
#define EV_ABS 3
#define BTN_LEFT 0x110
#define BTN_RIGHT 0x111
#define BTN_MIDDLE 0x112
#define REL_WHEEL 8

static int input_fd = -1;
static int fb_w, fb_h, swap_alt_cmd;
static volatile sig_atomic_t stop;
static uint8_t pressed[256];	/* Linux key codes held down by the clients, released when the last client goes */
static int last_buttons;

static void emit(uint16_t type, uint16_t code, int32_t value)
{
	struct { uint16_t type, code; int32_t value; } __attribute__((packed)) e = { type, code, value };
	if (input_fd >= 0 && write(input_fd, &e, sizeof(e)) != sizeof(e))
		perror("xnu-vnc: input");
}

static void syn(void) { emit(EV_SYN, 0, 0); }

/* X keysym -> Linux key code (US layout; the shift state comes from the client's own Shift events) */
static int keycode(rfbKeySym k)
{
	static const char row1[] = "qwertyuiop", row2[] = "asdfghjkl", row3[] = "zxcvbnm";
	static const struct { rfbKeySym sym; int code; } table[] = {
		{ XK_Escape, 1 }, { XK_BackSpace, 14 }, { XK_Tab, 15 }, { XK_ISO_Left_Tab, 15 }, { XK_Return, 28 },
		{ XK_KP_Enter, 28 }, { XK_Control_L, 29 }, { XK_Control_R, 97 }, { XK_Shift_L, 42 }, { XK_Shift_R, 54 },
		{ XK_Alt_L, 56 }, { XK_Alt_R, 100 }, { XK_Meta_L, 56 }, { XK_Meta_R, 100 }, { XK_ISO_Level3_Shift, 100 },
		{ XK_Super_L, 125 }, { XK_Super_R, 126 }, { XK_space, 57 }, { XK_Caps_Lock, 58 },
		{ XK_Home, 102 }, { XK_Up, 103 }, { XK_Page_Up, 104 }, { XK_Left, 105 }, { XK_Right, 106 }, { XK_End, 107 },
		{ XK_Down, 108 }, { XK_Page_Down, 109 }, { XK_Insert, 110 }, { XK_Delete, 111 }, { XK_KP_Delete, 111 },
		{ XK_F11, 87 }, { XK_F12, 88 },
		{ '-', 12 }, { '_', 12 }, { '=', 13 }, { '+', 13 }, { '[', 26 }, { '{', 26 }, { ']', 27 }, { '}', 27 },
		{ ';', 39 }, { ':', 39 }, { '\'', 40 }, { '"', 40 }, { '`', 41 }, { '~', 41 }, { '\\', 43 }, { '|', 43 },
		{ ',', 51 }, { '<', 51 }, { '.', 52 }, { '>', 52 }, { '/', 53 }, { '?', 53 },
		{ '!', 2 }, { '@', 3 }, { '#', 4 }, { '$', 5 }, { '%', 6 }, { '^', 7 }, { '&', 8 }, { '*', 9 }, { '(', 10 },
		{ ')', 11 }, { XK_KP_Add, 13 }, { XK_KP_Subtract, 12 }, { XK_KP_Multiply, 9 }, { XK_KP_Divide, 53 },
		{ XK_KP_Decimal, 52 },
	};
	const char *p;

	if (k >= 'A' && k <= 'Z')
		k += 'a' - 'A';
	if (k >= 'a' && k <= 'z') {
		if ((p = strchr(row1, (int)k)))
			return 16 + (int)(p - row1);
		if ((p = strchr(row2, (int)k)))
			return 30 + (int)(p - row2);
		if ((p = strchr(row3, (int)k)))
			return 44 + (int)(p - row3);
	}
	if (k >= XK_KP_0 && k <= XK_KP_9)
		k = '0' + (k - XK_KP_0);
	if (k >= '1' && k <= '9')
		return 2 + (int)(k - '1');
	if (k == '0')
		return 11;
	if (k >= XK_F1 && k <= XK_F10)
		return 59 + (int)(k - XK_F1);
	for (size_t i = 0; i < sizeof(table) / sizeof(table[0]); i++)
		if (table[i].sym == k)
			return table[i].code;
	return 0;
}

static void key_event(rfbBool down, rfbKeySym k, rfbClientPtr cl)
{
	int code = keycode(k);
	(void)cl;
	if (swap_alt_cmd)	/* Alt is where a Mac keyboard's Command is */
		code = code == 56 ? 125 : code == 100 ? 126 : code == 125 ? 56 : code == 126 ? 100 : code;
	if (!code)
		return;
	pressed[code] = down;
	emit(EV_KEY, code, down ? 1 : 0);
	syn();
}

static void pointer_event(int mask, int x, int y, rfbClientPtr cl)
{
	static const struct { int bit, code; } buttons[] = { { 1, BTN_LEFT }, { 2, BTN_MIDDLE }, { 4, BTN_RIGHT } };

	emit(EV_ABS, 0, fb_w > 1 ? (int)((int64_t)x * 32767 / (fb_w - 1)) : 0);
	emit(EV_ABS, 1, fb_h > 1 ? (int)((int64_t)y * 32767 / (fb_h - 1)) : 0);
	for (size_t i = 0; i < sizeof(buttons) / sizeof(buttons[0]); i++)
		if ((mask ^ last_buttons) & buttons[i].bit)
			emit(EV_KEY, buttons[i].code, mask & buttons[i].bit ? 1 : 0);
	if (mask & 8 & ~last_buttons)	/* wheel up, one notch a press */
		emit(EV_REL, REL_WHEEL, 1);
	if (mask & 16 & ~last_buttons)
		emit(EV_REL, REL_WHEEL, -1);
	last_buttons = mask;
	syn();
	rfbDefaultPtrAddEvent(mask, x, y, cl);
}

static void client_gone(rfbClientPtr cl)
{
	rfbScreenInfoPtr s = cl->screen;
	int others = 0;

	for (rfbClientPtr c = s->clientHead; c; c = c->next)
		others += c != cl;
	if (others)
		return;
	/* nothing held down after the last viewer went: a key or button would repeat or drag until the next one */
	for (int code = 0; code < 256; code++)
		if (pressed[code]) {
			emit(EV_KEY, code, 0);
			pressed[code] = 0;
		}
	if (last_buttons & 7) {
		if (last_buttons & 1) emit(EV_KEY, BTN_LEFT, 0);
		if (last_buttons & 2) emit(EV_KEY, BTN_MIDDLE, 0);
		if (last_buttons & 4) emit(EV_KEY, BTN_RIGHT, 0);
	}
	last_buttons = 0;
	syn();
}

static enum rfbNewClientAction new_client(rfbClientPtr cl)
{
	cl->clientGoneHook = client_gone;
	return RFB_CLIENT_ACCEPT;
}

/* A plain arrow, drawn by the viewer: the guest's pointer is not in the framebuffer */
static rfbCursorPtr arrow(void)
{
	static char shape[] =
		"x           "
		"xx          "
		"x.x         "
		"x..x        "
		"x...x       "
		"x....x      "
		"x.....x     "
		"x......x    "
		"x.......x   "
		"x........x  "
		"x.....xxxxx "
		"x..x..x     "
		"x.x x..x    "
		"xx  x..x    "
		"x    x..x   "
		"     x..x   "
		"      xx    ";
	static char mask[sizeof(shape)];

	for (size_t i = 0; i < sizeof(shape) - 1; i++)
		mask[i] = shape[i] == ' ' ? ' ' : 'x';
	char *source = strdup(shape);
	for (char *p = source; *p; p++)
		*p = *p == '.' ? 'x' : ' ';	/* source bits: the white body; mask bits: body and outline */
	rfbCursorPtr c = rfbMakeXCursor(12, 17, source, mask);
	free(source);
	c->foreRed = c->foreGreen = c->foreBlue = 0xffff;
	c->backRed = c->backGreen = c->backBlue = 0;
	c->xhot = 0;
	c->yhot = 0;
	return c;
}

static void on_signal(int sig) { (void)sig; stop = 1; }

static uint64_t now_us(void)
{
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return (uint64_t)t.tv_sec * 1000000 + t.tv_nsec / 1000;
}

static void usage(void)
{
	fprintf(stderr, "usage: xnu-vnc [-listen ADDR] [-port N] [-passwd-file FILE] [-input FILE] [-fps N] [-swap-alt-cmd]\n");
	exit(2);
}

int main(int argc, char **argv)
{
	const char *listen_addr = "127.0.0.1", *passwd_file = NULL, *input_path = NULL;
	int port = 5900, fps = 60;
	static const struct option opts[] = {
		{ "listen", required_argument, 0, 'l' }, { "port", required_argument, 0, 'p' },
		{ "passwd-file", required_argument, 0, 'w' }, { "input", required_argument, 0, 'i' },
		{ "fps", required_argument, 0, 'f' }, { "swap-alt-cmd", no_argument, 0, 's' }, { 0, 0, 0, 0 },
	};
	int c;

	while ((c = getopt_long_only(argc, argv, "", opts, NULL)) != -1) {
		switch (c) {
		case 'l': listen_addr = optarg; break;
		case 'p': port = atoi(optarg); break;
		case 'w': passwd_file = optarg; break;
		case 'i': input_path = optarg; break;
		case 'f': fps = atoi(optarg); break;
		case 's': swap_alt_cmd = 1; break;
		default: usage();
		}
	}
	if (fps < 1 || fps > 240)
		usage();

	int fd = open("/dev/xnu-fb", O_RDONLY | O_CLOEXEC);
	struct fki_fb_info info;
	if (fd < 0 || fb_read_info(fd, &info) < 0) {
		fprintf(stderr, "xnu-vnc: /dev/xnu-fb: %s (is the hosted system running, with fki.ko and xnu.ko that export it?)\n",
			strerror(errno));
		return 1;
	}
	if (info.magic != FKI_FB_MAGIC || info.format != FKI_FB_BGRA8888 || !info.width || !info.height ||
	    info.stride < info.width * 4 || (uint64_t)info.stride * info.height > info.size) {
		fprintf(stderr, "xnu-vnc: unexpected framebuffer %ux%u stride %u format %u\n", info.width, info.height,
			info.stride, info.format);
		return 1;
	}
	struct fb_state fb_st = { .fd = fd };
	fb_w = (int)info.width;
	fb_h = (int)info.height;
	if (input_path) {
		input_fd = open(input_path, O_WRONLY | O_APPEND | O_CLOEXEC);
		if (input_fd < 0)
			fprintf(stderr, "xnu-vnc: %s: %s (view only)\n", input_path, strerror(errno));
	} else {
		input_fd = open("/dev/xnu-input", O_WRONLY | O_CLOEXEC);
		if (input_fd < 0)
			input_fd = open("/var/tmp/xnu-input", O_WRONLY | O_APPEND | O_CLOEXEC);
		if (input_fd < 0)
			fprintf(stderr, "xnu-vnc: /dev/xnu-input and /var/tmp/xnu-input: %s (view only)\n", strerror(errno));
	}

	char *passwords[2] = { NULL, NULL };
	if (passwd_file) {
		FILE *f = fopen(passwd_file, "r");
		char line[256];
		if (!f || !fgets(line, sizeof(line), f)) {
			fprintf(stderr, "xnu-vnc: cannot read %s\n", passwd_file);
			return 1;
		}
		fclose(f);
		line[strcspn(line, "\r\n")] = 0;
		passwords[0] = strdup(line);
	}

	int fake_argc = 1;
	char *fake_argv[] = { argv[0], NULL };
	rfbScreenInfoPtr s = rfbGetScreen(&fake_argc, fake_argv, fb_w, fb_h, 8, 3, 4);
	if (!s)
		return 1;
	s->desktopName = "macOS (xnulinux)";
	s->frameBuffer = malloc((size_t)fb_w * fb_h * 4);
	s->paddedWidthInBytes = fb_w * 4;
	s->serverFormat.redShift = 16;	/* BGRA in memory: a little-endian 0xAARRGGBB */
	s->serverFormat.greenShift = 8;
	s->serverFormat.blueShift = 0;
	s->alwaysShared = TRUE;
	s->port = port;
	s->ipv6port = 0;
	s->deferUpdateTime = 0;
	if (!rfbStringToAddr((char *)listen_addr, &s->listenInterface)) {
		fprintf(stderr, "xnu-vnc: bad listen address %s\n", listen_addr);
		return 1;
	}
	if (passwords[0]) {
		s->authPasswdData = passwords;
		s->passwordCheck = rfbCheckPasswordByList;
	}
	s->kbdAddEvent = key_event;
	s->ptrAddEvent = pointer_event;
	s->newClientHook = new_client;
	s->cursor = arrow();
	memset(s->frameBuffer, 0, (size_t)fb_w * fb_h * 4);
	if (info.active_slot >= 0) {
		const uint8_t *fb = fb_map_current(&fb_st, &info);
		if (fb) {
			for (int y = 0; y < fb_h; y++)
				memcpy(s->frameBuffer + (size_t)y * fb_w * 4, fb + (size_t)y * info.stride,
				       (size_t)fb_w * 4);
		}
		fb_unmap_all(&fb_st);
	}
	rfbInitServer(s);
	if (s->listenSock < 0) {
		fprintf(stderr, "xnu-vnc: cannot listen on %s:%d\n", listen_addr, port);
		fb_unmap_all(&fb_st);
		return 1;
	}
	fprintf(stderr, "xnu-vnc: %dx%d on %s:%d%s\n", fb_w, fb_h, listen_addr, port, passwords[0] ? ", password" : "");

	signal(SIGINT, on_signal);
	signal(SIGTERM, on_signal);
	const uint64_t period = 1000000 / fps;
	const int tiles_x = (fb_w + TILE - 1) / TILE, tiles_y = (fb_h + TILE - 1) / TILE;
	uint8_t *dirty = malloc(tiles_x);
	uint64_t last_seq = 0;
	uint64_t next = now_us();
	while (!stop && rfbIsActive(s)) {
		uint64_t t = now_us();
		rfbProcessEvents(s, t < next ? (long)(next - t) : 0);
		if (now_us() < next)
			continue;
		next += period;
		if (next < now_us())
			next = now_us() + period;
		if (!s->clientHead) {
			fb_unmap_all(&fb_st);
			last_seq = 0;
			continue;
		}
		ioctl(fd, FKI_FB_BEAT);	/* the surfaces themselves, not a copy into the framebuffer */
		if (fb_read_info(fd, &info) < 0) {
			if (errno == ENODEV) {
				fb_unmap_all(&fb_st);
				break;
			}
			continue;
		}
		if (info.width != (uint32_t)fb_w || info.height != (uint32_t)fb_h ||
		    info.stride < info.width * 4 || (info.active_slot >= 0 ? (uint64_t)info.active_offset : 0) +
		    (uint64_t)info.stride * info.height > info.size)
			continue;
		if (last_seq && info.seq == last_seq)
			continue;
		const uint8_t *fb = fb_map_current(&fb_st, &info);
		if (!fb)
			continue;
		last_seq = info.seq;
		/*
		 * Whole rows first (one memcmp a row: most of a still screen is skipped at memory speed), then, in a row
		 * that differs, which tiles; a changed tile is copied from that row to the band's end and marked.
		 */
		const size_t row = (size_t)fb_w * 4;
		for (int ty = 0; ty < tiles_y; ty++) {
			int y0 = ty * TILE, y1 = y0 + TILE < fb_h ? y0 + TILE : fb_h;
			memset(dirty, 0, tiles_x);
			int left = tiles_x;	/* tiles not yet found changed in this band */
			for (int y = y0; y < y1 && left; y++) {
				uint8_t *shadow = (uint8_t *)s->frameBuffer + (size_t)y * row;
				const uint8_t *live = fb + (size_t)y * info.stride;
				if (!memcmp(shadow, live, row))
					continue;
				for (int tx = 0; tx < tiles_x; tx++) {
					if (dirty[tx])
						continue;
					int x0 = tx * TILE, x1 = x0 + TILE < fb_w ? x0 + TILE : fb_w;
					size_t bytes = (size_t)(x1 - x0) * 4;
					if (!memcmp(shadow + x0 * 4, live + x0 * 4, bytes))
						continue;
					dirty[tx] = 1;
					left--;
					for (int yy = y; yy < y1; yy++)
						memcpy((uint8_t *)s->frameBuffer + (size_t)yy * row + x0 * 4,
						       fb + (size_t)yy * info.stride + x0 * 4, bytes);
					rfbMarkRectAsModified(s, x0, y0, x1, y1);
				}
			}
		}
	}
	fb_unmap_all(&fb_st);
	rfbShutdownServer(s, TRUE);
	return 0;
}
