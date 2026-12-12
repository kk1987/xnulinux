// SPDX-License-Identifier: GPL-2.0-only
/*
 * Local 60 Hz SDL2 framebuffer viewer + HID input forwarder for hosted macOS.
 * Uses dlopen("libSDL2-2.0.so.0") so it compiles with plain cc ... -ldl (no libsdl2-dev).
 *
 * Build:
 *   cc -O2 -Wall -Wextra -o xnu-sdl-viewer xnu-sdl-viewer.c -ldl
 */
#define _POSIX_C_SOURCE 200809L
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

/* /dev/xnu-fb (fki-ko/fki_fb.c): read() gives struct fki_fb_info (32 bytes legacy or 48 bytes with seq/cursor_seq),
 * poll() sleeps until a new frame or cursor arrives, ioctl(FKI_FB_GET_CURSOR) fetches the guest cursor. */
struct xnu_fb_info {
	uint32_t width, height, stride, flags;
	uint64_t size, seq, cursor_seq;
};
struct fki_fb_info {
	uint32_t magic, width, height, stride, format, reserved;
	uint64_t size;
	uint64_t seq;
	uint64_t cursor_seq;
};
#define FKI_FB_MAGIC 0x62664b46u
#define FKI_FB_CURSOR_MAX 128
struct fki_fb_cursor_req {
	uint32_t width, height;
	int32_t hot_x, hot_y;
	uint32_t visible, max_bytes;
	uint64_t seq;
	uint64_t pixels_ptr;
};
#define FKI_FB_GET_CURSOR _IOWR('F', 1, struct fki_fb_cursor_req)

static int fb_get_info(int fd, struct xnu_fb_info *info)
{
	struct fki_fb_info fi = {0};
	ssize_t n = pread(fd, &fi, sizeof(fi), 0);
	if (n < 32 || fi.magic != FKI_FB_MAGIC)
		return -1;
	*info = (struct xnu_fb_info){
		fi.width, fi.height, fi.stride, 0, fi.size,
		n >= 40 ? fi.seq : 0,
		n >= 48 ? fi.cursor_seq : 0,
	};
	return 0;
}

/* SDL2 ABI constants (from SDL2 2.x headers, stable across 2.0..2.30). */
#define SDL_INIT_VIDEO                0x00000020u
#define SDL_WINDOWPOS_UNDEFINED       0x1fff0000
#define SDL_WINDOW_SHOWN              0x00000004u
#define SDL_WINDOW_BORDERLESS         0x00000010u
#define SDL_WINDOW_RESIZABLE          0x00000020u
#define SDL_WINDOW_FULLSCREEN_DESKTOP 0x00001001u
#define SDL_WINDOW_ALLOW_HIGHDPI      0x00002000u
#define SDL_RENDERER_ACCELERATED      0x00000002u
#define SDL_RENDERER_PRESENTVSYNC     0x00000004u
#define SDL_PIXELFORMAT_ARGB8888      0x16362004u /* little-endian [B, G, R, A] */
#define SDL_TEXTUREACCESS_STREAMING   1

#define SDL_QUIT                      0x100u
#define SDL_WINDOWEVENT               0x200u
#define SDL_KEYDOWN                   0x300u
#define SDL_KEYUP                     0x301u
#define SDL_MOUSEMOTION               0x400u
#define SDL_MOUSEBUTTONDOWN           0x401u
#define SDL_MOUSEBUTTONUP             0x402u
#define SDL_MOUSEWHEEL                0x403u
#define SDL_USEREVENT                 0x8000u

#define SDL_WINDOWEVENT_EXPOSED       3u
#define SDL_WINDOWEVENT_RESIZED       5u
#define SDL_WINDOWEVENT_SIZE_CHANGED  6u
#define SDL_WINDOWEVENT_FOCUS_LOST    13u

#define SDL_BUTTON_LEFT               1
#define SDL_BUTTON_MIDDLE             2
#define SDL_BUTTON_RIGHT              3
#define SDL_BUTTON_X1                 4
#define SDL_BUTTON_X2                 5
#define SDL_MOUSEWHEEL_FLIPPED        1u
#define SDL_SCANCODE_F                9u
#define SDL_SCANCODE_G                10u
#define SDL_SCANCODE_Q                20u
#define SDL_SCANCODE_LCTRL            224u
#define SDL_SCANCODE_LSHIFT           225u
#define SDL_SCANCODE_LALT             226u
#define SDL_SCANCODE_LGUI             227u
#define SDL_SCANCODE_RCTRL            228u
#define SDL_SCANCODE_RSHIFT           229u
#define SDL_SCANCODE_RALT             230u
#define SDL_SCANCODE_RGUI             231u
#define SDL_SCANCODE_AUDIOMUTE        262u
#define KMOD_CTRL                     0x00c0u
#define KMOD_ALT                      0x0300u

/* Linux evdev constants and 8-byte XnuInput record layout. */
#define EV_SYN     0u
#define EV_KEY     1u
#define EV_REL     2u
#define EV_ABS     3u
#define SYN_REPORT 0u
#define REL_X      0u
#define REL_Y      1u
#define REL_HWHEEL 6u
#define REL_WHEEL  8u
#define REL_WHEEL_HI_RES  0x0bu
#define REL_HWHEEL_HI_RES 0x0cu
#define ABS_X      0u
#define ABS_Y      1u
#define BTN_LEFT   0x110u
#define BTN_RIGHT  0x111u
#define BTN_MIDDLE 0x112u
#define BTN_SIDE   0x113u
#define BTN_EXTRA  0x114u
#define BTN_TOUCH  0x14au

#define MAX_DIRTY_BANDS        8
#define DIRTY_BAND_MERGE_GAP   16
#define HOT_FRAMES_AFTER_EVENT 30

struct xnu_ev {
	uint16_t type;
	uint16_t code;
	int32_t value;
};
_Static_assert(sizeof(struct xnu_ev) == 8, "xnu_ev must be 8 bytes");

union sdl_event {
	uint32_t type;
	uint8_t padding[56];
};

struct sdl_version {
	uint8_t major, minor, patch;
};

static inline uint32_t ev_u32(const union sdl_event *e, size_t off)
{
	uint32_t v;
	memcpy(&v, e->padding + off, sizeof(v));
	return v;
}

static inline int32_t ev_i32(const union sdl_event *e, size_t off)
{
	int32_t v;
	memcpy(&v, e->padding + off, sizeof(v));
	return v;
}

static inline float ev_f32(const union sdl_event *e, size_t off)
{
	float v;
	memcpy(&v, e->padding + off, sizeof(v));
	return v;
}

static inline uint16_t ev_u16(const union sdl_event *e, size_t off)
{
	uint16_t v;
	memcpy(&v, e->padding + off, sizeof(v));
	return v;
}

static inline uint8_t ev_u8(const union sdl_event *e, size_t off)
{
	return e->padding[off];
}

static uint64_t monotonic_ns(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}

/* USB HID usage (SDL_Scancode 0..255) -> Linux KEY_* (< 0x100), matching kexts/XnuInput/XnuInput.cpp. */
static const uint8_t hid_to_linux[256] = {
	  0,   0,   0,   0,  30,  48,  46,  32,  18,  33,  34,  35,  23,  36,  37,  38,
	 50,  49,  24,  25,  16,  19,  31,  20,  22,  47,  17,  45,  21,  44,   2,   3,
	  4,   5,   6,   7,   8,   9,  10,  11,  28,   1,  14,  15,  57,  12,  13,  26,
	 27,  43,  43,  39,  40,  41,  51,  52,  53,  58,  59,  60,  61,  62,  63,  64,
	 65,  66,  67,  68,  87,  88,  99,  70, 119, 110, 102, 104, 111, 107, 109, 106,
	105, 108, 103,  69,  98,  55,  74,  78,  96,  79,  80,  81,  75,  76,  77,  71,
	 72,  73,  82,  83,  86, 127, 116, 117, 183, 184, 185, 186, 187, 188, 189, 190,
	191, 192, 193, 194, 134, 138, 130, 132, 128, 129, 131, 137, 133, 135, 136, 113,
	115, 114,   0,   0,   0, 121,   0,  89,  93, 124,  92,  94,  95,   0,   0,   0,
	122, 123,  90,  91,  85,   0,   0,   0,   0,   0,   0,   0, 111,   0,   0,   0,
	  0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,
	  0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,
	  0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,
	  0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,
	 29,  42,  56, 125,  97,  54, 100, 126, 164, 166, 165, 163, 161, 115, 114, 113,
	150, 158, 159, 128, 136, 177, 178, 176, 142, 152, 173, 140,
};

struct sdl_display_mode {
	uint32_t format;
	int w, h;
	int refresh_rate;
	void *driverdata;
};

struct sdl_rect {
	int x, y, w, h;
};

struct sdl_api {
	void *lib;
	int (*Init)(uint32_t flags);
	void (*Quit)(void);
	const char *(*GetError)(void);
	void (*GetVersion)(struct sdl_version *ver);
	int (*GetDesktopDisplayMode)(int displayIndex, struct sdl_display_mode *mode);
	void *(*CreateWindow)(const char *title, int x, int y, int w, int h, uint32_t flags);
	void (*DestroyWindow)(void *window);
	void (*GetWindowSize)(void *window, int *w, int *h);
	void (*SetWindowPosition)(void *window, int x, int y);
	void (*SetWindowSize)(void *window, int w, int h);
	int (*SetWindowFullscreen)(void *window, uint32_t flags);
	int (*SetHint)(const char *name, const char *value);
	void *(*CreateRenderer)(void *window, int index, uint32_t flags);
	void (*DestroyRenderer)(void *renderer);
	int (*RenderSetLogicalSize)(void *renderer, int w, int h);
	void (*RenderGetLogicalSize)(void *renderer, int *w, int *h);
	int (*GetRendererOutputSize)(void *renderer, int *w, int *h);
	void *(*CreateTexture)(void *renderer, uint32_t format, int access, int w, int h);
	void (*DestroyTexture)(void *texture);
	int (*UpdateTexture)(void *texture, const void *rect, const void *pixels, int pitch);
	int (*RenderClear)(void *renderer);
	int (*RenderCopy)(void *renderer, void *texture, const void *srcrect, const void *dstrect);
	void (*RenderPresent)(void *renderer);
	int (*PollEvent)(union sdl_event *event);
	int (*WaitEventTimeout)(union sdl_event *event, int timeout);
	int (*PushEvent)(union sdl_event *event);
	int (*SetRelativeMouseMode)(int enabled);
	void (*SetWindowKeyboardGrab)(void *window, int grabbed);
	void (*SetWindowTitle)(void *window, const char *title);
	uint32_t (*GetWindowFlags)(void *window);
	int (*ShowCursor)(int toggle);
	void *(*CreateRGBSurfaceFrom)(void *pixels, int width, int height, int depth, int pitch,
				      uint32_t rmask, uint32_t gmask, uint32_t bmask, uint32_t amask);
	void (*FreeSurface)(void *surface);
	void *(*CreateColorCursor)(void *surface, int hot_x, int hot_y);
	void (*SetCursor)(void *cursor);
	void (*FreeCursor)(void *cursor);
	void (*EnableScreenSaver)(void);
	void (*StopTextInput)(void);
	uint32_t (*GetTicks)(void);
	void (*Delay)(uint32_t ms);
	int has_precise_wheel;
};

static volatile sig_atomic_t g_stop;
static volatile sig_atomic_t g_reopen_fki;

static void on_sig(int sig)
{
	(void)sig;
	g_stop = 1;
}

static void on_usr1(int sig)
{
	(void)sig;
	g_reopen_fki = 1;
}

static int load_sdl(struct sdl_api *s)
{
	s->lib = dlopen("libSDL2-2.0.so.0", RTLD_NOW | RTLD_LOCAL);
	if (!s->lib)
		s->lib = dlopen("libSDL2.so", RTLD_NOW | RTLD_LOCAL);
	if (!s->lib) {
		fprintf(stderr, "dlopen(libSDL2-2.0.so.0): %s\n", dlerror());
		return -1;
	}
#define LOAD_SYM(name)                                                       \
	do {                                                                 \
		*(void **)(&s->name) = dlsym(s->lib, "SDL_" #name);          \
		if (!s->name) {                                              \
			fprintf(stderr, "dlsym(SDL_%s): %s\n", #name, dlerror()); \
			dlclose(s->lib);                                     \
			s->lib = NULL;                                       \
			return -1;                                           \
		}                                                            \
	} while (0)
	LOAD_SYM(Init);
	LOAD_SYM(Quit);
	LOAD_SYM(GetError);
	LOAD_SYM(CreateWindow);
	LOAD_SYM(DestroyWindow);
	LOAD_SYM(GetWindowSize);
	LOAD_SYM(CreateRenderer);
	LOAD_SYM(DestroyRenderer);
	LOAD_SYM(RenderSetLogicalSize);
	LOAD_SYM(RenderGetLogicalSize);
	LOAD_SYM(CreateTexture);
	LOAD_SYM(DestroyTexture);
	LOAD_SYM(UpdateTexture);
	LOAD_SYM(RenderClear);
	LOAD_SYM(RenderCopy);
	LOAD_SYM(RenderPresent);
	LOAD_SYM(PollEvent);
	LOAD_SYM(SetRelativeMouseMode);
	LOAD_SYM(GetTicks);
	LOAD_SYM(Delay);
#undef LOAD_SYM
	*(void **)(&s->GetVersion) = dlsym(s->lib, "SDL_GetVersion");
	*(void **)(&s->ShowCursor) = dlsym(s->lib, "SDL_ShowCursor");
	*(void **)(&s->GetDesktopDisplayMode) = dlsym(s->lib, "SDL_GetDesktopDisplayMode");
	*(void **)(&s->SetWindowPosition) = dlsym(s->lib, "SDL_SetWindowPosition");
	*(void **)(&s->SetWindowSize) = dlsym(s->lib, "SDL_SetWindowSize");
	*(void **)(&s->SetWindowFullscreen) = dlsym(s->lib, "SDL_SetWindowFullscreen");
	*(void **)(&s->SetHint) = dlsym(s->lib, "SDL_SetHint");
	*(void **)(&s->GetRendererOutputSize) = dlsym(s->lib, "SDL_GetRendererOutputSize");
	*(void **)(&s->WaitEventTimeout) = dlsym(s->lib, "SDL_WaitEventTimeout");
	*(void **)(&s->PushEvent) = dlsym(s->lib, "SDL_PushEvent");
	*(void **)(&s->CreateRGBSurfaceFrom) = dlsym(s->lib, "SDL_CreateRGBSurfaceFrom");
	*(void **)(&s->FreeSurface) = dlsym(s->lib, "SDL_FreeSurface");
	*(void **)(&s->CreateColorCursor) = dlsym(s->lib, "SDL_CreateColorCursor");
	*(void **)(&s->SetCursor) = dlsym(s->lib, "SDL_SetCursor");
	*(void **)(&s->FreeCursor) = dlsym(s->lib, "SDL_FreeCursor");
	*(void **)(&s->EnableScreenSaver) = dlsym(s->lib, "SDL_EnableScreenSaver");
	*(void **)(&s->StopTextInput) = dlsym(s->lib, "SDL_StopTextInput");
	*(void **)(&s->SetWindowKeyboardGrab) = dlsym(s->lib, "SDL_SetWindowKeyboardGrab");
	*(void **)(&s->SetWindowTitle) = dlsym(s->lib, "SDL_SetWindowTitle");
	*(void **)(&s->GetWindowFlags) = dlsym(s->lib, "SDL_GetWindowFlags");

	if (s->GetVersion) {
		struct sdl_version ver = {0};
		s->GetVersion(&ver);
		if (ver.major > 2 || (ver.major == 2 && (ver.minor > 0 || ver.patch >= 18)))
			s->has_precise_wheel = 1;
	}
	return 0;
}

static int open_input(const char *path)
{
	if (!path || !path[0]) {
		int fd = open("/dev/xnu-input", O_WRONLY | O_CLOEXEC);
		if (fd >= 0)
			return fd;
		path = "/var/tmp/xnu-input";
	}
	int fd = open(path, O_WRONLY | O_APPEND | O_CREAT | O_CLOEXEC, 0666);
	if (fd < 0)
		fprintf(stderr, "warning: cannot open input %s: %s\n", path, strerror(errno));
	return fd;
}

static void write_events(int *in_fd, const char *in_path, const struct xnu_ev *evs, size_t count)
{
	if (!count)
		return;
	if (*in_fd < 0) {
		*in_fd = open_input(in_path);
		if (*in_fd < 0)
			return;
	}
	const uint8_t *p = (const uint8_t *)evs;
	size_t rem = count * sizeof(*evs);
	while (rem > 0) {
		ssize_t n = write(*in_fd, p, rem);
		if (n < 0) {
			if (errno == EINTR)
				continue;
			break;
		}
		p += (size_t)n;
		rem -= (size_t)n;
	}
}

static int32_t scale_coord(int32_t v, int dim)
{
	if (dim <= 1)
		return 0;
	if (v < 0)
		v = 0;
	if (v >= dim)
		v = dim - 1;
	return (int32_t)(((int64_t)v * 32767) / (dim - 1));
}

static uint16_t map_scancode(uint32_t sc, int swap_alt_cmd)
{
	if (swap_alt_cmd) {
		if (sc == SDL_SCANCODE_LALT)
			sc = SDL_SCANCODE_LGUI;
		else if (sc == SDL_SCANCODE_LGUI)
			sc = SDL_SCANCODE_LALT;
		else if (sc == SDL_SCANCODE_RALT)
			sc = SDL_SCANCODE_RGUI;
		else if (sc == SDL_SCANCODE_RGUI)
			sc = SDL_SCANCODE_RALT;
	}
	if (sc < 256u)
		return hid_to_linux[sc];
	if (sc == SDL_SCANCODE_AUDIOMUTE)
		return 113u; /* KEY_MUTE */
	return 0;
}

static uint16_t map_button(uint8_t btn)
{
	switch (btn) {
	case SDL_BUTTON_LEFT:   return BTN_LEFT;
	case SDL_BUTTON_RIGHT:  return BTN_RIGHT;
	case SDL_BUTTON_MIDDLE: return BTN_MIDDLE;
	case SDL_BUTTON_X1:     return BTN_SIDE;
	case SDL_BUTTON_X2:     return BTN_EXTRA;
	default:                return 0;
	}
}

struct viewer_input {
	int in_fd;
	const char *in_path;
	void *win;
	int fullscreen;
	int rel_grab;
	int kbd_grab;
	int window_w, window_h;	/* the window's size out of fullscreen, in points: one guest pixel per screen pixel */
	int title_grab;
	int suppress_g_up;
	int suppress_f_up;
	int swap_alt_cmd;
	int natural_scroll;
	float scroll_scale;
	float wheel_acc_x;
	float wheel_acc_y;
	int scroll_touch_active;
	uint64_t last_scroll_ns;
	uint8_t held_mods; /* bits 0..7: LCTRL, LSHIFT, LALT, LGUI, RCTRL, RSHIFT, RALT, RGUI */
};

static void end_scroll_gesture_if_idle(struct viewer_input *vi, uint64_t now_ns)
{
	if (vi->scroll_touch_active && now_ns - vi->last_scroll_ns >= 80000000ULL) {
		struct xnu_ev end_ev[2] = {
			{ EV_KEY, BTN_TOUCH, 0 },
			{ EV_SYN, SYN_REPORT, 0 },
		};
		write_events(&vi->in_fd, vi->in_path, end_ev, 2);
		vi->scroll_touch_active = 0;
		vi->wheel_acc_x = 0.0f;
		vi->wheel_acc_y = 0.0f;
	}
}

static uint8_t mod_bit(uint32_t sc)
{
	if (sc >= SDL_SCANCODE_LCTRL && sc <= SDL_SCANCODE_RGUI)
		return (uint8_t)(1u << (sc - SDL_SCANCODE_LCTRL));
	return 0;
}

static void release_held_mods(struct viewer_input *vi)
{
	struct xnu_ev rel[9];
	size_t n = 0;
	for (uint32_t i = 0; i < 8u; i++) {
		if (vi->held_mods & (1u << i)) {
			uint16_t code = map_scancode(SDL_SCANCODE_LCTRL + i, vi->swap_alt_cmd);
			if (code)
				rel[n++] = (struct xnu_ev){ EV_KEY, code, 0 };
		}
	}
	if (n) {
		rel[n++] = (struct xnu_ev){ EV_SYN, SYN_REPORT, 0 };
		write_events(&vi->in_fd, vi->in_path, rel, n);
	}
	vi->held_mods = 0;
}

static void flush_motion(struct viewer_input *vi, int coord_w, int coord_h,
			 int *has_abs, int abs_x, int abs_y,
			 int32_t *rel_dx, int32_t *rel_dy)
{
	struct xnu_ev out[4];
	size_t n = 0;

	if (*rel_dx || *rel_dy) {
		if (*rel_dx)
			out[n++] = (struct xnu_ev){ EV_REL, REL_X, *rel_dx };
		if (*rel_dy)
			out[n++] = (struct xnu_ev){ EV_REL, REL_Y, *rel_dy };
		out[n++] = (struct xnu_ev){ EV_SYN, SYN_REPORT, 0 };
		write_events(&vi->in_fd, vi->in_path, out, n);
		*rel_dx = 0;
		*rel_dy = 0;
		n = 0;
	}
	if (*has_abs) {
		out[n++] = (struct xnu_ev){ EV_ABS, ABS_X, scale_coord(abs_x, coord_w) };
		out[n++] = (struct xnu_ev){ EV_ABS, ABS_Y, scale_coord(abs_y, coord_h) };
		out[n++] = (struct xnu_ev){ EV_SYN, SYN_REPORT, 0 };
		write_events(&vi->in_fd, vi->in_path, out, n);
		*has_abs = 0;
	}
}

/* The keyboard is captured in fullscreen always, in a window when Ctrl+Alt+G asked for it (kbd_grab, kept across
 * fullscreen). Applied again on every window event: a fullscreen change, by us or by the window manager, and a focus
 * change can each leave the compositor's shortcuts inhibitor off. */
static void apply_keyboard_grab(const struct sdl_api *sdl, struct viewer_input *vi)
{
	if (sdl->GetWindowFlags)
		vi->fullscreen = (sdl->GetWindowFlags(vi->win) & SDL_WINDOW_FULLSCREEN_DESKTOP) != 0;
	int grab = vi->fullscreen || vi->kbd_grab;
	int show_grab_title = !vi->fullscreen && vi->kbd_grab;
	if (sdl->SetWindowKeyboardGrab)
		sdl->SetWindowKeyboardGrab(vi->win, grab);
	if (sdl->SetWindowTitle && show_grab_title != vi->title_grab) {
		sdl->SetWindowTitle(vi->win, show_grab_title ? "xnulinux - keyboard captured (Ctrl+Alt+G releases)" : "xnulinux");
		vi->title_grab = show_grab_title;
	}
}

static void handle_event(const struct sdl_api *sdl, const union sdl_event *e, int coord_w, int coord_h,
			 struct viewer_input *vi)
{
	struct xnu_ev out[4];
	size_t n = 0;

	switch (e->type) {
	case SDL_MOUSEMOTION: {
		if (vi->rel_grab) {
			int32_t dx = ev_i32(e, 28);
			int32_t dy = ev_i32(e, 32);
			if (!dx && !dy)
				return;
			if (dx)
				out[n++] = (struct xnu_ev){ EV_REL, REL_X, dx };
			if (dy)
				out[n++] = (struct xnu_ev){ EV_REL, REL_Y, dy };
			out[n++] = (struct xnu_ev){ EV_SYN, SYN_REPORT, 0 };
			break;
		}
		int32_t x = ev_i32(e, 20);
		int32_t y = ev_i32(e, 24);
		out[n++] = (struct xnu_ev){ EV_ABS, ABS_X, scale_coord(x, coord_w) };
		out[n++] = (struct xnu_ev){ EV_ABS, ABS_Y, scale_coord(y, coord_h) };
		out[n++] = (struct xnu_ev){ EV_SYN, SYN_REPORT, 0 };
		break;
	}
	case SDL_MOUSEBUTTONDOWN:
	case SDL_MOUSEBUTTONUP: {
		uint16_t code = map_button(ev_u8(e, 16));
		if (!code)
			return;
		int32_t down = (e->type == SDL_MOUSEBUTTONDOWN) ? 1 : 0;
		if (!vi->rel_grab) {
			int32_t x = ev_i32(e, 20);
			int32_t y = ev_i32(e, 24);
			out[n++] = (struct xnu_ev){ EV_ABS, ABS_X, scale_coord(x, coord_w) };
			out[n++] = (struct xnu_ev){ EV_ABS, ABS_Y, scale_coord(y, coord_h) };
		}
		out[n++] = (struct xnu_ev){ EV_KEY, code, down };
		out[n++] = (struct xnu_ev){ EV_SYN, SYN_REPORT, 0 };
		break;
	}
	case SDL_MOUSEWHEEL: {
		float fx = (float)ev_i32(e, 16);
		float fy = (float)ev_i32(e, 20);
		uint32_t dir = ev_u32(e, 24);
		if (sdl->has_precise_wheel) {
			float px = ev_f32(e, 28);
			float py = ev_f32(e, 32);
			if (px == px && px > -1000.0f && px < 1000.0f && (px != 0.0f || fx == 0.0f))
				fx = px;
			if (py == py && py > -1000.0f && py < 1000.0f && (py != 0.0f || fy == 0.0f))
				fy = py;
		}
		/* The values already follow the host's scrolling direction (libinput applies natural scrolling, and
		 * SDL_MOUSEWHEEL_FLIPPED only reports that it did): pass them on as they are, so the guest scrolls the way
		 * the host does with its own natural scrolling off (com.apple.swipescrolldirection false). Undoing the flip
		 * made a natural-scrolling host scroll the guest the traditional way. */
		(void)dir;
		if (vi->natural_scroll) {
			fx = -fx;
			fy = -fy;
		}
		/* XnuScroll expects Linux hi-res wheel units (3 units/pixel, 120 units = 40 px) bracketed by BTN_TOUCH.
		 * SDL's y is positive up and x positive right; XnuScroll (natural scrolling off in the guest) moves the view
		 * up for a positive REL_WHEEL_HI_RES but left for a positive REL_HWHEEL_HI_RES, so x changes sign. */
		vi->wheel_acc_x -= fx * 120.0f * vi->scroll_scale;
		vi->wheel_acc_y += fy * 120.0f * vi->scroll_scale;
		int32_t wx = (int32_t)vi->wheel_acc_x;
		int32_t wy = (int32_t)vi->wheel_acc_y;
		vi->wheel_acc_x -= (float)wx;
		vi->wheel_acc_y -= (float)wy;
		if (!wx && !wy)
			return;
		if (!vi->scroll_touch_active) {
			out[n++] = (struct xnu_ev){ EV_KEY, BTN_TOUCH, 1 };
			vi->scroll_touch_active = 1;
		}
		vi->last_scroll_ns = monotonic_ns();
		if (wy)
			out[n++] = (struct xnu_ev){ EV_REL, REL_WHEEL_HI_RES, wy };
		if (wx)
			out[n++] = (struct xnu_ev){ EV_REL, REL_HWHEEL_HI_RES, wx };
		out[n++] = (struct xnu_ev){ EV_SYN, SYN_REPORT, 0 };
		break;
	}
	case SDL_KEYDOWN:
	case SDL_KEYUP: {
		if (ev_u8(e, 13) != 0) /* key.repeat */
			return;
		uint32_t sc = ev_u32(e, 16);
		uint16_t mod = ev_u16(e, 24);
		int32_t down = (e->type == SDL_KEYDOWN) ? 1 : 0;

		/* Ctrl+Alt+Q quits: in fullscreen, with the keyboard captured, nothing else closes the viewer. */
		if (down && sc == SDL_SCANCODE_Q && (mod & KMOD_CTRL) && (mod & KMOD_ALT)) {
			release_held_mods(vi);
			g_stop = 1;
			return;
		}
		/* Ctrl+Alt+G captures the keyboard: the desktop's shortcuts (Alt+Tab, Super, ...) go to macOS. Not the
		 * pointer: XnuInput is a tablet (absolute X/Y only, no REL_X/REL_Y), and macOS's pointer is a display
		 * layer that is not in the framebuffer, so a captured pointer would move nothing and show no arrow. */
		if (down && sc == SDL_SCANCODE_G && (mod & KMOD_CTRL) && (mod & KMOD_ALT) && sdl->SetWindowKeyboardGrab) {
			release_held_mods(vi);
			vi->kbd_grab = !vi->kbd_grab;	/* in fullscreen: for the window after it */
			vi->suppress_g_up = 1;
			apply_keyboard_grab(sdl, vi);
			return;
		}
		if (!down && sc == SDL_SCANCODE_G && vi->suppress_g_up) {
			vi->suppress_g_up = 0;
			return;
		}

		if (down && sc == SDL_SCANCODE_F && (mod & KMOD_CTRL) && (mod & KMOD_ALT) &&
		    sdl->SetWindowFullscreen && vi->win) {
			release_held_mods(vi);
			vi->fullscreen = !vi->fullscreen;
			vi->suppress_f_up = 1;
			sdl->SetWindowFullscreen(vi->win, vi->fullscreen ? SDL_WINDOW_FULLSCREEN_DESKTOP : 0u);
			if (!vi->fullscreen && sdl->SetWindowSize)
				sdl->SetWindowSize(vi->win, vi->window_w, vi->window_h);
			apply_keyboard_grab(sdl, vi);
			return;
		}
		if (!down && sc == SDL_SCANCODE_F && vi->suppress_f_up) {
			vi->suppress_f_up = 0;
			return;
		}

		uint8_t mb = mod_bit(sc);
		if (mb)
			vi->held_mods = down ? (uint8_t)(vi->held_mods | mb) : (uint8_t)(vi->held_mods & ~mb);

		uint16_t code = map_scancode(sc, vi->swap_alt_cmd);
		if (!code)
			return;
		out[n++] = (struct xnu_ev){ EV_KEY, code, down };
		out[n++] = (struct xnu_ev){ EV_SYN, SYN_REPORT, 0 };
		break;
	}
	default:
		return;
	}
	write_events(&vi->in_fd, vi->in_path, out, n);
}

static void get_coord_space(const struct sdl_api *sdl, void *win, void *ren,
			    int fb_w, int fb_h, int *out_w, int *out_h)
{
	int w = 0, h = 0;
	sdl->RenderGetLogicalSize(ren, &w, &h);
	if (w <= 0 || h <= 0)
		sdl->GetWindowSize(win, &w, &h);
	*out_w = (w > 0) ? w : fb_w;
	*out_h = (h > 0) ? h : fb_h;
}

static int probe_dev_fb(const char *path, int *fd_out, struct xnu_fb_info *info_out)
{
	int fd = open(path, O_RDONLY | O_CLOEXEC);
	if (fd < 0)
		return -1;
	struct xnu_fb_info info = {0};
	if (fb_get_info(fd, &info) < 0 || info.width == 0 || info.height == 0 || info.size == 0) {
		close(fd);
		return -1;
	}
	*fd_out = fd;
	*info_out = info;
	return 0;
}

static void refresh_fb_map(const char *fb_path, int is_dev_fb, size_t *fb_map_bytes, int *fb_fd, void **fb_map)
{
	if (is_dev_fb) {
		if (*fb_fd < 0) {
			struct xnu_fb_info info = {0};
			if (probe_dev_fb(fb_path, fb_fd, &info) < 0)
				return;
			*fb_map_bytes = (size_t)info.size;
		}
		if (!*fb_map && *fb_map_bytes > 0) {
			void *m = mmap(NULL, *fb_map_bytes, PROT_READ, MAP_SHARED, *fb_fd, 0);
			if (m != MAP_FAILED)
				*fb_map = m;
		}
		return;
	}

	struct stat st;
	if (*fb_fd < 0) {
		*fb_fd = open(fb_path, O_RDONLY | O_CLOEXEC);
		if (*fb_fd < 0)
			return;
	}
	if (fstat(*fb_fd, &st) < 0) {
		if (*fb_map) {
			munmap(*fb_map, *fb_map_bytes);
			*fb_map = NULL;
		}
		close(*fb_fd);
		*fb_fd = -1;
		return;
	}
	if ((size_t)st.st_size < *fb_map_bytes) {
		if (*fb_map) {
			munmap(*fb_map, *fb_map_bytes);
			*fb_map = NULL;
		}
		return;
	}
	if (!*fb_map) {
		void *m = mmap(NULL, *fb_map_bytes, PROT_READ, MAP_SHARED, *fb_fd, 0);
		if (m != MAP_FAILED)
			*fb_map = m;
	}
}

struct dirty_band {
	int y0, y1; /* inclusive row range */
	int x0, x1; /* pixel range [x0, x1) */
};

/* Return 1 if row differs and write tight [x0, x1) changed pixel range, else 0. */
static int row_diff_bounds(const uint8_t *src, const uint8_t *dst, int width, int *x0_out, int *x1_out)
{
	const size_t row_bytes = (size_t)width * 4u;
	if (memcmp(src, dst, row_bytes) == 0)
		return 0;

	const uint64_t *s64 = (const uint64_t *)src;
	const uint64_t *d64 = (const uint64_t *)dst;
	int words = width / 2;
	int lo = 0;
	while (lo < words && s64[lo] == d64[lo])
		lo++;
	int hi = words;
	while (hi > lo && s64[hi - 1] == d64[hi - 1])
		hi--;

	int x0 = lo * 2;
	int x1 = hi * 2;
	if ((width & 1) && memcmp(src + (size_t)(width - 1) * 4u, dst + (size_t)(width - 1) * 4u, 4u) != 0) {
		if (lo == words)
			x0 = width - 1;
		x1 = width;
	}
	if (x0 >= x1) {
		x0 = 0;
		x1 = width;
	}
	*x0_out = x0;
	*x1_out = x1;
	return 1;
}

static int scan_dirty_bands(const uint8_t *src, const uint8_t *shadow, int width, int height,
			    uint32_t stride, struct dirty_band bands[MAX_DIRTY_BANDS])
{
	int nbands = 0;
	for (int y = 0; y < height; y++) {
		size_t off = (size_t)y * (size_t)stride;
		int x0 = 0, x1 = 0;
		if (!row_diff_bounds(src + off, shadow + off, width, &x0, &x1))
			continue;
		if (nbands > 0 && y - bands[nbands - 1].y1 <= DIRTY_BAND_MERGE_GAP) {
			struct dirty_band *b = &bands[nbands - 1];
			b->y1 = y;
			if (x0 < b->x0)
				b->x0 = x0;
			if (x1 > b->x1)
				b->x1 = x1;
		} else if (nbands < MAX_DIRTY_BANDS) {
			bands[nbands++] = (struct dirty_band){ y, y, x0, x1 };
		} else {
			/* Collapse into last band if too fragmented. */
			struct dirty_band *b = &bands[MAX_DIRTY_BANDS - 1];
			b->y1 = y;
			if (x0 < b->x0)
				b->x0 = x0;
			if (x1 > b->x1)
				b->x1 = x1;
		}
	}
	return nbands;
}

static int probe_idle_slice(const uint8_t *src, const uint8_t *shadow, int width, int height,
			    uint32_t stride, int phase)
{
	const size_t row_bytes = (size_t)width * 4u;
	for (int y = phase; y < height; y += 4) {
		size_t off = (size_t)y * (size_t)stride;
		if (memcmp(src + off, shadow + off, row_bytes) != 0)
			return 1;
	}
	return 0;
}

struct fb_watcher_ctx {
	int fb_fd;
	int (*push_event)(union sdl_event *);
	volatile sig_atomic_t remap_needed;
	volatile sig_atomic_t stop_watcher;
};

static void *fb_watcher_thread(void *arg)
{
	struct fb_watcher_ctx *ctx = (struct fb_watcher_ctx *)arg;
	struct pollfd pfd = { .fd = ctx->fb_fd, .events = POLLIN };
	while (!g_stop && !ctx->stop_watcher) {
		int r = poll(&pfd, 1, 200);
		if (r > 0 && (pfd.revents & (POLLIN | POLLHUP))) {
			if (pfd.revents & POLLHUP)
				ctx->remap_needed = 1;
			union sdl_event uev = {0};
			uev.type = SDL_USEREVENT;
			ctx->push_event(&uev);
			/* Wait briefly so the main thread's pread() clears the poll state before we re-poll. */
			struct timespec ts = { 0, 2000000 }; /* 2 ms */
			nanosleep(&ts, NULL);
		}
	}
	return NULL;
}

static void update_guest_cursor(const struct sdl_api *sdl, int fb_fd, void **cur_handle,
				uint8_t *cur_buf, int scale_div)
{
	static uint8_t raw_pixels[FKI_FB_CURSOR_MAX * FKI_FB_CURSOR_MAX * 4];
	struct fki_fb_cursor_req cur = {
		.max_bytes = sizeof(raw_pixels),
		.pixels_ptr = (uint64_t)(uintptr_t)raw_pixels,
	};
	if (!sdl->CreateRGBSurfaceFrom || !sdl->CreateColorCursor || !sdl->SetCursor)
		return;
	if (ioctl(fb_fd, FKI_FB_GET_CURSOR, &cur) < 0)
		return;
	if (!cur.visible || cur.width == 0 || cur.height == 0 ||
	    cur.width > FKI_FB_CURSOR_MAX || cur.height > FKI_FB_CURSOR_MAX) {
		if (sdl->ShowCursor)
			sdl->ShowCursor(cur.visible ? 1 : 0);
		return;
	}
	if (sdl->ShowCursor)
		sdl->ShowCursor(1);
	int w = (int)cur.width, h = (int)cur.height;
	int hx = cur.hot_x, hy = cur.hot_y;
	/* On HiDPI (2x) macOS desktop, the cursor surface is 2x pixels; downsample 2x if Wayland expects 1x cursor points. */
	if (scale_div == 2 && w >= 4 && h >= 4) {
		int dw = w / 2, dh = h / 2;
		for (int y = 0; y < dh; y++) {
			for (int x = 0; x < dw; x++) {
				const uint8_t *p00 = raw_pixels + ((y * 2) * w + (x * 2)) * 4;
				const uint8_t *p01 = raw_pixels + ((y * 2) * w + (x * 2 + 1)) * 4;
				const uint8_t *p10 = raw_pixels + ((y * 2 + 1) * w + (x * 2)) * 4;
				const uint8_t *p11 = raw_pixels + ((y * 2 + 1) * w + (x * 2 + 1)) * 4;
				uint8_t *dst = cur_buf + (y * dw + x) * 4;
				for (int c = 0; c < 4; c++)
					dst[c] = (uint8_t)(((unsigned)p00[c] + p01[c] + p10[c] + p11[c] + 2u) >> 2);
			}
		}
		w = dw; h = dh; hx /= 2; hy /= 2;
	} else {
		memcpy(cur_buf, raw_pixels, (size_t)w * (size_t)h * 4u);
	}
	if (hx < 0) hx = 0;
	if (hx >= w) hx = w - 1;
	if (hy < 0) hy = 0;
	if (hy >= h) hy = h - 1;
	/* Little-endian BGRA8888 masks: R=0x00ff0000, G=0x0000ff00, B=0x000000ff, A=0xff000000 */
	void *surf = sdl->CreateRGBSurfaceFrom(cur_buf, w, h, 32, w * 4,
					       0x00ff0000u, 0x0000ff00u, 0x000000ffu, 0xff000000u);
	if (!surf)
		return;
	void *ncur = sdl->CreateColorCursor(surf, hx, hy);
	sdl->FreeSurface(surf);
	if (!ncur)
		return;
	sdl->SetCursor(ncur);
	if (*cur_handle && sdl->FreeCursor)
		sdl->FreeCursor(*cur_handle);
	*cur_handle = ncur;
}

static int env_truthy(const char *name)
{
	const char *v = getenv(name);
	return v && (v[0] == '1' || v[0] == 't' || v[0] == 'T' || v[0] == 'y' || v[0] == 'Y');
}

static void usage(const char *argv0)
{
	printf("Usage: %s [OPTIONS]\n"
	       "  --fb PATH          Framebuffer device/dump (default: /dev/xnu-fb, fallback: $FB_DUMP or /dev/shm/xnu-fb.raw)\n"
	       "  --input PATH       Input event file (default: $INPUT_IN or /var/tmp/xnu-input)\n"
	       "  --width N          Framebuffer width in pixels (default: auto or 1280)\n"
	       "  --height N         Framebuffer height in pixels (default: auto or 800)\n"
	       "  --fps N            Target refresh rate in Hz (default: 60)\n"
	       "  --fullscreen       Open in desktop fullscreen mode\n"
	       "  --swap-alt-cmd     Swap Alt and Super/Command keys for macOS ergonomics (or $XNU_SWAP_ALT_CMD=1)\n"
	       "  --natural-scroll   Invert mouse wheel direction (or $XNU_NATURAL_SCROLL=1)\n"
	       "  --scroll-scale F   Multiply wheel delta by F (default: 1.0 or $XNU_SCROLL_SCALE)\n"
	       "  --scale-quality Q  SDL render scale quality: 0=nearest, 1=linear, 2=best (default: 1 or $XNU_SCALE_QUALITY)\n"
	       "  -h, --help         Show this help\n"
	       "Keys: Ctrl+Alt+F fullscreen, Ctrl+Alt+G capture the keyboard in a window (always in fullscreen),\n"
	       "      Ctrl+Alt+Q quit\n",
	       argv0);
}

int main(int argc, char **argv)
{
	const char *env_fb = getenv("FB_DUMP");
	const char *fallback_fb = (env_fb && env_fb[0]) ? env_fb : "/dev/shm/xnu-fb.raw";
	const char *fb_path = NULL;
	const char *in_path = getenv("INPUT_IN");
	const char *scale_quality = getenv("XNU_SCALE_QUALITY");
	const char *env_scroll = getenv("XNU_SCROLL_SCALE");
	int width = 1280, height = 800, fps = 120, fullscreen = 0;
	int user_fb = 0, user_width = 0, user_height = 0;
	int swap_alt_cmd = env_truthy("XNU_SWAP_ALT_CMD");
	int natural_scroll = env_truthy("XNU_NATURAL_SCROLL");
	float scroll_scale = (env_scroll && env_scroll[0]) ? (float)atof(env_scroll) : 1.0f;

	/* Default: prefer /dev/xnu-input, fallback to /var/tmp/xnu-input (handled inside open_input). */
	if (in_path && !in_path[0])
		in_path = NULL;
	if (!scale_quality || !scale_quality[0])
		scale_quality = "1";

	for (int i = 1; i < argc; i++) {
		if (!strcmp(argv[i], "-h") || !strcmp(argv[i], "--help")) {
			usage(argv[0]);
			return 0;
		} else if (!strcmp(argv[i], "--fullscreen")) {
			fullscreen = 1;
		} else if (!strcmp(argv[i], "--swap-alt-cmd")) {
			swap_alt_cmd = 1;
		} else if (!strcmp(argv[i], "--natural-scroll")) {
			natural_scroll = 1;
		} else if (!strcmp(argv[i], "--scroll-scale") && i + 1 < argc) {
			scroll_scale = (float)atof(argv[++i]);
		} else if (!strcmp(argv[i], "--scale-quality") && i + 1 < argc) {
			scale_quality = argv[++i];
		} else if (!strcmp(argv[i], "--fb") && i + 1 < argc) {
			fb_path = argv[++i];
			user_fb = 1;
		} else if (!strcmp(argv[i], "--input") && i + 1 < argc) {
			in_path = argv[++i];
		} else if (!strcmp(argv[i], "--width") && i + 1 < argc) {
			width = atoi(argv[++i]);
			user_width = 1;
		} else if (!strcmp(argv[i], "--height") && i + 1 < argc) {
			height = atoi(argv[++i]);
			user_height = 1;
		} else if (!strcmp(argv[i], "--fps") && i + 1 < argc) {
			fps = atoi(argv[++i]);
		} else {
			fprintf(stderr, "unknown or incomplete option: %s\n", argv[i]);
			usage(argv[0]);
			return 2;
		}
	}

	if (width <= 0 || height <= 0 || fps <= 0 || fps > 240) {
		fprintf(stderr, "invalid geometry/fps: %dx%d @ %d Hz\n", width, height, fps);
		return 2;
	}
	if (!(scroll_scale > 0.05f && scroll_scale <= 20.0f))
		scroll_scale = 1.0f;

	int fb_fd = -1;
	int is_dev_fb = 0;
	struct xnu_fb_info fb_info = {0};
	size_t fb_map_bytes = 0;
	uint32_t fb_stride = 0;
	void *fb_map = NULL;

	if (!user_fb) {
		if (probe_dev_fb("/dev/xnu-fb", &fb_fd, &fb_info) == 0) {
			fb_path = "/dev/xnu-fb";
			is_dev_fb = 1;
		} else {
			int wfd = open("/dev/xnu-fb", O_RDONLY | O_CLOEXEC);
			if (wfd >= 0) {
				/* fki.ko is loaded, guest hasn't exported the framebuffer yet: wait via poll() */
				fb_fd = wfd;
				fb_path = "/dev/xnu-fb";
				is_dev_fb = 1;
			} else {
				fb_path = fallback_fb;
			}
		}
	} else {
		struct stat st;
		if (!strcmp(fb_path, "/dev/xnu-fb") || !(stat(fb_path, &st) == 0 && S_ISREG(st.st_mode))) {
			if (probe_dev_fb(fb_path, &fb_fd, &fb_info) == 0) {
				is_dev_fb = 1;
			} else if (!strcmp(fb_path, "/dev/xnu-fb")) {
				int wfd = open("/dev/xnu-fb", O_RDONLY | O_CLOEXEC);
				if (wfd >= 0) {
					fb_fd = wfd;
					is_dev_fb = 1;
				} else {
					fb_path = fallback_fb;
				}
			}
		}
	}

	if (is_dev_fb) {
		if (!user_width && fb_info.width > 0)
			width = (int)fb_info.width;
		if (!user_height && fb_info.height > 0)
			height = (int)fb_info.height;
		fb_stride = fb_info.stride ? fb_info.stride : (uint32_t)width * 4u;
		fb_map_bytes = (size_t)fb_info.size;
		if (fb_map_bytes > 0) {
			fb_map = mmap(NULL, fb_map_bytes, PROT_READ, MAP_SHARED, fb_fd, 0);
			if (fb_map == MAP_FAILED) {
				fprintf(stderr, "mmap(%s): %s\n", fb_path, strerror(errno));
				fb_map = NULL;
			}
		}
	} else {
		fb_stride = (uint32_t)width * 4u;
		fb_map_bytes = (size_t)width * (size_t)height * 4u;
	}

	signal(SIGINT, on_sig);
	signal(SIGTERM, on_sig);
	signal(SIGUSR1, on_usr1);

	struct sdl_api sdl = {0};
	if (load_sdl(&sdl) < 0)
		return 1;

	/*
	 * Prevent SDL2 from inhibiting org.gnome.ScreenSaver over D-Bus every 30 s
	 * (bare Xorg has no GNOME Shell and DPMS/blanking is already disabled via xset).
	 */
	if (sdl.SetHint) {
		sdl.SetHint("SDL_VIDEO_ALLOW_SCREENSAVER", "1");
		sdl.SetHint("SDL_RENDER_SCALE_QUALITY", scale_quality);
	}

	/* sdl2-compat on SDL3 sizes Wayland windows in screen pixels by default and then clamps them to the desktop's
	 * bounds in points: off, the window is sized in points and its pixels follow the output scale (below). */
	setenv("SDL_VIDEO_WAYLAND_SCALE_TO_DISPLAY", "0", 0);
	/* SDL's own escape hatch: Alt+Tab in a fullscreen window that has the keyboard minimizes the window (the desktop
	 * then activates the window before it), so Alt+Tab never reached macOS in fullscreen. Ctrl+Alt+F and Ctrl+Alt+Q
	 * are the ways out here. */
	setenv("SDL_ALLOW_ALT_TAB_WHILE_GRABBED", "0", 0);
	if (sdl.Init(SDL_INIT_VIDEO) != 0) {
		fprintf(stderr, "SDL_Init: %s\n", sdl.GetError());
		dlclose(sdl.lib);
		return 1;
	}
	if (sdl.EnableScreenSaver)
		sdl.EnableScreenSaver();
	/* SDL2 enables text input (Wayland zwp_text_input_v3) by default, which activates
	 * host IMEs like fcitx5, shows the IME popup, and swallows keys in non-Latin mode.
	 * Stopping text input keeps raw scancodes going straight to macOS and preserves
	 * the host's per-app IME state when switching away and back. */
	if (sdl.StopTextInput)
		sdl.StopTextInput();

	int win_x = SDL_WINDOWPOS_UNDEFINED, win_y = SDL_WINDOWPOS_UNDEFINED;
	int win_w = width, win_h = height;
	struct sdl_display_mode dm = {0};
	if (fullscreen && sdl.GetDesktopDisplayMode && sdl.GetDesktopDisplayMode(0, &dm) == 0 &&
	    dm.w > 0 && dm.h > 0) {
		win_x = 0;
		win_y = 0;
		win_w = dm.w;
		win_h = dm.h;
	}

	/* Not borderless in fullscreen: a borderless window asks for client-side decorations, and nothing draws them once
	 * Ctrl+Alt+F has left fullscreen. */
	uint32_t win_flags = SDL_WINDOW_SHOWN | SDL_WINDOW_ALLOW_HIGHDPI | SDL_WINDOW_RESIZABLE |
			     (fullscreen ? SDL_WINDOW_FULLSCREEN_DESKTOP : 0u);
	void *win = sdl.CreateWindow("xnulinux", win_x, win_y, win_w, win_h, win_flags);
	if (!win) {
		fprintf(stderr, "SDL_CreateWindow: %s\n", sdl.GetError());
		sdl.Quit();
		dlclose(sdl.lib);
		return 1;
	}
	if (sdl.StopTextInput)
		sdl.StopTextInput();
	if (fullscreen) {
		if (sdl.SetWindowPosition)
			sdl.SetWindowPosition(win, 0, 0);
		if (sdl.SetWindowSize && dm.w > 0 && dm.h > 0)
			sdl.SetWindowSize(win, dm.w, dm.h);
	}

	void *ren = sdl.CreateRenderer(win, -1, SDL_RENDERER_ACCELERATED | SDL_RENDERER_PRESENTVSYNC);
	if (!ren)
		ren = sdl.CreateRenderer(win, -1, 0);
	if (!ren) {
		fprintf(stderr, "SDL_CreateRenderer: %s\n", sdl.GetError());
		sdl.DestroyWindow(win);
		sdl.Quit();
		dlclose(sdl.lib);
		return 1;
	}
	sdl.RenderSetLogicalSize(ren, width, height);
	/* A scaled desktop (Wayland output scale 1.85, say) gives the window more pixels than points: size the window so
	 * that one guest pixel is one screen pixel, not one point (a 2560x1600 guest would not fit on the screen). */
	/* That size is also the one to come back to from fullscreen: a --fullscreen start has no window size of its own
	 * (it would leave fullscreen at the screen's size). */
	int pt_w = 0, pt_h = 0, px_w = 0, px_h = 0, window_w = width, window_h = height;
	sdl.GetWindowSize(win, &pt_w, &pt_h);
	if (sdl.GetRendererOutputSize && sdl.GetRendererOutputSize(ren, &px_w, &px_h) == 0 && pt_w > 0 && px_w > pt_w) {
		window_w = (int)((int64_t)width * pt_w / px_w);
		window_h = (int)((int64_t)height * pt_w / px_w);
	}
	if (!fullscreen && sdl.SetWindowSize && (window_w != pt_w || window_h != pt_h))
		sdl.SetWindowSize(win, window_w, window_h);

	void *tex = sdl.CreateTexture(ren, SDL_PIXELFORMAT_ARGB8888, SDL_TEXTUREACCESS_STREAMING, width, height);
	if (!tex) {
		fprintf(stderr, "SDL_CreateTexture: %s\n", sdl.GetError());
		sdl.DestroyRenderer(ren);
		sdl.DestroyWindow(win);
		sdl.Quit();
		dlclose(sdl.lib);
		return 1;
	}

	struct viewer_input vi = {
		.in_fd = open_input(in_path),
		.in_path = in_path,
		.win = win,
		.fullscreen = fullscreen,
		.rel_grab = 0,
		.suppress_g_up = 0,
		.suppress_f_up = 0,
		.swap_alt_cmd = swap_alt_cmd,
		.natural_scroll = natural_scroll,
		.scroll_scale = scroll_scale,
		.wheel_acc_x = 0.0f,
		.wheel_acc_y = 0.0f,
		.held_mods = 0,
		.window_w = window_w,
		.window_h = window_h,
	};
	apply_keyboard_grab(&sdl, &vi);

	const uint64_t period_ns = 1000000000ULL / (uint64_t)fps;
	uint64_t next_frame_ns = monotonic_ns();
	uint64_t last_seq = fb_info.seq;
	uint64_t last_cursor_seq = 0;
	int fb_dirty_event = 1;
	void *guest_cursor = NULL;
	uint8_t *cursor_buf = malloc(FKI_FB_CURSOR_MAX * FKI_FB_CURSOR_MAX * 4);
	pthread_t watcher_tid;
	int watcher_started = 0;
	struct fb_watcher_ctx watcher_ctx = { .fb_fd = fb_fd, .push_event = sdl.PushEvent };
	if (is_dev_fb && fb_fd >= 0 && sdl.PushEvent &&
	    pthread_create(&watcher_tid, NULL, fb_watcher_thread, &watcher_ctx) == 0)
		watcher_started = 1;
	/* Only enable pure event-driven idle once the guest actually increments fb_info.seq via fki_fb_notify(). */
	int use_fb_events = (watcher_started && fb_info.seq > 0);
	uint8_t *shadow = NULL;
	size_t shadow_bytes = 0;
	int force_full = 1;
	int hot_frames = HOT_FRAMES_AFTER_EVENT;
	int idle_phase = 0;
	int coord_w = width, coord_h = height;
	int need_coord_refresh = 1;
	int has_pending_ev = 0;
	union sdl_event pending_ev;

	while (!g_stop) {
		if (need_coord_refresh) {
			get_coord_space(&sdl, win, ren, width, height, &coord_w, &coord_h);
			need_coord_refresh = 0;
		}

		int has_abs = 0, abs_x = 0, abs_y = 0;
		int32_t rel_dx = 0, rel_dy = 0;
		int got_input = 0;
		union sdl_event ev;
		for (;;) {
			if (has_pending_ev) {
				ev = pending_ev;
				has_pending_ev = 0;
			} else if (!sdl.PollEvent(&ev)) {
				break;
			}
			if (ev.type == SDL_QUIT) {
				g_stop = 1;
				break;
			}
			if (ev.type == SDL_USEREVENT) {
				fb_dirty_event = 1;
				continue;
			}
			if (ev.type == SDL_WINDOWEVENT) {
				uint8_t wev = ev_u8(&ev, 12);
				if (wev == SDL_WINDOWEVENT_FOCUS_LOST) {
					flush_motion(&vi, coord_w, coord_h, &has_abs, abs_x, abs_y, &rel_dx, &rel_dy);
					release_held_mods(&vi);
				}
				if (wev == SDL_WINDOWEVENT_EXPOSED ||
				    wev == SDL_WINDOWEVENT_RESIZED ||
				    wev == SDL_WINDOWEVENT_SIZE_CHANGED) {
					force_full = 1;
					need_coord_refresh = 1;
				}
				apply_keyboard_grab(&sdl, &vi);
				continue;
			}
			got_input = 1;
			if (ev.type == SDL_MOUSEMOTION) {
				if (vi.rel_grab) {
					rel_dx += ev_i32(&ev, 28);
					rel_dy += ev_i32(&ev, 32);
				} else {
					abs_x = ev_i32(&ev, 20);
					abs_y = ev_i32(&ev, 24);
					has_abs = 1;
				}
				continue;
			}
			flush_motion(&vi, coord_w, coord_h, &has_abs, abs_x, abs_y, &rel_dx, &rel_dy);
			handle_event(&sdl, &ev, coord_w, coord_h, &vi);
		}
		flush_motion(&vi, coord_w, coord_h, &has_abs, abs_x, abs_y, &rel_dx, &rel_dy);
		if (got_input)
			hot_frames = HOT_FRAMES_AFTER_EVENT;
		if (g_stop)
			break;
		if (g_reopen_fki) {
			/* SIGUSR1 from xnulinux-boot.sh: temporarily release /dev/xnu-fb & /dev/xnu-input so fki.ko can reload. */
			g_reopen_fki = 0;
			if (watcher_started) {
				watcher_ctx.stop_watcher = 1;
				pthread_join(watcher_tid, NULL);
				watcher_started = 0;
				watcher_ctx.stop_watcher = 0;
			}
			if (fb_map) {
				munmap(fb_map, fb_map_bytes);
				fb_map = NULL;
			}
			fb_map_bytes = 0;
			if (fb_fd >= 0) {
				close(fb_fd);
				fb_fd = -1;
			}
			if (vi.in_fd >= 0) {
				close(vi.in_fd);
				vi.in_fd = -1;
			}
			use_fb_events = 0;
			last_seq = 0;
			for (int tries = 0; tries < 50 && !g_stop; tries++) {
				struct timespec ts = { 0, 100000000 }; /* 100 ms */
				nanosleep(&ts, NULL);
				if (tries >= 5 && is_dev_fb) {
					int nfd = open(fb_path, O_RDONLY | O_CLOEXEC);
					if (nfd >= 0) {
						fb_fd = nfd;
						break;
					}
				}
			}
			vi.in_fd = open_input(vi.in_path);
			if (is_dev_fb && fb_fd >= 0 && sdl.PushEvent) {
				watcher_ctx.fb_fd = fb_fd;
				watcher_ctx.remap_needed = 1;
				if (pthread_create(&watcher_tid, NULL, fb_watcher_thread, &watcher_ctx) == 0)
					watcher_started = 1;
			}
			force_full = 1;
			fb_dirty_event = 1;
			continue;
		}

		uint64_t now = monotonic_ns();
		end_scroll_gesture_if_idle(&vi, now);
		int due = use_fb_events ? (fb_dirty_event || force_full) : (now >= next_frame_ns);
		if (due && (!use_fb_events || now >= next_frame_ns || force_full)) {
			fb_dirty_event = 0;
			next_frame_ns += period_ns;
			if (now >= next_frame_ns + period_ns)
				next_frame_ns = now + period_ns;

			int seq_changed = 0;
			if (is_dev_fb && fb_fd >= 0) {
				if (watcher_ctx.remap_needed) {
					watcher_ctx.remap_needed = 0;
					if (fb_map) {
						munmap(fb_map, fb_map_bytes);
						fb_map = NULL;
					}
					force_full = 1;
				}
				if (fb_get_info(fb_fd, &fb_info) == 0 && fb_info.size > 0) {
					if (watcher_started && fb_info.seq > 0)
						use_fb_events = 1;
					if (fb_info.seq != last_seq) {
						last_seq = fb_info.seq;
						seq_changed = 1;
						hot_frames = HOT_FRAMES_AFTER_EVENT;
					}
					if (fb_info.cursor_seq && fb_info.cursor_seq != last_cursor_seq) {
						last_cursor_seq = fb_info.cursor_seq;
						if (cursor_buf)
							update_guest_cursor(&sdl, fb_fd, &guest_cursor, cursor_buf,
								    (int)fb_info.width >= 2000 ? 2 : 1);
					}
					uint32_t new_stride = fb_info.stride ? fb_info.stride : (uint32_t)width * 4u;
					if ((size_t)fb_info.size != fb_map_bytes) {
						if (fb_map) {
							munmap(fb_map, fb_map_bytes);
							fb_map = NULL;
						}
						fb_map_bytes = (size_t)fb_info.size;
						force_full = 1;
					}
					fb_stride = new_stride;
					if (!user_width && !user_height && fb_info.width > 0 && fb_info.height > 0 &&
					    ((int)fb_info.width != width || (int)fb_info.height != height)) {
						width = (int)fb_info.width;
						height = (int)fb_info.height;
						void *new_tex = sdl.CreateTexture(ren, SDL_PIXELFORMAT_ARGB8888,
										  SDL_TEXTUREACCESS_STREAMING, width, height);
						if (new_tex) {
							sdl.DestroyTexture(tex);
							tex = new_tex;
							sdl.RenderSetLogicalSize(ren, width, height);
							need_coord_refresh = 1;
							force_full = 1;
						}
					}
				} else {
					/* Guest stopped / unexported: release refcounted framebuffer pages immediately. */
					if (fb_map) {
						munmap(fb_map, fb_map_bytes);
						fb_map = NULL;
					}
					fb_map_bytes = 0;
					use_fb_events = 0;
					last_seq = 0;
					force_full = 1;
				}
			}

			refresh_fb_map(fb_path, is_dev_fb, &fb_map_bytes, &fb_fd, &fb_map);
			if (fb_map && fb_map_bytes >= (size_t)height * (size_t)fb_stride) {
				if (shadow_bytes != fb_map_bytes) {
					uint8_t *ns = realloc(shadow, fb_map_bytes);
					if (ns) {
						shadow = ns;
						shadow_bytes = fb_map_bytes;
					} else {
						free(shadow);
						shadow = NULL;
						shadow_bytes = 0;
					}
					force_full = 1;
				}

				const uint8_t *src = (const uint8_t *)fb_map;
				struct dirty_band bands[MAX_DIRTY_BANDS];
				int nbands = 0;

				if (force_full || !shadow) {
					bands[0] = (struct dirty_band){ 0, height - 1, 0, width };
					nbands = 1;
				} else if (use_fb_events) {
					if (seq_changed)
						nbands = scan_dirty_bands(src, shadow, width, height, fb_stride, bands);
				} else if (hot_frames > 0 || seq_changed) {
					nbands = scan_dirty_bands(src, shadow, width, height, fb_stride, bands);
					if (nbands > 0)
						hot_frames = HOT_FRAMES_AFTER_EVENT;
					else if (hot_frames > 0)
						hot_frames--;
				} else {
					/*
					 * Idle mode: sample 1/4 of rows per tick (interleaved) to cut idle
					 * memory bandwidth 4x. On any single changed pixel, promote immediately
					 * to a full dirty-band scan in the same frame and re-arm 60 Hz hot scan.
					 */
					if (probe_idle_slice(src, shadow, width, height, fb_stride, idle_phase)) {
						nbands = scan_dirty_bands(src, shadow, width, height, fb_stride, bands);
						hot_frames = HOT_FRAMES_AFTER_EVENT;
					}
					idle_phase = (idle_phase + 1) & 3;
				}

				if (nbands > 0) {
					for (int bi = 0; bi < nbands; bi++) {
						int y0 = bands[bi].y0;
						int y1 = bands[bi].y1;
						int x0 = bands[bi].x0;
						int x1 = bands[bi].x1;
						size_t span_bytes = (size_t)(x1 - x0) * 4u;
						size_t x_byte = (size_t)x0 * 4u;
						if (shadow) {
							for (int y = y0; y <= y1; y++) {
								size_t off = (size_t)y * (size_t)fb_stride + x_byte;
								memcpy(shadow + off, src + off, span_bytes);
							}
						}
						struct sdl_rect rect = { x0, y0, x1 - x0, y1 - y0 + 1 };
						sdl.UpdateTexture(tex, &rect,
								  src + (size_t)y0 * (size_t)fb_stride + x_byte,
								  (int)fb_stride);
					}
					if (force_full)
						sdl.RenderClear(ren);
					sdl.RenderCopy(ren, tex, NULL, NULL);
					sdl.RenderPresent(ren);
					force_full = 0;
				}
			}
		}

		now = monotonic_ns();
		if (use_fb_events && !fb_dirty_event && !force_full) {
			int wait_ms = vi.scroll_touch_active ? 20 : 250;
			if (sdl.WaitEventTimeout) {
				if (sdl.WaitEventTimeout(&pending_ev, wait_ms))
					has_pending_ev = 1;
			} else {
				sdl.Delay((uint32_t)wait_ms);
			}
		} else if (now < next_frame_ns) {
			uint64_t rem_ns = next_frame_ns - now;
			int rem_ms = (int)(rem_ns / 1000000ULL);
			if (sdl.WaitEventTimeout && rem_ms > 0) {
				if (sdl.WaitEventTimeout(&pending_ev, rem_ms))
					has_pending_ev = 1;
			} else if (rem_ms > 0) {
				if (rem_ms > 2)
					rem_ms = 2;
				sdl.Delay((uint32_t)rem_ms);
			} else {
				struct timespec ts = { 0, (long)rem_ns };
				nanosleep(&ts, NULL);
			}
		}
	}

	if (watcher_started)
		pthread_join(watcher_tid, NULL);
	if (guest_cursor && sdl.FreeCursor)
		sdl.FreeCursor(guest_cursor);
	free(cursor_buf);
	release_held_mods(&vi);
	free(shadow);

	if (fb_map)
		munmap(fb_map, fb_map_bytes);
	if (fb_fd >= 0)
		close(fb_fd);
	if (vi.in_fd >= 0)
		close(vi.in_fd);
	sdl.DestroyTexture(tex);
	sdl.DestroyRenderer(ren);
	sdl.DestroyWindow(win);
	sdl.Quit();
	dlclose(sdl.lib);
	return 0;
}
