#!/usr/bin/env python3
"""Host LD_PRELOAD tests for packages/pp-portcursor/pp_portcursor.c using a second mock DRM .so."""
import os
import subprocess
import tempfile
import unittest

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(os.path.dirname(HERE))
SRC = os.path.join(ROOT, "packages", "pp-portcursor", "pp_portcursor.c")

MOCK_DRM_C = r"""
#define _GNU_SOURCE
#include <dlfcn.h>
#include <errno.h>
#include <linux/ioctl.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <unistd.h>

struct drm_cur { uint32_t flags, crtc_id; int32_t x, y; uint32_t w, h, handle; };
struct drm_cur2 { uint32_t flags, crtc_id; int32_t x, y; uint32_t w, h, handle; int32_t hx, hy; };
struct drm_flip { uint32_t crtc_id, fb_id, flags, reserved; uint64_t user_data; };
struct drm_atomic { uint32_t flags, count_objs; uint64_t a, b, c, d, e, f; };

#define CUR1 _IOWR('d', 0xA3, struct drm_cur)
#define FLIP _IOWR('d', 0xB0, struct drm_flip)
#define CUR2 _IOWR('d', 0xBB, struct drm_cur2)
#define ATOM _IOWR('d', 0xBC, struct drm_atomic)

static int mock_drm_fd(void)
{
	const char *s = getenv("MOCK_DRM_FD");
	return s ? atoi(s) : -1;
}

static void log_event(const char *fmt, ...)
{
	const char *lp = getenv("MOCK_DRM_LOG");
	if (!lp) return;
	FILE *f = fopen(lp, "a");
	if (!f) return;
	va_list ap;
	va_start(ap, fmt);
	vfprintf(f, fmt, ap);
	va_end(ap);
	fclose(f);
}

int fstat(int fd, struct stat *st)
{
	int (*real_fstat)(int, struct stat *) = dlsym(RTLD_NEXT, "fstat");
	if (fd >= 0 && fd == mock_drm_fd()) {
		st->st_mode = S_IFCHR | 0660;
		st->st_rdev = makedev(226, 0);
		return 0;
	}
	return real_fstat(fd, st);
}

int __fxstat(int ver, int fd, struct stat *st)
{
	int (*real_fx)(int, int, struct stat *) = dlsym(RTLD_NEXT, "__fxstat");
	if (fd >= 0 && fd == mock_drm_fd()) {
		st->st_mode = S_IFCHR | 0660;
		st->st_rdev = makedev(226, 0);
		return 0;
	}
	return real_fx ? real_fx(ver, fd, st) : -1;
}

int ioctl(int fd, unsigned long req, ...)
{
	va_list ap;
	va_start(ap, req);
	void *arg = va_arg(ap, void *);
	va_end(ap);
	if (req == CUR1 && arg) {
		struct drm_cur *c = (struct drm_cur *)arg;
		log_event("CUR1 fd=%d crtc=%u flags=%u handle=%u x=%d y=%d\n", fd, c->crtc_id, c->flags, c->handle, c->x, c->y);
		return 0;
	}
	if (req == CUR2 && arg) {
		struct drm_cur2 *c = (struct drm_cur2 *)arg;
		log_event("CUR2 fd=%d crtc=%u flags=%u handle=%u x=%d y=%d\n", fd, c->crtc_id, c->flags, c->handle, c->x, c->y);
		return 0;
	}
	if (req == FLIP) {
		log_event("FLIP fd=%d\n", fd);
		return 0;
	}
	if (req == ATOM) {
		log_event("ATOM fd=%d\n", fd);
		return 0;
	}
	int (*real_ioctl)(int, unsigned long, ...) = dlsym(RTLD_NEXT, "ioctl");
	return real_ioctl(fd, req, arg);
}

int close(int fd)
{
	if (fd >= 0 && fd == mock_drm_fd())
		log_event("CLOSE fd=%d\n", fd);
	int (*real_close)(int) = dlsym(RTLD_NEXT, "close");
	return real_close(fd);
}
"""

DRIVER_C = r"""
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/ioctl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

struct drm_cur { uint32_t flags, crtc_id; int32_t x, y; uint32_t w, h, handle; };
struct drm_flip { uint32_t crtc_id, fb_id, flags, reserved; uint64_t user_data; };
struct drm_atomic { uint32_t flags, count_objs; uint64_t a, b, c, d, e, f; };

#define CUR1 _IOWR('d', 0xA3, struct drm_cur)
#define FLIP _IOWR('d', 0xB0, struct drm_flip)
#define ATOM _IOWR('d', 0xBC, struct drm_atomic)

static void set_state(const char *path, const char *val)
{
	int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0600);
	assert(fd >= 0);
	assert(write(fd, val, 1) == 1);
	close(fd);
}

int main(int argc, char **argv)
{
	assert(argc == 3);
	const char *mode = argv[1];
	const char *state_path = argv[2];
	int drm_fd = atoi(getenv("MOCK_DRM_FD"));
	int other_fd = open("/dev/null", O_RDONLY);
	assert(other_fd >= 0);

	if (strcmp(mode, "gate") == 0) {
		struct drm_cur c = { .flags = 3, .crtc_id = 42, .x = 12, .y = 34, .w = 64, .h = 64, .handle = 99 };
		struct drm_flip fl = { .crtc_id = 42 };
		struct drm_atomic at = { .flags = 0 };

		/* Non-DRM fd ignored */
		errno = EADDRINUSE;
		assert(ioctl(other_fd, CUR1, &c) == 0);
		assert(errno == EADDRINUSE);

		/* State = '0': cursor hidden on initial BO+MOVE and errno preserved (no deadlock on state close). */
		set_state(state_path, "0");
		errno = EAGAIN;
		assert(ioctl(drm_fd, CUR1, &c) == 0);
		assert(errno == EAGAIN);

		/* State = '1': flip after poll interval shows saved cursor. */
		usleep(95000);
		set_state(state_path, "1");
		errno = EINTR;
		assert(ioctl(drm_fd, FLIP, &fl) == 0);
		assert(errno == EINTR);

		/* State = '0': atomic flip after poll interval hides cursor. */
		usleep(95000);
		set_state(state_path, "0");
		assert(ioctl(drm_fd, ATOM, &at) == 0);

		/* Show again then close(drm_fd): close hides cursor before closing; destructor must NOT touch fd again. */
		usleep(95000);
		set_state(state_path, "1");
		assert(ioctl(drm_fd, FLIP, &fl) == 0);
		errno = ECHILD;
		assert(close(drm_fd) == 0);
		assert(errno == ECHILD);
	} else if (strcmp(mode, "off") == 0) {
		struct drm_cur c = { .flags = 3, .crtc_id = 42, .x = 5, .y = 6, .w = 64, .h = 64, .handle = 77 };
		assert(ioctl(drm_fd, CUR1, &c) == 0);
		assert(close(drm_fd) == 0);
	}
	close(other_fd);
	return 0;
}
"""


class TestPortCursor(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.td = tempfile.TemporaryDirectory(prefix="pp-portcursor-test-")
        cls.gate_so = os.path.join(cls.td.name, "libpp-portcursor.so")
        cls.mock_so = os.path.join(cls.td.name, "libmock-drm.so")
        cls.driver = os.path.join(cls.td.name, "driver")
        mock_c = os.path.join(cls.td.name, "mock.c")
        drv_c = os.path.join(cls.td.name, "drv.c")
        with open(mock_c, "w", encoding="utf-8") as fh:
            fh.write(MOCK_DRM_C)
        with open(drv_c, "w", encoding="utf-8") as fh:
            fh.write(DRIVER_C)
        subprocess.run(
            ["gcc", "-std=gnu11", "-O2", "-fPIC", "-shared", "-Wall", "-Wextra", "-Werror",
             "-Wl,--as-needed", "-o", cls.gate_so, SRC, "-ldl", "-lpthread"],
            check=True,
        )
        subprocess.run(
            ["gcc", "-std=gnu11", "-O2", "-fPIC", "-shared", "-Wall", "-Wextra",
             "-o", cls.mock_so, mock_c, "-ldl"],
            check=True,
        )
        subprocess.run(["gcc", "-std=gnu11", "-O2", "-Wall", "-Wextra", "-o", cls.driver, drv_c], check=True)

    @classmethod
    def tearDownClass(cls):
        cls.td.cleanup()

    def run_driver(self, mode, enabled):
        log_path = os.path.join(self.td.name, f"{mode}.log")
        state_path = os.path.join(self.td.name, f"{mode}.state")
        if os.path.exists(log_path):
            os.unlink(log_path)
        p_drm = os.open("/dev/null", os.O_RDONLY)
        try:
            env = dict(os.environ)
            env["LD_PRELOAD"] = f"{self.gate_so}:{self.mock_so}"
            env["MOCK_DRM_FD"] = str(p_drm)
            env["MOCK_DRM_LOG"] = log_path
            env["SDL_KMSDRM_CURSOR_STATE_FILE"] = state_path
            if enabled:
                env["SDL_KMSDRM_CURSOR_ON_MOTION"] = "1"
            else:
                env.pop("SDL_KMSDRM_CURSOR_ON_MOTION", None)
            subprocess.run([self.driver, mode, state_path], env=env, pass_fds=(p_drm,), check=True, timeout=10)
        finally:
            os.close(p_drm)
        with open(log_path, encoding="utf-8") as fh:
            return fh.read().splitlines()

    def test_gate_lifecycle_no_deadlock_and_close_cleanup(self):
        lines = self.run_driver("gate", enabled=True)
        # Non-DRM fd passes through unchanged with handle=99.
        self.assertIn("handle=99", lines[0])
        self.assertNotIn("crtc=42 flags=1 handle=0", lines[0])
        # Initial DRM cursor call while state='0' hides cursor (handle=0).
        drm_events = [ln for ln in lines if ln.startswith(("CUR1", "CUR2", "FLIP", "ATOM", "CLOSE"))]
        self.assertTrue(any("flags=1 handle=0" in ln for ln in drm_events[:3]), drm_events)
        # Flip with state='1' restores saved handle=99 at saved pos (12, 34).
        flip_idx = next(i for i, ln in enumerate(drm_events) if ln.startswith("FLIP"))
        self.assertIn("handle=99 x=12 y=34", drm_events[flip_idx - 1])
        # Atomic flip with state='0' hides cursor again.
        atom_idx = next(i for i, ln in enumerate(drm_events) if ln.startswith("ATOM"))
        self.assertIn("flags=1 handle=0", drm_events[atom_idx - 1])
        # close(drm_fd) hides visible cursor before closing, and destructor emits nothing after CLOSE.
        close_idx = next(i for i, ln in enumerate(drm_events) if ln.startswith("CLOSE"))
        self.assertIn("flags=1 handle=0", drm_events[close_idx - 1])
        self.assertEqual(close_idx, len(drm_events) - 1, drm_events)

    def test_passthrough_when_disabled(self):
        lines = self.run_driver("off", enabled=False)
        self.assertEqual(len(lines), 2, lines)
        self.assertIn("handle=77", lines[0])
        self.assertTrue(lines[1].startswith("CLOSE "))


if __name__ == "__main__":
    unittest.main(verbosity=1)
