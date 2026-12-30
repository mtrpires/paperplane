/* SPDX-License-Identifier: GPL-3.0-or-later */
/* PaperJetOS: universal ports-only DRM cursor gate (LD_PRELOAD).
 *
 * When SDL_KMSDRM_CURSOR_ON_MOTION=1 is set (exported only to ports by the menu),
 * intercept DRM_IOCTL_MODE_CURSOR / DRM_IOCTL_MODE_CURSOR2 / PAGE_FLIP / ATOMIC
 * and close() so the hardware cursor starts hidden across all runtimes (SDL2,
 * SDL3, static SDL3, etc.), appears when /run/paperplane/port-mouse begins with
 * '1' (L3+R3 Mouse Mode), and disappears cleanly when it returns to '0', on
 * DRM fd close, or on exit.
 */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/ioctl.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <time.h>
#include <unistd.h>

#define PP_DRM_MAJOR            226u
#define PP_DRM_MODE_CURSOR_BO   0x01u
#define PP_DRM_MODE_CURSOR_MOVE 0x02u

struct pp_drm_mode_cursor {
	uint32_t flags;
	uint32_t crtc_id;
	int32_t x;
	int32_t y;
	uint32_t width;
	uint32_t height;
	uint32_t handle;
};

struct pp_drm_mode_cursor2 {
	uint32_t flags;
	uint32_t crtc_id;
	int32_t x;
	int32_t y;
	uint32_t width;
	uint32_t height;
	uint32_t handle;
	int32_t hot_x;
	int32_t hot_y;
};

struct pp_drm_mode_crtc_page_flip {
	uint32_t crtc_id;
	uint32_t fb_id;
	uint32_t flags;
	uint32_t reserved;
	uint64_t user_data;
};

struct pp_drm_mode_atomic {
	uint32_t flags;
	uint32_t count_objs;
	uint64_t objs_ptr;
	uint64_t count_props_ptr;
	uint64_t props_ptr;
	uint64_t prop_values_ptr;
	uint64_t reserved;
	uint64_t user_data;
};

_Static_assert(sizeof(struct pp_drm_mode_cursor) == 28, "drm_mode_cursor size");
_Static_assert(sizeof(struct pp_drm_mode_cursor2) == 36, "drm_mode_cursor2 size");
_Static_assert(sizeof(struct pp_drm_mode_crtc_page_flip) == 24, "drm_mode_crtc_page_flip size");
_Static_assert(sizeof(struct pp_drm_mode_atomic) == 56, "drm_mode_atomic size");

#define PP_DRM_IOCTL_MODE_CURSOR    _IOWR('d', 0xA3, struct pp_drm_mode_cursor)
#define PP_DRM_IOCTL_MODE_PAGE_FLIP _IOWR('d', 0xB0, struct pp_drm_mode_crtc_page_flip)
#define PP_DRM_IOCTL_MODE_CURSOR2   _IOWR('d', 0xBB, struct pp_drm_mode_cursor2)
#define PP_DRM_IOCTL_MODE_ATOMIC    _IOWR('d', 0xBC, struct pp_drm_mode_atomic)

typedef int (*ioctl_fn)(int, unsigned long, ...);
typedef int (*close_fn)(int);

static ioctl_fn g_real_ioctl;
static close_fn g_real_close;
static pthread_mutex_t g_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_once_t g_atfork_once = PTHREAD_ONCE_INIT;

static struct {
	int fd;
	uint32_t crtc_id;
	uint32_t handle;
	uint32_t width;
	uint32_t height;
	int32_t hot_x;
	int32_t hot_y;
	int is_v2;
	int32_t x;
	int32_t y;
	int has_pos;
	int visible; /* -1 unknown, 0 hidden, 1 shown */
	uint64_t last_poll_ms;
} g_cur = { .fd = -1, .visible = -1 };

static void atfork_prepare(void) { pthread_mutex_lock(&g_mu); }
static void atfork_parent(void) { pthread_mutex_unlock(&g_mu); }
static void atfork_child(void)
{
	pthread_mutex_init(&g_mu, NULL);
	__atomic_store_n(&g_cur.fd, -1, __ATOMIC_RELEASE);
	g_cur.handle = 0;
	g_cur.visible = -1;
}

static void register_atfork(void)
{
	(void)pthread_atfork(atfork_prepare, atfork_parent, atfork_child);
}

static void ensure_atfork(void)
{
	(void)pthread_once(&g_atfork_once, register_atfork);
}

static ioctl_fn get_real_ioctl(void)
{
	ioctl_fn fn = __atomic_load_n(&g_real_ioctl, __ATOMIC_ACQUIRE);
	if (!fn) {
		fn = (ioctl_fn)dlsym(RTLD_NEXT, "ioctl");
		__atomic_store_n(&g_real_ioctl, fn, __ATOMIC_RELEASE);
	}
	return fn;
}

static close_fn get_real_close(void)
{
	close_fn fn = __atomic_load_n(&g_real_close, __ATOMIC_ACQUIRE);
	if (!fn) {
		fn = (close_fn)dlsym(RTLD_NEXT, "close");
		__atomic_store_n(&g_real_close, fn, __ATOMIC_RELEASE);
	}
	return fn;
}

static int gate_enabled(void)
{
	static int cached = -1;
	int v = __atomic_load_n(&cached, __ATOMIC_RELAXED);
	if (v < 0) {
		const char *e = getenv("SDL_KMSDRM_CURSOR_ON_MOTION");
		v = (e && strcmp(e, "1") == 0) ? 1 : 0;
		__atomic_store_n(&cached, v, __ATOMIC_RELAXED);
	}
	return v;
}

static int is_drm_fd(int fd)
{
	struct stat st;
	return fd >= 0 && fstat(fd, &st) == 0 && S_ISCHR(st.st_mode) && major(st.st_rdev) == PP_DRM_MAJOR;
}

static uint64_t mono_ms(void)
{
	struct timespec ts;
	if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) return 0;
	return (uint64_t)ts.tv_sec * 1000u + (uint64_t)ts.tv_nsec / 1000000u;
}

/* Must be called WITHOUT holding g_mu; calls real_close directly to avoid close() recursion. */
static int read_mouse_state(void)
{
	const char *path = getenv("SDL_KMSDRM_CURSOR_STATE_FILE");
	if (!path || !path[0]) path = "/run/paperplane/port-mouse";
	int fd = open(path, O_RDONLY | O_CLOEXEC);
	if (fd < 0) return 0;
	char ch = '0';
	if (read(fd, &ch, 1) != 1) ch = '0';
	close_fn rc = get_real_close();
	if (rc) (void)rc(fd);
	return ch == '1' ? 1 : 0;
}

static void send_hide(ioctl_fn real_fn, int fd, uint32_t crtc_id)
{
	struct pp_drm_mode_cursor hide;
	memset(&hide, 0, sizeof hide);
	hide.flags = PP_DRM_MODE_CURSOR_BO;
	hide.crtc_id = crtc_id;
	(void)real_fn(fd, PP_DRM_IOCTL_MODE_CURSOR, &hide);
}

static void send_show_saved(ioctl_fn real_fn)
{
	if (g_cur.fd < 0 || !g_cur.handle) return;
	int32_t x = g_cur.has_pos ? g_cur.x : 320;
	int32_t y = g_cur.has_pos ? g_cur.y : 240;
	if (g_cur.is_v2) {
		struct pp_drm_mode_cursor2 c2;
		memset(&c2, 0, sizeof c2);
		c2.flags = PP_DRM_MODE_CURSOR_BO | PP_DRM_MODE_CURSOR_MOVE;
		c2.crtc_id = g_cur.crtc_id;
		c2.x = x;
		c2.y = y;
		c2.width = g_cur.width;
		c2.height = g_cur.height;
		c2.handle = g_cur.handle;
		c2.hot_x = g_cur.hot_x;
		c2.hot_y = g_cur.hot_y;
		(void)real_fn(g_cur.fd, PP_DRM_IOCTL_MODE_CURSOR2, &c2);
	} else {
		struct pp_drm_mode_cursor c1;
		memset(&c1, 0, sizeof c1);
		c1.flags = PP_DRM_MODE_CURSOR_BO | PP_DRM_MODE_CURSOR_MOVE;
		c1.crtc_id = g_cur.crtc_id;
		c1.x = x;
		c1.y = y;
		c1.width = g_cur.width;
		c1.height = g_cur.height;
		c1.handle = g_cur.handle;
		(void)real_fn(g_cur.fd, PP_DRM_IOCTL_MODE_CURSOR, &c1);
	}
}

static void drop_fd_if_dead(int fd, int err)
{
	if (err != EBADF && err != ENOTTY) return;
	if (__atomic_load_n(&g_cur.fd, __ATOMIC_ACQUIRE) != fd) return;
	pthread_mutex_lock(&g_mu);
	if (g_cur.fd == fd) {
		__atomic_store_n(&g_cur.fd, -1, __ATOMIC_RELEASE);
		g_cur.handle = 0;
		g_cur.visible = -1;
	}
	pthread_mutex_unlock(&g_mu);
}

static void sync_on_flip(ioctl_fn real_fn, int flip_fd)
{
	if (__atomic_load_n(&g_cur.fd, __ATOMIC_ACQUIRE) != flip_fd) return;
	if (!is_drm_fd(flip_fd)) return;

	uint64_t now = mono_ms();
	int need_poll = 0;
	pthread_mutex_lock(&g_mu);
	if (g_cur.fd == flip_fd && (g_cur.visible < 0 || now >= g_cur.last_poll_ms + 80u)) {
		g_cur.last_poll_ms = now;
		need_poll = 1;
	}
	pthread_mutex_unlock(&g_mu);
	if (!need_poll) return;

	int active = read_mouse_state();

	pthread_mutex_lock(&g_mu);
	if (g_cur.fd == flip_fd) {
		if (active && g_cur.visible != 1 && g_cur.handle) {
			send_show_saved(real_fn);
			g_cur.visible = 1;
		} else if (!active && g_cur.visible != 0) {
			send_hide(real_fn, g_cur.fd, g_cur.crtc_id);
			g_cur.visible = 0;
		}
	}
	pthread_mutex_unlock(&g_mu);
}

int close(int fd)
{
	close_fn real_close = get_real_close();
	if (!real_close) {
		errno = ENOSYS;
		return -1;
	}
	if (!gate_enabled() || fd < 0 || __atomic_load_n(&g_cur.fd, __ATOMIC_ACQUIRE) != fd)
		return real_close(fd);

	int saved = errno;
	ensure_atfork();
	ioctl_fn real_ioctl = get_real_ioctl();
	pthread_mutex_lock(&g_mu);
	if (g_cur.fd == fd) {
		if (real_ioctl && g_cur.visible == 1 && is_drm_fd(fd))
			send_hide(real_ioctl, fd, g_cur.crtc_id);
		__atomic_store_n(&g_cur.fd, -1, __ATOMIC_RELEASE);
		g_cur.handle = 0;
		g_cur.visible = -1;
	}
	pthread_mutex_unlock(&g_mu);
	errno = saved;
	return real_close(fd);
}

int ioctl(int fd, unsigned long request, ...)
{
	va_list ap;
	va_start(ap, request);
	void *arg = va_arg(ap, void *);
	va_end(ap);

	ioctl_fn real_fn = get_real_ioctl();
	if (!real_fn) {
		errno = ENOSYS;
		return -1;
	}
	if (!gate_enabled()) return real_fn(fd, request, arg);
	ensure_atfork();

	if (request == PP_DRM_IOCTL_MODE_PAGE_FLIP || request == PP_DRM_IOCTL_MODE_ATOMIC) {
		int saved = errno;
		sync_on_flip(real_fn, fd);
		errno = saved;
		int ret = real_fn(fd, request, arg);
		if (ret < 0) {
			int rerr = errno;
			drop_fd_if_dead(fd, rerr);
			errno = rerr;
		}
		return ret;
	}

	if ((request == PP_DRM_IOCTL_MODE_CURSOR || request == PP_DRM_IOCTL_MODE_CURSOR2) && arg) {
		int saved = errno;
		if (!is_drm_fd(fd)) {
			errno = saved;
			return real_fn(fd, request, arg);
		}
		int is_v2 = (request == PP_DRM_IOCTL_MODE_CURSOR2);
		uint32_t flags, crtc_id, width, height, handle;
		int32_t x, y, hot_x = 0, hot_y = 0;
		if (is_v2) {
			const struct pp_drm_mode_cursor2 *c = (const struct pp_drm_mode_cursor2 *)arg;
			flags = c->flags; crtc_id = c->crtc_id; x = c->x; y = c->y;
			width = c->width; height = c->height; handle = c->handle;
			hot_x = c->hot_x; hot_y = c->hot_y;
		} else {
			const struct pp_drm_mode_cursor *c = (const struct pp_drm_mode_cursor *)arg;
			flags = c->flags; crtc_id = c->crtc_id; x = c->x; y = c->y;
			width = c->width; height = c->height; handle = c->handle;
		}

		int active = read_mouse_state();
		uint64_t now = mono_ms();

		pthread_mutex_lock(&g_mu);
		__atomic_store_n(&g_cur.fd, fd, __ATOMIC_RELEASE);
		g_cur.crtc_id = crtc_id;
		if (flags & PP_DRM_MODE_CURSOR_MOVE) {
			g_cur.x = x;
			g_cur.y = y;
			g_cur.has_pos = 1;
		}
		if (flags & PP_DRM_MODE_CURSOR_BO) {
			if (handle) {
				g_cur.handle = handle;
				g_cur.width = width;
				g_cur.height = height;
				g_cur.hot_x = hot_x;
				g_cur.hot_y = hot_y;
				g_cur.is_v2 = is_v2;
			} else {
				g_cur.handle = 0;
			}
		}
		g_cur.last_poll_ms = now;
		if (!active) {
			if ((flags & PP_DRM_MODE_CURSOR_BO) || g_cur.visible != 0) {
				send_hide(real_fn, fd, crtc_id);
				g_cur.visible = 0;
			}
			pthread_mutex_unlock(&g_mu);
			errno = saved;
			return 0;
		}

		if (g_cur.visible != 1 && !(flags & PP_DRM_MODE_CURSOR_BO) && g_cur.handle)
			send_show_saved(real_fn);
		g_cur.visible = ((flags & PP_DRM_MODE_CURSOR_BO) && !handle) ? 0 : 1;
		pthread_mutex_unlock(&g_mu);
		errno = saved;
		int ret = real_fn(fd, request, arg);
		if (ret < 0) {
			int rerr = errno;
			drop_fd_if_dead(fd, rerr);
			errno = rerr;
		}
		return ret;
	}

	return real_fn(fd, request, arg);
}

__attribute__((constructor))
static void portcursor_init(void)
{
	ensure_atfork();
}

__attribute__((destructor))
static void portcursor_cleanup(void)
{
	if (!gate_enabled()) return;
	int saved = errno;
	ioctl_fn real_fn = get_real_ioctl();
	if (real_fn) {
		pthread_mutex_lock(&g_mu);
		if (g_cur.fd >= 0 && g_cur.visible == 1 && is_drm_fd(g_cur.fd)) {
			send_hide(real_fn, g_cur.fd, g_cur.crtc_id);
			g_cur.visible = 0;
		}
		__atomic_store_n(&g_cur.fd, -1, __ATOMIC_RELEASE);
		g_cur.handle = 0;
		pthread_mutex_unlock(&g_mu);
	}
	errno = saved;
}
