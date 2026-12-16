/*
 * ly-screensaver Wayland backend: fullscreen lock via
 * ext-session-lock-v1, software-rendered with the real console font
 * (same pixels as the X11 and TTY backends).
 *
 * SPDX-License-Identifier: GPL-2.0-only
 */

#define _GNU_SOURCE /* memfd_create */
#include "shared.h"

#include "ext-session-lock-v1-client-protocol.h"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#include <wayland-client.h>
#include <xkbcommon/xkbcommon.h>

#include <signal.h>

struct wl_output_state;

struct wl_app {
	struct wl_display *display;
	struct wl_registry *registry;
	struct wl_compositor *compositor;
	struct wl_shm *shm;
	struct wl_seat *seat;
	struct ext_session_lock_manager_v1 *lock_manager;
	struct ext_session_lock_v1 *lock;
	struct wl_keyboard *keyboard;
	struct wl_list outputs; /* struct wl_output_state::link */
	struct xkb_context *xkb_ctx;
	struct xkb_keymap *xkb_map;
	struct xkb_state *xkb_state;
	saver_state_t state;
	psf_t font;
	int sig_pipe[2];
	bool locked;     /* lock object is live */
	bool lock_active; /* compositor confirmed the session is locked */
	bool done;       /* main loop should exit */
	int exit_status; /* process exit code */
	bool unlocked;   /* auth succeeded, unlock requested */
};

struct wl_output_state {
	struct wl_list link;
	struct wl_app *app;
	struct wl_output *output;
	struct wl_surface *surface;
	struct ext_session_lock_surface_v1 *lock_surface;
	struct wl_buffer *buffer;
	void *data;
	size_t size;
	int fd;
	int width;       /* current shm buffer size */
	int height;
	int mode_width;  /* latest wl_output mode */
	int mode_height;
	bool has_mode;
	bool surface_made;
	bool configured; /* ack_configure sent for this surface */
};

static void fail_app(struct wl_app *app)
{
	if (!app->done) {
		app->exit_status = EXIT_FAILURE;
		app->done = true;
	}
}

/* --- rendering --- */

static void render_output(struct wl_app *app, struct wl_output_state *out)
{
	if (out->surface == NULL || out->buffer == NULL ||
	    out->data == NULL || !out->configured)
		return;
	sw_render(&app->state, &app->font, (uint32_t *)out->data, out->width,
		  out->height);
	wl_surface_attach(out->surface, out->buffer, 0, 0);
	wl_surface_damage(out->surface, 0, 0, out->width, out->height);
	wl_surface_commit(out->surface);
}

static void render_all(struct wl_app *app)
{
	struct wl_output_state *out;

	wl_list_for_each(out, &app->outputs, link) {
		if (out->surface != NULL)
			render_output(app, out);
	}
}

static int make_shm_buffer(struct wl_app *app, struct wl_output_state *out,
			   int width, int height)
{
	int stride = width * 4;
	size_t size = (size_t)stride * (size_t)height;
	struct wl_shm_pool *pool;
	int fd;
	void *data;
	char name[] = "/ly-screensaver-shm-XXXXXX";

	if (width <= 0 || height <= 0 || width > 7680 || height > 4320)
		return -1;
	fd = memfd_create("ly-screensaver", MFD_CLOEXEC | MFD_ALLOW_SEALING);
	if (fd < 0) {
		snprintf(name, sizeof(name), "/dev/shm/ly-screensaver-%d",
			 getpid());
		fd = open(name, O_RDWR | O_CREAT | O_EXCL | O_CLOEXEC,
			    (mode_t)0600);
		if (fd >= 0)
			unlink(name);
	}
	if (fd < 0)
		return -1;
	if (ftruncate(fd, (off_t)size) != 0) {
		close(fd);
		return -1;
	}
	data = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	if (data == MAP_FAILED) {
		close(fd);
		return -1;
	}
	pool = wl_shm_create_pool(app->shm, fd, (int32_t)size);
	if (pool == NULL) {
		munmap(data, size);
		close(fd);
		return -1;
	}
	out->buffer = wl_shm_pool_create_buffer(pool, 0, width, height,
						stride,
						WL_SHM_FORMAT_XRGB8888);
	wl_shm_pool_destroy(pool);
	if (out->buffer == NULL) {
		munmap(data, size);
		close(fd);
		return -1;
	}
	if (out->fd >= 0) {
		munmap(out->data, out->size);
		close(out->fd);
	}
	out->data = data;
	out->size = size;
	out->fd = fd;
	out->width = width;
	out->height = height;
	return 0;
}

static void destroy_shm_buffer(struct wl_output_state *out)
{
	if (out->buffer != NULL) {
		wl_buffer_destroy(out->buffer);
		out->buffer = NULL;
	}
	if (out->data != NULL) {
		munmap(out->data, out->size);
		out->data = NULL;
		out->size = 0;
	}
	if (out->fd >= 0) {
		close(out->fd);
		out->fd = -1;
	}
	out->width = 0;
	out->height = 0;
}

/* --- lock surfaces --- */

static void lock_surface_configure(void *data,
				   struct ext_session_lock_surface_v1 *surface,
				   uint32_t serial, uint32_t width,
				   uint32_t height)
{
	struct wl_output_state *out = (struct wl_output_state *)data;
	int w = (int)width, h = (int)height;

	(void)surface;
	if (w <= 0)
		w = out->mode_width;
	if (h <= 0)
		h = out->mode_height;
	if (w <= 0 || h <= 0) {
		fprintf(stderr, PROGRAM_NAME ": invalid lock surface "
			"configure size %dx%d\n", w, h);
		fail_app(out->app);
		return;
	}
	if (w != out->width || h != out->height || out->buffer == NULL) {
		destroy_shm_buffer(out);
		if (make_shm_buffer(out->app, out, w, h) != 0) {
			fprintf(stderr, PROGRAM_NAME ": cannot allocate "
				"frame buffer %dx%d\n", w, h);
			fail_app(out->app);
			return;
		}
	}
	ext_session_lock_surface_v1_ack_configure(out->lock_surface, serial);
	out->configured = true;
	render_output(out->app, out);
}

static const struct ext_session_lock_surface_v1_listener lock_surface_listener = {
	.configure = lock_surface_configure,
};

/* --- session lock --- */

static void make_surface_for_output(struct wl_app *app,
				    struct wl_output_state *out);

static void lock_locked(void *data, struct ext_session_lock_v1 *lock)
{
	struct wl_app *app = (struct wl_app *)data;
	struct wl_output_state *out;

	(void)lock;
	app->lock_active = true;
	wl_list_for_each(out, &app->outputs, link)
		make_surface_for_output(app, out);
}

static void lock_finished(void *data, struct ext_session_lock_v1 *lock)
{
	struct wl_app *app = (struct wl_app *)data;

	(void)lock;
	fprintf(stderr, PROGRAM_NAME ": another session lock took over, "
		"exiting\n");
	app->exit_status = EXIT_FAILURE;
	app->done = true;
}

static const struct ext_session_lock_v1_listener lock_listener = {
	.locked = lock_locked,
	.finished = lock_finished,
};

/* --- outputs --- */

static void output_geometry(void *data, struct wl_output *output, int32_t x,
			    int32_t y, int32_t physical_width,
			    int32_t physical_height, int32_t subpixel,
			    const char *make, const char *model,
			    int32_t transform)
{
	(void)data;
	(void)output;
	(void)x;
	(void)y;
	(void)physical_width;
	(void)physical_height;
	(void)subpixel;
	(void)make;
	(void)model;
	(void)transform;
}

/* Create the lock surface for an output with a known mode. The first
 * frame is drawn only after the compositor's initial configure + ack:
 * committing before the first ack is a protocol error. */
static void make_surface_for_output(struct wl_app *app,
				    struct wl_output_state *out)
{
	if (out->surface_made || app->lock == NULL || !out->has_mode)
		return;
	out->surface = wl_compositor_create_surface(app->compositor);
	if (out->surface == NULL) {
		fail_app(app);
		return;
	}
	out->lock_surface = ext_session_lock_v1_get_lock_surface(
		app->lock, out->surface, out->output);
	if (out->lock_surface == NULL) {
		wl_surface_destroy(out->surface);
		out->surface = NULL;
		fail_app(app);
		return;
	}
	ext_session_lock_surface_v1_add_listener(out->lock_surface,
						 &lock_surface_listener,
						 out);
	out->surface_made = true;
	/* No buffer/commit yet: the compositor's first configure drives
	 * buffer creation, ack and the initial frame (see
	 * lock_surface_configure). */
}

static void output_mode(void *data, struct wl_output *output, uint32_t flags,
			int32_t width, int32_t height, int32_t refresh)
{
	struct wl_output_state *out = (struct wl_output_state *)data;

	(void)output;
	(void)refresh;
	if (!(flags & WL_OUTPUT_MODE_CURRENT))
		return;
	out->mode_width = width;
	out->mode_height = height;
	out->has_mode = width > 0 && height > 0;
	/* Do not render/commit here: the lock surface configure event owns
	 * buffer sizing, ack_configure and rendering. Committing before the
	 * first ack is a protocol error. */
}

static void output_done(void *data, struct wl_output *output)
{
	struct wl_output_state *out = (struct wl_output_state *)data;

	(void)output;
	if (out->app->locked)
		make_surface_for_output(out->app, out);
}

static void output_scale(void *data, struct wl_output *output, int32_t factor)
{
	(void)data;
	(void)output;
	(void)factor;
	/* Single-scale 8x16 cells; HiDPI renders small but crisp. */
}

static void output_name(void *data, struct wl_output *output, const char *name)
{
	(void)data;
	(void)output;
	(void)name;
}

static void output_description(void *data, struct wl_output *output,
			       const char *description)
{
	(void)data;
	(void)output;
	(void)description;
}

static const struct wl_output_listener output_listener = {
	.geometry = output_geometry,
	.mode = output_mode,
	.done = output_done,
	.scale = output_scale,
	.name = output_name,
	.description = output_description,
};

/* --- keyboard --- */

static void keyboard_keymap(void *data, struct wl_keyboard *keyboard,
			    uint32_t format, int32_t fd, uint32_t size)
{
	struct wl_app *app = (struct wl_app *)data;
	char *map;

	(void)keyboard;
	if (format != WL_KEYBOARD_KEYMAP_FORMAT_XKB_V1) {
		close(fd);
		return;
	}
	map = mmap(NULL, size, PROT_READ, MAP_PRIVATE, fd, 0);
	if (map == MAP_FAILED) {
		close(fd);
		return;
	}
	if (app->xkb_map != NULL) {
		xkb_state_unref(app->xkb_state);
		xkb_keymap_unref(app->xkb_map);
		app->xkb_state = NULL;
		app->xkb_map = NULL;
	}
	app->xkb_map = xkb_keymap_new_from_string(app->xkb_ctx, map,
						 XKB_KEYMAP_FORMAT_TEXT_V1,
						 XKB_KEYMAP_COMPILE_NO_FLAGS);
	munmap(map, size);
	close(fd);
	if (app->xkb_map == NULL) {
		fprintf(stderr, PROGRAM_NAME ": cannot compile xkb keymap\n");
		return;
	}
	app->xkb_state = xkb_state_new(app->xkb_map);
	if (app->xkb_state == NULL)
		fprintf(stderr, PROGRAM_NAME ": cannot create xkb state\n");
}

static void keyboard_enter(void *data, struct wl_keyboard *keyboard,
			   uint32_t serial, struct wl_surface *surface,
			   struct wl_array *keys)
{
	(void)data;
	(void)keyboard;
	(void)serial;
	(void)surface;
	(void)keys;
}

static void keyboard_leave(void *data, struct wl_keyboard *keyboard,
			   uint32_t serial, struct wl_surface *surface)
{
	(void)data;
	(void)keyboard;
	(void)serial;
	(void)surface;
}

static void keyboard_key(void *data, struct wl_keyboard *keyboard,
			 uint32_t serial, uint32_t time, uint32_t key,
			 uint32_t key_state)
{
	struct wl_app *app = (struct wl_app *)data;
	xkb_keysym_t sym;
	char utf8[16];
	int n;

	(void)keyboard;
	(void)serial;
	(void)time;
	if (key_state != WL_KEYBOARD_KEY_STATE_PRESSED)
		return;
	if (app->xkb_state == NULL)
		return;
	sym = xkb_state_key_get_one_sym(app->xkb_state, key + 8);
	n = xkb_state_key_get_utf8(app->xkb_state, key + 8, utf8,
				    sizeof(utf8));
	uint32_t ch = 0;

	if (n == 1 && utf8[0] >= 32 && utf8[0] < 127)
		ch = (uint32_t)utf8[0];
	/* xkb keysyms share numbering with LK_* values. */
	locker_keypress(&app->state, (uint32_t)sym, ch);
	render_all(app);
}

static void keyboard_modifiers(void *data, struct wl_keyboard *keyboard,
			       uint32_t serial, uint32_t mods_depressed,
			       uint32_t mods_latched, uint32_t mods_locked,
			       uint32_t group)
{
	struct wl_app *app = (struct wl_app *)data;

	(void)keyboard;
	(void)serial;
	if (app->xkb_state == NULL)
		return;
	xkb_state_update_mask(app->xkb_state, mods_depressed, mods_latched,
			      mods_locked, 0, 0, group);
}

static void keyboard_repeat_info(void *data, struct wl_keyboard *keyboard,
				 int32_t rate, int32_t delay)
{
	(void)data;
	(void)keyboard;
	(void)rate;
	(void)delay;
	/* No key repeat: each physical press is one event. */
}

static const struct wl_keyboard_listener keyboard_listener = {
	.keymap = keyboard_keymap,
	.enter = keyboard_enter,
	.leave = keyboard_leave,
	.key = keyboard_key,
	.modifiers = keyboard_modifiers,
	.repeat_info = keyboard_repeat_info,
};

/* --- seat --- */

static void seat_capabilities(void *data, struct wl_seat *seat, uint32_t caps)
{
	struct wl_app *app = (struct wl_app *)data;

	if ((caps & WL_SEAT_CAPABILITY_KEYBOARD) != 0 &&
	    app->keyboard == NULL) {
		app->keyboard = wl_seat_get_keyboard(seat);
		wl_keyboard_add_listener(app->keyboard, &keyboard_listener,
					 app);
	} else if ((caps & WL_SEAT_CAPABILITY_KEYBOARD) == 0 &&
		   app->keyboard != NULL) {
		wl_keyboard_destroy(app->keyboard);
		app->keyboard = NULL;
	}
}

static void seat_name(void *data, struct wl_seat *seat, const char *name)
{
	(void)data;
	(void)seat;
	(void)name;
}

static const struct wl_seat_listener seat_listener = {
	.capabilities = seat_capabilities,
	.name = seat_name,
};

/* --- registry --- */

static void registry_global(void *data, struct wl_registry *registry,
			    uint32_t name, const char *interface,
			    uint32_t version)
{
	struct wl_app *app = (struct wl_app *)data;

	if (strcmp(interface, wl_compositor_interface.name) == 0) {
		uint32_t v = version < 4 ? version : 4;

		app->compositor = wl_registry_bind(registry, name,
						   &wl_compositor_interface,
						   v);
	} else if (strcmp(interface, wl_shm_interface.name) == 0) {
		app->shm = wl_registry_bind(registry, name,
					    &wl_shm_interface, 1);
	} else if (strcmp(interface, wl_seat_interface.name) == 0) {
		uint32_t v = version < 5 ? version : 5;

		app->seat = wl_registry_bind(registry, name,
					     &wl_seat_interface, v);
		wl_seat_add_listener(app->seat, &seat_listener, app);
	} else if (strcmp(interface,
			   ext_session_lock_manager_v1_interface.name) == 0) {
		app->lock_manager = wl_registry_bind(
			registry, name,
			&ext_session_lock_manager_v1_interface, 1);
	} else if (strcmp(interface, wl_output_interface.name) == 0) {
		uint32_t v = version < 3 ? version : 3;
		struct wl_output_state *out = calloc(1, sizeof(*out));

		if (out == NULL)
			return;
		out->app = app;
		out->fd = -1;
		out->output = wl_registry_bind(registry, name,
					       &wl_output_interface, v);
		wl_output_add_listener(out->output, &output_listener, out);
		wl_list_insert(&app->outputs, &out->link);
	}
}

static void registry_global_remove(void *data, struct wl_registry *registry,
				   uint32_t name)
{
	(void)data;
	(void)registry;
	(void)name;
	/* Outputs vanishing mid-lock are left alone; the compositor
	 * tears down their surfaces when unlocking. */
}

static const struct wl_registry_listener registry_listener = {
	.global = registry_global,
	.global_remove = registry_global_remove,
};

/* --- signals via non-blocking self-pipe (async-signal-safe) --- */

static int wl_sig_write = -1;

static void on_wl_signal(int sig)
{
	char c = (char)sig;

	if (wl_sig_write >= 0) {
		ssize_t n = write(wl_sig_write, &c, 1);

		(void)n;
	}
}

static bool wl_set_nonblock(int fd)
{
	int flags = fcntl(fd, F_GETFL);

	if (flags < 0)
		return false;
	return fcntl(fd, F_SETFL, flags | O_NONBLOCK) == 0;
}

static void drain_sig_pipe(int fd)
{
	char buf[32];

	for (;;) {
		ssize_t n = read(fd, buf, sizeof(buf));

		if (n > 0)
			continue;
		if (n < 0 && errno == EINTR)
			continue;
		break;
	}
}

static void destroy_output_surfaces(struct wl_app *app)
{
	struct wl_output_state *out;

	wl_list_for_each(out, &app->outputs, link) {
		if (out->lock_surface != NULL) {
			ext_session_lock_surface_v1_destroy(out->lock_surface);
			out->lock_surface = NULL;
		}
		if (out->surface != NULL) {
			wl_surface_destroy(out->surface);
			out->surface = NULL;
		}
		out->surface_made = false;
		out->configured = false;
	}
}

/* --- main Wayland entry point --- */

int run_wayland(void)
{
	struct wl_app app;
	struct sigaction sa;
	struct pollfd pfds[3];
	char font_path[512];

	memset(&app, 0, sizeof(app));
	wl_list_init(&app.outputs);
	app.exit_status = EXIT_FAILURE;
	app.sig_pipe[0] = -1;
	app.sig_pipe[1] = -1;

	if (getenv("WAYLAND_DISPLAY") == NULL && getenv("WAYLAND_SOCKET") == NULL) {
		fprintf(stderr, PROGRAM_NAME ": no Wayland display found "
			"(WAYLAND_DISPLAY is unset)\n");
		return EXIT_FAILURE;
	}
	app.display = wl_display_connect(NULL);
	if (app.display == NULL) {
		fprintf(stderr, PROGRAM_NAME ": cannot connect to Wayland "
			"display\n");
		return EXIT_FAILURE;
	}

	if (g_consolefont != NULL) {
		if (psf_load(&app.font, g_consolefont) != 0) {
			fprintf(stderr, PROGRAM_NAME ": cannot load '%s'\n",
				g_consolefont);
			wl_display_disconnect(app.display);
			return EXIT_FAILURE;
		}
	} else if (console_font_path(font_path, sizeof(font_path)) == 0 &&
		   psf_load(&app.font, font_path) == 0) {
		/* exact console font ly uses */
	} else if (psf_load(&app.font,
			    "/usr/share/kbd/consolefonts/default8x16.psfu.gz") == 0) {
		/* last resort */
	} else {
		fprintf(stderr, PROGRAM_NAME ": no console font found "
			"(see --consolefont)\n");
		wl_display_disconnect(app.display);
		return EXIT_FAILURE;
	}

	state_init(&app.state);

	app.xkb_ctx = xkb_context_new(XKB_CONTEXT_NO_FLAGS);
	if (app.xkb_ctx == NULL) {
		fprintf(stderr, PROGRAM_NAME ": cannot create xkb context\n");
		state_release(&app.state);
		psf_free(&app.font);
		wl_display_disconnect(app.display);
		return EXIT_FAILURE;
	}

	app.registry = wl_display_get_registry(app.display);
	wl_registry_add_listener(app.registry, &registry_listener, &app);
	if (wl_display_roundtrip(app.display) < 0) {
		fprintf(stderr, PROGRAM_NAME ": Wayland roundtrip failed\n");
		goto fail;
	}
	if (app.compositor == NULL || app.shm == NULL || app.seat == NULL) {
		fprintf(stderr, PROGRAM_NAME ": compositor lacks "
			"wl_compositor/wl_shm/wl_seat\n");
		goto fail;
	}
	if (app.lock_manager == NULL) {
		fprintf(stderr, PROGRAM_NAME ": compositor does not support "
			"ext-session-lock-v1; cannot lock securely\n");
		goto fail;
	}

	if (pipe(app.sig_pipe) != 0) {
		fprintf(stderr, PROGRAM_NAME ": cannot create signal pipe: %s\n",
			strerror(errno));
		goto fail;
	}
	if (!wl_set_nonblock(app.sig_pipe[0]) ||
	    !wl_set_nonblock(app.sig_pipe[1])) {
		fprintf(stderr, PROGRAM_NAME ": cannot configure signal pipe: %s\n",
			strerror(errno));
		close(app.sig_pipe[0]);
		close(app.sig_pipe[1]);
		app.sig_pipe[0] = -1;
		app.sig_pipe[1] = -1;
		goto fail;
	}
	wl_sig_write = app.sig_pipe[1];
	memset(&sa, 0, sizeof(sa));
	sa.sa_handler = on_wl_signal;
	sigemptyset(&sa.sa_mask);
	sa.sa_flags = 0;
	if (sigaction(SIGTERM, &sa, NULL) != 0 ||
	    sigaction(SIGINT, &sa, NULL) != 0) {
		fprintf(stderr, PROGRAM_NAME ": cannot install signal handlers: %s\n",
			strerror(errno));
		wl_sig_write = -1;
		close(app.sig_pipe[0]);
		close(app.sig_pipe[1]);
		app.sig_pipe[0] = -1;
		app.sig_pipe[1] = -1;
		goto fail;
	}

	app.lock = ext_session_lock_manager_v1_lock(app.lock_manager);
	if (app.lock == NULL) {
		fprintf(stderr, PROGRAM_NAME ": cannot create session lock\n");
		goto fail_loop;
	}
	ext_session_lock_v1_add_listener(app.lock, &lock_listener, &app);
	app.locked = true;
	/* Second roundtrip: outputs report modes, lock object binds. */
	if (wl_display_roundtrip(app.display) < 0)
		goto fail_loop;

	pfds[0].fd = wl_display_get_fd(app.display);
	pfds[0].events = POLLIN;
	pfds[1].fd = app.sig_pipe[0];
	pfds[1].events = POLLIN;

	while (!app.done) {
		int afd = locker_auth_fd(&app.state);
		nfds_t nfds = 2;
		int pr;

		while (wl_display_prepare_read(app.display) != 0) {
			if (wl_display_dispatch_pending(app.display) < 0) {
				app.done = true;
				break;
			}
		}
		if (app.done)
			break;
		if (wl_display_flush(app.display) < 0) {
			if (errno == EINTR) {
				wl_display_cancel_read(app.display);
				continue;
			}
			if (errno != EAGAIN) {
				fprintf(stderr, PROGRAM_NAME ": Wayland flush failed: %s\n",
					strerror(errno));
				app.done = true;
				wl_display_cancel_read(app.display);
				break;
			}
		}
		pfds[0].revents = 0;
		pfds[1].revents = 0;
		if (afd >= 0) {
			pfds[2].fd = afd;
			pfds[2].events = POLLIN;
			pfds[2].revents = 0;
			nfds = 3;
		}
		pr = poll(pfds, nfds, -1);
		if (pr < 0) {
			wl_display_cancel_read(app.display);
			if (errno == EINTR)
				continue;
			fprintf(stderr, PROGRAM_NAME ": Wayland poll failed: %s\n",
				strerror(errno));
			app.done = true;
			break;
		}
		if (pfds[1].revents & (POLLERR | POLLNVAL)) {
			wl_display_cancel_read(app.display);
			app.done = true;
			break;
		}
		if (pfds[1].revents & (POLLIN | POLLHUP)) {
			drain_sig_pipe(app.sig_pipe[0]);
			wl_display_cancel_read(app.display);
			app.exit_status = EXIT_FAILURE;
			app.done = true;
			break;
		}
		if (afd >= 0 &&
		    (pfds[2].revents & (POLLIN | POLLHUP | POLLERR | POLLNVAL))) {
			if (locker_auth_poll(&app.state)) {
				wl_display_cancel_read(app.display);
				app.unlocked = true;
				app.exit_status = EXIT_SUCCESS;
				app.done = true;
				break;
			}
			render_all(&app);
		}
		bool display_ready = (pfds[0].revents & POLLIN) != 0;
		bool display_error = (pfds[0].revents &
				      (POLLERR | POLLHUP | POLLNVAL)) != 0;

		if (display_ready) {
			if (wl_display_read_events(app.display) < 0) {
				app.done = true;
				break;
			}
		} else {
			wl_display_cancel_read(app.display);
		}
		if (display_error) {
			app.done = true;
			break;
		}
		if (wl_display_dispatch_pending(app.display) < 0) {
			app.done = true;
			break;
		}
	}

fail_loop:
	wl_sig_write = -1;
	if (app.sig_pipe[0] >= 0)
		close(app.sig_pipe[0]);
	if (app.sig_pipe[1] >= 0)
		close(app.sig_pipe[1]);
	if (app.lock != NULL) {
		if (app.lock_active)
			ext_session_lock_v1_unlock_and_destroy(app.lock);
		else
			ext_session_lock_v1_destroy(app.lock);
		app.lock = NULL;
	}
	destroy_output_surfaces(&app);
	if (app.lock_active)
		(void)wl_display_roundtrip(app.display);
	{
		struct wl_output_state *out, *tmp;

		wl_list_for_each_safe(out, tmp, &app.outputs, link) {
			if (out->buffer != NULL)
				wl_buffer_destroy(out->buffer);
			if (out->data != NULL)
				munmap(out->data, out->size);
			if (out->fd >= 0)
				close(out->fd);
			if (out->output != NULL)
				wl_output_destroy(out->output);
			wl_list_remove(&out->link);
			free(out);
		}
	}
	if (app.keyboard != NULL)
		wl_keyboard_destroy(app.keyboard);
	if (app.xkb_state != NULL)
		xkb_state_unref(app.xkb_state);
	if (app.xkb_map != NULL)
		xkb_keymap_unref(app.xkb_map);
	if (app.xkb_ctx != NULL)
		xkb_context_unref(app.xkb_ctx);
	if (app.lock_manager != NULL)
		ext_session_lock_manager_v1_destroy(app.lock_manager);
	if (app.seat != NULL)
		wl_seat_destroy(app.seat);
	if (app.shm != NULL)
		wl_shm_destroy(app.shm);
	if (app.compositor != NULL)
		wl_compositor_destroy(app.compositor);
	if (app.registry != NULL)
		wl_registry_destroy(app.registry);
	state_release(&app.state);
	psf_free(&app.font);
	wl_display_disconnect(app.display);
	return app.exit_status;

fail:
	state_release(&app.state);
	psf_free(&app.font);
	if (app.xkb_ctx != NULL)
		xkb_context_unref(app.xkb_ctx);
	wl_display_disconnect(app.display);
	return EXIT_FAILURE;
}
