// SPDX-License-Identifier: GPL-2.0-only
/*
 * Local 60 Hz SDL2 framebuffer viewer + HID input forwarder for hosted macOS.
 * Uses dlopen("libSDL2-2.0.so.0") so it compiles with plain cc ... -ldl (no libsdl2-dev).
 *
 * Build:
 *   cc -O2 -Wall -Wextra -o xnu-sdl-viewer xnu-sdl-viewer.c -ldl
 */
#define _POSIX_C_SOURCE 200809L
#include <dirent.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/input.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

/* /dev/xnu-fb (fki-ko/fki_fb.c): read() gives struct fki_fb_info (32 bytes legacy, 48 bytes with seq/cursor_seq,
 * 72 bytes with live guest cursor position, or 88 bytes with zero-copy IOSurface slot info); poll() sleeps until a new
 * frame, cursor change, or slot invalidation arrives. */
#define FKI_FB_SLOTS 8
#define FKI_FB_SLOT_STRIDE (64UL << 20)
struct xnu_fb_info {
	uint32_t width, height, stride, flags;
	uint64_t size, seq, cursor_seq, cursor_pos_seq;
	int32_t cursor_x, cursor_y;
	uint32_t cursor_visible, has_cursor_pos;
	int32_t active_slot;
	uint32_t active_offset;
	uint64_t active_gen;
};
struct fki_fb_info {
	uint32_t magic, width, height, stride, format, reserved;
	uint64_t size;
	uint64_t seq;
	uint64_t cursor_seq;
	uint64_t cursor_pos_seq;
	int32_t cursor_x, cursor_y;
	uint32_t cursor_visible, cursor_pad;
	int32_t active_slot;
	uint32_t active_offset;
	uint64_t active_gen;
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
/* this program shows WindowServer's surfaces itself: counted at least every 200 ms, XnuDisplay names them instead of
 * copying each frame into the framebuffer (fki_fb_export_ctl in fki-ko/fki.h) */
#define FKI_FB_BEAT _IO('F', 2)

static int fb_get_info(int fd, struct xnu_fb_info *info)
{
	struct fki_fb_info fi = {0};
	ssize_t n = pread(fd, &fi, sizeof(fi), 0);
	if (n < 32 || fi.magic != FKI_FB_MAGIC)
		return -1;
	*info = (struct xnu_fb_info){
		.width = fi.width,
		.height = fi.height,
		.stride = fi.stride,
		.flags = 0,
		.size = fi.size,
		.seq = n >= 40 ? fi.seq : 0,
		.cursor_seq = n >= 48 ? fi.cursor_seq : 0,
		.cursor_pos_seq = n >= 56 ? fi.cursor_pos_seq : 0,
		.cursor_x = n >= 64 ? fi.cursor_x : 0,
		.cursor_y = n >= 64 ? fi.cursor_y : 0,
		.cursor_visible = n >= 68 ? fi.cursor_visible : 1u,
		.has_cursor_pos = n >= 68 ? 1u : 0u,
		.active_slot = n >= 88 ? fi.active_slot : -1,
		.active_offset = n >= 88 ? fi.active_offset : 0u,
		.active_gen = n >= 88 ? fi.active_gen : 0u,
	};
	return 0;
}

static void unmap_zc_slots(void *maps[FKI_FB_SLOTS], size_t sizes[FKI_FB_SLOTS], uint64_t gens[FKI_FB_SLOTS])
{
	for (int s = 0; s < FKI_FB_SLOTS; s++) {
		if (maps[s]) {
			munmap(maps[s], sizes[s]);
			maps[s] = NULL;
		}
		sizes[s] = 0;
		gens[s] = 0;
	}
}

/* SDL2 ABI constants (from SDL2 2.x headers, stable across 2.0..2.30). */
#define SDL_INIT_VIDEO                0x00000020u
#define SDL_WINDOWPOS_UNDEFINED       0x1fff0000
#define SDL_WINDOWPOS_CENTERED        0x2fff0000
#define SDL_WINDOW_SHOWN              0x00000004u
#define SDL_WINDOW_BORDERLESS         0x00000010u
#define SDL_WINDOW_RESIZABLE          0x00000020u
#define SDL_WINDOW_MAXIMIZED          0x00000080u
#define SDL_WINDOW_INPUT_FOCUS        0x00000200u
#define SDL_WINDOW_FULLSCREEN_DESKTOP 0x00001001u
#define SDL_WINDOW_ALLOW_HIGHDPI      0x00002000u
#define SDL_RENDERER_ACCELERATED      0x00000002u
#define SDL_RENDERER_PRESENTVSYNC     0x00000004u
#define SDL_PIXELFORMAT_ARGB8888      0x16362004u /* little-endian [B, G, R, A] */
#define SDL_TEXTUREACCESS_STREAMING   1
#define SDL_BLENDMODE_BLEND           1

#define SDL_QUIT                      0x100u
#define SDL_WINDOWEVENT               0x200u
#define SDL_KEYDOWN                   0x300u
#define SDL_KEYUP                     0x301u
#define SDL_MOUSEMOTION               0x400u
#define SDL_MOUSEBUTTONDOWN           0x401u
#define SDL_MOUSEBUTTONUP             0x402u
#define SDL_MOUSEWHEEL                0x403u
#define SDL_FINGERDOWN                0x700u
#define SDL_FINGERUP                  0x701u
#define SDL_FINGERMOTION              0x702u
#define SDL_TOUCH_MOUSEID             0xffffffffu /* mouse events SDL synthesizes from touches */
#define SDL_USEREVENT                 0x8000u

#define SDL_WINDOWEVENT_EXPOSED       3u
#define SDL_WINDOWEVENT_RESIZED       5u
#define SDL_WINDOWEVENT_SIZE_CHANGED  6u
#define SDL_WINDOWEVENT_ENTER         10u
#define SDL_WINDOWEVENT_LEAVE         11u
#define SDL_WINDOWEVENT_FOCUS_GAINED  12u
#define SDL_WINDOWEVENT_FOCUS_LOST    13u

#define SDL_BUTTON_LEFT               1
#define SDL_BUTTON_MIDDLE             2
#define SDL_BUTTON_RIGHT              3
#define SDL_BUTTON_X1                 4
#define SDL_BUTTON_X2                 5
#define SDL_MOUSEWHEEL_FLIPPED        1u
#define SDL_SCANCODE_F                9u
#define SDL_SCANCODE_G                10u
#define SDL_SCANCODE_P                19u
#define SDL_SCANCODE_Q                20u
#define SDL_SCANCODE_S                22u
#define SDL_SCANCODE_PRINTSCREEN      70u
#define SDL_SCANCODE_RIGHT            79u
#define SDL_SCANCODE_LEFT             80u
#define SDL_SCANCODE_DOWN             81u
#define SDL_SCANCODE_UP               82u
#define SDL_SCANCODE_F20              111u
#define SDL_SCANCODE_MUTE             127u
#define SDL_SCANCODE_LCTRL            224u
#define SDL_SCANCODE_LSHIFT           225u
#define SDL_SCANCODE_LALT             226u
#define SDL_SCANCODE_LGUI             227u
#define SDL_SCANCODE_RCTRL            228u
#define SDL_SCANCODE_RSHIFT           229u
#define SDL_SCANCODE_RALT             230u
#define SDL_SCANCODE_RGUI             231u
#define SDL_SCANCODE_AUDIONEXT        258u
#define SDL_SCANCODE_AUDIOPREV        259u
#define SDL_SCANCODE_AUDIOSTOP        260u
#define SDL_SCANCODE_AUDIOPLAY        261u
#define SDL_SCANCODE_AUDIOMUTE        262u
#define SDL_SCANCODE_CALCULATOR       266u
#define SDL_SCANCODE_BRIGHTNESSDOWN   275u
#define SDL_SCANCODE_BRIGHTNESSUP     276u
#define SDL_SCANCODE_DISPLAYSWITCH    277u
#define KMOD_SHIFT                    0x0003u
#define KMOD_CTRL                     0x00c0u
#define KMOD_ALT                      0x0300u
#define KMOD_GUI                      0x0c00u
#define SDL_SYSWM_WAYLAND             6u

/* Trackpad MT2 logical range matching kexts/XnuInput/XnuInput.cpp. */
#define XNU_MT2_MAX_X 8134
#define XNU_MT2_MAX_Y 5206
#define XNU_BTN_TRACKPAD 0x100u /* BTN_0: clickpad physical button */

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

struct sdl_syswm_info {
	struct sdl_version version;
	uint32_t subsystem;
	union {
		struct {
			void *display;
			void *surface;
			void *shell_surface;
			void *egl_window;
			void *xdg_surface;
			void *xdg_toplevel;
			void *xdg_popup;
			void *xdg_positioner;
		} wl;
		uint8_t dummy[64];
	} info;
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

static inline int64_t ev_i64(const union sdl_event *e, size_t off)
{
	int64_t v;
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
	int (*SetTextureBlendMode)(void *texture, int blendMode);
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
	int (*GetWindowWMInfo)(void *window, struct sdl_syswm_info *info);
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

/* SIGUSR2: the touchpad thread logs its state. Send it to the viewer only (pkill -USR2 -x xnu-sdl-viewer): mac-gui
 * has no handler for it and dies. */
static volatile sig_atomic_t g_tp_dump;
static int g_tp_wake_fd = -1;

static void on_usr2(int sig)
{
	(void)sig;
	g_tp_dump = 1;
	if (g_tp_wake_fd >= 0) {
		char c = 2;
		ssize_t r = write(g_tp_wake_fd, &c, 1);
		(void)r;
	}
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
	*(void **)(&s->SetTextureBlendMode) = dlsym(s->lib, "SDL_SetTextureBlendMode");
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
	*(void **)(&s->GetWindowWMInfo) = dlsym(s->lib, "SDL_GetWindowWMInfo");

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

static pthread_mutex_t g_in_lock = PTHREAD_MUTEX_INITIALIZER;
/* Between SIGUSR1 and the reopening no thread may open /dev/xnu-input again: fki.ko could not be unloaded. Under
 * g_in_lock. What is written meanwhile is dropped, the guest it was for has ended. */
static int g_in_released;

static void write_events(int *in_fd, const char *in_path, const struct xnu_ev *evs, size_t count)
{
	if (!count)
		return;
	pthread_mutex_lock(&g_in_lock);
	if (g_in_released) {
		pthread_mutex_unlock(&g_in_lock);
		return;
	}
	if (*in_fd < 0) {
		*in_fd = open_input(in_path);
		if (*in_fd < 0) {
			pthread_mutex_unlock(&g_in_lock);
			return;
		}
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
	pthread_mutex_unlock(&g_in_lock);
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
	int win_focused;
	int enter_motion_pending; /* next SDL_MOUSEMOTION is the synthetic one from wl_pointer.enter */
	int wl_hotkeys_active;
	int rel_grab;
	int kbd_grab;
	void *ren;	/* for the guest's and the screen's size when Ctrl+Alt+F leaves fullscreen */
	int user_w, user_h;	/* the window's size, in points, from --window-size or resizing by hand; 0: the default size */
	int unplaced;	/* started fullscreen and not left it yet: KWin has no position for the window */
	int auto_w, auto_h;	/* the size the viewer gave the window last: another one means it was resized by hand */
	int title_grab;
	int suppress_g_up;
	int suppress_f_up;
	uint32_t suppress_kwin_up;	/* scancode of a Ctrl+Alt+arrow sent to KWin, whose release macOS must not see either */
	int swap_alt_cmd;
	int natural_scroll;
	float scroll_scale;
	float wheel_acc_x;
	float wheel_acc_y;
	int scroll_touch_active;
	uint64_t last_scroll_ns;
	uint8_t held_mods; /* bits 0..7: LCTRL, LSHIFT, LALT, LGUI, RCTRL, RSHIFT, RALT, RGUI */
	uint8_t held_buttons; /* bits 0..2: BTN_LEFT, BTN_RIGHT, BTN_MIDDLE sent down to the guest through SDL */
	uint8_t held_media; /* bits 0..3: KEY_PLAYPAUSE, KEY_NEXTSONG, KEY_PREVIOUSSONG, KEY_STOPCD sent down to the guest */
	uint32_t mod_down_ms; /* SDL timestamp of the last modifier press, to tell a firmware chord from a typed one */
};

/* ---- Touchscreen (on unless XNU_TOUCHSCREEN=0): SDL finger events -> XnuInput's HID touchscreen ----
 * Each finger is a contact in the guest's touchscreen, as ABS_MT_* under XNU_EV_TOUCHSCREEN (kexts/XnuInput), in the
 * guest's 0..32767 screen space; SDL's normalized finger position spans the window as the guest's screen does. The mouse
 * events SDL synthesizes from touches are dropped, so a touch is not also a click. */
#define XNU_EV_TOUCHSCREEN 0x1e
#define TS_MAX_SLOTS 10
static int g_touchscreen;
static volatile sig_atomic_t g_ts_grabbed;	/* the touchscreen grab thread holds the device (set by that thread) */
static volatile sig_atomic_t g_ts_grab_changes;	/* bumped by that thread each time it lifted every guest contact */
static int64_t g_ts_finger[TS_MAX_SLOTS];
static int g_ts_used[TS_MAX_SLOTS];
static int32_t g_ts_next_id;

static inline int64_t ev_i64(const union sdl_event *e, size_t off);

static int32_t ts_coord(float v)
{
	if (!(v > 0.0f))
		return 0;
	if (v >= 1.0f)
		return 32767;
	return (int32_t)(v * 32767.0f + 0.5f);
}

/* 1 when the event is the touchscreen's: a finger, or a mouse event SDL made from one (then dropped). */
static int ts_handle_event(struct viewer_input *vi, const union sdl_event *e)
{
	if (e->type == SDL_MOUSEMOTION || e->type == SDL_MOUSEBUTTONDOWN || e->type == SDL_MOUSEBUTTONUP)
		return ev_u32(e, 12) == SDL_TOUCH_MOUSEID;
	if (e->type != SDL_FINGERDOWN && e->type != SDL_FINGERUP && e->type != SDL_FINGERMOTION)
		return 0;
	/* The grab thread lifts every guest contact when it takes or gives back the device, these included: a finger
	 * that was down through SDL when the window went fullscreen gets no SDL up (KWin cancels it), so forget them. */
	static sig_atomic_t seen_changes;
	if (seen_changes != g_ts_grab_changes) {
		seen_changes = g_ts_grab_changes;
		memset(g_ts_used, 0, sizeof(g_ts_used));
	}
	if (g_ts_grabbed)
		return 1;
	int64_t finger = ev_i64(e, 16);
	int slot = -1;
	for (int i = 0; i < TS_MAX_SLOTS; i++)
		if (g_ts_used[i] && g_ts_finger[i] == finger)
			slot = i;
	if (slot < 0) {
		if (e->type != SDL_FINGERDOWN)
			return 1;
		for (int i = 0; i < TS_MAX_SLOTS && slot < 0; i++)
			if (!g_ts_used[i])
				slot = i;
		if (slot < 0)
			return 1;	/* more fingers than contacts: this one is not passed on */
	}
	if (e->type == SDL_FINGERDOWN && getenv("XNU_TS_DEBUG"))
		fprintf(stderr, "xnu-sdl-viewer: finger %lld down at %.4f,%.4f (slot %d)\n", (long long)finger, ev_f32(e, 24),
			ev_f32(e, 28), slot);
	struct xnu_ev out[5];
	size_t n = 0;
	out[n++] = (struct xnu_ev){ XNU_EV_TOUCHSCREEN, ABS_MT_SLOT, slot };
	if (e->type == SDL_FINGERUP) {
		g_ts_used[slot] = 0;
		out[n++] = (struct xnu_ev){ XNU_EV_TOUCHSCREEN, ABS_MT_TRACKING_ID, -1 };
	} else {
		if (!g_ts_used[slot]) {
			g_ts_used[slot] = 1;
			g_ts_finger[slot] = finger;
			out[n++] = (struct xnu_ev){ XNU_EV_TOUCHSCREEN, ABS_MT_TRACKING_ID, g_ts_next_id++ & 0xffff };
		}
		out[n++] = (struct xnu_ev){ XNU_EV_TOUCHSCREEN, ABS_MT_POSITION_X, ts_coord(ev_f32(e, 24)) };
		out[n++] = (struct xnu_ev){ XNU_EV_TOUCHSCREEN, ABS_MT_POSITION_Y, ts_coord(ev_f32(e, 28)) };
	}
	out[n++] = (struct xnu_ev){ EV_SYN, SYN_REPORT, 0 };
	write_events(&vi->in_fd, vi->in_path, out, n);
	return 1;
}

/* The keyboard's firmware sends some function keys as a chord (F1 = Super+P, F2 = Super+Shift+S), modifiers and key
 * in one HID report, so they reach the viewer within a millisecond or two. A person typing the same chord holds the
 * modifier well before the key; only the near-simultaneous one is the function key, the typed one goes to macOS. */
#define FIRMWARE_CHORD_MS 30u

static int firmware_chord(const struct viewer_input *vi, uint32_t ts_ms)
{
	return (uint32_t)(ts_ms - vi->mod_down_ms) <= FIRMWARE_CHORD_MS;
}

/* ---- Raw evdev touchpad passthrough (Linux MT Protocol B -> XnuInput MT2) ---- */

#define TP_MAX_SLOTS 10

#ifndef MT_TOOL_PALM
#define MT_TOOL_PALM 2
#endif

enum tp_gesture_state { TP_PASS = 0, TP_3F_PEND = 1, TP_3F_CONSUMED = 2 };

enum tp_palm_state {
	TP_PALM_NONE = 0,	/* normal finger */
	TP_PALM_HW   = 1,	/* hardware ABS_MT_TOOL_TYPE == MT_TOOL_PALM (sticky until lift) */
	TP_PALM_DWT  = 2,	/* landed during Disable-While-Typing window */
	TP_PALM_EDGE = 3,	/* landed in left/right edge palm exclusion zone */
};

struct tp_slot {
	int32_t tracking_id;
	int32_t x, y;
	int32_t start_x, start_y;
	int32_t major, minor, pressure;
	int32_t tool_type;	/* Linux kernel stored ABS_MT_TOOL_TYPE (persists across touches in same slot) */
	int active;
	int newly_down;
	uint64_t down_ns;	/* monotonic_ns() of the frame the contact landed in */
	enum tp_palm_state palm;
	int pinch;		/* one of a wide pinch's two fingers (tp_wide_pinch), until lift */
};

/*
 * Handing the touchpad back to the other evdev clients (libinput in KWin, InputActions' own fd) after a grab.
 *
 * The input core filters device-wide, grabbed or not (drivers/input/input.c, input_handle_abs_event): a per-slot MT
 * value that equals the stored one is dropped, and ABS_MT_SLOT only goes out lazily, in front of the first value for
 * another slot that passes that filter. While the viewer holds EVIOCGRAB only the viewer sees the events, yet the
 * stored values move on; EVIOCGRAB 0 resynchronizes nobody (no SYN_DROPPED). Afterwards the other clients can hold a
 * stale current slot (the next touch is filed under the wrong slot: 2 fingers count as 1) or a stale per-slot value
 * that later touches never re-send because it now equals the stored one. The bad one is ABS_MT_TOOL_TYPE: a PALM left
 * in libinput's slot (hid-multitouch reports low-confidence contacts as MT_TOOL_PALM) marks every later touch in that
 * slot as a palm, so the KDE side is "one finger short" until libinput resyncs.
 *
 * The fix is a "peer resync kick" right after every ungrab, with no finger down: write v', v for every MT axis of every
 * slot into our own evdev fd (input_inject_event). With no grab held both pass the filter and reach every client, which
 * ends with the kernel's stored value; the slots go out in an order that forces an explicit ABS_MT_SLOT for each and
 * ends at the device's emitted slot. TRACKING_ID and keys are never written (that would make phantom touches or
 * clicks); both grab edges are gated on an idle touchpad, so every tracking id is -1 and every key 0 for the kernel and
 * for the last frame each client got. It does not depend on what happened during the grab, so it also heals state left
 * by a crashed or killed earlier instance (the kick also runs at open).
 *
 * The functions below take only the fd and this state so that a test can #include this file (with
 * XNU_SDL_VIEWER_NO_MAIN defined) and drive them against a uinput device.
 */
#define TP_HO_MAX_SLOTS 64

struct tp_handover {
	int can_inject;		/* fd is O_RDWR and XNU_TOUCHPAD_PEER_RESYNC is not 0 */
	int debug;		/* log grab-time vs release-time slot and TOOL_TYPE, and every kick */
	int resync_pending;	/* a kick is owed (open, or a release with a finger down): run it once the touchpad is idle */
	int ghost_watch;	/* we injected (open, kick): watch for a ghost contact until the touchpad is next idle */
	uint64_t last_ev_ns;	/* ghost watch: when our fd last had events while not grabbed */
	uint64_t ghost_arm_ns;	/* ghost watch: when it was armed (it stays armed at least TP_HO_GHOST_NS) */
	int grab_slot;		/* debug: emitted ABS_MT_SLOT at grab time, -1 unknown */
	int grab_nslots;	/* debug: slots in grab_tool[], 0 if the device has no ABS_MT_TOOL_TYPE */
	int32_t grab_tool[TP_HO_MAX_SLOTS];	/* debug: ABS_MT_TOOL_TYPE per slot at grab time */
};

struct tp_ctx {
	int tp_fd;		/* -1 while the device is gone (unplugged, driver rebound): the thread looks for it again */
	struct tp_handover ho;	/* grab / release-with-resync state for tp_fd */
	volatile sig_atomic_t exited;	/* set by the touchpad thread as its last action (the watchdog waits for it) */
	const char *want_path;	/* --touchpad / $XNU_TOUCHPAD, or NULL: the first touchpad found */
	char dev_path[128];
	int wake_pipe[2];
	struct viewer_input *vi;
	int all_gestures;		/* 1 = forward 3-finger swipes to macOS too; 0 = 3-finger KWin escape */
	int min_x, max_x, min_y, max_y;
	volatile sig_atomic_t want_grab;
	volatile sig_atomic_t is_grabbed;
	/* Set by the touchpad thread after a 3-finger swipe ran a KWin shortcut (Overview, Grid View, another desktop),
	 * or by the main thread on F12 / Ctrl+Alt+arrows / focus while a KWin overlay is active: the touchpad stays
	 * released to KWin while the viewer may still have focus. Cleared by the main thread once KWin's overlay is
	 * gone and a genuine in-window host pointer/wheel/key event arrives (or on focus gain with no KWin overlay). */
	volatile sig_atomic_t suspended;
	uint64_t yield_until_ns;/* monotonic_ns() grace deadline after an explicit KWin yield (atomic cross-thread) */
	int debug;		/* XNU_TOUCHPAD_DEBUG=1: log grabs, finger-count changes and what the guest is sent */
	int peer_resync;	/* XNU_TOUCHPAD_PEER_RESYNC=0 turns the peer resync kick off (A/B testing) */
	int palm_enabled;	/* XNU_TOUCHPAD_PALM=0 disables 3-layer palm rejection (default 1) */
	uint64_t dwt_ns;	/* XNU_TOUCHPAD_DWT_MS: Disable-While-Typing window in ns (default 300 ms; 0 = off) */
	int edge_pct;		/* XNU_TOUCHPAD_EDGE_PCT: left/right edge exclusion width % (default 8; 0 = off) */
	uint64_t last_typing_ns;/* monotonic_ns() of last non-shortcut typing keydown (atomic cross-thread) */
	volatile sig_atomic_t stop;
	int (*push_event)(union sdl_event *);
};

static inline int test_bit_u8(const uint8_t *bits, unsigned bit)
{
	return (bits[bit / 8u] & (1u << (bit % 8u))) != 0;
}

/* EVIOCGMTSLOTS for n slots (n <= TP_HO_MAX_SLOTS). */
static int tp_ho_get_mt(int fd, unsigned code, int32_t *vals, int n)
{
	struct {
		uint32_t code;
		int32_t values[TP_HO_MAX_SLOTS];
	} req;
	memset(&req, 0, sizeof(req));
	req.code = code;
	if (ioctl(fd, EVIOCGMTSLOTS(sizeof(uint32_t) + (size_t)n * sizeof(int32_t)), &req) < 0)
		return -1;
	memcpy(vals, req.values, (size_t)n * sizeof(int32_t));
	return 0;
}

/* Emitted ABS_MT_SLOT and the slot count (capped at TP_HO_MAX_SLOTS); -1 if the device has no MT slots. */
static int tp_ho_slot_info(int fd, int *cur, int *n)
{
	struct input_absinfo si;
	if (ioctl(fd, EVIOCGABS(ABS_MT_SLOT), &si) < 0 || si.maximum < 0)
		return -1;
	*n = si.maximum + 1 > TP_HO_MAX_SLOTS ? TP_HO_MAX_SLOTS : si.maximum + 1;
	*cur = si.value;
	return 0;
}

/*
 * Whether the touchpad is in use according to the kernel (grabbed or not): a finger or the button down, a BTN_TOOL_*
 * set, or any slot with a tracking id. 1 = busy, 0 = idle, -1 = the ioctl failed (errno set; callers treat it as busy
 * and check for ENODEV). An error must not read as "idle": that would let a grab edge fall in the middle of a touch.
 */
static int tp_ho_fingers_down(int fd)
{
	static const unsigned keys_busy[] = { BTN_TOUCH, BTN_LEFT, BTN_TOOL_FINGER, BTN_TOOL_DOUBLETAP,
					      BTN_TOOL_TRIPLETAP, BTN_TOOL_QUADTAP, BTN_TOOL_QUINTTAP };
	uint8_t keys[(KEY_MAX + 7) / 8];
	memset(keys, 0, sizeof(keys));
	if (ioctl(fd, EVIOCGKEY(sizeof(keys)), keys) < 0)
		return -1;
	for (size_t i = 0; i < sizeof(keys_busy) / sizeof(keys_busy[0]); i++)
		if (test_bit_u8(keys, keys_busy[i]))
			return 1;
	int cur, n;
	if (tp_ho_slot_info(fd, &cur, &n) < 0)
		return 0;	/* no MT slots: the keys are all there is */
	int32_t ids[TP_HO_MAX_SLOTS];
	if (tp_ho_get_mt(fd, ABS_MT_TRACKING_ID, ids, n) < 0)
		return -1;
	for (int i = 0; i < n; i++)
		if (ids[i] >= 0)
			return 1;
	return 0;
}

/* A value != v that the kernel's defuzz (input_defuzz_abs_event) passes unchanged, both v -> v' and back: a distance
 * above 2*fuzz. Stay inside [min,max] when possible so libinput does not warn about out-of-range axis values. */
static int32_t tp_ho_alt(int32_t v, const struct input_absinfo *ai)
{
	int64_t delta = 2 * (int64_t)(ai->fuzz > 0 ? ai->fuzz : 0) + 1;
	if ((int64_t)v + delta <= ai->maximum)
		return (int32_t)(v + delta);
	if ((int64_t)v - delta >= ai->minimum)
		return (int32_t)(v - delta);
	return v > 0 ? (int32_t)(v - delta) : (int32_t)(v + delta);
}

/* write() all of evs, retrying on EINTR (evdev_write takes its mutex interruptibly). The caller keeps each call within
 * evdev_write's 4096-byte cap, so a short count means something went wrong. */
static int tp_ho_write(int fd, const struct input_event *evs, size_t n)
{
	size_t len = n * sizeof(evs[0]);
	ssize_t w;
	do
		w = write(fd, evs, len);
	while (w < 0 && errno == EINTR);
	return w == (ssize_t)len ? 0 : -1;
}

static void tp_ho_log_tools(char *buf, size_t sz, const int32_t *tool, int n)
{
	int o = 0;
	buf[0] = 0;
	for (int i = 0; i < n && o < (int)sz - 16; i++)
		o += snprintf(buf + o, sz - (size_t)o, " %d:%d", i, tool[i]);
}

/* A kick or a ghost cleanup has just written: from now until the touchpad is next idle, tp_ho_ghost_check() watches for
 * a contact that only the kernel's slot table still holds. */
static void tp_ho_ghost_arm(struct tp_handover *ho)
{
	ho->ghost_watch = 1;
	ho->last_ev_ns = ho->ghost_arm_ns = monotonic_ns();
}

/*
 * The peer resync kick (see struct tp_handover). Call only while this fd does not hold the grab: injected into a
 * grabbed device the events reach the grabbing client alone (input_inject_event, evdev_pass_values). Returns 0 when the
 * kick went out and read back clean, 1 when it was not run (injection disabled, or the touchpad is busy: then
 * ho->resync_pending is set and the caller runs it again once the touchpad is idle), -1 when it failed.
 *
 * Limits: another evdev client holding EVIOCGRAB shares our input handle, so the kernel accepts and stores our events
 * but delivers them only to that client; the read-back cannot tell (the stored values end where they started). And
 * evdev_write injects event by event, so a hardware frame from a finger landing during the kick can slip in between:
 * its input_mt_slot() moves the staged slot, the rest of the kick lands in that contact's slot and the slot the kick
 * was on never gets its values sent (a stale PALM there survives). The read-back cannot see this either (the kick's own
 * frame for the touched slot restores its stored values), so whenever a finger is down after the kick another kick is
 * owed and runs once the touchpad is idle again. The reverse, the kick's ABS_MT_SLOT landing inside a driver frame,
 * can leave a ghost contact in the kernel: see tp_ho_ghost_check(), which every kick arms.
 */
static int tp_resync_peers(int fd, struct tp_handover *ho, const char *why)
{
	enum { CHUNK = 4096 / sizeof(struct input_event) };	/* evdev_write injects at most 4096 bytes per call */
	enum { NCODES = ABS_MT_TOOL_Y - ABS_MT_TOUCH_MAJOR + 1 };
	if (!ho->can_inject) {
		ho->resync_pending = 0;
		return 1;
	}
	int busy = tp_ho_fingers_down(fd);
	if (busy != 0) {
		ho->resync_pending = 1;
		if (ho->debug)
			fprintf(stderr, "xnu-sdl-viewer: tp peer resync (%s) deferred: touchpad %s\n", why,
				busy < 0 ? strerror(errno) : "busy");
		return 1;
	}

	int d, n;
	uint8_t abs_bits[(ABS_MAX + 7) / 8] = {0};
	if (tp_ho_slot_info(fd, &d, &n) < 0 || ioctl(fd, EVIOCGBIT(EV_ABS, sizeof(abs_bits)), abs_bits) < 0) {
		fprintf(stderr, "xnu-sdl-viewer: tp peer resync (%s) failed: no MT slot info: %s\n", why, strerror(errno));
		ho->resync_pending = 0;
		return -1;
	}
	if (d < 0 || d >= n)
		d = 0;

	/* Every per-slot axis the device has, except the slot itself and the tracking id: on this pad POSITION_X/Y and
	 * TOOL_TYPE, elsewhere also PRESSURE, TOUCH_MAJOR and the like. */
	unsigned codes[NCODES];
	struct input_absinfo ai[NCODES];
	int32_t vals[NCODES][TP_HO_MAX_SLOTS], after[TP_HO_MAX_SLOTS];
	int nc = 0, tool_idx = -1;
	for (unsigned c = ABS_MT_TOUCH_MAJOR; c <= ABS_MT_TOOL_Y; c++) {
		if (c == ABS_MT_SLOT || c == ABS_MT_TRACKING_ID || !test_bit_u8(abs_bits, c))
			continue;
		if (ioctl(fd, EVIOCGABS(c), &ai[nc]) < 0 || tp_ho_get_mt(fd, c, vals[nc], n) < 0)
			continue;
		if (c == ABS_MT_TOOL_TYPE)
			tool_idx = nc;
		codes[nc++] = c;
	}
	if (nc == 0) {
		fprintf(stderr, "xnu-sdl-viewer: tp peer resync (%s) failed: no per-slot axes readable\n", why);
		ho->resync_pending = 0;
		return -1;
	}

	/* One frame per slot, starting at d+1 and ending at d: consecutive frames are for different slots and the first
	 * differs from the emitted slot, so each frame carries an explicit ABS_MT_SLOT and every client ends on slot d,
	 * the kernel's absinfo[ABS_MT_SLOT]. */
	struct input_event buf[CHUNK];
	size_t nb = 0;
	int rc = 0;
	const size_t frame_len = 1 + 2 * (size_t)nc + 1;
	for (int j = 1; j <= n && rc == 0; j++) {
		int k = (d + j) % n;
		if (nb + frame_len > CHUNK) {
			rc = tp_ho_write(fd, buf, nb);
			nb = 0;
		}
		memset(buf + nb, 0, frame_len * sizeof(buf[0]));
		buf[nb].type = EV_ABS, buf[nb].code = ABS_MT_SLOT, buf[nb].value = k, nb++;
		for (int c = 0; c < nc; c++) {
			buf[nb].type = EV_ABS, buf[nb].code = (uint16_t)codes[c], buf[nb].value = tp_ho_alt(vals[c][k], &ai[c]);
			nb++;
			buf[nb].type = EV_ABS, buf[nb].code = (uint16_t)codes[c], buf[nb].value = vals[c][k], nb++;
		}
		buf[nb].type = EV_SYN, buf[nb].code = SYN_REPORT, buf[nb].value = 0, nb++;
	}
	/* The single-touch emulation axes are filtered the same way against absinfo[].value. libinput ignores them on an
	 * MT touchpad; other readers might not. */
	static const unsigned st_codes[] = { ABS_X, ABS_Y, ABS_PRESSURE };
	size_t st_start = nb;
	if (rc == 0 && nb + 2 * 3 + 1 > CHUNK) {
		rc = tp_ho_write(fd, buf, nb);
		nb = st_start = 0;
	}
	for (size_t i = 0; i < sizeof(st_codes) / sizeof(st_codes[0]) && rc == 0; i++) {
		struct input_absinfo sa;
		if (!test_bit_u8(abs_bits, st_codes[i]) || ioctl(fd, EVIOCGABS(st_codes[i]), &sa) < 0)
			continue;
		memset(buf + nb, 0, 2 * sizeof(buf[0]));
		buf[nb].type = EV_ABS, buf[nb].code = (uint16_t)st_codes[i], buf[nb].value = tp_ho_alt(sa.value, &sa), nb++;
		buf[nb].type = EV_ABS, buf[nb].code = (uint16_t)st_codes[i], buf[nb].value = sa.value, nb++;
	}
	if (nb > st_start) {
		memset(buf + nb, 0, sizeof(buf[0]));
		buf[nb].type = EV_SYN, buf[nb].code = SYN_REPORT, buf[nb].value = 0, nb++;
	}
	if (rc == 0 && nb > 0)
		rc = tp_ho_write(fd, buf, nb);
	int werr = errno;
	ho->resync_pending = 0;
	tp_ho_ghost_arm(ho);	/* even a failed write may have put events in */

	if (rc != 0) {
		fprintf(stderr, "xnu-sdl-viewer: tp peer resync (%s) failed: write: %s\n", why, strerror(werr));
		return -1;
	}

	/* Read back: the stored values must be where they were and the emitted slot must be d. A finger landing meanwhile
	 * changes them legitimately; only an idle touchpad gives a verdict. */
	int d2 = -1, n2 = 0, bad = 0;
	if (tp_ho_slot_info(fd, &d2, &n2) < 0 || (n >= 2 && d2 != d))
		bad = 1;
	for (int c = 0; c < nc && !bad; c++)
		if (tp_ho_get_mt(fd, codes[c], after, n) < 0 || memcmp(after, vals[c], (size_t)n * sizeof(int32_t)) != 0)
			bad = 1;
	if (bad && tp_ho_fingers_down(fd) == 0) {
		fprintf(stderr, "xnu-sdl-viewer: tp peer resync (%s) failed: read-back mismatch (slot %d -> %d)\n", why, d, d2);
		return -1;
	}
	/* A finger is down now (bad implies it here): it may have cut into the kick, see Limits. Run it again when idle. */
	if (bad || tp_ho_fingers_down(fd) != 0)
		ho->resync_pending = 1;
	if (ho->debug) {
		char tools[TP_HO_MAX_SLOTS * 8];
		if (tool_idx >= 0)
			tp_ho_log_tools(tools, sizeof(tools), vals[tool_idx], n);
		else
			snprintf(tools, sizeof(tools), " n/a");
		fprintf(stderr, "xnu-sdl-viewer: tp peer resync (%s): %d slots, %d axes, slot %d; tool%s%s\n", why, n, nc, d,
			tools, ho->resync_pending ? " (touch during kick: not verified, kick again when idle)" : "");
	}
	return 0;
}

/*
 * Ghost contacts. The kick's ABS_MT_SLOT writes share the kernel's staged slot (mt->slot) with the driver, and every
 * injected event takes dev->event_lock on its own. hid-multitouch sends a contact as input_mt_slot(s) followed by
 * input_mt_report_slot_state(), two separate locked sections, and the latter reads and writes whatever slot is staged
 * by then. A finger landing while the kick's write() runs can therefore get its TRACKING_ID filed under the kick's slot:
 * the driver gives the contact a second id in its own slot on the next frame, clears only that one at lift-off, and
 * the kick's slot keeps a tracking id forever (MT_CLS_WIN_8 has no INPUT_MT_DROP_UNUSED; hid-multitouch's sticky-finger
 * timer only looks at its own active_slots). Every client then sees one finger too many, the pointer emulation keeps
 * BTN_TOUCH set, and tp_ho_fingers_down() reports busy forever: no grab, no owed kick. The same can happen to the
 * ghost cleanup below and, in principle, to a lift.
 *
 * It cannot be prevented from userspace, so it is detected and cleared. A real contact is never silent: the driver
 * sends a frame with an advancing MSC_TIMESTAMP for every report, a Win8 precision touchpad reports continuously while
 * a finger is on it, and hid-multitouch itself releases all contacts after 100 ms without a report (MT_QUIRK_STICKY_
 * FINGERS). So when, after one of our writes, the kernel still says busy but our fd has had no event for
 * TP_HO_GHOST_NS, every tracking id left is a ghost: inject TRACKING_ID -1 for each (as mt_release_contacts() does) and
 * BTN_TOUCH/BTN_TOOL_* 0 for the keys the pointer emulation left set, then owe a kick. BTN_LEFT is never touched. Only
 * devices that advertise MSC_TIMESTAMP are cleaned (without it a still finger could be silent).
 *
 * Call from the not-grabbed loop. Returns 1 while watching (poll again within ~50 ms), 0 when not watching, -1 on
 * error (errno set).
 */
#define TP_HO_GHOST_NS 250000000ULL

static int tp_ho_ghost_check(int fd, struct tp_handover *ho, uint64_t now_ns)
{
	if (!ho->ghost_watch)
		return 0;
	int busy = tp_ho_fingers_down(fd);
	if (busy < 0)
		return -1;
	struct input_event drain[64];
	ssize_t r;
	int got = 0;
	while ((r = read(fd, drain, sizeof(drain))) > 0)
		got = 1;
	if (got || busy == 0) {
		ho->last_ev_ns = now_ns;
		/* Idle ends the watch, but not right away: the driver half of a raced contact can trail our write(). */
		if (busy == 0 && now_ns - ho->ghost_arm_ns >= TP_HO_GHOST_NS) {
			ho->ghost_watch = 0;
			return 0;
		}
		return 1;
	}
	if (now_ns - ho->last_ev_ns < TP_HO_GHOST_NS)
		return 1;

	uint8_t msc_bits[(MSC_MAX + 7) / 8] = {0};
	if (ioctl(fd, EVIOCGBIT(EV_MSC, sizeof(msc_bits)), msc_bits) < 0 || !test_bit_u8(msc_bits, MSC_TIMESTAMP)) {
		ho->ghost_watch = 0;	/* silence proves nothing here */
		return 0;
	}
	static const unsigned keys_emu[] = { BTN_TOUCH, BTN_TOOL_FINGER, BTN_TOOL_DOUBLETAP, BTN_TOOL_TRIPLETAP,
					     BTN_TOOL_QUADTAP, BTN_TOOL_QUINTTAP };
	uint8_t keys[(KEY_MAX + 7) / 8] = {0};
	int32_t ids[TP_HO_MAX_SLOTS];
	int d, n;
	if (ioctl(fd, EVIOCGKEY(sizeof(keys)), keys) < 0 || tp_ho_slot_info(fd, &d, &n) < 0 ||
	    tp_ho_get_mt(fd, ABS_MT_TRACKING_ID, ids, n) < 0)
		return -1;
	struct input_event buf[2 * TP_HO_MAX_SLOTS + 8];
	size_t nb = 0;
	char list[TP_HO_MAX_SLOTS * 16];
	int o = 0;
	list[0] = 0;
	memset(buf, 0, sizeof(buf));
	for (int k = 0; k < n; k++) {
		if (ids[k] < 0)
			continue;
		buf[nb].type = EV_ABS, buf[nb].code = ABS_MT_SLOT, buf[nb].value = k, nb++;
		buf[nb].type = EV_ABS, buf[nb].code = ABS_MT_TRACKING_ID, buf[nb].value = -1, nb++;
		if (o < (int)sizeof(list) - 24)
			o += snprintf(list + o, sizeof(list) - (size_t)o, " %d:%d", k, ids[k]);
	}
	for (size_t i = 0; i < sizeof(keys_emu) / sizeof(keys_emu[0]); i++) {
		if (!test_bit_u8(keys, keys_emu[i]))
			continue;
		buf[nb].type = EV_KEY, buf[nb].code = (uint16_t)keys_emu[i], buf[nb].value = 0, nb++;
		if (o < (int)sizeof(list) - 24)
			o += snprintf(list + o, sizeof(list) - (size_t)o, " key0x%x", keys_emu[i]);
	}
	if (nb == 0) {
		/* Busy only through BTN_LEFT: not something an injection of ours can leave behind. */
		ho->ghost_watch = 0;
		return 0;
	}
	buf[nb].type = EV_SYN, buf[nb].code = SYN_REPORT, buf[nb].value = 0, nb++;
	unsigned long long silent_ms = (unsigned long long)((now_ns - ho->last_ev_ns) / 1000000ULL);
	int rc = tp_ho_write(fd, buf, nb);
	int werr = errno;
	tp_ho_ghost_arm(ho);		/* the cleanup can race a landing finger too: keep watching until idle */
	ho->resync_pending = 1;		/* the slot values the ghost's frames carried were fine, but the kick it cut was not */
	fprintf(stderr, "xnu-sdl-viewer: tp ghost contact: busy and silent for %llu ms, cleared%s%s%s\n", silent_ms,
		list, rc ? ": write failed: " : "", rc ? strerror(werr) : "");
	return 1;
}

/* Debug: remember the emitted slot and the per-slot TOOL_TYPE at grab time; the release log compares against them. */
static void tp_ho_snapshot(int fd, struct tp_handover *ho)
{
	int n;
	ho->grab_slot = -1;
	ho->grab_nslots = 0;
	if (tp_ho_slot_info(fd, &ho->grab_slot, &n) == 0 && tp_ho_get_mt(fd, ABS_MT_TOOL_TYPE, ho->grab_tool, n) == 0)
		ho->grab_nslots = n;
}

/*
 * Take the touchpad: only while it is idle (see tp_ho_fingers_down), after draining what queued up on our fd while it
 * was not grabbed (including our own kicks). The idle check and EVIOCGRAB are two ioctls, so a finger can land in
 * between; it is checked again under the grab, and if so the grab is undone at once (with a kick, deferred until the
 * touchpad is idle). Returns 0 grabbed, 1 busy (not grabbed: retry soon), -1 on error with errno set (ENODEV: gone).
 */
static int tp_handover_grab(int fd, struct tp_handover *ho)
{
	int busy = tp_ho_fingers_down(fd);
	if (busy != 0)
		return busy < 0 && errno == ENODEV ? -1 : 1;
	struct input_event drain[64];
	while (read(fd, drain, sizeof(drain)) > 0)
		;
	if (ioctl(fd, EVIOCGRAB, 1) < 0)
		return -1;
	busy = tp_ho_fingers_down(fd);
	if (busy != 0) {
		int err = errno;
		(void)ioctl(fd, EVIOCGRAB, 0);
		if (ho->debug)
			fprintf(stderr, "xnu-sdl-viewer: tp grab raced a touch: released again\n");
		tp_resync_peers(fd, ho, "grab race");
		if (busy < 0 && err == ENODEV) {
			errno = ENODEV;
			return -1;
		}
		return 1;
	}
	ho->ghost_watch = 0;	/* idle under the grab: nothing to watch for */
	if (ho->debug)
		tp_ho_snapshot(fd, ho);
	return 0;
}

/*
 * Give the touchpad back: EVIOCGRAB 0, then the peer resync kick, strictly in that order (evdev_ungrab has cleared the
 * grab and waited out RCU readers before it returns). The caller makes sure the touchpad is idle first where it can;
 * if it is not, the kick is deferred (ho->resync_pending). Returns 0 when released (EINVAL: was not grabbed), -1 when
 * EVIOCGRAB 0 failed with errno set (ENODEV: gone).
 */
static int tp_handover_release(int fd, struct tp_handover *ho, const char *why)
{
	if (ho->debug) {
		/* Evidence for which client-side state goes stale: what moved while the others saw nothing. */
		int cur = -1, n = 0;
		int32_t tool[TP_HO_MAX_SLOTS];
		char now[TP_HO_MAX_SLOTS * 8] = "", changed[TP_HO_MAX_SLOTS * 8] = "";
		int have_tool = tp_ho_slot_info(fd, &cur, &n) == 0 && tp_ho_get_mt(fd, ABS_MT_TOOL_TYPE, tool, n) == 0;
		if (have_tool) {
			tp_ho_log_tools(now, sizeof(now), tool, n);
			int o = 0;
			for (int i = 0; i < n && i < ho->grab_nslots && o < (int)sizeof(changed) - 24; i++)
				if (tool[i] != ho->grab_tool[i])
					o += snprintf(changed + o, sizeof(changed) - (size_t)o, " tool%d %d->%d", i,
						      ho->grab_tool[i], tool[i]);
		}
		fprintf(stderr, "xnu-sdl-viewer: tp release (%s): slot %d (at grab %d); tool%s; changed during grab:%s%s\n",
			why, cur, ho->grab_slot, have_tool ? now : " n/a", cur != ho->grab_slot ? " slot" : "",
			changed[0] || cur != ho->grab_slot ? changed : " nothing");
	}
	if (ioctl(fd, EVIOCGRAB, 0) < 0 && errno != EINVAL) {
		int err = errno;
		fprintf(stderr, "xnu-sdl-viewer: tp release (%s): EVIOCGRAB 0: %s\n", why, strerror(err));
		errno = err;
		return -1;
	}
	tp_resync_peers(fd, ho, why);
	return 0;
}

static int probe_touchpad_fd(int fd, int *min_x, int *max_x, int *min_y, int *max_y)
{
	uint8_t ev_bits[(EV_MAX + 7) / 8] = {0};
	uint8_t abs_bits[(ABS_MAX + 7) / 8] = {0};
	uint8_t prop_bits[(INPUT_PROP_MAX + 7) / 8] = {0};

	if (ioctl(fd, EVIOCGBIT(0, sizeof(ev_bits)), ev_bits) < 0)
		return -1;
	if (!test_bit_u8(ev_bits, EV_ABS) || !test_bit_u8(ev_bits, EV_KEY))
		return -1;
	if (ioctl(fd, EVIOCGBIT(EV_ABS, sizeof(abs_bits)), abs_bits) < 0)
		return -1;
	if (!test_bit_u8(abs_bits, ABS_MT_POSITION_X) ||
	    !test_bit_u8(abs_bits, ABS_MT_POSITION_Y) ||
	    !test_bit_u8(abs_bits, ABS_MT_TRACKING_ID))
		return -1;
	if (ioctl(fd, EVIOCGPROP(sizeof(prop_bits)), prop_bits) >= 0) {
		if (test_bit_u8(prop_bits, INPUT_PROP_DIRECT))
			return -1; /* skip touchscreens */
		if (!test_bit_u8(prop_bits, INPUT_PROP_POINTER) && !test_bit_u8(prop_bits, INPUT_PROP_BUTTONPAD))
			return -1;
	}
	struct input_absinfo ax = {0}, ay = {0};
	if (ioctl(fd, EVIOCGABS(ABS_MT_POSITION_X), &ax) < 0 ||
	    ioctl(fd, EVIOCGABS(ABS_MT_POSITION_Y), &ay) < 0)
		return -1;
	if (ax.maximum <= ax.minimum || ay.maximum <= ay.minimum)
		return -1;
	*min_x = ax.minimum;
	*max_x = ax.maximum;
	*min_y = ay.minimum;
	*max_y = ay.maximum;
	return 0;
}

/* The matched touchpad, opened read-only for the probe, again read-write: the peer resync kick writes events into it
 * (a write() needs FMODE_WRITE). Only the touchpad is ever opened for writing, never the other devices scanned. Without
 * write access (no seat ACL) keep the read-only fd and run without the kick, as before it existed. */
static int tp_reopen_rw(const char *path, int ro_fd, int *writable)
{
	static int warned;
	int min_x, max_x, min_y, max_y;
	int fd = open(path, O_RDWR | O_NONBLOCK | O_CLOEXEC);
	if (fd >= 0 && probe_touchpad_fd(fd, &min_x, &max_x, &min_y, &max_y) == 0) {
		close(ro_fd);
		*writable = 1;
		return fd;
	}
	int err = fd < 0 ? errno : ENODEV;
	if (fd >= 0)
		close(fd);
	if (!warned) {
		warned = 1;
		fprintf(stderr, "xnu-sdl-viewer: touchpad %s not writable (%s): peer resync after release disabled\n", path,
			strerror(err));
	}
	*writable = 0;
	return ro_fd;
}

static int open_touchpad_device(const char *explicit_path, char *out_path, size_t out_sz,
				int *min_x, int *max_x, int *min_y, int *max_y, int *writable)
{
	*writable = 0;
	if (explicit_path && explicit_path[0]) {
		int fd = open(explicit_path, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
		if (fd < 0)
			return -1;
		if (probe_touchpad_fd(fd, min_x, max_x, min_y, max_y) < 0) {
			close(fd);
			return -1;
		}
		snprintf(out_path, out_sz, "%s", explicit_path);
		return tp_reopen_rw(explicit_path, fd, writable);
	}
	for (int i = 0; i < 64; i++) {
		char path[64];
		snprintf(path, sizeof(path), "/dev/input/event%d", i);
		int fd = open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
		if (fd < 0)
			continue;
		if (probe_touchpad_fd(fd, min_x, max_x, min_y, max_y) == 0) {
			snprintf(out_path, out_sz, "%s", path);
			return tp_reopen_rw(path, fd, writable);
		}
		close(fd);
	}
	return -1;
}

static int32_t tp_scale(int32_t v, int lo, int hi, int dst_max)
{
	if (hi <= lo)
		return 0;
	if (v < lo) v = lo;
	if (v > hi) v = hi;
	return (int32_t)(((int64_t)(v - lo) * dst_max) / (hi - lo));
}

static void invoke_kde_shortcut(const char *component, const char *shortcut)
{
	pid_t p = fork();
	if (p == 0) {
		pid_t p2 = fork();
		if (p2 == 0) {
			int devnull = open("/dev/null", O_RDWR);
			if (devnull >= 0) {
				dup2(devnull, 0);
				dup2(devnull, 1);
				dup2(devnull, 2);
				if (devnull > 2)
					close(devnull);
			}
			char arg[128];
			snprintf(arg, sizeof(arg), "string:%s", shortcut);
			execlp("dbus-send", "dbus-send", "--session", "--type=method_call",
			       "--dest=org.kde.kglobalaccel", component,
			       "org.kde.kglobalaccel.Component.invokeShortcut", arg, (char *)NULL);
			execlp("qdbus6", "qdbus6", "org.kde.kglobalaccel", component,
			       "org.kde.kglobalaccel.Component.invokeShortcut", shortcut, (char *)NULL);
			_exit(127);
		}
		_exit(0);
	} else if (p > 0) {
		waitpid(p, NULL, 0);
	}
}

static void tp_invoke_kwin_shortcut(const char *shortcut)
{
	invoke_kde_shortcut("/component/kwin", shortcut);
}

/* ---- Wayland raw wl_keyboard hook for host function keys (F3/F4 brightness, F5 mute, F11 mic mute) ----
 * SDL3 (behind sdl2-compat) maps Linux KEY_BRIGHTNESSDOWN (224), KEY_BRIGHTNESSUP (225) and KEY_MICMUTE (248)
 * to SDL_SCANCODE_UNKNOWN, and with keyboard shortcuts inhibited in fullscreen KWin hands them to the viewer
 * instead of PowerDevil/kmix. Binding a secondary wl_keyboard on our own wl_event_queue over SDL's wl_display
 * delivers the exact Linux evdev keycodes without touching SDL's queue or requiring extra permissions/libraries. */

struct wl_proxy;
struct wl_display;
struct wl_event_queue;
struct wl_interface_stub { const char *name; int version; int method_count; const void *methods; int event_count; const void *events; };

struct wl_registry_listener_stub {
	void (*global)(void *data, void *registry, uint32_t name, const char *interface, uint32_t version);
	void (*global_remove)(void *data, void *registry, uint32_t name);
};

struct wl_seat_listener_stub {
	void (*capabilities)(void *data, void *seat, uint32_t caps);
	void (*name)(void *data, void *seat, const char *name);
};

struct wl_keyboard_listener_stub {
	void (*keymap)(void *data, void *kbd, uint32_t format, int32_t fd, uint32_t size);
	void (*enter)(void *data, void *kbd, uint32_t serial, void *surface, void *keys);
	void (*leave)(void *data, void *kbd, uint32_t serial, void *surface);
	void (*key)(void *data, void *kbd, uint32_t serial, uint32_t time, uint32_t key, uint32_t state);
	void (*modifiers)(void *data, void *kbd, uint32_t serial, uint32_t depressed, uint32_t latched, uint32_t locked, uint32_t group);
	void (*repeat_info)(void *data, void *kbd, int32_t rate, int32_t delay);
};

struct wl_hotkeys {
	void *lib;
	void *dpy;
	void *surface;
	void *queue;
	void *registry;
	void *seat;
	uint32_t seat_ver;
	void *kbd;
	struct viewer_input *vi;
	int active;
	int *live_flag;	/* viewer_input's wl_hotkeys_active: follows active, so SDL's fallback takes over without a keyboard */
	int focused;
	uint8_t shift_held;
	uint8_t meta_held;
	int32_t repeat_rate;
	int32_t repeat_delay;
	uint32_t repeat_key;
	uint64_t next_repeat_ns;

	void *(*create_queue)(void *dpy);
	void (*destroy_queue)(void *queue);
	int (*dispatch_queue_pending)(void *dpy, void *queue);
	int (*roundtrip_queue)(void *dpy, void *queue);
	int (*flush)(void *dpy);
	void *(*proxy_create_wrapper)(void *proxy);
	void (*proxy_set_queue)(void *proxy, void *queue);
	void (*proxy_wrapper_destroy)(void *proxy);
	void *(*proxy_marshal_flags)(void *proxy, uint32_t opcode, const void *iface, uint32_t ver, uint32_t flags, ...);
	int (*proxy_add_listener)(void *proxy, void (**impl)(void), void *data);
	void (*proxy_destroy)(void *proxy);
	uint32_t (*proxy_get_version)(void *proxy);
	const void *iface_registry;
	const void *iface_seat;
	const void *iface_keyboard;
};

static void release_held_mods(struct viewer_input *vi);
static void tp_set_want_grab(struct tp_ctx *tp, int want);
static void tp_suspend_for_kwin(struct tp_ctx *tp, uint64_t now_ns);
static struct tp_ctx *g_tp;

/* Inject a synthetic modifier+key chord directly into macOS /dev/xnu-input (Linux KEY_* codes, pre-swap). */
static void inject_guest_chord(struct viewer_input *vi, const uint16_t *mods, size_t nmods, uint16_t key)
{
	if (!vi)
		return;
	uint8_t held = vi->held_mods;
	release_held_mods(vi);
	struct xnu_ev ev[8];
	size_t n = 0;
	for (size_t i = 0; i < nmods && n < 6; i++)
		ev[n++] = (struct xnu_ev){ EV_KEY, mods[i], 1 };
	ev[n++] = (struct xnu_ev){ EV_SYN, SYN_REPORT, 0 };
	write_events(&vi->in_fd, vi->in_path, ev, n);

	struct timespec ts_mod = { 0, 8000000 }; /* 8 ms so XnuInput reports modifiers before the key */
	nanosleep(&ts_mod, NULL);

	struct xnu_ev down_ev[2] = { { EV_KEY, key, 1 }, { EV_SYN, SYN_REPORT, 0 } };
	write_events(&vi->in_fd, vi->in_path, down_ev, 2);

	struct timespec ts_hold = { 0, 35000000 }; /* 35 ms hold so macOS WindowServer/Spotlight/Screenshot latches it */
	nanosleep(&ts_hold, NULL);

	struct xnu_ev up_ev[8];
	size_t u = 0;
	up_ev[u++] = (struct xnu_ev){ EV_KEY, key, 0 };
	for (size_t i = nmods; i > 0 && u < 7; i--)
		up_ev[u++] = (struct xnu_ev){ EV_KEY, mods[i - 1], 0 };
	up_ev[u++] = (struct xnu_ev){ EV_SYN, SYN_REPORT, 0 };
	write_events(&vi->in_fd, vi->in_path, up_ev, u);

	/* Modifiers the user still holds (Shift for Shift+PrtSc, say) are down again in macOS, as they are on the
	 * keyboard: their releases are still to come and are forwarded as usual. */
	struct xnu_ev re[9];
	size_t r = 0;
	for (uint32_t i = 0; i < 8u; i++) {
		if (held & (1u << i)) {
			uint16_t code = map_scancode(SDL_SCANCODE_LCTRL + i, vi->swap_alt_cmd);
			if (code)
				re[r++] = (struct xnu_ev){ EV_KEY, code, 1 };
		}
	}
	if (r) {
		re[r++] = (struct xnu_ev){ EV_SYN, SYN_REPORT, 0 };
		write_events(&vi->in_fd, vi->in_path, re, r);
	}
	vi->held_mods = held;
}

static void inject_guest_key(struct viewer_input *vi, uint16_t code, int down)
{
	if (!vi)
		return;
	struct xnu_ev ev[2] = { { EV_KEY, code, down ? 1 : 0 }, { EV_SYN, SYN_REPORT, 0 } };
	write_events(&vi->in_fd, vi->in_path, ev, 2);
}

static void trigger_macos_screenshot(struct viewer_input *vi, int shift, int ctrl)
{
	static const uint16_t cmd_shift[2] = { KEY_LEFTMETA, KEY_LEFTSHIFT };
	uint16_t key = shift ? KEY_3 : (ctrl ? KEY_4 : KEY_5); /* Cmd+Shift+5 toolbar, Shift+F2=3 full, Ctrl+F2=4 region */
	inject_guest_chord(vi, cmd_shift, 2, key);
}

static void trigger_macos_spotlight(struct viewer_input *vi)
{
	static const uint16_t cmd[1] = { KEY_LEFTMETA };
	inject_guest_chord(vi, cmd, 1, KEY_SPACE);
}

static const uint16_t media_keys[4] = { KEY_PLAYPAUSE, KEY_NEXTSONG, KEY_PREVIOUSSONG, KEY_STOPCD };

/* The route is chosen at the press and the release follows it: Shift going down or up while the key is held must not
 * leave the guest's key pressed (a release sent to KDE instead) or send it a release it never got the press for. */
static void trigger_media_key(struct viewer_input *vi, uint32_t key, int down, int shift)
{
	if (!vi)
		return;
	uint8_t bit = 0;
	for (unsigned i = 0; i < 4u; i++)
		if (media_keys[i] == key)
			bit = (uint8_t)(1u << i);
	if (!down) {
		if (vi->held_media & bit) {
			vi->held_media &= (uint8_t)~bit;
			inject_guest_key(vi, (uint16_t)key, 0);
		}
		return;
	}
	if (shift) {
		const char *act = (key == KEY_PLAYPAUSE) ? "playpausemedia" :
				  (key == KEY_NEXTSONG) ? "nextmedia" :
				  (key == KEY_PREVIOUSSONG) ? "previousmedia" : "stopmedia";
		invoke_kde_shortcut("/component/mediacontrol", act);
		return;
	}
	if (vi->held_media & bit)
		return;
	vi->held_media |= bit;
	inject_guest_key(vi, (uint16_t)key, 1);
}

/* Media keys the guest got pressed, released: when the window loses the focus their release goes elsewhere. */
static void release_held_media(struct viewer_input *vi)
{
	for (unsigned i = 0; i < 4u; i++)
		if (vi->held_media & (1u << i))
			inject_guest_key(vi, media_keys[i], 0);
	vi->held_media = 0;
}

/* Run a shell snippet, output discarded: detached (double fork, no zombie), or waiting for it to end. */
static void run_sh(const char *script, int wait)
{
	pid_t p = fork();
	if (p == 0) {
		pid_t p2 = wait ? 0 : fork();
		if (p2 == 0) {
			int devnull = open("/dev/null", O_RDWR);
			if (devnull >= 0) {
				dup2(devnull, 0);
				dup2(devnull, 1);
				dup2(devnull, 2);
				if (devnull > 2)
					close(devnull);
			}
			execl("/bin/sh", "sh", "-c", script, (char *)NULL);
			_exit(127);
		}
		_exit(0);
	} else if (p > 0) {
		waitpid(p, NULL, 0);
	}
}

static void spawn_sh(const char *script)
{
	run_sh(script, 0);
}

/* KWin has no place to put a window back to that started fullscreen, and leaves it in the screen's top left corner. A
 * Wayland client cannot place its own window, so have a KWin script center it as soon as it has the size w x h (points,
 * without the title bar). Call it right before leaving fullscreen: it returns once the script is waiting (some 20 ms).
 * The script does its work once and is unloaded; without KWin nothing happens. */
static void center_window_after_fullscreen(int w, int h)
{
	char sh[2048];
	snprintf(sh, sizeof(sh),
		 "s='org.kde.KWin /Scripting org.kde.kwin.Scripting'; n=xnu-sdl-viewer-center\n"
		 "f=$(mktemp \"${XDG_RUNTIME_DIR:-/tmp}/$n-XXXXXX\") || exit\n"
		 "cat > \"$f\" <<'JS'\n"
		 "for (const w of workspace.windowList()) {\n"
		 "  if (w.pid !== %d) continue;\n"
		 "  const center = () => {\n"
		 "    const g = w.frameGeometry, c = w.clientGeometry;\n"
		 "    if (Math.abs(c.width - %d) > 2 || Math.abs(c.height - %d) > 2) return;\n"
		 "    w.frameGeometryChanged.disconnect(center);\n"
		 "    const a = workspace.clientArea(KWin.PlacementArea, w);\n"
		 "    w.frameGeometry = {x: a.x + Math.max(0, Math.floor((a.width - g.width) / 2)),\n"
		 "      y: a.y + Math.max(0, Math.floor((a.height - g.height) / 2)), width: g.width, height: g.height};\n"
		 "  };\n"
		 "  w.frameGeometryChanged.connect(center);\n"
		 "}\n"
		 "JS\n"
		 "timeout 1 qdbus6 $s.unloadScript $n\n"
		 "id=$(timeout 1 qdbus6 $s.loadScript \"$f\" $n) && timeout 1 qdbus6 org.kde.KWin /Scripting/Script$id "
		 "org.kde.kwin.Script.run\n"
		 "rm -f \"$f\"\n"
		 "{ sleep 3; timeout 1 qdbus6 $s.unloadScript $n; } 9>&- &\n",
		 (int)getpid(), w, h);
	run_sh(sh, 1);
}

/* F12 goes back to the Linux desktop used last, and so does quitting with Ctrl+Alt+Q. mac-gui records the desktop it
 * is started from; the viewer records the one the user goes to whenever the window loses the focus to another desktop
 * (Ctrl+Alt+arrows, Overview, a desktop shortcut), so the record does not go stale when macOS is entered or left some
 * other way. It also keeps mac-gui.viewer-focused, which tells mac-gui that F12 (a KWin shortcut when the keyboard is
 * not captured) was pressed in the viewer and should go back instead of bringing the viewer forward. */
static void note_viewer_focus_flag(int focused)
{
	const char *rdir = getenv("XDG_RUNTIME_DIR");
	char path[256];
	snprintf(path, sizeof(path), "%s/mac-gui.viewer-focused", (rdir && rdir[0]) ? rdir : "/tmp");
	FILE *f = fopen(path, "w");
	if (f) {
		fprintf(f, "%d\n", focused ? 1 : 0);
		fclose(f);
	}
}

static void note_viewer_focus(int focused)
{
	note_viewer_focus_flag(focused);
	if (focused)
		spawn_sh("r=${XDG_RUNTIME_DIR:-/tmp}; d=$(qdbus6 org.kde.KWin /KWin org.kde.KWin.currentDesktop) && "
			 "[ -n \"$d\" ] && printf '%s\\n' \"$d\" > \"$r/mac-gui.mac-desktop\"");
	else	/* KWin activates a window on the new desktop as it switches; give it a moment */
		spawn_sh("sleep 0.3; r=${XDG_RUNTIME_DIR:-/tmp}; d=$(qdbus6 org.kde.KWin /KWin org.kde.KWin.currentDesktop) || exit 0; "
			 "m=$(cat \"$r/mac-gui.mac-desktop\" 2>/dev/null); "
			 "[ -n \"$d\" ] && [ \"$d\" != \"$m\" ] && printf '%s\\n' \"$d\" > \"$r/mac-gui.prev-desktop\"; exit 0");
}

static void switch_back_to_linux(struct viewer_input *vi)
{
	if (vi) {
		release_held_mods(vi);
		release_held_media(vi);
	}
	if (g_tp)
		tp_suspend_for_kwin(g_tp, monotonic_ns());
	int desk = 1;
	const char *rdir = getenv("XDG_RUNTIME_DIR");
	char path[256];
	snprintf(path, sizeof(path), "%s/mac-gui.prev-desktop", (rdir && rdir[0]) ? rdir : "/tmp");
	FILE *f = fopen(path, "r");
	if (f) {
		int v = 0;
		if (fscanf(f, "%d", &v) == 1 && v >= 1 && v <= 20)
			desk = v;
		fclose(f);
	}
	char sc[48];
	snprintf(sc, sizeof(sc), "Switch to Desktop %d", desk);
	invoke_kde_shortcut("/component/kwin", sc);
}

static void trigger_brightness(uint32_t key)
{
	if (key == KEY_BRIGHTNESSDOWN)
		invoke_kde_shortcut("/component/org_kde_powerdevil", "Decrease Screen Brightness");
	else if (key == KEY_BRIGHTNESSUP)
		invoke_kde_shortcut("/component/org_kde_powerdevil", "Increase Screen Brightness");
}

static void on_wl_kbd_keymap(void *data, void *kbd, uint32_t format, int32_t fd, uint32_t size)
{
	(void)data; (void)kbd; (void)format; (void)size;
	if (fd >= 0)
		close(fd);
}

static void on_wl_kbd_enter(void *data, void *kbd, uint32_t serial, void *surface, void *keys)
{
	struct wl_hotkeys *w = data;
	(void)kbd; (void)serial; (void)keys;
	w->focused = (surface == w->surface);
}

static void on_wl_kbd_leave(void *data, void *kbd, uint32_t serial, void *surface)
{
	struct wl_hotkeys *w = data;
	(void)kbd; (void)serial; (void)surface;
	w->focused = 0;
	w->shift_held = 0;
	w->meta_held = 0;
	w->repeat_key = 0;
}

static void on_wl_kbd_key(void *data, void *kbd, uint32_t serial, uint32_t time, uint32_t key, uint32_t state)
{
	struct wl_hotkeys *w = data;
	(void)kbd; (void)serial; (void)time;
	int down = (state == 1);

	if (key == KEY_LEFTSHIFT) {
		w->shift_held = down ? (uint8_t)(w->shift_held | 1u) : (uint8_t)(w->shift_held & ~1u);
		return;
	}
	if (key == KEY_RIGHTSHIFT) {
		w->shift_held = down ? (uint8_t)(w->shift_held | 2u) : (uint8_t)(w->shift_held & ~2u);
		return;
	}
	if (key == KEY_LEFTMETA) {
		w->meta_held = down ? (uint8_t)(w->meta_held | 1u) : (uint8_t)(w->meta_held & ~1u);
		return;
	}
	if (key == KEY_RIGHTMETA) {
		w->meta_held = down ? (uint8_t)(w->meta_held | 2u) : (uint8_t)(w->meta_held & ~2u);
		return;
	}
	if (!w->focused)
		return;

	if (key == KEY_BRIGHTNESSDOWN || key == KEY_BRIGHTNESSUP) {
		if (down) {
			trigger_brightness(key);
			w->repeat_key = key;
			uint64_t delay_ms = (w->repeat_delay > 0) ? (uint64_t)w->repeat_delay : 400ULL;
			w->next_repeat_ns = monotonic_ns() + delay_ms * 1000000ULL;
		} else if (w->repeat_key == key) {
			w->repeat_key = 0;
		}
		return;
	}
	if (key == KEY_MUTE && down) {
		invoke_kde_shortcut("/component/kmix", w->meta_held ? "mic_mute" : "mute");
		return;
	}
	if ((key == KEY_MICMUTE || key == KEY_F20) && down) {
		invoke_kde_shortcut("/component/kmix", "mic_mute");
		return;
	}
	if (key == KEY_SWITCHVIDEOMODE && down) {
		invoke_kde_shortcut("/component/org_kde_kscreen_desktop", "ShowOSD");
		return;
	}
	/* KEY_PRINT is not handled here: SDL reports it as PrintScreen, and handle_event() turns that into the screenshot
	 * chord (with Ctrl as well as Shift). Taking it here too sent macOS the chord twice. */
	if (key == KEY_PLAYPAUSE || key == KEY_NEXTSONG || key == KEY_PREVIOUSSONG || key == KEY_STOPCD) {
		trigger_media_key(w->vi, key, down, w->shift_held != 0);
		return;
	}
	if (key == KEY_CALC && down) {
		trigger_macos_spotlight(w->vi);
		return;
	}
	if (key == KEY_PROG2 && down) {
		switch_back_to_linux(w->vi);
		return;
	}
}

static void on_wl_kbd_modifiers(void *data, void *kbd, uint32_t serial, uint32_t depressed, uint32_t latched, uint32_t locked, uint32_t group)
{
	/* The compositor's own modifier state, also sent on enter: right even when Shift or Super went down before the
	 * viewer had focus (the key events above never saw them). Standard xkb masks: Shift = bit 0, Mod4 (Super) = 6. */
	struct wl_hotkeys *w = data;
	(void)kbd; (void)serial; (void)latched; (void)locked; (void)group;
	w->shift_held = (depressed & 0x01u) ? 1u : 0u;
	w->meta_held = (depressed & 0x40u) ? 1u : 0u;
}

static void on_wl_kbd_repeat_info(void *data, void *kbd, int32_t rate, int32_t delay)
{
	struct wl_hotkeys *w = data;
	(void)kbd;
	w->repeat_rate = rate;
	w->repeat_delay = delay;
}

static const struct wl_keyboard_listener_stub wl_kbd_listener = {
	.keymap = on_wl_kbd_keymap,
	.enter = on_wl_kbd_enter,
	.leave = on_wl_kbd_leave,
	.key = on_wl_kbd_key,
	.modifiers = on_wl_kbd_modifiers,
	.repeat_info = on_wl_kbd_repeat_info,
};

static void on_wl_seat_caps(void *data, void *seat, uint32_t caps)
{
	struct wl_hotkeys *w = data;
	if ((caps & 2u) && !w->kbd) { /* WL_SEAT_CAPABILITY_KEYBOARD = 2 */
		w->kbd = w->proxy_marshal_flags(seat, 1u, w->iface_keyboard, w->proxy_get_version(seat), 0u, NULL);
		if (w->kbd) {
			w->proxy_add_listener(w->kbd, (void (**)(void))(void *)&wl_kbd_listener, w);
			w->active = 1;
			if (w->live_flag)
				*w->live_flag = 1;
		}
	} else if (!(caps & 2u) && w->kbd) {
		if (w->seat_ver >= 3u)
			w->proxy_marshal_flags(w->kbd, 0u, NULL, w->proxy_get_version(w->kbd), 1u);
		else
			w->proxy_destroy(w->kbd);
		w->kbd = NULL;
		w->active = 0;
		w->focused = 0;
		w->shift_held = 0;
		w->meta_held = 0;
		w->repeat_key = 0;
		if (w->live_flag)
			*w->live_flag = 0;
	}
}

static void on_wl_seat_name(void *data, void *seat, const char *name)
{
	(void)data; (void)seat; (void)name;
}

static const struct wl_seat_listener_stub wl_seat_listener = {
	.capabilities = on_wl_seat_caps,
	.name = on_wl_seat_name,
};

static void on_wl_reg_global(void *data, void *registry, uint32_t name, const char *interface, uint32_t version)
{
	struct wl_hotkeys *w = data;
	if (!w->seat && strcmp(interface, "wl_seat") == 0) {
		uint32_t v = version < 5u ? version : 5u;
		w->seat = w->proxy_marshal_flags(registry, 0u, w->iface_seat, v, 0u, name, "wl_seat", v, NULL);
		if (w->seat) {
			w->seat_ver = v;
			w->proxy_add_listener(w->seat, (void (**)(void))(void *)&wl_seat_listener, w);
		}
	}
}

static void on_wl_reg_remove(void *data, void *registry, uint32_t name)
{
	(void)data; (void)registry; (void)name;
}

static const struct wl_registry_listener_stub wl_reg_listener = {
	.global = on_wl_reg_global,
	.global_remove = on_wl_reg_remove,
};

static int wl_hotkeys_init(const struct sdl_api *sdl, void *win, struct viewer_input *vi, struct wl_hotkeys *w)
{
	memset(w, 0, sizeof(*w));
	w->vi = vi;
	w->repeat_rate = 15;
	w->repeat_delay = 400;
	if (!sdl->GetWindowWMInfo || !sdl->GetVersion)
		return -1;
	struct sdl_syswm_info wmi = {0};
	sdl->GetVersion(&wmi.version);
	if (!sdl->GetWindowWMInfo(win, &wmi) || wmi.subsystem != SDL_SYSWM_WAYLAND ||
	    !wmi.info.wl.display || !wmi.info.wl.surface)
		return -1;

	w->lib = dlopen("libwayland-client.so.0", RTLD_LAZY | RTLD_LOCAL);
	if (!w->lib)
		return -1;
#define WL_SYM(field, sym)                                     \
	do {                                                   \
		*(void **)(&w->field) = dlsym(w->lib, sym);    \
		if (!w->field) goto fail;                      \
	} while (0)
	WL_SYM(create_queue, "wl_display_create_queue");
	WL_SYM(destroy_queue, "wl_event_queue_destroy");
	WL_SYM(dispatch_queue_pending, "wl_display_dispatch_queue_pending");
	WL_SYM(roundtrip_queue, "wl_display_roundtrip_queue");
	WL_SYM(flush, "wl_display_flush");
	WL_SYM(proxy_create_wrapper, "wl_proxy_create_wrapper");
	WL_SYM(proxy_set_queue, "wl_proxy_set_queue");
	WL_SYM(proxy_wrapper_destroy, "wl_proxy_wrapper_destroy");
	WL_SYM(proxy_marshal_flags, "wl_proxy_marshal_flags");
	WL_SYM(proxy_add_listener, "wl_proxy_add_listener");
	WL_SYM(proxy_destroy, "wl_proxy_destroy");
	WL_SYM(proxy_get_version, "wl_proxy_get_version");
	WL_SYM(iface_registry, "wl_registry_interface");
	WL_SYM(iface_seat, "wl_seat_interface");
	WL_SYM(iface_keyboard, "wl_keyboard_interface");
#undef WL_SYM

	w->dpy = wmi.info.wl.display;
	w->surface = wmi.info.wl.surface;
	w->queue = w->create_queue(w->dpy);
	if (!w->queue)
		goto fail;
	void *dpy_wrap = w->proxy_create_wrapper(w->dpy);
	if (!dpy_wrap)
		goto fail;
	w->proxy_set_queue(dpy_wrap, w->queue);
	w->registry = w->proxy_marshal_flags(dpy_wrap, 1u, w->iface_registry, 1u, 0u, NULL);
	w->proxy_wrapper_destroy(dpy_wrap);
	if (!w->registry)
		goto fail;
	w->proxy_add_listener(w->registry, (void (**)(void))(void *)&wl_reg_listener, w);
	w->roundtrip_queue(w->dpy, w->queue);
	if (w->seat)
		w->roundtrip_queue(w->dpy, w->queue);
	if (w->active) {
		fprintf(stderr, "xnu-sdl-viewer: Wayland raw hotkey hook ready (F1/F2/F3/F4/F5/F8/F9/F11/F12)\n");
		return 0;
	}
fail:
	if (w->kbd) {
		if (w->seat_ver >= 3u)
			w->proxy_marshal_flags(w->kbd, 0u, NULL, w->proxy_get_version(w->kbd), 1u);
		else
			w->proxy_destroy(w->kbd);
	}
	if (w->seat) w->proxy_destroy(w->seat);
	if (w->registry) w->proxy_destroy(w->registry);
	if (w->queue) w->destroy_queue(w->queue);
	if (w->lib) dlclose(w->lib);
	memset(w, 0, sizeof(*w));
	return -1;
}

static void wl_hotkeys_poll(struct wl_hotkeys *w, uint64_t now_ns)
{
	/* Dispatch even with no keyboard: the seat's capabilities event that brings one back arrives on this queue. */
	if (!w->queue)
		return;
	w->dispatch_queue_pending(w->dpy, w->queue);
	if (!w->active)
		return;
	if (w->repeat_key && w->focused && w->repeat_rate > 0 && now_ns >= w->next_repeat_ns) {
		trigger_brightness(w->repeat_key);
		uint64_t step_ns = 1000000000ULL / (uint64_t)(w->repeat_rate > 25 ? 25 : w->repeat_rate);
		if (step_ns < 50000000ULL)
			step_ns = 50000000ULL;
		w->next_repeat_ns = now_ns + step_ns;
	}
}

static void wl_hotkeys_destroy(struct wl_hotkeys *w)
{
	if (!w->lib)
		return;
	if (w->kbd) {
		if (w->seat_ver >= 3u)
			w->proxy_marshal_flags(w->kbd, 0u, NULL, w->proxy_get_version(w->kbd), 1u);
		else
			w->proxy_destroy(w->kbd);
	}
	if (w->seat) w->proxy_destroy(w->seat);
	if (w->registry) w->proxy_destroy(w->registry);
	if (w->flush && w->dpy) w->flush(w->dpy);
	if (w->queue) w->destroy_queue(w->queue);
	dlclose(w->lib);
	memset(w, 0, sizeof(*w));
}

static void tp_wake(struct tp_ctx *tp)
{
	if (tp->wake_pipe[1] >= 0) {
		char c = 1;
		ssize_t r = write(tp->wake_pipe[1], &c, 1);
		(void)r;
	}
}

static void tp_set_want_grab(struct tp_ctx *tp, int want)
{
	if (!tp)
		return;
	if (tp->want_grab != want) {
		tp->want_grab = want;
		tp_wake(tp);
	}
}

/* Grace period after an explicit KWin yield (F12, Ctrl+Alt+arrows, 3-finger KWin swipe) so KWin has time to switch
 * desktops or activate Overview before incidental pointer motion re-grabs the touchpad. */
#define TP_KWIN_YIELD_NS 250000000ULL

static void tp_suspend_for_kwin(struct tp_ctx *tp, uint64_t now_ns)
{
	if (!tp)
		return;
	__atomic_store_n(&tp->yield_until_ns, now_ns + TP_KWIN_YIELD_NS, __ATOMIC_RELEASE);
	tp->suspended = 1;
	tp_set_want_grab(tp, 0);
}

static int sdl_scancode_is_typing(uint32_t sc)
{
	return (sc >= 4u && sc <= 39u) || sc == 40u ||
	       (sc >= 42u && sc <= 56u) || sc == 100u;
}

static inline int tp_slot_visible(const struct tp_slot *s)
{
	return s->active && s->palm == TP_PALM_NONE;
}

static const char *tp_palm_name(enum tp_palm_state p)
{
	switch (p) {
	case TP_PALM_HW:   return "hw";
	case TP_PALM_DWT:  return "dwt";
	case TP_PALM_EDGE: return "edge";
	default:           return "none";
	}
}

/*
 * 3-layer palm rejection (mirrors libinput's PTP touchpad heuristics since EVIOCGRAB bypasses libinput):
 *  1. Hardware MT_TOOL_PALM (ABS_MT_TOOL_TYPE == 2): sticky until contact lifts.
 *  2. Disable-While-Typing (DWT): new contacts landing within dwt_ns of a typing key (excluding modifiers
 *     and Cmd/Ctrl/Alt shortcuts) are suppressed until lift or an intentional post-DWT center drag.
 *  3. Edge exclusion zones: new contacts landing in the left/right edge_pct% strips are suppressed until they
 *     drag clearly into the center interior (with hysteresis, outside DWT).
 * Two contacts landing at almost the same time far apart are a wide pinch, not a palm beside a pointing
 * finger (that finger is near the middle). The edge zones let both through at once: one finger reaching macOS alone
 * and moving makes the whole gesture a pointer motion. And a later MT_TOOL_PALM does not end them: the touchpad
 * flags a finger resting on its top or bottom edge once it starts to move.
 * A physical click with no visible contact releases the most recently landed DWT/edge contact, the finger that
 * most likely clicked. Only that one: with a visible finger, or a second suppressed contact, also released, the
 * click would reach macOS with two fingers down and become a secondary click.
 */
#define TP_PINCH_LAND_NS 100000000ULL		/* the two fingers of a pinch land within this */
#define TP_PINCH_MIN_DX ((XNU_MT2_MAX_X * 85) / 121)	/* and at least 85 mm apart sideways, on the 121 mm pad */
#define TP_PINCH_MIN_DY ((XNU_MT2_MAX_Y * 30) / 76)	/* or 30 mm up and down, of 76 */
#define TP_PINCH_EDGE_DX ((XNU_MT2_MAX_X * 45) / 121)	/* on an edge strip also at most 45 mm sideways: a palm in the
							 * corner is further from the pointing finger */

static int tp_wide_pinch(const struct tp_slot *a, const struct tp_slot *b)
{
	uint64_t dt = a->down_ns > b->down_ns ? a->down_ns - b->down_ns : b->down_ns - a->down_ns;
	int32_t dx = a->start_x > b->start_x ? a->start_x - b->start_x : b->start_x - a->start_x;
	int32_t dy = a->start_y > b->start_y ? a->start_y - b->start_y : b->start_y - a->start_y;
	int on_edge = a->palm == TP_PALM_EDGE || b->palm == TP_PALM_EDGE;

	return dt <= TP_PINCH_LAND_NS &&
	       (dx >= TP_PINCH_MIN_DX || (dy >= TP_PINCH_MIN_DY && (!on_edge || dx <= TP_PINCH_EDGE_DX)));
}

static void tp_palm_update_frame(const struct tp_ctx *tp, struct tp_slot slots[TP_MAX_SLOTS],
				 int button, uint64_t now_ns)
{
	if (!tp->palm_enabled) {
		for (int i = 0; i < TP_MAX_SLOTS; i++) {
			slots[i].palm = TP_PALM_NONE;
			slots[i].newly_down = 0;
		}
		return;
	}

	uint64_t last_typing = __atomic_load_n(&tp->last_typing_ns, __ATOMIC_ACQUIRE);
	int in_dwt = (tp->dwt_ns > 0 && last_typing > 0 && now_ns >= last_typing &&
		      (now_ns - last_typing) < tp->dwt_ns);
	int32_t edge_w = (tp->edge_pct > 0 && tp->edge_pct < 45)
			     ? (XNU_MT2_MAX_X * tp->edge_pct) / 100 : 0;
	int32_t edge_exit = edge_w + edge_w / 2;
	const int32_t dwt_move_thresh = (XNU_MT2_MAX_X * 10) / 121; /* ~10 mm on 121 mm pad */

	for (int i = 0; i < TP_MAX_SLOTS; i++) {
		struct tp_slot *s = &slots[i];
		if (!s->active) {
			s->palm = TP_PALM_NONE;
			s->newly_down = 0;
			s->pinch = 0;
			continue;
		}
		if (s->newly_down) {
			s->start_x = s->x;
			s->start_y = s->y;
			s->down_ns = now_ns;
			s->newly_down = 0;
			s->pinch = 0;
			if (s->tool_type == MT_TOOL_PALM) {
				s->palm = TP_PALM_HW;
			} else if (in_dwt) {
				s->palm = TP_PALM_DWT;
			} else if (edge_w > 0 &&
				   (s->x < edge_w || s->x > (XNU_MT2_MAX_X - edge_w))) {
				s->palm = TP_PALM_EDGE;
			} else {
				s->palm = TP_PALM_NONE;
			}
			if (s->palm != TP_PALM_NONE && tp->debug)
				fprintf(stderr, "xnu-sdl-viewer: tp palm slot %d rejected (%s, x=%d y=%d)\n",
					i, tp_palm_name(s->palm), s->x, s->y);
			continue;
		}

		if (s->pinch)
			continue;
		if (s->tool_type == MT_TOOL_PALM) {
			if (s->palm != TP_PALM_HW && tp->debug)
				fprintf(stderr, "xnu-sdl-viewer: tp palm slot %d escalated to hw (x=%d y=%d)\n",
					i, s->x, s->y);
			s->palm = TP_PALM_HW;
			continue;
		}
		if (s->palm == TP_PALM_HW)
			continue;

		if (s->palm == TP_PALM_EDGE) {
			int in_center = (s->x >= edge_exit && s->x <= (XNU_MT2_MAX_X - edge_exit));
			if (in_center && !in_dwt) {
				if (tp->debug)
					fprintf(stderr, "xnu-sdl-viewer: tp palm slot %d edge released (x=%d)\n",
						i, s->x);
				s->palm = TP_PALM_NONE;
			}
		} else if (s->palm == TP_PALM_DWT) {
			int in_center = (edge_w == 0) || (s->x >= edge_w && s->x <= (XNU_MT2_MAX_X - edge_w));
			int32_t dx = s->x - s->start_x;
			int32_t dy = s->y - s->start_y;
			if (dx < 0) dx = -dx;
			if (dy < 0) dy = -dy;
			if (!in_dwt && in_center && (dx >= dwt_move_thresh || dy >= dwt_move_thresh)) {
				if (tp->debug)
					fprintf(stderr, "xnu-sdl-viewer: tp palm slot %d dwt released (dx=%d dy=%d)\n",
						i, dx, dy);
				s->palm = TP_PALM_NONE;
			}
		}
	}
	for (int i = 0; i < TP_MAX_SLOTS; i++) {
		for (int j = i + 1; j < TP_MAX_SLOTS; j++) {
			struct tp_slot *a = &slots[i], *b = &slots[j];
			if (!a->active || !b->active || (a->pinch && b->pinch) ||
			    (a->palm != TP_PALM_NONE && a->palm != TP_PALM_EDGE) ||
			    (b->palm != TP_PALM_NONE && b->palm != TP_PALM_EDGE) || !tp_wide_pinch(a, b))
				continue;
			if (tp->debug)
				fprintf(stderr, "xnu-sdl-viewer: tp slots %d, %d are a wide pinch (%d,%d %s and %d,%d %s)\n", i, j,
					a->x, a->y, tp_palm_name(a->palm), b->x, b->y, tp_palm_name(b->palm));
			a->pinch = b->pinch = 1;
			a->palm = b->palm = TP_PALM_NONE;
		}
	}
	if (!button)
		return;
	int clicker = -1;
	for (int i = 0; i < TP_MAX_SLOTS; i++) {
		if (tp_slot_visible(&slots[i]))
			return;
		if (slots[i].active && (slots[i].palm == TP_PALM_DWT || slots[i].palm == TP_PALM_EDGE) &&
		    (clicker < 0 || slots[i].down_ns >= slots[clicker].down_ns))
			clicker = i;
	}
	if (clicker >= 0) {
		if (tp->debug)
			fprintf(stderr, "xnu-sdl-viewer: tp palm slot %d released by the click (%s)\n",
				clicker, tp_palm_name(slots[clicker].palm));
		slots[clicker].palm = TP_PALM_NONE;
	}
}

static void tp_log_state(const char *what, const struct tp_slot slots[TP_MAX_SLOTS], int button,
			 const int guest_active[TP_MAX_SLOTS], int guest_button, int extra)
{
	char buf[512];
	int o = snprintf(buf, sizeof(buf), "xnu-sdl-viewer: tp %s (%d): touchpad", what, extra);
	for (int i = 0; i < TP_MAX_SLOTS && o < (int)sizeof(buf) - 48; i++)
		if (slots[i].active) {
			o += snprintf(buf + o, sizeof(buf) - (size_t)o, " %d:%d@%d,%d", i, slots[i].tracking_id,
				      slots[i].x, slots[i].y);
			if (slots[i].palm != TP_PALM_NONE)
				o += snprintf(buf + o, sizeof(buf) - (size_t)o, "[P:%s]", tp_palm_name(slots[i].palm));
		}
	o += snprintf(buf + o, sizeof(buf) - (size_t)o, " btn %d; guest", button);
	for (int i = 0; i < TP_MAX_SLOTS && o < (int)sizeof(buf) - 12; i++)
		if (guest_active[i])
			o += snprintf(buf + o, sizeof(buf) - (size_t)o, " %d", i);
	snprintf(buf + o, sizeof(buf) - (size_t)o, " btn %d", guest_button);
	fprintf(stderr, "%s\n", buf);
}

static void tp_emit_guest_sync(struct tp_ctx *tp, const struct tp_slot slots[TP_MAX_SLOTS], int button,
			       int guest_active[TP_MAX_SLOTS], int *guest_button)
{
	struct xnu_ev out[TP_MAX_SLOTS * 7 + 4];
	size_t n = 0;

	for (int i = 0; i < TP_MAX_SLOTS; i++) {
		if (tp_slot_visible(&slots[i])) {
			out[n++] = (struct xnu_ev){ EV_ABS, ABS_MT_SLOT, i };
			if (!guest_active[i]) {
				out[n++] = (struct xnu_ev){ EV_ABS, ABS_MT_TRACKING_ID, slots[i].tracking_id >= 0 ? slots[i].tracking_id : i + 1 };
				guest_active[i] = 1;
				if (tp->debug)
					fprintf(stderr, "xnu-sdl-viewer: tp guest slot %d down (id %d)\n", i, slots[i].tracking_id);
			}
			out[n++] = (struct xnu_ev){ EV_ABS, ABS_MT_POSITION_X, slots[i].x };
			out[n++] = (struct xnu_ev){ EV_ABS, ABS_MT_POSITION_Y, slots[i].y };
			if (slots[i].major > 0)
				out[n++] = (struct xnu_ev){ EV_ABS, ABS_MT_TOUCH_MAJOR, slots[i].major };
			if (slots[i].minor > 0)
				out[n++] = (struct xnu_ev){ EV_ABS, ABS_MT_TOUCH_MINOR, slots[i].minor };
			if (slots[i].pressure > 0)
				out[n++] = (struct xnu_ev){ EV_ABS, ABS_MT_PRESSURE, slots[i].pressure };
		} else if (guest_active[i]) {
			out[n++] = (struct xnu_ev){ EV_ABS, ABS_MT_SLOT, i };
			out[n++] = (struct xnu_ev){ EV_ABS, ABS_MT_TRACKING_ID, -1 };
			guest_active[i] = 0;
			if (tp->debug)
				fprintf(stderr, "xnu-sdl-viewer: tp guest slot %d up\n", i);
		}
	}
	if (button != *guest_button) {
		out[n++] = (struct xnu_ev){ EV_KEY, XNU_BTN_TRACKPAD, button ? 1 : 0 };
		*guest_button = button;
		if (tp->debug)
			fprintf(stderr, "xnu-sdl-viewer: tp guest button %d\n", button);
	}
	if (n > 0) {
		out[n++] = (struct xnu_ev){ EV_SYN, SYN_REPORT, 0 };
		write_events(&tp->vi->in_fd, tp->vi->in_path, out, n);
	}
}

static void tp_release_guest_touches(struct tp_ctx *tp, int guest_active[TP_MAX_SLOTS], int *guest_button)
{
	struct tp_slot empty[TP_MAX_SLOTS];
	memset(empty, 0, sizeof(empty));
	tp_emit_guest_sync(tp, empty, 0, guest_active, guest_button);
}

/* Read the touchpad's whole state back from the kernel: after SYN_DROPPED (the evdev buffer overflowed and the events
 * since are lost, see Documentation/input/event-codes.rst) and after the grab (fingers already down). */
static void tp_resync(struct tp_ctx *tp, struct tp_slot slots[TP_MAX_SLOTS], int *cur_slot, int *button)
{
	struct {
		uint32_t code;
		int32_t values[TP_MAX_SLOTS];
	} req;
	static const uint32_t codes[] = { ABS_MT_TRACKING_ID, ABS_MT_POSITION_X, ABS_MT_POSITION_Y,
					  ABS_MT_TOUCH_MAJOR, ABS_MT_TOUCH_MINOR, ABS_MT_PRESSURE,
					  ABS_MT_TOOL_TYPE };
	int32_t vals[7][TP_MAX_SLOTS];

	for (size_t c = 0; c < sizeof(codes) / sizeof(codes[0]); c++) {
		memset(&req, 0, sizeof(req));
		req.code = codes[c];
		for (int i = 0; i < TP_MAX_SLOTS; i++)
			req.values[i] = codes[c] == ABS_MT_TRACKING_ID ? -1 : 0;
		if (ioctl(tp->tp_fd, EVIOCGMTSLOTS(sizeof(req)), &req) < 0 && codes[c] == ABS_MT_TRACKING_ID)
			return; /* keep the current state rather than drop every finger */
		memcpy(vals[c], req.values, sizeof(vals[c]));
	}
	for (int i = 0; i < TP_MAX_SLOTS; i++) {
		struct tp_slot *s = &slots[i];
		int was_active = s->active;
		int32_t prev_id = s->tracking_id;
		s->tracking_id = vals[0][i];
		s->active = vals[0][i] >= 0;
		s->x = tp_scale(vals[1][i], tp->min_x, tp->max_x, XNU_MT2_MAX_X);
		s->y = tp_scale(vals[2][i], tp->min_y, tp->max_y, XNU_MT2_MAX_Y);
		s->major = vals[3][i];
		s->minor = vals[4][i];
		s->pressure = vals[5][i];
		s->tool_type = vals[6][i];
		if (!s->active) {
			s->palm = TP_PALM_NONE;
			s->newly_down = 0;
		} else if (!was_active || s->tracking_id != prev_id) {
			s->newly_down = 1;
			s->palm = TP_PALM_NONE;
		}
	}
	struct input_absinfo slot_info;
	if (ioctl(tp->tp_fd, EVIOCGABS(ABS_MT_SLOT), &slot_info) == 0 &&
	    slot_info.value >= 0 && slot_info.value < TP_MAX_SLOTS)
		*cur_slot = slot_info.value;
	uint8_t keys[(KEY_MAX + 7) / 8];
	memset(keys, 0, sizeof(keys));
	if (ioctl(tp->tp_fd, EVIOCGKEY(sizeof(keys)), keys) >= 0)
		*button = test_bit_u8(keys, BTN_LEFT);
}

/* tp_fd was just opened (start-up or after it came back): kick the other clients once the touchpad is idle, which heals
 * state left behind by an earlier instance that crashed, was killed or timed out holding the grab. */
static void tp_opened(struct tp_ctx *tp, int writable)
{
	tp->ho.can_inject = writable && tp->peer_resync;
	tp->ho.debug = tp->debug;
	tp->ho.resync_pending = 1;
	tp_ho_ghost_arm(&tp->ho);	/* an earlier instance may have left one */
}

/* The touchpad's fd failed (ENODEV, POLLERR/POLLHUP: the device went away, e.g. i2c-hid rebound it): give the guest its
 * fingers back and close it; the thread opens it again when it reappears. */
static void tp_lost(struct tp_ctx *tp, int *grabbed, int guest_active[TP_MAX_SLOTS], int *guest_button)
{
	fprintf(stderr, "xnu-sdl-viewer: touchpad %s went away; waiting for it to come back\n", tp->dev_path);
	tp_release_guest_touches(tp, guest_active, guest_button);
	close(tp->tp_fd);
	tp->tp_fd = -1;
	*grabbed = 0;
	tp->is_grabbed = 0;
	if (tp->push_event) {
		union sdl_event uev = {0};
		uev.type = SDL_USEREVENT;
		tp->push_event(&uev);
	}
}

static void *touchpad_thread(void *arg)
{
	struct tp_ctx *tp = (struct tp_ctx *)arg;
	struct tp_slot slots[TP_MAX_SLOTS];
	struct tp_slot tap_snapshot[TP_MAX_SLOTS];
	int guest_active[TP_MAX_SLOTS] = {0};
	int guest_button = 0;
	int cur_slot = 0;
	int button = 0;
	int grabbed = 0;
	int dropped = 0;	/* SYN_DROPPED seen: ignore events up to the next SYN_REPORT, then resync */
	int prev_active = 0;	/* fingers down at the previous SYN_REPORT */
	enum tp_gesture_state gstate = TP_PASS;
	int32_t start_cx = 0, start_cy = 0;
	uint64_t start_3f_ns = 0;
	int ran_shortcut = 0;	/* the 3-finger swipe ran a KWin shortcut: release the touchpad once the fingers lift */

	memset(slots, 0, sizeof(slots));
	memset(tap_snapshot, 0, sizeof(tap_snapshot));
	for (int i = 0; i < TP_MAX_SLOTS; i++)
		slots[i].tracking_id = -1;

	uint64_t last_open_try_ns = 0;

	while (!g_stop && !tp->stop) {
		if (tp->tp_fd < 0) {
			uint64_t now_ns = monotonic_ns();
			if (now_ns - last_open_try_ns >= 1000000000ULL) {
				last_open_try_ns = now_ns;
				int writable;
				tp->tp_fd = open_touchpad_device(tp->want_path, tp->dev_path, sizeof(tp->dev_path),
								 &tp->min_x, &tp->max_x, &tp->min_y, &tp->max_y, &writable);
				if (tp->tp_fd >= 0) {
					fprintf(stderr, "xnu-sdl-viewer: touchpad back on %s\n", tp->dev_path);
					tp_opened(tp, writable);
				}
			}
			if (tp->tp_fd < 0) {
				struct pollfd wp = { .fd = tp->wake_pipe[0], .events = POLLIN };
				if (poll(&wp, 1, 1000) > 0) {
					char cbuf[32];
					while (read(tp->wake_pipe[0], cbuf, sizeof(cbuf)) > 0)
						;
				}
				continue;
			}
		}
		int want = tp->want_grab ? 1 : 0;
		int poll_ms = 200;
		/* A kick owed from the open or from a release with a finger down: run it once the touchpad is idle. */
		if (!grabbed && tp->ho.can_inject && tp_ho_ghost_check(tp->tp_fd, &tp->ho, monotonic_ns()) > 0)
			poll_ms = 50;	/* a contact after one of our writes: make sure it is a real one (see Ghost contacts) */
		if (!grabbed && tp->ho.resync_pending) {
			tp_resync_peers(tp->tp_fd, &tp->ho, "open/deferred");
			if (tp->ho.resync_pending)
				poll_ms = poll_ms < 100 ? poll_ms : 100;
		}
		/* Take or give back the touchpad only while no finger is on it. A grab in the middle of a touch (focus
		 * coming back at the end of a KWin 3-finger swipe) or a release in the middle of one leaves libinput and
		 * KWin's gesture handlers with touches that never end or never began: InputActions (kwin_gestures)
		 * crashed KWin in TouchpadTriggerHandler::touchMotion after one. */
		int busy = want != grabbed ? tp_ho_fingers_down(tp->tp_fd) : 0;
		if (busy < 0 && errno == ENODEV) {
			tp_lost(tp, &grabbed, guest_active, &guest_button);
			continue;
		}
		if (busy) {
			if (!want)
				tp_release_guest_touches(tp, guest_active, &guest_button);	/* macOS lets go now */
			poll_ms = 20;
		} else if (want != grabbed) {
			if (want) {
				int grab_rc = tp_handover_grab(tp->tp_fd, &tp->ho);
				if (grab_rc < 0 && errno == ENODEV) {
					tp_lost(tp, &grabbed, guest_active, &guest_button);
					continue;
				}
				if (grab_rc == 1)
					poll_ms = 20;	/* a finger landed just now: try again once it lifts */
				if (grab_rc == 0) {
					grabbed = 1;
					tp->is_grabbed = 1;
					cur_slot = 0;
					button = 0;
					gstate = TP_PASS;
					ran_shortcut = 0;
					dropped = 0;
					memset(slots, 0, sizeof(slots));
					for (int i = 0; i < TP_MAX_SLOTS; i++)
						slots[i].tracking_id = -1;
					tp_resync(tp, slots, &cur_slot, &button);
					tp_palm_update_frame(tp, slots, button, monotonic_ns());
					prev_active = 0;
					for (int i = 0; i < TP_MAX_SLOTS; i++)
						prev_active += tp_slot_visible(&slots[i]);
					if (tp->debug)
						tp_log_state("grabbed", slots, button, guest_active, guest_button, prev_active);
					if (tp->push_event) {
						union sdl_event uev = {0};
						uev.type = SDL_USEREVENT;
						tp->push_event(&uev);
					}
				}
			} else {
				/* Every release goes through here: focus loss, the KWin suspend after a 3-finger swipe,
				 * Ctrl+Alt+arrows, SIGUSR1 and keyboard-grab changes all only clear want_grab. */
				tp_release_guest_touches(tp, guest_active, &guest_button);
				int susp = tp->suspended;
				if (tp->debug)
					tp_log_state(susp ? "released (KWin)" : "released", slots, button, guest_active,
						     guest_button, 0);
				if (tp_handover_release(tp->tp_fd, &tp->ho, susp ? "release, KWin" : "release") < 0 &&
				    errno == ENODEV) {
					tp_lost(tp, &grabbed, guest_active, &guest_button);
					continue;
				}
				grabbed = 0;
				tp->is_grabbed = 0;
				gstate = TP_PASS;
				ran_shortcut = 0;
				if (tp->push_event) {
					union sdl_event uev = {0};
					uev.type = SDL_USEREVENT;
					tp->push_event(&uev);
				}
			}
		}

		struct pollfd pfds[2];
		pfds[0] = (struct pollfd){ .fd = tp->wake_pipe[0], .events = POLLIN };
		pfds[1] = (struct pollfd){ .fd = tp->tp_fd, .events = grabbed ? POLLIN : 0 };
		int nfds = grabbed ? 2 : 1;
		int r = poll(pfds, (nfds_t)nfds, poll_ms);
		if (r <= 0)
			continue;
		if (pfds[0].revents & POLLIN) {
			char cbuf[32];
			while (read(tp->wake_pipe[0], cbuf, sizeof(cbuf)) > 0)
				;
		}
		if (g_tp_dump) {
			g_tp_dump = 0;
			tp_log_state(grabbed ? "state, grabbed" : "state, not grabbed", slots, button, guest_active, guest_button,
				     (int)gstate);
		}
		if (grabbed && (pfds[1].revents & (POLLERR | POLLHUP | POLLNVAL))) {
			tp_lost(tp, &grabbed, guest_active, &guest_button);
			continue;
		}
		if (!grabbed || !(pfds[1].revents & POLLIN))
			continue;

		struct input_event evs[64];
		ssize_t nbytes;
		while ((nbytes = read(tp->tp_fd, evs, sizeof(evs))) > 0) {
			size_t count = (size_t)nbytes / sizeof(evs[0]);
			for (size_t i = 0; i < count; i++) {
				const struct input_event *e = &evs[i];
				if (e->type == EV_SYN && e->code == SYN_DROPPED) {
					dropped = 1;
					continue;
				}
				if (dropped) {
					if (e->type != EV_SYN || e->code != SYN_REPORT)
						continue;
					/* The frame after the drop: take the state from the kernel, then handle it as a frame. */
					dropped = 0;
					tp_resync(tp, slots, &cur_slot, &button);
				}
				if (e->type == EV_ABS) {
					switch (e->code) {
					case ABS_MT_SLOT:
						if (e->value >= 0 && e->value < TP_MAX_SLOTS)
							cur_slot = e->value;
						break;
					case ABS_MT_TRACKING_ID:
						if (e->value >= 0) {
							slots[cur_slot].tracking_id = e->value;
							slots[cur_slot].active = 1;
							slots[cur_slot].newly_down = 1;
							slots[cur_slot].palm = TP_PALM_NONE;
							slots[cur_slot].major = 0;
							slots[cur_slot].minor = 0;
							slots[cur_slot].pressure = 0;
							/* Do NOT reset tool_type: Linux input core suppresses unchanged
							 * ABS_MT_TOOL_TYPE across touches in the same slot. */
						} else {
							slots[cur_slot].tracking_id = -1;
							slots[cur_slot].active = 0;
							slots[cur_slot].newly_down = 0;
							slots[cur_slot].palm = TP_PALM_NONE;
						}
						break;
					case ABS_MT_TOOL_TYPE:
						slots[cur_slot].tool_type = e->value;
						break;
					case ABS_MT_POSITION_X:
						slots[cur_slot].x = tp_scale(e->value, tp->min_x, tp->max_x, XNU_MT2_MAX_X);
						break;
					case ABS_MT_POSITION_Y:
						slots[cur_slot].y = tp_scale(e->value, tp->min_y, tp->max_y, XNU_MT2_MAX_Y);
						break;
					case ABS_MT_TOUCH_MAJOR:
						slots[cur_slot].major = e->value;
						break;
					case ABS_MT_TOUCH_MINOR:
						slots[cur_slot].minor = e->value;
						break;
					case ABS_MT_PRESSURE:
						slots[cur_slot].pressure = e->value;
						break;
					default:
						break;
					}
				} else if (e->type == EV_KEY && e->code == BTN_LEFT) {
					button = e->value ? 1 : 0;
				} else if (e->type == EV_SYN && e->code == SYN_REPORT) {
					uint64_t frame_ns = monotonic_ns();
					tp_palm_update_frame(tp, slots, button, frame_ns);
					int active = 0;
					int64_t sum_x = 0, sum_y = 0;
					for (int s = 0; s < TP_MAX_SLOTS; s++) {
						if (tp_slot_visible(&slots[s])) {
							active++;
							sum_x += slots[s].x;
							sum_y += slots[s].y;
						}
					}
					int32_t cx = active ? (int32_t)(sum_x / active) : 0;
					int32_t cy = active ? (int32_t)(sum_y / active) : 0;
					int was_active = prev_active;
					prev_active = active;
					if (!tp->want_grab)
						continue;	/* waiting for the fingers to lift before releasing the touchpad */
					if (tp->debug && active != was_active)
						tp_log_state("fingers", slots, button, guest_active, guest_button, (int)gstate);

					if (tp->all_gestures) {
						tp_emit_guest_sync(tp, slots, button, guest_active, &guest_button);
						continue;
					}

					if (gstate == TP_3F_CONSUMED) {
						if (active == 0 && !button) {
							gstate = TP_PASS;
							if (ran_shortcut) {
								/* KWin's Overview or Grid View is up, or another desktop: it needs the touchpad
								 * and the viewer may still have the focus. */
								ran_shortcut = 0;
								__atomic_store_n(&tp->yield_until_ns,
										 monotonic_ns() + TP_KWIN_YIELD_NS,
										 __ATOMIC_RELEASE);
								tp->suspended = 1;
								tp->want_grab = 0;
								break;
							}
						}
						continue;
					}

					/* Only a third finger landing starts a possible 3-finger swipe or tap: lifting one finger of
					 * four (the end of a 4-finger gesture) must not, or a quick lift of the other three becomes
					 * a 3-finger tap (Look Up) in macOS. */
					if (gstate == TP_PASS && active == 3 && was_active < 3 && !button) {
						gstate = TP_3F_PEND;
						start_cx = cx;
						start_cy = cy;
						start_3f_ns = monotonic_ns();
						memcpy(tap_snapshot, slots, sizeof(tap_snapshot));
						continue;
					}

					if (gstate == TP_3F_PEND) {
						if (active >= 4) {
							/* 4-finger macOS gesture (Mission Control / App Exposé / Spaces). */
							gstate = TP_PASS;
							tp_emit_guest_sync(tp, slots, button, guest_active, &guest_button);
						} else if (active == 3 && !button) {
							int32_t dx = cx - start_cx;
							int32_t dy = cy - start_cy;
							int32_t adx = dx < 0 ? -dx : dx;
							int32_t ady = dy < 0 ? -dy : dy;
							if (adx >= 520 || ady >= 390) {
								tp_release_guest_touches(tp, guest_active, &guest_button);
								const char *sc;
								if (adx >= ady)
									sc = (dx > 0) ? "Switch One Desktop to the Left"
										      : "Switch One Desktop to the Right";
								else
									sc = (dy < 0) ? "Overview" : "Grid View";
								tp_invoke_kwin_shortcut(sc);
								ran_shortcut = 1;
								gstate = TP_3F_CONSUMED;
							}
						} else if (active == 0 && !button) {
							uint64_t dt_ns = monotonic_ns() - start_3f_ns;
							if (dt_ns < 280000000ULL) {
								/* Quick 3-finger tap -> pass to macOS for Look Up. */
								tp_emit_guest_sync(tp, tap_snapshot, 0, guest_active, &guest_button);
								struct timespec ts = { 0, 12000000 };
								nanosleep(&ts, NULL);
								tp_release_guest_touches(tp, guest_active, &guest_button);
							} else {
								tp_release_guest_touches(tp, guest_active, &guest_button);
							}
							gstate = TP_PASS;
						} else {
							gstate = TP_PASS;
							tp_emit_guest_sync(tp, slots, button, guest_active, &guest_button);
						}
						continue;
					}

					tp_emit_guest_sync(tp, slots, button, guest_active, &guest_button);
				}
			}
			if (!tp->want_grab)
				break;	/* released (suspended above): leave the rest to KWin */
		}
	}

	if (grabbed) {
		/* Exit (quit, SIGINT/SIGTERM, Ctrl+Alt+Q, the watchdog): give the fingers a moment to lift so the release
		 * stays on an idle touchpad and the kick can run. If they stay down, release anyway: the pending lifts reach
		 * everyone, and the next instance's open kick heals the per-slot values. */
		tp_release_guest_touches(tp, guest_active, &guest_button);
		for (int i = 0; i < 25 && tp_ho_fingers_down(tp->tp_fd) > 0; i++) {
			struct timespec ts = { 0, 20000000 };
			nanosleep(&ts, NULL);
		}
		tp_handover_release(tp->tp_fd, &tp->ho, "exit");
		tp->is_grabbed = 0;
	}
	/* A kick still owed (a finger or resting palm stayed down at the release, or one landed during the kick) would
	 * otherwise never run: no later instance may come to do its open kick, and KDE would stay a finger short. Wait for
	 * the touchpad to go idle, bounded (the main thread joins this one, the watchdog waits for exited). */
	if (tp->tp_fd >= 0 && tp->ho.can_inject && tp->ho.resync_pending) {
		for (int i = 0; i < 150 && tp->ho.resync_pending; i++) {
			if (tp_ho_fingers_down(tp->tp_fd) == 0)
				tp_resync_peers(tp->tp_fd, &tp->ho, "exit, pending");
			if (tp->ho.resync_pending) {
				struct timespec ts = { 0, 20000000 };
				nanosleep(&ts, NULL);
			}
		}
	}
	tp->exited = 1;
	return NULL;
}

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

/* Buttons the guest got pressed through SDL, released: when the touchpad is grabbed (its button's release then comes
 * through evdev to the touchpad thread, never as an SDL event) or the window loses the focus. A click that focuses the
 * window and so starts the grab left the guest's tablet button down. */
static void release_held_buttons(struct viewer_input *vi)
{
	static const uint16_t codes[3] = { BTN_LEFT, BTN_RIGHT, BTN_MIDDLE };
	struct xnu_ev out[8];
	size_t n = 0;

	for (int b = 0; b < 3; b++)
		if (vi->held_buttons & (1u << b))
			out[n++] = (struct xnu_ev){ EV_KEY, codes[b], 0 };
	vi->held_buttons = 0;
	if (n) {
		out[n++] = (struct xnu_ev){ EV_SYN, SYN_REPORT, 0 };
		write_events(&vi->in_fd, vi->in_path, out, n);
	}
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

/*
 * Query KWin's org.kde.kwin.Effects.activeEffects over session D-Bus via dlopen("libsystemd.so.0") (no build
 * dependency, ~0.2 ms roundtrip, 100 ms timeout).
 *
 * When the user switches virtual desktops inside KWin Overview (e.g. clicking VD2 in the top bar while Overview stays
 * open), KWin activates the fullscreen viewer on VD2 (wl_keyboard.enter -> SDL_WINDOWEVENT_FOCUS_GAINED) and
 * PointerInputRedirection::update() sends wl_pointer.enter (which SDL3 turns into SDL_WINDOWEVENT_ENTER + a synthetic
 * SDL_MOUSEMOTION) even though Overview still owns the screen and input. Querying activeEffects tells us authoritatively
 * whether a fullscreen KWin overlay effect is active; on non-KDE compositors or if D-Bus is unavailable it returns -1
 * and the viewer falls back to the compositor-agnostic pointer filter.
 */
struct kwin_overlay {
	void *lib;
	void *bus; /* sd_bus * */
	int tried_dlopen;
	uint64_t retry_after_ns;
	uint64_t last_active_ns;
	int last_result;
	int (*open_user)(void **ret);
	int (*set_timeout)(void *bus, uint64_t usec);
	int (*get_strv)(void *bus, const char *dest, const char *path, const char *iface,
			const char *member, void *reterr, char ***ret);
	void *(*flush_close_unref)(void *bus);
};

static int kwin_effect_blocks_grab(const char *name)
{
	if (!name)
		return 0;
	return strcmp(name, "overview") == 0 ||
	       strcmp(name, "windowview") == 0 ||
	       strcmp(name, "tileseditor") == 0 ||
	       strcmp(name, "cube") == 0 ||
	       strcmp(name, "desktopgrid") == 0 ||
	       strcmp(name, "logout") == 0 ||
	       strcmp(name, "sessionquit") == 0 ||
	       strcmp(name, "colorpicker") == 0;
}

/* Returns 1 if a fullscreen KWin overlay effect is active, 0 if KWin reports none, -1 if unavailable. */
static int kwin_overlay_is_active(struct kwin_overlay *ko, uint64_t now_ns, int allow_cache)
{
	if (!ko)
		return -1;
	if (allow_cache && ko->last_result == 1 && now_ns >= ko->last_active_ns &&
	    (now_ns - ko->last_active_ns) < 15000000ULL)
		return 1;
	if (!ko->tried_dlopen) {
		ko->tried_dlopen = 1;
		ko->lib = dlopen("libsystemd.so.0", RTLD_LAZY | RTLD_LOCAL);
		if (ko->lib) {
			*(void **)(&ko->open_user) = dlsym(ko->lib, "sd_bus_open_user");
			*(void **)(&ko->set_timeout) = dlsym(ko->lib, "sd_bus_set_method_call_timeout");
			*(void **)(&ko->get_strv) = dlsym(ko->lib, "sd_bus_get_property_strv");
			*(void **)(&ko->flush_close_unref) = dlsym(ko->lib, "sd_bus_flush_close_unref");
			if (!ko->open_user || !ko->get_strv || !ko->flush_close_unref) {
				dlclose(ko->lib);
				ko->lib = NULL;
			}
		}
	}
	if (!ko->lib)
		return -1;
	if (!ko->bus) {
		if (now_ns < ko->retry_after_ns)
			return -1;
		if (ko->open_user(&ko->bus) < 0 || !ko->bus) {
			ko->bus = NULL;
			ko->retry_after_ns = now_ns + 5000000000ULL;
			return -1;
		}
		if (ko->set_timeout)
			ko->set_timeout(ko->bus, 100000ULL); /* 100 ms max so a wedged compositor never stalls the viewer */
	}
	char **effects = NULL;
	int rc = ko->get_strv(ko->bus, "org.kde.KWin", "/Effects", "org.kde.kwin.Effects",
			      "activeEffects", NULL, &effects);
	if (rc < 0) {
		ko->flush_close_unref(ko->bus);
		ko->bus = NULL;
		ko->retry_after_ns = now_ns + 5000000000ULL;
		ko->last_result = -1;
		return -1;
	}
	int active = 0;
	if (effects) {
		for (size_t i = 0; effects[i]; i++) {
			if (!active && kwin_effect_blocks_grab(effects[i]))
				active = 1;
			free(effects[i]);
		}
		free(effects);
	}
	ko->last_result = active;
	if (active)
		ko->last_active_ns = now_ns;
	return active;
}

static void kwin_overlay_destroy(struct kwin_overlay *ko)
{
	if (!ko)
		return;
	if (ko->bus && ko->flush_close_unref)
		ko->flush_close_unref(ko->bus);
	if (ko->lib)
		dlclose(ko->lib);
	memset(ko, 0, sizeof(*ko));
}

/* ---- Touchscreen grab (on unless XNU_TOUCHSCREEN=0): while the viewer is fullscreen and focused, the touchscreen's
 * evdev device is held with EVIOCGRAB and its multi-touch frames go straight to the guest, so KWin sees no touches and
 * its three- and four-finger touchscreen gestures do not take the swipes meant for macOS. Out of fullscreen the touches
 * reach the viewer through SDL (ts_handle_event). The grab changes only while no finger is down, so neither side is
 * left with a touch that never ends. The device: $XNU_TOUCHSCREEN_DEV, else the first direct-input multi-touch device
 * that opens read-write (70-xnulinux-touchscreen.rules gives the seat's user access). Fullscreen shows the guest's
 * screen across the whole panel, so the device's range maps onto the guest's 0..32767. */
static volatile sig_atomic_t g_ts_want_grab;
static int g_ts_wake[2] = { -1, -1 };
static int g_ts_out = -1;	/* the grab thread's /dev/xnu-input, under g_in_lock: SIGUSR1 closes it, ts_write() opens it again */

static int ts_write(const struct xnu_ev *evs, size_t count)	/* 0, or -1: /dev/xnu-input does not open */
{
	int err = 0;

	pthread_mutex_lock(&g_in_lock);
	if (!g_in_released) {
		if (g_ts_out < 0)
			g_ts_out = open("/dev/xnu-input", O_WRONLY | O_CLOEXEC);
		if (g_ts_out < 0)
			err = -1;
		else if (count) {
			ssize_t w = write(g_ts_out, evs, count * sizeof(evs[0]));
			(void)w;
		}
	}
	pthread_mutex_unlock(&g_in_lock);
	return err;
}

static void ts_close_out(void)	/* with g_in_lock held */
{
	if (g_ts_out >= 0)
		close(g_ts_out);
	g_ts_out = -1;
}

static void ts_set_want_grab(int want)
{
	want = want ? 1 : 0;
	if (g_ts_want_grab == want)
		return;
	g_ts_want_grab = want;
	if (g_ts_wake[1] >= 0) {
		char c = 1;
		ssize_t w = write(g_ts_wake[1], &c, 1);
		(void)w;
	}
}

static int ts_open_device(char *path, size_t path_sz)
{
	const char *env = getenv("XNU_TOUCHSCREEN_DEV");
	if (env && env[0]) {
		snprintf(path, path_sz, "%s", env);
		return open(path, O_RDWR | O_NONBLOCK | O_CLOEXEC);
	}
	DIR *d = opendir("/dev/input");
	if (!d)
		return -1;
	struct dirent *de;
	int fd = -1;
	while (fd < 0 && (de = readdir(d))) {
		if (strncmp(de->d_name, "event", 5))
			continue;
		snprintf(path, path_sz, "/dev/input/%s", de->d_name);
		int f = open(path, O_RDWR | O_NONBLOCK | O_CLOEXEC);
		if (f < 0)
			continue;
		uint8_t props[(INPUT_PROP_MAX + 8) / 8] = {0}, abs[(ABS_MAX + 8) / 8] = {0};
		if (ioctl(f, EVIOCGPROP(sizeof(props)), props) >= 0 && ioctl(f, EVIOCGBIT(EV_ABS, sizeof(abs)), abs) >= 0 &&
		    test_bit_u8(props, INPUT_PROP_DIRECT) && test_bit_u8(abs, ABS_MT_SLOT) && test_bit_u8(abs, ABS_MT_POSITION_X))
			fd = f;
		else
			close(f);
	}
	closedir(d);
	return fd;
}

static int32_t ts_scale_abs(int32_t v, const struct input_absinfo *ai)
{
	if (ai->maximum <= ai->minimum)
		return 0;
	int64_t r = ((int64_t)(v - ai->minimum) * 32767) / (ai->maximum - ai->minimum);
	return r < 0 ? 0 : r > 32767 ? 32767 : (int32_t)r;
}

static void *ts_grab_thread(void *arg)
{
	(void)arg;
	char path[300];
	int fd = ts_open_device(path, sizeof(path));
	int out_err = ts_write(NULL, 0);
	struct input_absinfo ax, ay;
	if (fd < 0 || out_err || ioctl(fd, EVIOCGABS(ABS_MT_POSITION_X), &ax) < 0 || ioctl(fd, EVIOCGABS(ABS_MT_POSITION_Y), &ay) < 0) {
		fprintf(stderr, "xnu-sdl-viewer: touchscreen grab off: %s\n",
			fd < 0 ? "no touchscreen device opens read-write" : "cannot open /dev/xnu-input");
		if (fd >= 0)
			close(fd);
		pthread_mutex_lock(&g_in_lock);
		ts_close_out();
		pthread_mutex_unlock(&g_in_lock);
		return NULL;
	}
	fprintf(stderr, "xnu-sdl-viewer: touchscreen grab ready on %s (%d..%d x %d..%d)\n", path, ax.minimum, ax.maximum,
		ay.minimum, ay.maximum);
	int grabbed = 0, slot = 0;
	int32_t active[TS_MAX_SLOTS] = {0};	/* slots the guest has down from this thread */
	struct xnu_ev frame[256];
	size_t n = 0;
	for (;;) {
		if (grabbed != g_ts_want_grab && tp_ho_fingers_down(fd) == 0) {
			if (ioctl(fd, EVIOCGRAB, g_ts_want_grab ? 1 : 0) == 0) {
				grabbed = g_ts_want_grab;
				g_ts_grabbed = grabbed;
				/* Lift every guest contact at each change: touches that came through SDL may never get their
				 * up event (KWin cancels them when the window goes fullscreen or loses the focus), and nobody
				 * would end them, leaving macOS with fingers that stay down. */
				n = 0;
				for (int i = 0; i < TS_MAX_SLOTS; i++) {
					frame[n++] = (struct xnu_ev){ XNU_EV_TOUCHSCREEN, ABS_MT_SLOT, i };
					frame[n++] = (struct xnu_ev){ XNU_EV_TOUCHSCREEN, ABS_MT_TRACKING_ID, -1 };
					active[i] = 0;
				}
				frame[n++] = (struct xnu_ev){ EV_SYN, SYN_REPORT, 0 };
				ts_write(frame, n);
				g_ts_grab_changes++;
				n = 0;
				int cur, cnt;
				slot = tp_ho_slot_info(fd, &cur, &cnt) == 0 ? cur : 0;
				fprintf(stderr, "xnu-sdl-viewer: touchscreen %s\n", grabbed ? "grabbed" : "released");
			}
		}
		struct pollfd pfd[2] = { { fd, POLLIN, 0 }, { g_ts_wake[0], POLLIN, 0 } };
		/* while a grab change waits for the fingers to lift, look again soon */
		if (poll(pfd, 2, grabbed != g_ts_want_grab ? 50 : -1) < 0 && errno != EINTR)
			break;
		if (pfd[1].revents & POLLIN) {
			char buf[16];
			while (read(g_ts_wake[0], buf, sizeof(buf)) > 0)
				;
		}
		if (pfd[0].revents & (POLLERR | POLLHUP | POLLNVAL))
			break;
		struct input_event evs[64];
		ssize_t r;
		while ((r = read(fd, evs, sizeof(evs))) > 0) {
			for (size_t i = 0; i < (size_t)r / sizeof(evs[0]); i++) {
				const struct input_event *e = &evs[i];
				if (!grabbed)
					continue;
				if (e->type == EV_ABS && e->code == ABS_MT_SLOT) {
					slot = e->value;
				} else if (e->type == EV_ABS && slot >= 0 && slot < TS_MAX_SLOTS &&
					   (e->code == ABS_MT_TRACKING_ID || e->code == ABS_MT_POSITION_X || e->code == ABS_MT_POSITION_Y)) {
					if (n + 4 >= sizeof(frame) / sizeof(frame[0]))
						continue;
					int32_t v = e->value;
					if (e->code == ABS_MT_TRACKING_ID)
						active[slot] = v >= 0;
					else
						v = ts_scale_abs(v, e->code == ABS_MT_POSITION_X ? &ax : &ay);
					frame[n++] = (struct xnu_ev){ XNU_EV_TOUCHSCREEN, ABS_MT_SLOT, slot };
					frame[n++] = (struct xnu_ev){ XNU_EV_TOUCHSCREEN, e->code, v };
				} else if (e->type == EV_SYN && e->code == SYN_REPORT && n) {
					frame[n++] = (struct xnu_ev){ EV_SYN, SYN_REPORT, 0 };
					ts_write(frame, n);
					n = 0;
				}
			}
		}
		if (r < 0 && errno != EAGAIN && errno != EINTR)
			break;
	}
	/* the device is gone: lift whatever the guest still has down */
	n = 0;
	for (int i = 0; i < TS_MAX_SLOTS; i++)
		if (active[i]) {
			frame[n++] = (struct xnu_ev){ XNU_EV_TOUCHSCREEN, ABS_MT_SLOT, i };
			frame[n++] = (struct xnu_ev){ XNU_EV_TOUCHSCREEN, ABS_MT_TRACKING_ID, -1 };
		}
	if (n) {
		frame[n++] = (struct xnu_ev){ EV_SYN, SYN_REPORT, 0 };
		ts_write(frame, n);
	}
	fprintf(stderr, "xnu-sdl-viewer: touchscreen grab stopped: %s\n", path);
	close(fd);
	pthread_mutex_lock(&g_in_lock);
	ts_close_out();
	pthread_mutex_unlock(&g_in_lock);
	return NULL;
}

/* ---- USB passthrough "auto" default: tell the host's sing-usbip policy (xnu-usbip.service, run --policy) whether
 * macOS is in front, i.e. the viewer has the focus, fullscreen or in a window. A USB device plugged in while it does
 * gets passed through to the guest. One line per change on a Unix socket ($XNU_USBIP_CONTROL, default
 * /run/xnu-usbip/control.sock); the server answers each with a JSON status line, drained and ignored here, and counts
 * a closed connection as "back". No server, no harm: the state is sent again on the next change. */
static int usb_ctl_fd = -1;
static int usb_front_sent = -1;

static int usb_ctl_connect(void)
{
	const char *path = getenv("XNU_USBIP_CONTROL");
	if (!path || !path[0])
		path = "/run/xnu-usbip/control.sock";
	int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
	if (fd < 0)
		return -1;
	struct sockaddr_un sa = { .sun_family = AF_UNIX };
	snprintf(sa.sun_path, sizeof(sa.sun_path), "%s", path);
	if (connect(fd, (struct sockaddr *)&sa, sizeof(sa)) < 0) {
		close(fd);
		return -1;
	}
	return fd;
}

static void usb_note_front(int front)
{
	if (front == usb_front_sent)
		return;
	const char *msg = front ? "viewer front\n" : "viewer back\n";
	for (int attempt = 0; attempt < 2; attempt++) {
		if (usb_ctl_fd >= 0) {
			char buf[4096];
			ssize_t n;
			while ((n = read(usb_ctl_fd, buf, sizeof(buf))) > 0)
				;
			if (n == 0 || (n < 0 && errno != EAGAIN && errno != EWOULDBLOCK)) {
				close(usb_ctl_fd);
				usb_ctl_fd = -1;
			}
		}
		if (usb_ctl_fd < 0)
			usb_ctl_fd = usb_ctl_connect();
		if (usb_ctl_fd < 0)
			break;
		if (send(usb_ctl_fd, msg, strlen(msg), MSG_NOSIGNAL) == (ssize_t)strlen(msg)) {
			usb_front_sent = front;
			return;
		}
		close(usb_ctl_fd);
		usb_ctl_fd = -1;
	}
	usb_front_sent = -1;
}

/* The window's default side length, as a part of the screen's. */
#define WINDOWED_SCALE 0.87

/* The window's default size out of fullscreen, in points, on a screen of screen_w x screen_h points with px pixels to pt points:
 * one guest pixel per screen pixel, or, when that (nearly) fills the screen, as a guest at the panel's own resolution
 * does, the guest scaled down to WINDOWED_SCALE: a window as large as the screen looks as if it were still fullscreen. */
static void windowed_size(int fb_w, int fb_h, int pt, int px, int screen_w, int screen_h, int *out_w, int *out_h)
{
	double w = fb_w, h = fb_h;
	if (pt > 0 && px > pt) {
		w = w * pt / px;
		h = h * pt / px;
	}
	if (screen_w > 0 && screen_h > 0 && (w > screen_w * 0.9 || h > screen_h * 0.9)) {
		double fw = screen_w * WINDOWED_SCALE / w, fh = screen_h * WINDOWED_SCALE / h;
		double f = fw < fh ? fw : fh;
		w *= f;
		h *= f;
	}
	*out_w = (int)w;
	*out_h = (int)h;
}

/* Before the window goes fullscreen: keep its size for the way back if it was resized by hand. Until the viewer quits;
 * the next one starts with the default size again. A point of difference is the compositor's rounding on a scaled screen. */
static void remember_window_size(const struct sdl_api *sdl, struct viewer_input *vi)
{
	int w = 0, h = 0;
	if (sdl->GetWindowFlags && (sdl->GetWindowFlags(vi->win) & SDL_WINDOW_MAXIMIZED))
		return;
	sdl->GetWindowSize(vi->win, &w, &h);
	if (w > 0 && h > 0 && (abs(w - vi->auto_w) > 1 || abs(h - vi->auto_h) > 1)) {
		vi->user_w = vi->auto_w = w;
		vi->user_h = vi->auto_h = h;
	}
}

/* The keyboard (and raw touchpad passthrough, when focused) is captured in fullscreen always, in a window when
 * Ctrl+Alt+G asked for it (kbd_grab, kept across fullscreen). Applied again on every window event. */
static void apply_keyboard_grab(const struct sdl_api *sdl, struct viewer_input *vi)
{
	if (sdl->GetWindowFlags) {
		uint32_t fl = sdl->GetWindowFlags(vi->win);
		vi->fullscreen = (fl & SDL_WINDOW_FULLSCREEN_DESKTOP) != 0;
		/* Do NOT overwrite vi->win_focused from GetWindowFlags(): SDL updates window flags while pumping
		 * Wayland events, before SDL_WINDOWEVENT_FOCUS_GAINED is dequeued. Reading it here on an earlier
		 * window event (ENTER/EXPOSED/FOCUS_LOST) would observe win_focused=1 before FOCUS_GAINED has
		 * checked KWin's overlay state or set suspended=1, grabbing the touchpad prematurely. */
	}
	int grab = vi->fullscreen || vi->kbd_grab;
	int show_grab_title = !vi->fullscreen && vi->kbd_grab;
	if (sdl->SetWindowKeyboardGrab)
		sdl->SetWindowKeyboardGrab(vi->win, grab);
	if (sdl->SetWindowTitle && show_grab_title != vi->title_grab) {
		sdl->SetWindowTitle(vi->win, show_grab_title ? "xnulinux - keyboard captured (Ctrl+Alt+G releases)" : "xnulinux");
		vi->title_grab = show_grab_title;
	}
	if (g_tp)
		tp_set_want_grab(g_tp, grab && vi->win_focused && !g_tp->suspended);
	if (g_touchscreen)
		ts_set_want_grab(vi->fullscreen && vi->win_focused);
	usb_note_front(vi->win_focused);
}

static void handle_window_event(const struct sdl_api *sdl, struct viewer_input *vi, struct kwin_overlay *ko,
				uint8_t wev, int *force_full, int *need_coord_refresh, uint64_t now_ns)
{
	if (wev == SDL_WINDOWEVENT_FOCUS_LOST) {
		vi->win_focused = 0;
		vi->enter_motion_pending = 0;
		release_held_mods(vi);
		release_held_buttons(vi);
		release_held_media(vi);
		note_viewer_focus(0);
		/* The key-ups these wait for go to whichever window has the focus now; left set, they
		 * would swallow the release of the next press of that key and leave it down in macOS. */
		vi->suppress_kwin_up = 0;
		vi->suppress_g_up = 0;
		vi->suppress_f_up = 0;
		if (g_tp) {
			__atomic_store_n(&g_tp->yield_until_ns, 0, __ATOMIC_RELEASE);
			/* Stay suspended while unfocused so no intermediate window event before the next
			 * FOCUS_GAINED can ever grab the touchpad. */
			g_tp->suspended = 1;
		}
	} else if (wev == SDL_WINDOWEVENT_FOCUS_GAINED) {
		vi->win_focused = 1;
		note_viewer_focus(1);
		if (g_tp) {
			/* KWin can hand the window focus while Overview or Grid View is still on screen (switching
			 * to VD2 inside Overview, or a 4-finger swipe on another desktop): keep the touchpad
			 * suspended whenever a KWin overlay is active (or compositor state is unknown). When KWin
			 * confirms no overlay is active (e.g. F12 straight to macOS), grab immediately so
			 * multi-finger gestures work without a prior 1-finger move. */
			int ov = kwin_overlay_is_active(ko, now_ns, 0);
			if (ov == 0) {
				__atomic_store_n(&g_tp->yield_until_ns, 0, __ATOMIC_RELEASE);
				g_tp->suspended = 0;
			} else {
				g_tp->suspended = 1;
				if (g_tp->debug)
					fprintf(stderr, "xnu-sdl-viewer: tp focus gained: staying suspended (%s)\n",
						ov == 1 ? "KWin overlay active" : "waiting for pointer");
			}
		}
	} else if (wev == SDL_WINDOWEVENT_ENTER) {
		vi->enter_motion_pending = 1;
	} else if (wev == SDL_WINDOWEVENT_LEAVE) {
		vi->enter_motion_pending = 0;
	}
	if (wev == SDL_WINDOWEVENT_EXPOSED ||
	    wev == SDL_WINDOWEVENT_RESIZED ||
	    wev == SDL_WINDOWEVENT_SIZE_CHANGED) {
		if (force_full)
			*force_full = 1;
		if (need_coord_refresh)
			*need_coord_refresh = 1;
	}
	apply_keyboard_grab(sdl, vi);
}

/* Filter/resume gate while raw touchpad passthrough is suspended (e.g. KWin Overview/Grid View or explicit yield).
 * Returns 1 if the event was consumed (caller should drop it and continue), 0 to process it normally. */
static int tp_handle_suspended_event(const struct sdl_api *sdl, struct viewer_input *vi, struct kwin_overlay *ko,
				     const union sdl_event *ev, uint64_t now_ns)
{
	int is_enter_motion = 0;
	if (ev->type == SDL_MOUSEMOTION && vi->enter_motion_pending) {
		vi->enter_motion_pending = 0;
		is_enter_motion = 1;
	}

	if (!g_tp || !g_tp->suspended || !vi->win_focused)
		return 0;

	/* Never resume on an orphan SDL_MOUSEBUTTONUP (release of a click on the Overview desktop bar), and drop it so it
	 * does not reach macOS. */
	if (ev->type == SDL_MOUSEBUTTONUP)
		return 1;

	int is_pointer = (ev->type == SDL_MOUSEMOTION || ev->type == SDL_MOUSEBUTTONDOWN || ev->type == SDL_MOUSEWHEEL);
	int is_key = (ev->type == SDL_KEYDOWN && !mod_bit(ev_u32(ev, 16)) &&
		      !(ev_u16(ev, 24) & (KMOD_CTRL | KMOD_ALT)));
	if (!is_pointer && !is_key)
		return 0;

	uint64_t yield_until = __atomic_load_n(&g_tp->yield_until_ns, __ATOMIC_ACQUIRE);
	if (yield_until && now_ns < yield_until)
		return is_pointer ? 1 : 0;

	int ov = kwin_overlay_is_active(ko, now_ns, 1);
	if (ov == 1)
		return is_pointer; /* KWin overlay is still up: keep the touchpad released */

	/* wl_pointer.enter's synthetic SDL_MOUSEMOTION: KWin sends it on a desktop switch inside Overview, while Overview
	 * is still up, but also when Overview closes onto the viewer. Resume on it only when KWin confirms no overlay is
	 * active; without KWin's answer it proves nothing, so wait for real pointer input. Dropped either way. */
	if (is_enter_motion && ov != 0)
		return 1;

	/* For a key press, only auto-resume if KWin explicitly confirmed no overlay is active (non-KWin stays
	 * pointer-gated), and let the key itself proceed to macOS. */
	if (is_key) {
		if (ov == 0) {
			__atomic_store_n(&g_tp->yield_until_ns, 0, __ATOMIC_RELEASE);
			g_tp->suspended = 0;
			apply_keyboard_grab(sdl, vi);
		}
		return 0;
	}

	/* Genuine host pointer/wheel activity in the focused window with no KWin overlay active: resume touchpad
	 * passthrough and drop this wake-up event so it does not warp the guest cursor to the old host position. */
	__atomic_store_n(&g_tp->yield_until_ns, 0, __ATOMIC_RELEASE);
	g_tp->suspended = 0;
	apply_keyboard_grab(sdl, vi);
	return 1;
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
		uint8_t bb = code == BTN_LEFT ? 1 : code == BTN_RIGHT ? 2 : code == BTN_MIDDLE ? 4 : 0;
		vi->held_buttons = down ? (uint8_t)(vi->held_buttons | bb) : (uint8_t)(vi->held_buttons & ~bb);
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
		/* macOS applies its Natural scrolling (one setting for mice and trackpads) on top: with it on, as the
		 * passed-through Magic Trackpad wants, --natural-scroll turns these back so the host's direction holds. */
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
		int repeat = (ev_u8(e, 13) != 0); /* key.repeat */
		uint32_t sc = ev_u32(e, 16);
		uint16_t mod = ev_u16(e, 24);
		int32_t down = (e->type == SDL_KEYDOWN) ? 1 : 0;
		uint32_t ts_ms = ev_u32(e, 4); /* common.timestamp */
		if (down && !repeat && mod_bit(sc))
			vi->mod_down_ms = ts_ms;

		/* Host hardware keys (F3/F4 brightness, F5 mute, F11 mic mute): never forward to guest XnuInput.
		 * On Wayland they are handled via wl_hotkeys (raw evdev codes before SDL3 drops brightness/micmute);
		 * on X11/native SDL2 fall back to invoking KDE shortcuts here. */
		if (sc == SDL_SCANCODE_BRIGHTNESSDOWN || sc == SDL_SCANCODE_BRIGHTNESSUP) {
			if (down && !vi->wl_hotkeys_active)
				trigger_brightness(sc == SDL_SCANCODE_BRIGHTNESSDOWN ? KEY_BRIGHTNESSDOWN : KEY_BRIGHTNESSUP);
			return;
		}
		if (sc == SDL_SCANCODE_MUTE || sc == SDL_SCANCODE_AUDIOMUTE) {
			if (down && !repeat && !vi->wl_hotkeys_active)
				invoke_kde_shortcut("/component/kmix", (mod & KMOD_GUI) ? "mic_mute" : "mute");
			return;
		}
		if (sc == SDL_SCANCODE_F20) {
			if (down && !repeat && !vi->wl_hotkeys_active)
				invoke_kde_shortcut("/component/kmix", "mic_mute");
			return;
		}
		if (sc == SDL_SCANCODE_DISPLAYSWITCH) {
			if (down && !repeat && !vi->wl_hotkeys_active)
				invoke_kde_shortcut("/component/org_kde_kscreen_desktop", "ShowOSD");
			return;
		}
		/* F1 Projection on HP OmniBook X 14 sends Super+P (physical Meta+P; macOS Print is Alt+P when swapped).
		 * A typed Super+P (Option+P with --swap-alt-cmd) still goes to macOS: see firmware_chord(). */
		if (down && !repeat && sc == SDL_SCANCODE_P && (mod & KMOD_GUI) &&
		    !(mod & (KMOD_CTRL | KMOD_ALT | KMOD_SHIFT)) && firmware_chord(vi, ts_ms)) {
			release_held_mods(vi);
			vi->suppress_kwin_up = sc;
			invoke_kde_shortcut("/component/org_kde_kscreen_desktop", "ShowOSD");
			return;
		}
		/* F2 PrtSc -> macOS native screenshot:
		 * - Standard keyboards send PrintScreen (KEY_SYSRQ): Cmd+Shift+5 toolbar (Shift=3 full, Ctrl=4 region).
		 * - HP OmniBook X 14 sends Windows Snipping Tool chord Super+Shift+S (physical Meta+Shift+S; macOS
		 *   Save As is Alt+Shift+S when swapped): Cmd+Shift+5 toolbar (with Ctrl -> Cmd+Shift+4 region). */
		if (sc == SDL_SCANCODE_PRINTSCREEN) {
			if (down && !repeat)
				trigger_macos_screenshot(vi, (mod & KMOD_SHIFT) != 0, (mod & KMOD_CTRL) != 0);
			return;
		}
		if (down && !repeat && sc == SDL_SCANCODE_S && (mod & KMOD_GUI) && (mod & KMOD_SHIFT) && !(mod & KMOD_ALT) &&
		    firmware_chord(vi, ts_ms)) {	/* a typed Super+Shift+S (Option+Shift+S) goes to macOS */
			vi->suppress_kwin_up = sc;
			trigger_macos_screenshot(vi, 0, (mod & KMOD_CTRL) != 0);
			return;
		}
		/* F8 Play/Pause (and external media keys) -> macOS Consumer Control HID; Shift -> host KDE mediacontrol. */
		if (sc == SDL_SCANCODE_AUDIOPLAY || sc == SDL_SCANCODE_AUDIONEXT ||
		    sc == SDL_SCANCODE_AUDIOPREV || sc == SDL_SCANCODE_AUDIOSTOP) {
			if (!repeat && !vi->wl_hotkeys_active) {
				uint32_t lk = (sc == SDL_SCANCODE_AUDIOPLAY) ? KEY_PLAYPAUSE :
					      (sc == SDL_SCANCODE_AUDIONEXT) ? KEY_NEXTSONG :
					      (sc == SDL_SCANCODE_AUDIOPREV) ? KEY_PREVIOUSSONG : KEY_STOPCD;
				trigger_media_key(vi, lk, down, (mod & KMOD_SHIFT) != 0);
			}
			return;
		}
		/* F9 Calculator -> macOS Spotlight (Cmd+Space). */
		if (sc == SDL_SCANCODE_CALCULATOR) {
			if (down && !repeat && !vi->wl_hotkeys_active)
				trigger_macos_spotlight(vi);
			return;
		}
		/* Refresh Disable-While-Typing timestamp on normal typing keys (including key repeat),
		 * excluding modifiers and Cmd/Ctrl/Alt shortcuts so Cmd+click/drag/zoom work immediately. */
		if (down && g_tp && sdl_scancode_is_typing(sc) && !(mod & (KMOD_CTRL | KMOD_ALT | KMOD_GUI)))
			__atomic_store_n(&g_tp->last_typing_ns, monotonic_ns(), __ATOMIC_RELEASE);

		if (repeat)
			return;

		/* Ctrl+Alt+Q quits: in fullscreen, with the keyboard captured, nothing else closes the viewer. It goes back to
		 * the Linux desktop used last, as F12 does, instead of leaving the user on the one the viewer had. */
		if (down && sc == SDL_SCANCODE_Q && (mod & KMOD_CTRL) && (mod & KMOD_ALT)) {
			switch_back_to_linux(vi);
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
			/* While still fullscreen, the window's size is its screen's. The guest's resolution may have changed since
			 * the viewer started. */
			int win_w = 0, win_h = 0;
			if (!vi->fullscreen) {
				remember_window_size(sdl, vi);
			} else if (vi->user_w > 0) {
				win_w = vi->user_w;
				win_h = vi->user_h;
			} else if (vi->ren) {
				int fb_w = 0, fb_h = 0, pt_w = 0, pt_h = 0, px_w = 0, px_h = 0;
				sdl->RenderGetLogicalSize(vi->ren, &fb_w, &fb_h);
				sdl->GetWindowSize(vi->win, &pt_w, &pt_h);
				if (sdl->GetRendererOutputSize)
					sdl->GetRendererOutputSize(vi->ren, &px_w, &px_h);
				windowed_size(fb_w, fb_h, pt_w, px_w, pt_w, pt_h, &win_w, &win_h);
			}
			/* SDL (3.4.22) keeps the ID of the display the window was put on, and a display that went away and came back,
			 * as the panel does over a suspend, has a new one: with the old ID SDL drops the request without telling
			 * the compositor. Placing the window again looks the display up. */
			if (sdl->SetWindowPosition)
				sdl->SetWindowPosition(vi->win, SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED);
			if (vi->unplaced && vi->fullscreen && win_w > 0 && win_h > 0) {
				vi->unplaced = 0;
				center_window_after_fullscreen(win_w, win_h);
			}
			vi->fullscreen = !vi->fullscreen;
			vi->suppress_f_up = 1;
			sdl->SetWindowFullscreen(vi->win, vi->fullscreen ? SDL_WINDOW_FULLSCREEN_DESKTOP : 0u);
			if (!vi->fullscreen && sdl->SetWindowSize && win_w > 0 && win_h > 0) {
				sdl->SetWindowSize(vi->win, win_w, win_h);
				vi->auto_w = win_w;
				vi->auto_h = win_h;
			}
			apply_keyboard_grab(sdl, vi);
			return;
		}
		if (!down && sc == SDL_SCANCODE_F && vi->suppress_f_up) {
			vi->suppress_f_up = 0;
			return;
		}

		/* Ctrl+Alt+arrows run KWin's Overview, Grid View and desktop switching: with the keyboard captured (always in
		 * fullscreen) the desktop's own shortcuts go to macOS, and with --touchpad-all-gestures so do 3-finger
		 * swipes. The touchpad is released to KWin as after a 3-finger swipe (struct tp_ctx's suspended). */
		if (down && (mod & KMOD_CTRL) && (mod & KMOD_ALT) &&
		    (sc == SDL_SCANCODE_UP || sc == SDL_SCANCODE_DOWN || sc == SDL_SCANCODE_LEFT || sc == SDL_SCANCODE_RIGHT)) {
			release_held_mods(vi);
			vi->suppress_kwin_up = sc;
			if (g_tp)
				tp_suspend_for_kwin(g_tp, monotonic_ns());
			tp_invoke_kwin_shortcut(sc == SDL_SCANCODE_UP ? "Overview" :
						sc == SDL_SCANCODE_DOWN ? "Grid View" :
						sc == SDL_SCANCODE_LEFT ? "Switch One Desktop to the Left" :
									  "Switch One Desktop to the Right");
			return;
		}
		if (!down && vi->suppress_kwin_up && sc == vi->suppress_kwin_up) {
			vi->suppress_kwin_up = 0;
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

/*
 * Zero-copy frames (fki_fb.c slots) are WindowServer's / CAMetalLayer's own IOSurfaces. XnuDisplay completes a swap
 * immediately, so an uncapped fullscreen app (e.g. 3DMark loading at 500-900 fps) can recycle a triple-buffered surface
 * and start clearing/rendering into it while the watcher is still copying it. Three snapshot buffers (busy, ready, and
 * a free scratch slot) let the watcher verify each copy before publishing: if any of 64 sampled rows changed during the
 * memcpy, or if the slot generation changed / guest seq advanced by >= 2 (recycling a triple-buffered surface), the
 * torn copy is discarded without touching the last clean ready snapshot.
 */
struct fb_snapshots {
	pthread_mutex_t lock;
	uint8_t *buf[3];
	size_t cap[3];
	uint32_t width[3], height[3], stride[3];
	uint64_t seq[3];
	int ready;	/* the newest complete snapshot not yet taken by the main thread, or -1 */
	int busy;	/* the snapshot the main thread is drawing from, or -1 */
	/* statistics since the last report (fb_stats_report), under lock */
	uint64_t guest_frames;		/* fki_fb_info.seq advanced by */
	uint64_t taken;			/* clean snapshots published */
	uint64_t missed;		/* guest frames never snapshotted (seq jumped by more than one) */
	uint64_t replaced;		/* snapshots overwritten before the main thread drew them */
	uint64_t rewritten;		/* copies discarded because the surface was rewritten or recycled mid-copy */
	uint64_t copy_ns, copy_max_ns;
	uint64_t wake_ns, wake_max_ns;	/* from poll() waking to the snapshot being ready */
	uint64_t last_seq;
};

struct fb_watcher_ctx {
	int fb_fd;
	int (*push_event)(union sdl_event *);
	volatile sig_atomic_t remap_needed;
	volatile sig_atomic_t stop_watcher;
	int zerocopy;		/* snapshot zero-copy slots (0: XNU_FB_ZEROCOPY=0, the viewer reads the legacy copy) */
	struct fb_snapshots *snaps;
	void *maps[FKI_FB_SLOTS];	/* the watcher's own slot mappings */
	size_t map_sizes[FKI_FB_SLOTS];
	uint64_t map_gens[FKI_FB_SLOTS];
};

/*
 * Copy the active slot's frame into a free snapshot buffer and verify it was not rewritten/recycled mid-copy.
 * Updates *info with a post-copy fb_get_info() read when available.
 * Returns: 1 if a clean snapshot was published, -1 if torn/discarded, 0 on mapping/bounds error.
 * With `force` it publishes the copy whatever its checks say: where every copy takes longer than the surface stays
 * unused (a large frame, a fast app), a torn frame beats none.
 */
static int fb_snapshot_frame(struct fb_watcher_ctx *ctx, struct xnu_fb_info *info, uint64_t woke_ns, int allow_seq_slip,
			     int force)
{
	struct fb_snapshots *sn = ctx->snaps;
	int s = info->active_slot;
	if (s < 0 || s >= FKI_FB_SLOTS || !info->size || !info->width || !info->height)
		return 0;
	uint32_t stride = info->stride ? info->stride : info->width * 4u;
	size_t need = (size_t)stride * info->height;
	if (!ctx->maps[s] || ctx->map_gens[s] != info->active_gen || ctx->map_sizes[s] != (size_t)info->size) {
		if (ctx->maps[s])
			munmap(ctx->maps[s], ctx->map_sizes[s]);
		ctx->maps[s] = mmap(NULL, (size_t)info->size, PROT_READ, MAP_SHARED, ctx->fb_fd,
				    (off_t)(s + 1) * (off_t)FKI_FB_SLOT_STRIDE);
		if (ctx->maps[s] == MAP_FAILED) {
			ctx->maps[s] = NULL;
			ctx->map_sizes[s] = 0;
			ctx->map_gens[s] = 0;
			return 0;
		}
		ctx->map_sizes[s] = (size_t)info->size;
		ctx->map_gens[s] = info->active_gen;
	}
	if ((size_t)info->active_offset + need > ctx->map_sizes[s])
		return 0;
	const uint8_t *src = (const uint8_t *)ctx->maps[s] + info->active_offset;

	pthread_mutex_lock(&sn->lock);
	int w = 0;
	while (w == sn->busy || w == sn->ready)
		w++;
	pthread_mutex_unlock(&sn->lock);
	if (sn->cap[w] < need) {
		uint8_t *nb = realloc(sn->buf[w], need);
		if (!nb)
			return 0;
		sn->buf[w] = nb;
		sn->cap[w] = need;
	}
	uint64_t t0 = monotonic_ns();
	memcpy(sn->buf[w], src, need);
	uint64_t t1 = monotonic_ns();
	/* Did WindowServer or a fullscreen app start drawing into the surface while we copied? Sample 64 rows, 256 bytes each. */
	int changed = 0;
	for (uint32_t k = 0; k < 64 && !changed; k++) {
		uint32_t y = (uint32_t)(((uint64_t)k * info->height) / 64u);
		size_t off = (size_t)y * stride + (size_t)((k * 997u) % (stride > 256 ? stride - 256 : 1)) / 4u * 4u;
		if (memcmp(sn->buf[w] + off, src + off, 256) != 0)
			changed = 1;
	}
	struct xnu_fb_info after;
	int after_ok = fb_get_info(ctx->fb_fd, &after) == 0;
	int recycled = 0;
	if (after_ok) {
		if (after.active_gen != info->active_gen && after.active_slot == info->active_slot)
			recycled = 1;
		else if (!allow_seq_slip && after.seq >= info->seq + 2)
			recycled = 1;
	}
	uint64_t copied_seq = info->seq;
	uint32_t copied_w = info->width, copied_h = info->height;
	if (after_ok)
		*info = after;

	if ((changed || recycled) && !force) {
		pthread_mutex_lock(&sn->lock);
		sn->rewritten++;
		pthread_mutex_unlock(&sn->lock);
		return -1;
	}

	pthread_mutex_lock(&sn->lock);
	if (sn->ready >= 0)
		sn->replaced++;
	sn->width[w] = copied_w;
	sn->height[w] = copied_h;
	sn->stride[w] = stride;
	sn->seq[w] = copied_seq;
	sn->ready = w;
	sn->taken++;
	if (sn->last_seq && copied_seq > sn->last_seq) {
		sn->guest_frames += copied_seq - sn->last_seq;
		sn->missed += copied_seq - sn->last_seq - 1;
	}
	sn->last_seq = copied_seq;
	sn->copy_ns += t1 - t0;
	if (t1 - t0 > sn->copy_max_ns)
		sn->copy_max_ns = t1 - t0;
	sn->wake_ns += t1 - woke_ns;
	if (t1 - woke_ns > sn->wake_max_ns)
		sn->wake_max_ns = t1 - woke_ns;
	pthread_mutex_unlock(&sn->lock);
	return 1;
}

static void fb_watcher_unmap(struct fb_watcher_ctx *ctx)
{
	for (int s = 0; s < FKI_FB_SLOTS; s++) {
		if (ctx->maps[s])
			munmap(ctx->maps[s], ctx->map_sizes[s]);
		ctx->maps[s] = NULL;
		ctx->map_sizes[s] = 0;
		ctx->map_gens[s] = 0;
	}
}

static void *fb_watcher_thread(void *arg)
{
	struct fb_watcher_ctx *ctx = (struct fb_watcher_ctx *)arg;
	struct pollfd pfd = { .fd = ctx->fb_fd, .events = POLLIN };
	uint64_t last_seq = 0;
	struct xnu_fb_info pending_info = {0};
	int have_pending = 0;
	int consec_drops = 0;
	uint64_t pushed_cursor_seq = 0, pushed_cursor_pos_seq = 0;
	while (!g_stop && !ctx->stop_watcher) {
		int r = poll(&pfd, 1, have_pending ? 0 : 200);
		if (ctx->zerocopy)
			ioctl(ctx->fb_fd, FKI_FB_BEAT);
		if ((r > 0 && (pfd.revents & (POLLIN | POLLHUP))) || have_pending) {
			uint64_t woke = monotonic_ns();
			if (r > 0 && (pfd.revents & POLLHUP)) {
				ctx->remap_needed = 1;
				fb_watcher_unmap(ctx);
				have_pending = 0;
			}
			/* Reading the info clears the poll state for this file (fb_read), so no pause is needed before the
			 * next poll() as long as the read works. */
			struct xnu_fb_info info;
			int read_ok = 0;
			if (r > 0 && (pfd.revents & (POLLIN | POLLHUP))) {
				read_ok = ctx->snaps && fb_get_info(ctx->fb_fd, &info) == 0;
				have_pending = 0;
			} else if (have_pending) {
				info = pending_info;
				read_ok = ctx->snaps != NULL;
				have_pending = 0;
			}
			int published = 0, tried_snap = 0;
			if (read_ok && ctx->zerocopy && info.active_slot >= 0) {
				for (int tries = 0; tries < 3 && !g_stop && !ctx->stop_watcher; tries++) {
					if (info.active_slot < 0) {
						last_seq = 0;
						consec_drops = 0;
						break;
					}
					if (info.seq == last_seq)
						break;
					tried_snap = 1;
					uint64_t attempt_seq = info.seq;
					int res = fb_snapshot_frame(ctx, &info, woke, consec_drops >= 12, consec_drops >= 24);
					if (res == 1) {
						consec_drops = 0;
						last_seq = attempt_seq;
						published = 1;
						if (info.seq != attempt_seq && info.active_slot >= 0) {
							pending_info = info;
							have_pending = 1;
						}
						break;
					} else if (res == -1) {
						consec_drops++;
						if (info.seq == attempt_seq) {
							struct timespec ts = { 0, 500000 }; /* 0.5 ms */
							nanosleep(&ts, NULL);
							if (fb_get_info(ctx->fb_fd, &info) != 0)
								break;
						}
						if (tries == 2 && info.active_slot >= 0 && info.seq != last_seq) {
							pending_info = info;
							have_pending = 1;
						}
					} else {
						break;
					}
				}
			} else if (read_ok && info.active_slot < 0) {
				last_seq = 0;
				consec_drops = 0;
			}
			/* A dropped copy wakes the main thread only for the cursor, which it draws over the last clean frame;
			 * otherwise a pointer that moves while copies drop would wait for the main loop's 250 ms timeout. */
			int cursor_moved = read_ok && (info.cursor_seq != pushed_cursor_seq ||
						       info.cursor_pos_seq != pushed_cursor_pos_seq);
			if (published || !tried_snap || cursor_moved) {
				union sdl_event uev = {0};
				uev.type = SDL_USEREVENT;
				ctx->push_event(&uev);
				if (read_ok) {
					pushed_cursor_seq = info.cursor_seq;
					pushed_cursor_pos_seq = info.cursor_pos_seq;
				}
			}
			if (!read_ok) {
				struct timespec ts = { 0, 2000000 }; /* 2 ms: let the main thread's read clear the poll state */
				nanosleep(&ts, NULL);
			}
		}
	}
	fb_watcher_unmap(ctx);
	return NULL;
}

/* Display statistics, logged every 10 s while frames arrive (or always with XNU_VIEWER_STATS=1). */
struct fb_render_stats {
	uint64_t presents, frames_drawn, upload_ns, upload_max_ns, present_ns, present_max_ns;
	uint64_t second_start_ns, second_frames, peak_fps;
	uint64_t report_ns;
};

static void fb_stats_report(struct fb_snapshots *sn, struct fb_render_stats *rs, uint64_t now, int always, int zerocopy)
{
	if (!rs->report_ns) {
		rs->report_ns = now;
		return;
	}
	if (now - rs->report_ns < 10000000000ULL)
		return;
	double secs = (double)(now - rs->report_ns) / 1e9;
	rs->report_ns = now;
	uint64_t taken = 0, missed = 0, replaced = 0, rewritten = 0, gframes = 0, cns = 0, cmax = 0, wns = 0, wmax = 0;
	if (sn) {
		pthread_mutex_lock(&sn->lock);
		taken = sn->taken; missed = sn->missed; replaced = sn->replaced; rewritten = sn->rewritten;
		gframes = sn->guest_frames; cns = sn->copy_ns; cmax = sn->copy_max_ns; wns = sn->wake_ns; wmax = sn->wake_max_ns;
		sn->taken = sn->missed = sn->replaced = sn->rewritten = sn->guest_frames = 0;
		sn->copy_ns = sn->copy_max_ns = sn->wake_ns = sn->wake_max_ns = 0;
		pthread_mutex_unlock(&sn->lock);
	}
	if (rs->frames_drawn || taken || always)
		fprintf(stderr,
			"xnu-sdl-viewer: stats %.0fs (%s): guest frames %llu, snapshots %llu (missed %llu, replaced %llu, "
			"surface rewritten right after copy %llu), copy mean %llu us max %llu us, wake-to-snapshot mean %llu us "
			"max %llu us; drawn %llu (%.1f/s, peak %llu/s), presents %llu, scan+upload mean %llu us max %llu us, "
			"present mean %llu us max %llu us\n",
			secs, zerocopy ? "zero-copy snapshots" : "legacy copy",
			(unsigned long long)gframes, (unsigned long long)taken, (unsigned long long)missed,
			(unsigned long long)replaced, (unsigned long long)rewritten,
			(unsigned long long)(taken ? cns / taken / 1000 : 0), (unsigned long long)(cmax / 1000),
			(unsigned long long)(taken ? wns / taken / 1000 : 0), (unsigned long long)(wmax / 1000),
			(unsigned long long)rs->frames_drawn, (double)rs->frames_drawn / secs, (unsigned long long)rs->peak_fps,
			(unsigned long long)rs->presents,
			(unsigned long long)(rs->frames_drawn ? rs->upload_ns / rs->frames_drawn / 1000 : 0),
			(unsigned long long)(rs->upload_max_ns / 1000),
			(unsigned long long)(rs->presents ? rs->present_ns / rs->presents / 1000 : 0),
			(unsigned long long)(rs->present_max_ns / 1000));
	rs->presents = rs->frames_drawn = rs->upload_ns = rs->upload_max_ns = rs->present_ns = rs->present_max_ns = 0;
	rs->peak_fps = 0;
}

/*
 * Watchdog: when the compositor dies (KWin crashed and was restarted), NVIDIA's EGL can leave the main thread in
 * SDL_RenderPresent waiting on a DRM syncobj that is never signalled. The viewer then lived on with no window, still
 * holding mac-gui's single-instance lock, so mac-gui only tried to activate a window that no longer existed. If the
 * main loop has not come round for 15 s, let macOS's fingers and buttons go and exit.
 */
static volatile uint64_t g_main_beat_ns;

static void *watchdog_thread(void *arg)
{
	struct viewer_input *vi = (struct viewer_input *)arg;
	while (!g_stop) {
		struct timespec ts = { 1, 0 };
		nanosleep(&ts, NULL);
		uint64_t beat = g_main_beat_ns;
		if (!beat || g_stop || monotonic_ns() - beat < 15000000000ULL)
			continue;
		fprintf(stderr, "xnu-sdl-viewer: main loop stuck for %llu s (compositor gone?): exiting\n",
			(unsigned long long)((monotonic_ns() - beat) / 1000000000ULL));
		/* The touchpad thread is not the stuck one (the main thread is, in EGL present): let it run its exit path, so
		 * the touchpad goes back to KWin with the peer resync kick rather than by close() without one. Bounded: if it
		 * does not finish, close at _exit still ungrabs and the next instance's open kick heals. */
		struct tp_ctx *tpc = g_tp;
		if (tpc) {
			tpc->want_grab = 0;
			tpc->stop = 1;
			tp_wake(tpc);
			for (int i = 0; i < 400 && !tpc->exited; i++) {	/* exit path: 0.5 s for lifts + up to 3 s owed kick */
				struct timespec ws = { 0, 10000000 };
				nanosleep(&ws, NULL);
			}
		}
		struct xnu_ev out[TP_MAX_SLOTS * 2 + 8];
		size_t n = 0;
		for (int i = 0; i < TP_MAX_SLOTS; i++) {
			out[n++] = (struct xnu_ev){ EV_ABS, ABS_MT_SLOT, i };
			out[n++] = (struct xnu_ev){ EV_ABS, ABS_MT_TRACKING_ID, -1 };
		}
		out[n++] = (struct xnu_ev){ EV_KEY, XNU_BTN_TRACKPAD, 0 };
		out[n++] = (struct xnu_ev){ EV_KEY, BTN_LEFT, 0 };
		out[n++] = (struct xnu_ev){ EV_KEY, BTN_RIGHT, 0 };
		out[n++] = (struct xnu_ev){ EV_SYN, SYN_REPORT, 0 };
		if (pthread_mutex_trylock(&g_in_lock) == 0) {
			if (vi->in_fd >= 0) {
				ssize_t w = write(vi->in_fd, out, n * sizeof(out[0]));
				(void)w;
			}
			pthread_mutex_unlock(&g_in_lock);
		}
		_exit(1);
	}
	return NULL;
}

struct cursor_overlay {
	void *tex;
	int w, h;
	int hot_x, hot_y;
	int valid;
};

static void update_guest_cursor(const struct sdl_api *sdl, void *ren, int fb_fd, void **cur_handle,
				struct cursor_overlay *ov, uint8_t *cur_buf, int scale_div, int hide_host_cursor)
{
	static uint8_t raw_pixels[FKI_FB_CURSOR_MAX * FKI_FB_CURSOR_MAX * 4];
	struct fki_fb_cursor_req cur = {
		.max_bytes = sizeof(raw_pixels),
		.pixels_ptr = (uint64_t)(uintptr_t)raw_pixels,
	};
	if (ioctl(fb_fd, FKI_FB_GET_CURSOR, &cur) < 0)
		return;
	if (!cur.visible || cur.width == 0 || cur.height == 0 ||
	    cur.width > FKI_FB_CURSOR_MAX || cur.height > FKI_FB_CURSOR_MAX) {
		if (ov)
			ov->valid = 0;
		if (sdl->ShowCursor && !hide_host_cursor)
			sdl->ShowCursor(cur.visible ? 1 : 0);
		return;
	}
	int raw_w = (int)cur.width, raw_h = (int)cur.height;
	if (ov && ren) {
		if (!ov->tex || ov->w != raw_w || ov->h != raw_h) {
			if (ov->tex)
				sdl->DestroyTexture(ov->tex);
			ov->tex = sdl->CreateTexture(ren, SDL_PIXELFORMAT_ARGB8888,
						     SDL_TEXTUREACCESS_STREAMING, raw_w, raw_h);
			if (ov->tex && sdl->SetTextureBlendMode)
				sdl->SetTextureBlendMode(ov->tex, SDL_BLENDMODE_BLEND);
			ov->w = raw_w;
			ov->h = raw_h;
		}
		if (ov->tex) {
			sdl->UpdateTexture(ov->tex, NULL, raw_pixels, raw_w * 4);
			ov->hot_x = cur.hot_x;
			ov->hot_y = cur.hot_y;
			ov->valid = 1;
		}
	}
	if (!sdl->CreateRGBSurfaceFrom || !sdl->CreateColorCursor || !sdl->SetCursor)
		return;
	if (sdl->ShowCursor)
		sdl->ShowCursor(hide_host_cursor ? 0 : 1);
	int w = raw_w, h = raw_h;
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

/*
 * Screenshots for automated tests: `xnu-sdl-viewer --screenshot FILE.png` asks the running viewer, over the Unix socket
 * $XNU_VIEWER_SOCK (default $XDG_RUNTIME_DIR/xnu-sdl-viewer.sock), for the frame its window shows and writes it as a
 * PNG ("-": standard output). No window switching and no second reader of /dev/xnu-fb, so the display path under test
 * (zero-copy or copied) stays as it is. The frame is the guest's framebuffer at its own resolution, without the pointer.
 *
 * Protocol, one request per connection: the client sends "screenshot\n"; the viewer answers "ok WIDTH HEIGHT LENGTH\n"
 * followed by LENGTH bytes of PNG, or "error REASON\n".
 */
struct shot_ctl {
	int listen_fd;
	int (*push_event)(union sdl_event *);
	pthread_mutex_t lock;
	pthread_cond_t cond;
	int want;		/* a client waits for the main thread's copy */
	int done;		/* 1: pix holds a frame; -1: there was none to give */
	uint8_t *pix;		/* BGRA rows of stride bytes, owned by the client thread once done */
	uint32_t w, h, stride;
};

static void shot_sock_path(char *buf, size_t sz)
{
	const char *env = getenv("XNU_VIEWER_SOCK");
	const char *rdir = getenv("XDG_RUNTIME_DIR");
	if (env && env[0])
		snprintf(buf, sz, "%s", env);
	else if (rdir && rdir[0])
		snprintf(buf, sz, "%s/xnu-sdl-viewer.sock", rdir);
	else
		snprintf(buf, sz, "/tmp/xnu-sdl-viewer-%u.sock", (unsigned)getuid());
}

static uint32_t png_crc_table[256];

static uint32_t png_crc(uint32_t crc, const uint8_t *p, size_t n)
{
	if (!png_crc_table[1])
		for (uint32_t i = 0; i < 256; i++) {
			uint32_t c = i;
			for (int k = 0; k < 8; k++)
				c = (c & 1) ? 0xedb88320u ^ (c >> 1) : c >> 1;
			png_crc_table[i] = c;
		}
	crc = ~crc;
	while (n--)
		crc = png_crc_table[(crc ^ *p++) & 0xff] ^ (crc >> 8);
	return ~crc;
}

static uint8_t *png_put32(uint8_t *p, uint32_t v)
{
	p[0] = (uint8_t)(v >> 24);
	p[1] = (uint8_t)(v >> 16);
	p[2] = (uint8_t)(v >> 8);
	p[3] = (uint8_t)v;
	return p + 4;
}

/* Deflate through zlib when the host has it (dlopen, like SDL: no build dependency), else stored blocks. */
static uint8_t *shot_deflate(const uint8_t *raw, size_t n, size_t *out_n)
{
	static void *zlib;
	static unsigned long (*z_bound)(unsigned long);
	static int (*z_compress2)(uint8_t *, unsigned long *, const uint8_t *, unsigned long, int);
	if (!zlib && (zlib = dlopen("libz.so.1", RTLD_NOW | RTLD_LOCAL))) {
		*(void **)&z_bound = dlsym(zlib, "compressBound");
		*(void **)&z_compress2 = dlsym(zlib, "compress2");
	}
	if (z_bound && z_compress2) {
		unsigned long cap = z_bound((unsigned long)n);
		uint8_t *out = malloc(cap);
		if (out && z_compress2(out, &cap, raw, (unsigned long)n, 1) == 0) {
			*out_n = cap;
			return out;
		}
		free(out);
	}
	size_t blocks = n / 65535 + 1;
	uint8_t *out = malloc(2 + n + blocks * 5 + 4), *p = out;
	if (!out)
		return NULL;
	*p++ = 0x78;
	*p++ = 0x01;
	uint32_t a = 1, b = 0;
	for (size_t i = 0; i < n; i++) {
		a = (a + raw[i]) % 65521u;
		b = (b + a) % 65521u;
	}
	size_t off = 0;
	do {
		size_t len = n - off > 65535 ? 65535 : n - off;
		*p++ = off + len == n;
		*p++ = (uint8_t)len;
		*p++ = (uint8_t)(len >> 8);
		*p++ = (uint8_t)~len;
		*p++ = (uint8_t)(~len >> 8);
		memcpy(p, raw + off, len);
		p += len;
		off += len;
	} while (off < n);
	p = png_put32(p, b << 16 | a);
	*out_n = (size_t)(p - out);
	return out;
}

/* BGRA rows to an RGB PNG (the framebuffer's alpha is not meaningful). */
static uint8_t *shot_png(const uint8_t *pix, uint32_t w, uint32_t h, uint32_t stride, size_t *len)
{
	size_t row = (size_t)w * 3 + 1, raw_n = row * h;
	uint8_t *raw = malloc(raw_n);
	if (!raw)
		return NULL;
	for (uint32_t y = 0; y < h; y++) {
		const uint8_t *s = pix + (size_t)y * stride;
		uint8_t *d = raw + row * y;
		*d++ = 0;	/* filter: none */
		for (uint32_t x = 0; x < w; x++, s += 4) {
			*d++ = s[2];
			*d++ = s[1];
			*d++ = s[0];
		}
	}
	size_t z_n = 0;
	uint8_t *z = shot_deflate(raw, raw_n, &z_n);
	free(raw);
	if (!z)
		return NULL;
	size_t n = 8 + (12 + 13) + (12 + z_n) + 12;
	uint8_t *png = malloc(n), *p = png;
	if (png) {
		static const uint8_t sig[8] = { 0x89, 'P', 'N', 'G', '\r', '\n', 0x1a, '\n' };
		memcpy(p, sig, 8);
		p += 8;
		p = png_put32(p, 13);
		uint8_t *t = p;
		memcpy(p, "IHDR", 4);
		p = png_put32(p + 4, w);
		p = png_put32(p, h);
		*p++ = 8;	/* bit depth */
		*p++ = 2;	/* colour type: RGB */
		*p++ = 0;
		*p++ = 0;
		*p++ = 0;
		p = png_put32(p, png_crc(0, t, (size_t)(p - t)));
		p = png_put32(p, (uint32_t)z_n);
		t = p;
		memcpy(p, "IDAT", 4);
		memcpy(p + 4, z, z_n);
		p += 4 + z_n;
		p = png_put32(p, png_crc(0, t, (size_t)(p - t)));
		p = png_put32(p, 0);
		t = p;
		memcpy(p, "IEND", 4);
		p += 4;
		p = png_put32(p, png_crc(0, t, 4));
		*len = (size_t)(p - png);
	}
	free(z);
	return png;
}

static int write_all(int fd, const void *buf, size_t n)
{
	const uint8_t *p = buf;
	while (n) {
		ssize_t w = write(fd, p, n);
		if (w < 0 && errno == EINTR)
			continue;
		if (w <= 0)
			return -1;
		p += w;
		n -= (size_t)w;
	}
	return 0;
}

static void shot_answer(struct shot_ctl *sc, int cfd)
{
	char req[64];
	size_t got = 0;
	while (got < sizeof(req) - 1) {
		ssize_t r = read(cfd, req + got, sizeof(req) - 1 - got);
		if (r <= 0)
			return;
		got += (size_t)r;
		if (memchr(req, '\n', got))
			break;
	}
	req[got] = 0;
	if (strncmp(req, "screenshot", 10) != 0) {
		dprintf(cfd, "error unknown request\n");
		return;
	}
	/* The main thread copies the frame it shows (the shadow of its texture) when it next runs; wake it. */
	pthread_mutex_lock(&sc->lock);
	sc->want = 1;
	sc->done = 0;
	pthread_mutex_unlock(&sc->lock);
	union sdl_event uev = {0};
	uev.type = SDL_USEREVENT;
	if (sc->push_event)
		sc->push_event(&uev);
	struct timespec until;
	clock_gettime(CLOCK_REALTIME, &until);
	until.tv_sec += 3;
	pthread_mutex_lock(&sc->lock);
	while (!sc->done && !g_stop)
		if (pthread_cond_timedwait(&sc->cond, &sc->lock, &until) == ETIMEDOUT)
			break;
	int done = sc->done;
	uint8_t *pix = sc->pix;
	uint32_t w = sc->w, h = sc->h, stride = sc->stride;
	sc->want = 0;
	sc->done = 0;
	sc->pix = NULL;
	pthread_mutex_unlock(&sc->lock);
	if (done != 1) {
		free(pix);
		dprintf(cfd, "error %s\n", done ? "no frame shown yet" : "the viewer did not answer");
		return;
	}
	size_t len = 0;
	uint8_t *png = shot_png(pix, w, h, stride, &len);
	free(pix);
	if (!png) {
		dprintf(cfd, "error out of memory\n");
		return;
	}
	char head[64];
	int hn = snprintf(head, sizeof(head), "ok %u %u %zu\n", w, h, len);
	if (write_all(cfd, head, (size_t)hn) == 0)
		write_all(cfd, png, len);
	free(png);
}

static void *shot_thread(void *arg)
{
	struct shot_ctl *sc = arg;
	struct pollfd pfd = { .fd = sc->listen_fd, .events = POLLIN };
	while (!g_stop) {
		if (poll(&pfd, 1, 250) <= 0)
			continue;
		int cfd = accept(sc->listen_fd, NULL, NULL);
		if (cfd < 0)
			continue;
		fcntl(cfd, F_SETFD, FD_CLOEXEC);
		struct timeval tv = { 5, 0 };
		setsockopt(cfd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
		setsockopt(cfd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
		shot_answer(sc, cfd);
		close(cfd);
	}
	return NULL;
}

/* Listen on the screenshot socket; another viewer's stale socket is replaced. Returns 0 if the thread runs. */
static int shot_start(struct shot_ctl *sc, pthread_t *tid)
{
	struct sockaddr_un sa = { .sun_family = AF_UNIX };
	shot_sock_path(sa.sun_path, sizeof(sa.sun_path));
	sc->listen_fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
	if (sc->listen_fd < 0)
		return -1;
	unlink(sa.sun_path);
	mode_t old = umask(077);
	int ok = bind(sc->listen_fd, (struct sockaddr *)&sa, sizeof(sa)) == 0 && listen(sc->listen_fd, 4) == 0;
	umask(old);
	if (!ok || pthread_create(tid, NULL, shot_thread, sc) != 0) {
		fprintf(stderr, "xnu-sdl-viewer: no screenshot socket at %s: %s\n", sa.sun_path, strerror(errno));
		close(sc->listen_fd);
		sc->listen_fd = -1;
		return -1;
	}
	return 0;
}

static void shot_stop(struct shot_ctl *sc, pthread_t tid)
{
	char path[sizeof(((struct sockaddr_un *)0)->sun_path)];
	pthread_join(tid, NULL);
	shot_sock_path(path, sizeof(path));
	unlink(path);
	close(sc->listen_fd);
}

/* Main thread: hand a waiting client a copy of the frame the window shows. */
static void shot_serve(struct shot_ctl *sc, const uint8_t *shadow, size_t shadow_bytes, uint32_t w, uint32_t h,
		       uint32_t stride)
{
	if (sc->listen_fd < 0)
		return;
	pthread_mutex_lock(&sc->lock);
	if (sc->want && !sc->done) {
		size_t n = (size_t)stride * h;
		sc->pix = shadow && shadow_bytes >= n && n ? malloc(n) : NULL;
		if (sc->pix) {
			memcpy(sc->pix, shadow, n);
			sc->w = w;
			sc->h = h;
			sc->stride = stride;
		}
		sc->done = sc->pix ? 1 : -1;
		pthread_cond_broadcast(&sc->cond);
	}
	pthread_mutex_unlock(&sc->lock);
}

/* `--screenshot FILE`: the client side. */
static int shot_request(const char *out_path)
{
	struct sockaddr_un sa = { .sun_family = AF_UNIX };
	shot_sock_path(sa.sun_path, sizeof(sa.sun_path));
	int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
	if (fd < 0 || connect(fd, (struct sockaddr *)&sa, sizeof(sa)) != 0) {
		fprintf(stderr, "xnu-sdl-viewer: no viewer listening at %s: %s\n", sa.sun_path, strerror(errno));
		return 1;
	}
	struct timeval tv = { 10, 0 };
	setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
	if (write_all(fd, "screenshot\n", 11) != 0) {
		fprintf(stderr, "xnu-sdl-viewer: request failed: %s\n", strerror(errno));
		return 1;
	}
	char head[128];
	size_t hn = 0;
	while (hn < sizeof(head) - 1) {
		ssize_t r = read(fd, head + hn, 1);
		if (r <= 0)
			break;
		if (head[hn++] == '\n')
			break;
	}
	head[hn] = 0;
	unsigned w = 0, h = 0;
	size_t len = 0;
	if (sscanf(head, "ok %u %u %zu", &w, &h, &len) != 3 || !len) {
		fprintf(stderr, "xnu-sdl-viewer: %s", hn ? head : "no answer\n");
		return 1;
	}
	uint8_t *png = malloc(len);
	size_t got = 0;
	while (png && got < len) {
		ssize_t r = read(fd, png + got, len - got);
		if (r <= 0)
			break;
		got += (size_t)r;
	}
	close(fd);
	if (!png || got != len) {
		fprintf(stderr, "xnu-sdl-viewer: short screenshot (%zu of %zu bytes)\n", got, len);
		return 1;
	}
	int rc = 0;
	if (!strcmp(out_path, "-")) {
		rc = write_all(STDOUT_FILENO, png, len);
	} else {
		char tmp[4096];
		snprintf(tmp, sizeof(tmp), "%s.part", out_path);
		int ofd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
		rc = ofd < 0 || write_all(ofd, png, len) != 0 || close(ofd) != 0 || rename(tmp, out_path) != 0 ? -1 : 0;
		if (rc)
			unlink(tmp);
	}
	free(png);
	if (rc) {
		fprintf(stderr, "xnu-sdl-viewer: cannot write %s: %s\n", out_path, strerror(errno));
		return 1;
	}
	fprintf(stderr, "%ux%u\n", w, h);
	return 0;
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
	       "  --window-size WxH  Size of the window's content when not fullscreen, in the desktop's points (default: one\n"
	       "                     guest pixel per screen pixel, or 87%% of the screen's width and height if that fills it)\n"
	       "  --swap-alt-cmd     Swap Alt and Super/Command keys for macOS ergonomics (or $XNU_SWAP_ALT_CMD=1)\n"
	       "  --natural-scroll   Invert wheel and touchpad scrolling: for a guest with Natural scrolling on, so it still\n"
	       "                     scrolls the host's way (or $XNU_NATURAL_SCROLL=1)\n"
	       "  --scroll-scale F   Multiply wheel delta by F (default: 1.0 or $XNU_SCROLL_SCALE)\n"
	       "  --scale-quality Q  SDL render scale quality: 0=nearest, 1=linear, 2=best (default: 1 or $XNU_SCALE_QUALITY)\n"
	       "  --touchpad-passthrough  Pass the raw touchpad through to macOS as a Magic Trackpad 2 (off by default;\n"
	       "                     or $XNU_TOUCHPAD_PASSTHROUGH=1)\n"
	       "  --touchpad PATH    Pass this evdev touchpad through (implies --touchpad-passthrough; default: auto or $XNU_TOUCHPAD)\n"
	       "  --no-touchpad      Never pass the touchpad through (or $XNU_NO_TOUCHPAD=1)\n"
	       "  --touchpad-all-gestures Forward 3-finger swipes to macOS too (disables 3-finger KWin desktop switch)\n"
	       "  --screenshot FILE  Save the frame the running viewer shows as a PNG (\"-\": stdout) and exit; for tests.\n"
	       "                     The viewer listens on $XNU_VIEWER_SOCK or $XDG_RUNTIME_DIR/xnu-sdl-viewer.sock\n"
	       "  -h, --help         Show this help\n"
	       "Keys: Ctrl+Alt+F fullscreen, Ctrl+Alt+G capture the keyboard in a window (always in fullscreen),\n"
	       "      Ctrl+Alt+Q quit and go back to the last Linux desktop, Ctrl+Alt+Up/Down KWin Overview/Grid View,\n"
	       "      Ctrl+Alt+Left/Right previous/next desktop\n",
	       argv0);
}

/* A test that #includes this file for the touchpad handover functions defines XNU_SDL_VIEWER_NO_MAIN. */
#ifndef XNU_SDL_VIEWER_NO_MAIN
int main(int argc, char **argv)
{
	const char *env_fb = getenv("FB_DUMP");
	const char *fallback_fb = (env_fb && env_fb[0]) ? env_fb : "/dev/shm/xnu-fb.raw";
	const char *fb_path = NULL;
	const char *in_path = getenv("INPUT_IN");
	const char *scale_quality = getenv("XNU_SCALE_QUALITY");
	const char *env_scroll = getenv("XNU_SCROLL_SCALE");
	const char *tp_path = getenv("XNU_TOUCHPAD");
	/* The touchscreen goes to the guest's direct-touch screen unless XNU_TOUCHSCREEN is 0 (or n, f): without one
	 * there are no finger events, and the grab thread finds no device and stops. */
	const char *ts_env = getenv("XNU_TOUCHSCREEN");
	g_touchscreen = !(ts_env && (ts_env[0] == '0' || ts_env[0] == 'n' || ts_env[0] == 'N' || ts_env[0] == 'f' ||
				     ts_env[0] == 'F'));
	if (g_touchscreen && pipe(g_ts_wake) == 0) {
		fcntl(g_ts_wake[0], F_SETFL, O_NONBLOCK | O_CLOEXEC);
		fcntl(g_ts_wake[1], F_SETFL, O_NONBLOCK);
		fcntl(g_ts_wake[0], F_SETFD, FD_CLOEXEC);
		fcntl(g_ts_wake[1], F_SETFD, FD_CLOEXEC);
		pthread_t ts_tid;
		if (pthread_create(&ts_tid, NULL, ts_grab_thread, NULL) == 0)
			pthread_detach(ts_tid);
	}
	/* Raw touchpad passthrough is off by default (still being tested): XNU_TOUCHPAD_PASSTHROUGH=1 or
	 * --touchpad-passthrough turns it on; XNU_NO_TOUCHPAD=1 or --no-touchpad forces it off. */
	int tp_disable = !env_truthy("XNU_TOUCHPAD_PASSTHROUGH") || env_truthy("XNU_NO_TOUCHPAD");
	int tp_all_gestures = env_truthy("XNU_TOUCHPAD_ALL_GESTURES");
	int width = 1280, height = 800, fps = 120, fullscreen = 0, opt_win_w = 0, opt_win_h = 0;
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
		} else if (!strcmp(argv[i], "--screenshot") && i + 1 < argc) {
			return shot_request(argv[i + 1]);
		} else if (!strcmp(argv[i], "--fullscreen")) {
			fullscreen = 1;
		} else if (!strcmp(argv[i], "--window-size") && i + 1 < argc) {
			char end;
			if (sscanf(argv[++i], "%dx%d%c", &opt_win_w, &opt_win_h, &end) != 2 || opt_win_w <= 0 || opt_win_h <= 0 ||
			    opt_win_w > 16384 || opt_win_h > 16384) {
				fprintf(stderr, "invalid --window-size %s: expected WIDTHxHEIGHT, such as 1354x846\n", argv[i]);
				return 2;
			}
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
		} else if (!strcmp(argv[i], "--touchpad") && i + 1 < argc) {
			tp_path = argv[++i];
			tp_disable = 0;
		} else if (!strcmp(argv[i], "--touchpad-passthrough")) {
			tp_disable = 0;
		} else if (!strcmp(argv[i], "--no-touchpad")) {
			tp_disable = 1;
		} else if (!strcmp(argv[i], "--touchpad-all-gestures")) {
			tp_all_gestures = 1;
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
	struct xnu_fb_info fb_info = { .active_slot = -1 };
	size_t fb_map_bytes = 0;
	uint32_t fb_stride = 0;
	void *fb_map = NULL;
	void *slot_maps[FKI_FB_SLOTS] = {0};
	size_t slot_sizes[FKI_FB_SLOTS] = {0};
	uint64_t slot_gens[FKI_FB_SLOTS] = {0};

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
		if (fb_map_bytes > 0 && fb_info.active_slot < 0) {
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

	/* Not signal(): with _POSIX_C_SOURCE alone glibc's is System V's, which takes the handler away after one signal,
	 * and the second SIGUSR1 (another start of xnulinux-boot.sh) ended the viewer. */
	static const struct { int sig; void (*fn)(int); } handlers[] = {
		{ SIGINT, on_sig }, { SIGTERM, on_sig }, { SIGUSR1, on_usr1 }, { SIGUSR2, on_usr2 } };
	for (size_t i = 0; i < sizeof(handlers) / sizeof(handlers[0]); i++) {
		struct sigaction sa = { .sa_handler = handlers[i].fn };
		sigemptyset(&sa.sa_mask);
		sigaction(handlers[i].sig, &sa, NULL);
	}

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
	/* Ctrl+Alt+F works the size out again when it leaves fullscreen. */
	int window_w = opt_win_w, window_h = opt_win_h;
	if (!fullscreen && sdl.SetWindowSize) {
		int pt_w = 0, pt_h = 0, px_w = 0, px_h = 0;
		sdl.GetWindowSize(win, &pt_w, &pt_h);
		if (sdl.GetRendererOutputSize)
			sdl.GetRendererOutputSize(ren, &px_w, &px_h);
		if (sdl.GetDesktopDisplayMode)
			sdl.GetDesktopDisplayMode(0, &dm);
		if (!opt_win_w)
			windowed_size(width, height, pt_w, px_w, dm.w, dm.h, &window_w, &window_h);
		if (window_w != pt_w || window_h != pt_h)
			sdl.SetWindowSize(win, window_w, window_h);
	}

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
		.ren = ren,
		.unplaced = fullscreen,
		.user_w = opt_win_w,
		.user_h = opt_win_h,
		.auto_w = window_w,
		.auto_h = window_h,
	};
	const char *peer_resync_env = getenv("XNU_TOUCHPAD_PEER_RESYNC");
	const char *palm_env = getenv("XNU_TOUCHPAD_PALM");
	const char *dwt_env = getenv("XNU_TOUCHPAD_DWT_MS");
	const char *edge_env = getenv("XNU_TOUCHPAD_EDGE_PCT");
	int tp_palm = !(palm_env && palm_env[0] == '0');
	int tp_dwt_ms = (dwt_env && dwt_env[0]) ? atoi(dwt_env) : 300;
	if (tp_dwt_ms < 0) tp_dwt_ms = 0;
	if (tp_dwt_ms > 2000) tp_dwt_ms = 2000;
	int tp_edge_pct = (edge_env && edge_env[0]) ? atoi(edge_env) : 8;
	if (tp_edge_pct < 0) tp_edge_pct = 0;
	if (tp_edge_pct > 40) tp_edge_pct = 40;
	struct tp_ctx tp = { .tp_fd = -1, .want_path = tp_path, .wake_pipe = { -1, -1 }, .vi = &vi,
			     .all_gestures = tp_all_gestures, .push_event = sdl.PushEvent,
			     .debug = env_truthy("XNU_TOUCHPAD_DEBUG"),
			     .peer_resync = !(peer_resync_env && peer_resync_env[0] == '0'),
			     .palm_enabled = tp_palm,
			     .dwt_ns = (uint64_t)tp_dwt_ms * 1000000ULL,
			     .edge_pct = tp_edge_pct };
	pthread_t tp_tid;
	int tp_started = 0;
	if (!tp_disable) {
		int tp_writable;
		tp.tp_fd = open_touchpad_device(tp_path, tp.dev_path, sizeof(tp.dev_path),
						&tp.min_x, &tp.max_x, &tp.min_y, &tp.max_y, &tp_writable);
		if (tp.tp_fd >= 0)
			tp_opened(&tp, tp_writable);	/* the thread runs the open kick as soon as it starts */
		if (tp.tp_fd >= 0 && pipe(tp.wake_pipe) == 0) {
			fcntl(tp.wake_pipe[0], F_SETFL, O_NONBLOCK);
			fcntl(tp.wake_pipe[1], F_SETFL, O_NONBLOCK);
			fcntl(tp.wake_pipe[0], F_SETFD, FD_CLOEXEC);
			fcntl(tp.wake_pipe[1], F_SETFD, FD_CLOEXEC);
			g_tp_wake_fd = tp.wake_pipe[1];
			if (pthread_create(&tp_tid, NULL, touchpad_thread, &tp) == 0) {
				tp_started = 1;
				g_tp = &tp;
				fprintf(stderr, "xnu-sdl-viewer: raw touchpad passthrough ready on %s (%d..%d x %d..%d, 3f=%s, palm=%s dwt=%dms edge=%d%%)\n",
					tp.dev_path, tp.min_x, tp.max_x, tp.min_y, tp.max_y,
					tp.all_gestures ? "macOS" : "KWin",
					tp.palm_enabled ? "on" : "off", tp_dwt_ms, tp_edge_pct);
			}
		}
		if (!tp_started) {
			g_tp_wake_fd = -1;
			if (tp.tp_fd >= 0) { close(tp.tp_fd); tp.tp_fd = -1; }
			if (tp.wake_pipe[0] >= 0) { close(tp.wake_pipe[0]); tp.wake_pipe[0] = -1; }
			if (tp.wake_pipe[1] >= 0) { close(tp.wake_pipe[1]); tp.wake_pipe[1] = -1; }
		}
	}
	struct kwin_overlay kwin_ov = {0};
	struct wl_hotkeys wl_hk = {0};
	if (wl_hotkeys_init(&sdl, win, &vi, &wl_hk) == 0) {
		vi.wl_hotkeys_active = 1;
		wl_hk.live_flag = &vi.wl_hotkeys_active;
	}
	if (sdl.GetWindowFlags) {
		uint32_t fl = sdl.GetWindowFlags(win);
		vi.fullscreen = (fl & SDL_WINDOW_FULLSCREEN_DESKTOP) != 0;
		vi.win_focused = (fl & SDL_WINDOW_INPUT_FOCUS) != 0;
	}
	if (g_tp)
		g_tp->suspended = (!vi.win_focused || kwin_overlay_is_active(&kwin_ov, monotonic_ns(), 0) != 0) ? 1 : 0;
	apply_keyboard_grab(&sdl, &vi);

	const uint64_t period_ns = 1000000000ULL / (uint64_t)fps;
	uint64_t next_frame_ns = monotonic_ns();
	uint64_t last_seq = fb_info.seq;
	uint64_t last_cursor_seq = 0;
	uint64_t last_cursor_pos_seq = 0;
	int last_tp_grabbed = 0;
	int fb_dirty_event = 1;
	void *guest_cursor = NULL;
	struct cursor_overlay cur_ov = {0};
	uint8_t *cursor_buf = malloc(FKI_FB_CURSOR_MAX * FKI_FB_CURSOR_MAX * 4);
	pthread_t watcher_tid;
	int watcher_started = 0;
	const char *env_zc = getenv("XNU_FB_ZEROCOPY");
	int fb_zerocopy = !(env_zc && env_zc[0] == '0');	/* 0: read the guest's legacy copy (A/B, or if snapshots tear) */
	int stats_always = env_truthy("XNU_VIEWER_STATS");
	static struct fb_snapshots snaps = { .lock = PTHREAD_MUTEX_INITIALIZER, .ready = -1, .busy = -1 };
	struct fb_render_stats rstats = {0};
	struct fb_watcher_ctx watcher_ctx = { .fb_fd = fb_fd, .push_event = sdl.PushEvent, .zerocopy = fb_zerocopy,
					      .snaps = &snaps };
	if (is_dev_fb && fb_fd >= 0 && sdl.PushEvent &&
	    pthread_create(&watcher_tid, NULL, fb_watcher_thread, &watcher_ctx) == 0)
		watcher_started = 1;
	struct shot_ctl shot = { .listen_fd = -1, .push_event = sdl.PushEvent, .lock = PTHREAD_MUTEX_INITIALIZER,
				 .cond = PTHREAD_COND_INITIALIZER };
	pthread_t shot_tid;
	int shot_started = shot_start(&shot, &shot_tid) == 0;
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

	pthread_t watchdog_tid;
	g_main_beat_ns = monotonic_ns();
	if (pthread_create(&watchdog_tid, NULL, watchdog_thread, &vi) == 0)
		pthread_detach(watchdog_tid);
	while (!g_stop) {
		g_main_beat_ns = monotonic_ns();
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
				if (wev == SDL_WINDOWEVENT_FOCUS_LOST)
					flush_motion(&vi, coord_w, coord_h, &has_abs, abs_x, abs_y, &rel_dx, &rel_dy);
				handle_window_event(&sdl, &vi, &kwin_ov, wev, &force_full, &need_coord_refresh, monotonic_ns());
				continue;
			}
			if (g_touchscreen && ts_handle_event(&vi, &ev)) {
				got_input = 1;
				continue;
			}
			if (tp_handle_suspended_event(&sdl, &vi, &kwin_ov, &ev, monotonic_ns()))
				continue;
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
		wl_hotkeys_poll(&wl_hk, monotonic_ns());
		if (got_input)
			hot_frames = HOT_FRAMES_AFTER_EVENT;
		if (g_stop)
			break;
		if (g_reopen_fki) {
			/* SIGUSR1 from xnulinux-boot.sh: temporarily release /dev/xnu-fb & /dev/xnu-input so fki.ko can reload. */
			g_reopen_fki = 0;
			if (g_tp)
				tp_set_want_grab(g_tp, 0);
			if (watcher_started) {
				watcher_ctx.stop_watcher = 1;
				pthread_join(watcher_tid, NULL);
				watcher_started = 0;
				watcher_ctx.stop_watcher = 0;
			}
			pthread_mutex_lock(&snaps.lock);
			snaps.ready = -1;
			snaps.last_seq = 0;
			pthread_mutex_unlock(&snaps.lock);
			unmap_zc_slots(slot_maps, slot_sizes, slot_gens);
			if (fb_map) {
				munmap(fb_map, fb_map_bytes);
				fb_map = NULL;
			}
			fb_map_bytes = 0;
			if (fb_fd >= 0) {
				close(fb_fd);
				fb_fd = -1;
			}
			pthread_mutex_lock(&g_in_lock);
			g_in_released = 1;
			if (vi.in_fd >= 0) {
				close(vi.in_fd);
				vi.in_fd = -1;
			}
			ts_close_out();
			pthread_mutex_unlock(&g_in_lock);
			fprintf(stderr, "xnu-sdl-viewer: SIGUSR1: let go of the devices\n");
			use_fb_events = 0;
			last_seq = 0;
			last_cursor_seq = 0;
			last_cursor_pos_seq = 0;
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
			pthread_mutex_lock(&g_in_lock);
			g_in_released = 0;
			vi.in_fd = open_input(vi.in_path);
			pthread_mutex_unlock(&g_in_lock);
			fprintf(stderr, "xnu-sdl-viewer: the devices are open again: framebuffer %s, input %s\n",
				fb_fd >= 0 ? "yes" : "not yet", vi.in_fd >= 0 ? "yes" : "no");
			apply_keyboard_grab(&sdl, &vi);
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

		int tp_grabbed = (tp_started && tp.is_grabbed && fb_info.has_cursor_pos) ? 1 : 0;
		int tp_grab_changed = (tp_grabbed != last_tp_grabbed);
		if (tp_grab_changed) {
			last_tp_grabbed = tp_grabbed;
			if (tp_grabbed)
				release_held_buttons(&vi);
			if (sdl.ShowCursor)
				sdl.ShowCursor(tp_grabbed ? 0 : 1);
			fb_dirty_event = 1;
		}

		uint64_t now = monotonic_ns();
		end_scroll_gesture_if_idle(&vi, now);
		int due = use_fb_events ? (fb_dirty_event || force_full) : (now >= next_frame_ns);
		/* With the touchpad passed through, the cursor is drawn here from the guest's position, a round trip behind
		 * the finger: draw each move at once rather than at the next frame slot (vsync still paces presents). */
		if (due && (!use_fb_events || now >= next_frame_ns || force_full || tp_grab_changed || tp_grabbed)) {
			fb_dirty_event = 0;
			next_frame_ns += period_ns;
			if (now >= next_frame_ns + period_ns)
				next_frame_ns = now + period_ns;

			int seq_changed = 0;
			int cursor_overlay_dirty = tp_grab_changed;
			if (is_dev_fb && fb_fd >= 0) {
				if (watcher_ctx.remap_needed) {
					watcher_ctx.remap_needed = 0;
					unmap_zc_slots(slot_maps, slot_sizes, slot_gens);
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
							update_guest_cursor(&sdl, ren, fb_fd, &guest_cursor, &cur_ov, cursor_buf,
								    (int)fb_info.width >= 2000 ? 2 : 1, tp_grabbed);
						cursor_overlay_dirty = 1;
					}
					if (fb_info.has_cursor_pos && fb_info.cursor_pos_seq != last_cursor_pos_seq) {
						last_cursor_pos_seq = fb_info.cursor_pos_seq;
						if (tp_grabbed)
							cursor_overlay_dirty = 1;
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
						int old_scale_div = width >= 2000 ? 2 : 1;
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
						if (cursor_buf && fb_info.cursor_seq && (width >= 2000 ? 2 : 1) != old_scale_div) {
							update_guest_cursor(&sdl, ren, fb_fd, &guest_cursor, &cur_ov, cursor_buf,
									    width >= 2000 ? 2 : 1, tp_grabbed);
							cursor_overlay_dirty = 1;
						}
					}
				} else {
					/* Guest stopped / unexported: release refcounted framebuffer pages immediately. */
					unmap_zc_slots(slot_maps, slot_sizes, slot_gens);
					if (fb_map) {
						munmap(fb_map, fb_map_bytes);
						fb_map = NULL;
					}
					fb_map_bytes = 0;
					fb_info.active_slot = -1;
					use_fb_events = 0;
					last_seq = 0;
					force_full = 1;
				}
			}

			const uint8_t *src = NULL;
			size_t src_bytes = 0;
			int snap_idx = -1;
			int zc_active = is_dev_fb && fb_fd >= 0 && fb_zerocopy && fb_info.active_slot >= 0 &&
					fb_info.active_slot < FKI_FB_SLOTS && fb_info.size > 0;
			/* The watcher snapshots only frames it is woken for, and the file's poll state is shared with this thread's
			 * own info reads (probe_dev_fb at start-up already marked the current frame seen). So right after start-up,
			 * or after a remap, there may be neither a snapshot nor a shadow until the guest happens to draw again: an
			 * idle macOS can take many seconds, and on Wayland the window stays unmapped until the first present. Read
			 * the slot directly for that one frame instead. */
			int zc_snap_ready = 0;
			if (zc_active && watcher_started) {
				pthread_mutex_lock(&snaps.lock);
				zc_snap_ready = snaps.ready >= 0;
				pthread_mutex_unlock(&snaps.lock);
			}
			int zc_have_shadow = shadow && shadow_bytes >= (size_t)fb_stride * (size_t)height;
			if (zc_active && watcher_started && (zc_snap_ready || (zc_have_shadow && !force_full))) {
				/* Draw from the watcher's snapshot (see struct fb_snapshots); with no new one, from the shadow,
				 * which holds what the texture shows. */
				if (fb_map) {
					munmap(fb_map, fb_map_bytes);
					fb_map = NULL;
				}
				unmap_zc_slots(slot_maps, slot_sizes, slot_gens);
				pthread_mutex_lock(&snaps.lock);
				if (snaps.ready >= 0) {
					int r = snaps.ready;
					snaps.ready = -1;
					if (snaps.width[r] == (uint32_t)width && snaps.height[r] == (uint32_t)height &&
					    snaps.stride[r] == fb_stride) {
						snaps.busy = r;
						snap_idx = r;
					}
				}
				pthread_mutex_unlock(&snaps.lock);
				if (snap_idx >= 0) {
					src = snaps.buf[snap_idx];
					src_bytes = (size_t)fb_stride * (size_t)height;
					seq_changed = 1;
				} else if (zc_have_shadow) {
					src = shadow;
					src_bytes = shadow_bytes;
					seq_changed = 0;
				}
			} else if (zc_active) {
				/* Zero-copy IOSurface slot active: release legacy offset-0 mapping so guest skips copySurface(). */
				if (fb_map) {
					munmap(fb_map, fb_map_bytes);
					fb_map = NULL;
				}
				int s = fb_info.active_slot;
				if (!slot_maps[s] || slot_gens[s] != fb_info.active_gen || slot_sizes[s] != (size_t)fb_info.size) {
					if (slot_maps[s]) {
						munmap(slot_maps[s], slot_sizes[s]);
						slot_maps[s] = NULL;
					}
					void *m = mmap(NULL, (size_t)fb_info.size, PROT_READ, MAP_SHARED, fb_fd,
						       (off_t)(s + 1) * (off_t)FKI_FB_SLOT_STRIDE);
					if (m != MAP_FAILED) {
						slot_maps[s] = m;
						slot_sizes[s] = (size_t)fb_info.size;
						slot_gens[s] = fb_info.active_gen;
					} else {
						slot_sizes[s] = 0;
						slot_gens[s] = 0;
					}
				}
				if (slot_maps[s] && fb_info.active_offset < slot_sizes[s]) {
					src = (const uint8_t *)slot_maps[s] + fb_info.active_offset;
					src_bytes = slot_sizes[s] - fb_info.active_offset;
				}
			} else {
				refresh_fb_map(fb_path, is_dev_fb, &fb_map_bytes, &fb_fd, &fb_map);
				if (fb_map) {
					src = (const uint8_t *)fb_map;
					src_bytes = fb_map_bytes;
				}
			}

			size_t frame_need = (size_t)height * (size_t)fb_stride;
			if (src && src_bytes >= frame_need) {
				if (shadow_bytes != frame_need) {
					uint8_t *ns = realloc(shadow, frame_need);
					if (ns) {
						shadow = ns;
						shadow_bytes = frame_need;
					} else {
						free(shadow);
						shadow = NULL;
						shadow_bytes = 0;
					}
					force_full = 1;
				}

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

				if (nbands > 0 || cursor_overlay_dirty) {
					uint64_t up0 = monotonic_ns();
					for (int bi = 0; bi < nbands; bi++) {
						int y0 = bands[bi].y0;
						int y1 = bands[bi].y1;
						int x0 = bands[bi].x0;
						int x1 = bands[bi].x1;
						size_t span_bytes = (size_t)(x1 - x0) * 4u;
						size_t x_byte = (size_t)x0 * 4u;
						if (shadow && src != shadow) {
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
					uint64_t up1 = monotonic_ns();
					if (nbands > 0) {
						rstats.frames_drawn++;
						rstats.upload_ns += up1 - up0;
						if (up1 - up0 > rstats.upload_max_ns)
							rstats.upload_max_ns = up1 - up0;
						if (up1 - rstats.second_start_ns >= 1000000000ULL) {
							if (rstats.second_frames > rstats.peak_fps)
								rstats.peak_fps = rstats.second_frames;
							rstats.second_start_ns = up1;
							rstats.second_frames = 0;
						}
						rstats.second_frames++;
					}
					if (force_full)
						sdl.RenderClear(ren);
					sdl.RenderCopy(ren, tex, NULL, NULL);
					if (tp_grabbed && fb_info.cursor_visible && cur_ov.valid && cur_ov.tex) {
						struct sdl_rect cdst = {
							fb_info.cursor_x,
							fb_info.cursor_y,
							cur_ov.w,
							cur_ov.h,
						};
						sdl.RenderCopy(ren, cur_ov.tex, NULL, &cdst);
					}
					uint64_t pr0 = monotonic_ns();
					sdl.RenderPresent(ren);
					uint64_t pr1 = monotonic_ns();
					rstats.presents++;
					rstats.present_ns += pr1 - pr0;
					if (pr1 - pr0 > rstats.present_max_ns)
						rstats.present_max_ns = pr1 - pr0;
					if (nbands > 0)
						force_full = 0;
				}
			}
			if (snap_idx >= 0) {
				pthread_mutex_lock(&snaps.lock);
				snaps.busy = -1;
				pthread_mutex_unlock(&snaps.lock);
			}
			fb_stats_report(watcher_started && zc_active ? &snaps : NULL, &rstats, monotonic_ns(), stats_always,
					zc_active);
		}

		shot_serve(&shot, shadow, shadow_bytes, (uint32_t)width, (uint32_t)height, (uint32_t)fb_stride);

		now = monotonic_ns();
		if (use_fb_events && !fb_dirty_event && !force_full) {
			/* Keys only the Wayland hook sees (SDL3 has no scancode for brightness and mic mute) may raise no SDL
			 * event to end the wait, and their events sit on the hook's queue until the next pass: keep the wait
			 * short while it is listening. */
			int wait_ms = (vi.scroll_touch_active || wl_hk.repeat_key) ? 20 :
				      (wl_hk.active && wl_hk.focused) ? 50 : 250;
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

	if (tp_started) {
		tp.stop = 1;
		tp_wake(&tp);
		pthread_join(tp_tid, NULL);
		g_tp = NULL;
		g_tp_wake_fd = -1;
		if (tp.tp_fd >= 0) close(tp.tp_fd);
		if (tp.wake_pipe[0] >= 0) close(tp.wake_pipe[0]);
		if (tp.wake_pipe[1] >= 0) close(tp.wake_pipe[1]);
	}
	if (watcher_started)
		pthread_join(watcher_tid, NULL);
	if (shot_started)
		shot_stop(&shot, shot_tid);
	if (cur_ov.tex)
		sdl.DestroyTexture(cur_ov.tex);
	if (guest_cursor && sdl.FreeCursor)
		sdl.FreeCursor(guest_cursor);
	free(cursor_buf);
	release_held_mods(&vi);
	release_held_media(&vi);
	note_viewer_focus_flag(0);
	free(shadow);

	unmap_zc_slots(slot_maps, slot_sizes, slot_gens);
	if (fb_map)
		munmap(fb_map, fb_map_bytes);
	if (fb_fd >= 0)
		close(fb_fd);
	if (vi.in_fd >= 0)
		close(vi.in_fd);
	sdl.DestroyTexture(tex);
	sdl.DestroyRenderer(ren);
	wl_hotkeys_destroy(&wl_hk);
	kwin_overlay_destroy(&kwin_ov);
	sdl.DestroyWindow(win);
	sdl.Quit();
	dlclose(sdl.lib);
	return 0;
}
#endif /* XNU_SDL_VIEWER_NO_MAIN */
