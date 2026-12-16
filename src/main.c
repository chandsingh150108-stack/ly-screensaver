/*
 * ly-screensaver - a minimal ly-inspired TUI screen locker/saver.
 *
 * Inspired by ly (https://github.com/fairyglade/ly), a TUI display
 * manager. This project is not affiliated with ly; it only borrows
 * the stark centered-box look. Many thanks to the ly authors.
 *
 * SPDX-License-Identifier: GPL-2.0-only
 *
 * Copyright (C) 2026 Chand
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program; if not, see <https://www.gnu.org/licenses/>.
 *
 * Backend notes:
 *   --tty         termbox2 fullscreen window (development / TTY testing)
 *   -root         X11 fullscreen override-redirect window (standalone lock)
 *   -window-id W  draw into an existing X window W (preview / testing)
 *   --wayland     Wayland fullscreen lock via ext-session-lock-v1
 *
 * Authentication is done via PAM (service "ly-screensaver", installed
 * as /etc/pam.d/ly-screensaver, falling back to "login").
 * On success the program exits 0. No other key exits the locker;
 * --tty additionally honors Ctrl-C for testing convenience.
 */

#define TB_IMPL
#include "../vendor/termbox2.h"

#include "shared.h"

#include <X11/Xlib.h>
#include <X11/Xutil.h>
#include <X11/keysym.h>

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

volatile sig_atomic_t g_terminate = 0;
static int g_sig_pipe[2] = { -1, -1 };
const char *g_consolefont = NULL;
const char *g_session = "xfce";

static void on_signal(int sig)
{
	char c = (char)sig;

	g_terminate = 1;
	if (g_sig_pipe[1] >= 0) {
		ssize_t n = write(g_sig_pipe[1], &c, 1);

		(void)n;
	}
}

static bool set_cloexec(int fd)
{
	int flags = fcntl(fd, F_GETFD);

	if (flags < 0)
		return false;
	return fcntl(fd, F_SETFD, flags | FD_CLOEXEC) == 0;
}

static bool set_nonblock(int fd)
{
	int flags = fcntl(fd, F_GETFL);

	if (flags < 0)
		return false;
	return fcntl(fd, F_SETFL, flags | O_NONBLOCK) == 0;
}

static int install_signal_actions(void)
{
	struct sigaction sa;

	memset(&sa, 0, sizeof(sa));
	sa.sa_handler = on_signal;
	sigemptyset(&sa.sa_mask);
	sa.sa_flags = 0;
	if (sigaction(SIGTERM, &sa, NULL) != 0 ||
	    sigaction(SIGINT, &sa, NULL) != 0)
		return -1;
	return 0;
}

static int setup_signals(void)
{
	if (pipe(g_sig_pipe) != 0)
		return -1;
	if (!set_cloexec(g_sig_pipe[0]) || !set_cloexec(g_sig_pipe[1]) ||
	    !set_nonblock(g_sig_pipe[0]) || !set_nonblock(g_sig_pipe[1]) ||
	    install_signal_actions() != 0) {
		close(g_sig_pipe[0]);
		close(g_sig_pipe[1]);
		g_sig_pipe[0] = -1;
		g_sig_pipe[1] = -1;
		return -1;
	}
	return 0;
}

static void drain_signals(void)
{
	char buf[32];

	if (g_sig_pipe[0] < 0)
		return;
	for (;;) {
		ssize_t n = read(g_sig_pipe[0], buf, sizeof(buf));

		if (n > 0)
			continue;
		if (n < 0 && errno == EINTR)
			continue;
		break;
	}
}

static void teardown_signals(void)
{
	if (g_sig_pipe[0] >= 0)
		close(g_sig_pipe[0]);
	if (g_sig_pipe[1] >= 0)
		close(g_sig_pipe[1]);
	g_sig_pipe[0] = -1;
	g_sig_pipe[1] = -1;
}

/* --- termbox2 (TTY) backend --- */

static void tty_draw_text(int x, int y, const char *text, size_t len,
			  uint32_t fg, uint32_t bg)
{
	for (size_t i = 0; i < len; i++)
		tb_set_cell(x + (int)i, y, (uint32_t)text[i], fg, bg);
}

/* Exact ly layout: corner hints, centered inner 47x9 box with outer
 * borders (49x11 span), version line bottom-left. */
static void tty_draw_box(const saver_state_t *st, int width, int height)
{
	char line[CONTENT_W + 1];
	char masked[MAX_PASSWORD + 1];
	const uint32_t fg = TB_WHITE;
	const uint32_t bg = TB_BLACK;
	const uint32_t err_fg = (uint32_t)(TB_RED | TB_BOLD);
	/* ly centers the inner box; borders extend one cell beyond it. */
	int bx = (width - INNER_W) / 2;
	int by = (height - INNER_H) / 2;
	int row;
	int col;

	tb_clear();
	if (bx < 1)
		bx = 1;
	if (by < 1)
		by = 1;

	for (int x = 0; x < INNER_W; x++) {
		tb_set_cell(bx + x, by - 1, 0x2500, fg, bg);
		tb_set_cell(bx + x, by + INNER_H, 0x2500, fg, bg);
	}
	for (int y = 0; y < INNER_H; y++) {
		tb_set_cell(bx - 1, by + y, 0x2502, fg, bg);
		tb_set_cell(bx + INNER_W, by + y, 0x2502, fg, bg);
	}
	tb_set_cell(bx - 1, by - 1, 0x250C, fg, bg);
	tb_set_cell(bx + INNER_W, by - 1, 0x2510, fg, bg);
	tb_set_cell(bx - 1, by + INNER_H, 0x2514, fg, bg);
	tb_set_cell(bx + INNER_W, by + INNER_H, 0x2518, fg, bg);

	row = by + MARGIN_V;
	col = bx + MARGIN_H;

	/* Row 0: info line (hostname). ly shows the error here in red. */
	if (st->error != NULL) {
		pad_copy(line, CONTENT_W, st->error);
		tty_draw_text(col, row, line, CONTENT_W, err_fg, bg);
	} else {
		pad_copy(line, CONTENT_W, st->hostname);
		tty_draw_text(col, row, line, CONTENT_W, fg, bg);
	}
	row++;

	/* Row 1: session specifier + value ("x11      <session>"). */
	format_row(line, "x11", st->session);
	tty_draw_text(col, row, line, CONTENT_W, fg, bg);
	row++;

	/* Row 2: login ("login    <user>"). */
	format_row(line, "login", st->login);
	tty_draw_text(col, row, line, CONTENT_W, fg, bg);
	row++;

	/* Row 3: password with asterisk mask + hardware cursor. */
	if (st->show_password) {
		format_row(line, "password", st->password);
		tty_draw_text(col, row, line, CONTENT_W, fg, bg);
	} else {
		for (size_t i = 0; i < st->password_len; i++)
			masked[i] = '*';
		masked[st->password_len] = '\0';
		format_row(line, "password", masked);
		tty_draw_text(col, row, line, CONTENT_W, fg, bg);
	}
	{
		int cx = col + LABELS_MAX + 1 + (int)st->password_len;

		if (cx < col + CONTENT_W)
			tb_set_cursor(cx, row);
	}
	/* Rows 4-6 stay blank, exactly like ly. */

	/* Corners: top-left key hints, bottom-left version. */
	tty_draw_text(0, 0,
		      "F1 shutdown F2 reboot F6 increase brightness "
		      "F5 decrease brightness F7 toggle password",
		      strlen("F1 shutdown F2 reboot F6 increase brightness "
			     "F5 decrease brightness F7 toggle password"),
		      fg, bg);
	{
		char ver[64];

		snprintf(ver, sizeof(ver), "%s %s", PROGRAM_NAME,
			 PROGRAM_VERSION);
		tty_draw_text(0, height - 1, ver, strlen(ver), fg, bg);
	}

	tb_present();
}

static int run_tty(void)
{
	saver_state_t st;
	struct tb_event ev;
	bool unlocked = false;

	state_init(&st);
	if (tb_init() != 0) {
		fprintf(stderr, PROGRAM_NAME ": cannot initialize terminal\n");
		state_release(&st);
		return EXIT_FAILURE;
	}
	if (install_signal_actions() != 0) {
		fprintf(stderr, PROGRAM_NAME ": cannot install signal handlers\n");
		state_release(&st);
		tb_shutdown();
		return EXIT_FAILURE;
	}

	while (!g_terminate) {
		int timeout = locker_auth_fd(&st) >= 0 ? 50 : 100;
		int rv;

		tty_draw_box(&st, tb_width(), tb_height());
		rv = tb_peek_event(&ev, timeout);
		if (locker_auth_fd(&st) >= 0 &&
		    locker_auth_poll(&st)) {
			unlocked = true;
			break;
		}
		if (rv != TB_OK)
			continue;
		if (ev.type == TB_EVENT_RESIZE)
			continue;
		if (ev.type != TB_EVENT_KEY)
			continue;
		if (ev.key == TB_KEY_CTRL_C) {
			break; /* testing escape hatch; GUI modes have none */
		} else if (ev.key == TB_KEY_ENTER) {
			locker_keypress(&st, LK_RETURN, 0);
		} else if (ev.key == TB_KEY_BACKSPACE || ev.key == TB_KEY_BACKSPACE2) {
			locker_keypress(&st, LK_BACKSPACE, 0);
		} else if (ev.key == TB_KEY_ESC) {
			locker_keypress(&st, LK_ESCAPE, 0);
		} else if (ev.key == TB_KEY_F7) {
			locker_keypress(&st, LK_F7, 0);
		} else if (ev.key == TB_KEY_F1 || ev.key == TB_KEY_F2 ||
			   ev.key == TB_KEY_F5 || ev.key == TB_KEY_F6) {
			uint32_t ks = ev.key == TB_KEY_F1 ? LK_F1 :
				      ev.key == TB_KEY_F2 ? LK_F2 :
				      ev.key == TB_KEY_F5 ? LK_F5 : LK_F6;

			locker_keypress(&st, ks, 0);
		} else if (ev.ch >= 32 && ev.ch < 127) {
			locker_keypress(&st, 0, (uint32_t)ev.ch);
		}
	}

	state_release(&st);
	tb_shutdown();
	if (unlocked)
		return EXIT_SUCCESS;
	return g_terminate ? EXIT_FAILURE : EXIT_SUCCESS;
}

/* --- X11 backend (-root / -window-id) --- */

typedef struct {
	Display *dpy;
	int screen;
	Window win;
	GC gc;
	psf_t font;
	Pixmap cache[512][2];
	bool have_cache[512][2];
	unsigned long white;
	unsigned long red;
	int depth;
} x11_ctx_t;

/* Blit one glyph (8x16) at pixel position (x, y). color: 0 white, 1 red. */
static void x11_blit(x11_ctx_t *ctx, uint32_t glyph, int x, int y, int color)
{
	if (ctx->font.glyphs == NULL || ctx->font.nglyphs == 0)
		return;
	if (glyph >= ctx->font.nglyphs || glyph >= 512) {
		glyph = (uint32_t)'?';
		if (glyph >= ctx->font.nglyphs)
			glyph = 0;
	}

	if (!ctx->have_cache[glyph][color]) {
		Pixmap px = XCreatePixmap(ctx->dpy, ctx->win, 8, 16,
					  (unsigned int)ctx->depth);
		const uint8_t *g = ctx->font.glyphs +
				   (size_t)glyph * ctx->font.charsize;

		XSetForeground(ctx->dpy, ctx->gc,
			       BlackPixel(ctx->dpy, ctx->screen));
		XFillRectangle(ctx->dpy, px, ctx->gc, 0, 0, 8, 16);
		XSetForeground(ctx->dpy, ctx->gc,
			       color != 0 ? ctx->red : ctx->white);
		for (uint32_t row = 0; row < 16; row++) {
			uint8_t bits = g[row];

			for (uint32_t col = 0; col < 8; col++) {
				if ((bits & (uint8_t)(0x80 >> col)) != 0)
					XDrawPoint(ctx->dpy, px, ctx->gc,
						   (int)col, (int)row);
			}
		}
		ctx->cache[glyph][color] = px;
		ctx->have_cache[glyph][color] = true;
	}
	XCopyArea(ctx->dpy, ctx->cache[glyph][color], ctx->win, ctx->gc,
		  0, 0, 8, 16, x, y);
}

static void x11_text(x11_ctx_t *ctx, const char *text, size_t len, int x,
		     int y, int color)
{
	for (size_t i = 0; i < len; i++) {
		uint8_t c = (uint8_t)text[i];
		uint32_t glyph = c < 32 || c > 126 ? (uint32_t)'?' : c;

		x11_blit(ctx, glyph, x + (int)i * 8, y, color);
	}
}

static void x11_box_cell(x11_ctx_t *ctx, int kind, int x, int y)
{
	/* kind: 0 H, 1 V, 2 UL, 3 UR, 4 LL, 5 LR */
	static const char ascii[6] = { '-', '|', '+', '+', '+', '+' };

	if (ctx->font.ascii_box)
		x11_text(ctx, &ascii[kind], 1, x, y, 0);
	else
		x11_blit(ctx, (uint32_t)ctx->font.box[kind], x, y, 0);
}

static void x11_draw_row(x11_ctx_t *ctx, int bx, int by, int index,
			 const char *text, bool is_error)
{
	int y = by + index * 16;
	int color = is_error ? 1 : 0;

	for (size_t i = 0; i < CONTENT_W; i++) {
		uint8_t c = (uint8_t)text[i];
		uint32_t glyph = c < 32 || c > 126 ? (uint32_t)'?' : c;

		x11_blit(ctx, glyph, bx + (int)i * 8, y, color);
	}
}

static void x11_draw(x11_ctx_t *ctx, int width, int height,
		     const saver_state_t *st)
{
	char line[CONTENT_W + 1];
	char masked[MAX_PASSWORD + 1];
	char ver[64];
	int cols = width / 8;
	int rows = height / 16;
	/* ly centers the inner box; borders extend one cell beyond it. */
	int bx = (width - INNER_W * 8) / 2;
	int by = (height - INNER_H * 16) / 2;
	int r;
	static const char hints[] =
		"F1 shutdown F2 reboot F6 increase brightness "
		"F5 decrease brightness F7 toggle password";

	XSetForeground(ctx->dpy, ctx->gc,
		       BlackPixel(ctx->dpy, ctx->screen));
	XFillRectangle(ctx->dpy, ctx->win, ctx->gc, 0, 0,
		       (unsigned int)width, (unsigned int)height);

	if (bx < 8)
		bx = 8;
	if (by < 16)
		by = 16;

	/* Top/bottom edges with corners. */
	x11_box_cell(ctx, 2, bx - 8, by - 16);
	for (int x = 0; x < INNER_W; x++)
		x11_box_cell(ctx, 0, bx + x * 8, by - 16);
	x11_box_cell(ctx, 3, bx + INNER_W * 8, by - 16);
	for (int y = 0; y < INNER_H; y++) {
		x11_box_cell(ctx, 1, bx - 8, by + y * 16);
		x11_box_cell(ctx, 1, bx + INNER_W * 8, by + y * 16);
	}
	x11_box_cell(ctx, 4, bx - 8, by + INNER_H * 16);
	for (int x = 0; x < INNER_W; x++)
		x11_box_cell(ctx, 0, bx + x * 8, by + INNER_H * 16);
	x11_box_cell(ctx, 5, bx + INNER_W * 8, by + INNER_H * 16);

	/* Interior is already black; blank_box fill is a no-op. */
	r = MARGIN_V;

	/* Row 0: hostname, replaced by the red error on failure. */
	if (st->error != NULL) {
		pad_copy(line, CONTENT_W, st->error);
		x11_draw_row(ctx, bx + MARGIN_H * 8, by, r++, line, true);
	} else {
		pad_copy(line, CONTENT_W, st->hostname);
		x11_draw_row(ctx, bx + MARGIN_H * 8, by, r++, line, false);
	}

	/* Row 1: session ("x11      <session>"). */
	format_row(line, "x11", st->session);
	x11_draw_row(ctx, bx + MARGIN_H * 8, by, r++, line, false);

	/* Row 2: login ("login    <user>"). */
	format_row(line, "login", st->login);
	x11_draw_row(ctx, bx + MARGIN_H * 8, by, r++, line, false);

	/* Row 3: password with asterisk mask. Rows 4-6 stay blank. */
	if (st->show_password) {
		format_row(line, "password", st->password);
	} else {
		for (size_t i = 0; i < st->password_len; i++)
			masked[i] = '*';
		masked[st->password_len] = '\0';
		format_row(line, "password", masked);
	}
	x11_draw_row(ctx, bx + MARGIN_H * 8, by, r, line, false);
	{
		/* Hardware-cursor equivalent: solid block after input. */
		int cx = bx + (MARGIN_H + LABELS_MAX + 1 +
			       (int)st->password_len) * 8;
		int cy = by + r * 16;

		if (cx < bx + (MARGIN_H + CONTENT_W) * 8) {
			XSetForeground(ctx->dpy, ctx->gc, ctx->white);
			XFillRectangle(ctx->dpy, ctx->win, ctx->gc,
				       (unsigned int)cx, (unsigned int)cy,
				       8, 16);
		}
	}

	/* Corners, exactly like ly: hints top-left, version bottom-left. */
	if (cols > 0) {
		size_t n = sizeof(hints) - 1;

		if (n > (size_t)cols)
			n = (size_t)cols;
		x11_text(ctx, hints, n, 0, 0, 0);
	}
	if (rows > 0) {
		snprintf(ver, sizeof(ver), "%s %s", PROGRAM_NAME,
			 PROGRAM_VERSION);
		x11_text(ctx, ver, strlen(ver), 0, (rows - 1) * 16, 0);
	}

	XFlush(ctx->dpy);
}

/*
 * Resolve the console font ly uses. Search order:
 *   1. --consolefont path (explicit override)
 *   2. FONT= from /etc/vconsole.conf (systemd distros: Arch, Fedora, ...)
 *      looked up in every known console font directory
 *   3. well-known 8x16 defaults in every known directory
 * Known directories cover Arch/Fedora/Gentoo (/usr/share/kbd/...) and
 * Debian/Ubuntu (/usr/share/consolefonts from console-setup).
 */
static int run_x11(Window parent)
{
	Display *dpy = XOpenDisplay(NULL);
	saver_state_t st;
	x11_ctx_t ctx;
	Window win = parent;
	int width = 800;
	int height = 600;
	int screen;
	bool locked = true;
	int status = EXIT_FAILURE;

	if (dpy == NULL) {
		fprintf(stderr, PROGRAM_NAME ": cannot open display\n");
		return EXIT_FAILURE;
	}
	screen = DefaultScreen(dpy);

	if (parent == 0) {
		XSetWindowAttributes attrs;

		width = DisplayWidth(dpy, screen);
		height = DisplayHeight(dpy, screen);
		win = XCreateSimpleWindow(dpy, RootWindow(dpy, screen), 0, 0,
					  (unsigned int)width,
					  (unsigned int)height, 0,
					  BlackPixel(dpy, screen),
					  BlackPixel(dpy, screen));
		memset(&attrs, 0, sizeof(attrs));
		attrs.override_redirect = True;
		XChangeWindowAttributes(dpy, win, CWOverrideRedirect,
					&attrs);
		XStoreName(dpy, win, PROGRAM_NAME);
		XMapRaised(dpy, win);
		(void)XGrabKeyboard(dpy, win, True, GrabModeAsync,
				    GrabModeAsync, CurrentTime);
		(void)XGrabPointer(dpy, win, True, 0, GrabModeAsync,
				   GrabModeAsync, win, None, CurrentTime);
	} else {
		XWindowAttributes attrs;

		if (XGetWindowAttributes(dpy, parent, &attrs)) {
			width = attrs.width;
			height = attrs.height;
		}
	}

	memset(&ctx, 0, sizeof(ctx));
	ctx.dpy = dpy;
	ctx.screen = screen;
	ctx.win = win;
	ctx.depth = DefaultDepth(dpy, screen);
	{
		char path[512];

		if (g_consolefont != NULL) {
			if (psf_load(&ctx.font, g_consolefont) != 0) {
				fprintf(stderr,
					PROGRAM_NAME ": cannot load '%s'\n",
					g_consolefont);
				if (parent == 0)
					XDestroyWindow(dpy, win);
				XCloseDisplay(dpy);
				return EXIT_FAILURE;
			}
		} else if (console_font_path(path, sizeof(path)) == 0 &&
			   psf_load(&ctx.font, path) == 0) {
			/* exact console font ly uses */
		} else if (psf_load(&ctx.font,
				    "/usr/share/kbd/consolefonts/default8x16.psfu.gz") == 0) {
			/* last resort */
		} else {
			fprintf(stderr,
				PROGRAM_NAME ": no console font found "
				"(see --consolefont)\n");
			if (parent == 0)
				XDestroyWindow(dpy, win);
			XCloseDisplay(dpy);
			return EXIT_FAILURE;
		}
	}

	ctx.gc = XCreateGC(dpy, win, 0, NULL);
	XSetForeground(dpy, ctx.gc, WhitePixel(dpy, screen));
	XSetBackground(dpy, ctx.gc, BlackPixel(dpy, screen));
	ctx.white = WhitePixel(dpy, screen);
	{
		XColor red = { .red = 65535, .green = 0, .blue = 0,
			       .flags = DoRed | DoGreen | DoBlue };

		if (!XAllocColor(dpy, DefaultColormap(dpy, screen), &red)) {
			fprintf(stderr,
				PROGRAM_NAME ": cannot allocate red\n");
			XFreeGC(dpy, ctx.gc);
			psf_free(&ctx.font);
			if (parent == 0)
				XDestroyWindow(dpy, win);
			XCloseDisplay(dpy);
			return EXIT_FAILURE;
		}
		ctx.red = red.pixel;
	}

	XSelectInput(dpy, win, ExposureMask | KeyPressMask | StructureNotifyMask);

	state_init(&st);
	if (setup_signals() != 0) {
		fprintf(stderr, PROGRAM_NAME ": cannot install signal handlers\n");
		state_release(&st);
		for (uint32_t g = 0; g < 512; g++) {
			for (int c = 0; c < 2; c++) {
				if (ctx.have_cache[g][c])
					XFreePixmap(dpy, ctx.cache[g][c]);
			}
		}
		psf_free(&ctx.font);
		XFreeGC(dpy, ctx.gc);
		if (parent == 0)
			XDestroyWindow(dpy, win);
		XCloseDisplay(dpy);
		return EXIT_FAILURE;
	}
	x11_draw(&ctx, width, height, &st);

	while (!g_terminate && locked) {
		XEvent ev;
		int xfd = ConnectionNumber(dpy);
		int afd;
		struct pollfd pfds[3];
		nfds_t nfds;
		int pr;
		bool redraw = false;

		while (XPending(dpy) > 0) {
			XNextEvent(dpy, &ev);
			if (ev.type == Expose || ev.type == ConfigureNotify) {
				if (ev.type == ConfigureNotify) {
					width = ((XConfigureEvent *)&ev)->width;
					height = ((XConfigureEvent *)&ev)->height;
				}
				redraw = true;
			} else if (ev.type == KeyPress) {
				KeySym sym = XLookupKeysym(&ev.xkey, 0);
				char buf[32];
				int n = XLookupString(&ev.xkey, buf,
						      sizeof(buf), NULL, NULL);
				uint32_t ch =
					n == 1 && buf[0] >= 32 && buf[0] < 127 ?
					(uint32_t)buf[0] : 0;

				/* X11 keysyms share numbering with LK_* values. */
				locker_keypress(&st, (uint32_t)sym, ch);
				redraw = true;
			}
		}
		if (redraw)
			x11_draw(&ctx, width, height, &st);
		if (g_terminate || !locked)
			break;

		afd = locker_auth_fd(&st);
		pfds[0].fd = xfd;
		pfds[0].events = POLLIN;
		pfds[0].revents = 0;
		pfds[1].fd = g_sig_pipe[0];
		pfds[1].events = POLLIN;
		pfds[1].revents = 0;
		nfds = 2;
		if (afd >= 0) {
			pfds[2].fd = afd;
			pfds[2].events = POLLIN;
			pfds[2].revents = 0;
			nfds = 3;
		}
		pr = poll(pfds, nfds, -1);
		if (pr < 0) {
			if (errno == EINTR)
				continue;
			fprintf(stderr, PROGRAM_NAME ": poll failed: %s\n",
				strerror(errno));
			break;
		}
		if (pfds[1].revents & (POLLIN | POLLHUP)) {
			drain_signals();
			break;
		}
		if (pfds[1].revents & (POLLERR | POLLNVAL))
			break;
		if (pfds[0].revents & (POLLERR | POLLHUP | POLLNVAL))
			break;
		if (afd >= 0 &&
		    (pfds[2].revents & (POLLIN | POLLHUP | POLLERR | POLLNVAL))) {
			if (locker_auth_poll(&st)) {
				locked = false;
				status = EXIT_SUCCESS;
				break;
			}
			x11_draw(&ctx, width, height, &st);
		}
	}

	state_release(&st);
	teardown_signals();
	for (uint32_t g = 0; g < 512; g++) {
		for (int c = 0; c < 2; c++) {
			if (ctx.have_cache[g][c])
				XFreePixmap(dpy, ctx.cache[g][c]);
		}
	}
	psf_free(&ctx.font);
	XFreeGC(dpy, ctx.gc);
	if (parent == 0) {
		XUngrabKeyboard(dpy, CurrentTime);
		XUngrabPointer(dpy, CurrentTime);
		XDestroyWindow(dpy, win);
	}
	XCloseDisplay(dpy);
	return status;
}

/* --- entry point --- */

/*
 * Render the lock screen to a binary PPM file without any display.
 * Self-test for the software renderer shared with the Wayland backend.
 */
static int dump_ppm(const char *path, int width, int height)
{
	saver_state_t st;
	psf_t font;
	uint32_t *px;
	FILE *fp;
	char font_path[512];

	if (g_consolefont != NULL) {
		if (psf_load(&font, g_consolefont) != 0) {
			fprintf(stderr, PROGRAM_NAME ": cannot load '%s'\n",
				g_consolefont);
			return EXIT_FAILURE;
		}
	} else if (console_font_path(font_path, sizeof(font_path)) == 0 &&
		   psf_load(&font, font_path) == 0) {
		/* exact console font ly uses */
	} else if (psf_load(&font,
			    "/usr/share/kbd/consolefonts/default8x16.psfu.gz") == 0) {
		/* last resort */
	} else {
		fprintf(stderr, PROGRAM_NAME ": no console font found "
			"(see --consolefont)\n");
		return EXIT_FAILURE;
	}

	px = calloc((size_t)width * (size_t)height, sizeof(*px));
	if (px == NULL) {
		fprintf(stderr, PROGRAM_NAME ": out of memory\n");
		psf_free(&font);
		return EXIT_FAILURE;
	}
	state_init(&st);
	sw_render(&st, &font, px, width, height);
	state_release(&st);
	psf_free(&font);

	fp = fopen(path, "wb");
	if (fp == NULL) {
		fprintf(stderr, PROGRAM_NAME ": cannot open '%s'\n", path);
		free(px);
		return EXIT_FAILURE;
	}
	fprintf(fp, "P6\n%d %d\n255\n", width, height);
	for (int i = 0; i < width * height; i++) {
		uint32_t c = px[i];
		uint8_t rgb[3] = { (uint8_t)(c >> 16), (uint8_t)(c >> 8),
				   (uint8_t)c };

		if (fwrite(rgb, 1, 3, fp) != 3) {
			fprintf(stderr, PROGRAM_NAME ": write failed\n");
			fclose(fp);
			free(px);
			return EXIT_FAILURE;
		}
	}
	fclose(fp);
	free(px);
	return EXIT_SUCCESS;
}

#ifdef HAVE_WAYLAND
int run_wayland(void);
#endif

static void usage(const char *argv0)
{
	printf("Usage: %s [--tty | -root | -window-id ID | --wayland] [options]\n"
	       "  --tty             termbox2 fullscreen (testing, Ctrl-C exits)\n"
	       "  -root             X11 fullscreen standalone lock\n"
	       "  -window-id W      X11 preview into window W\n"
#ifdef HAVE_WAYLAND
	       "  --wayland         Wayland fullscreen lock (ext-session-lock)\n"
#endif
	       "  --consolefont P   console .psf(.gz) to blit "
	       "(default: distro console font)\n"
	       "  --session NAME    session label shown in the box "
	       "(default: xfce)\n"
	       "  --dump-ppm F [WxH] render the lock screen to a PPM file\n"
	       "                    and exit (self-test, no display needed)\n",
	       argv0);
}


int main(int argc, char *argv[])
{
	bool use_tty = false;
	bool use_root = false;
	bool use_wayland = false;
	bool backend_forced = false;
	unsigned long wid = 0;
	const char *dump_path = NULL;
	int dump_w = 640, dump_h = 400;

	for (int i = 1; i < argc; i++) {
		if (strcmp(argv[i], "--tty") == 0) {
			use_tty = true;
			backend_forced = true;
		} else if (strcmp(argv[i], "-root") == 0) {
			use_root = true;
			backend_forced = true;
		} else if (strcmp(argv[i], "-window-id") == 0 && i + 1 < argc) {
			char *end = NULL;

			wid = strtoul(argv[++i], &end, 0);
			if (end == argv[i] || *end != '\0') {
				fprintf(stderr,
					PROGRAM_NAME ": invalid window id\n");
				return EXIT_FAILURE;
			}
			backend_forced = true;
		} else if (strcmp(argv[i], "--wayland") == 0) {
			use_wayland = true;
			backend_forced = true;
		} else if (strcmp(argv[i], "--help") == 0 ||
			   strcmp(argv[i], "-h") == 0) {
			usage(argv[0]);
			return EXIT_SUCCESS;
		} else if (strcmp(argv[i], "--version") == 0 ||
			   strcmp(argv[i], "-V") == 0) {
			printf(PROGRAM_NAME " %s\n", PROGRAM_VERSION);
			return EXIT_SUCCESS;
		} else if ((strcmp(argv[i], "--geometry") == 0 ||
			    strcmp(argv[i], "--display") == 0) &&
			   i + 1 < argc) {
			i++; /* xscreensaver compatibility: ignored */
		} else if ((strcmp(argv[i], "--consolefont") == 0 ||
			    strcmp(argv[i], "--font") == 0) && i + 1 < argc) {
			g_consolefont = argv[++i];
		} else if (strcmp(argv[i], "--session") == 0 && i + 1 < argc) {
			g_session = argv[++i];
		} else if (strcmp(argv[i], "--dump-ppm") == 0 && i + 1 < argc) {
			dump_path = argv[++i];
			if (i + 1 < argc && strchr(argv[i + 1], 'x') != NULL) {
				if (sscanf(argv[++i], "%dx%d", &dump_w,
					   &dump_h) != 2 || dump_w <= 0 ||
				    dump_h <= 0 || dump_w > 4096 ||
				    dump_h > 4096) {
					fprintf(stderr,
						PROGRAM_NAME
						": invalid WxH '%s'\n",
						argv[i]);
					return EXIT_FAILURE;
				}
			}
		} else {
			fprintf(stderr, PROGRAM_NAME ": unknown option '%s'\n",
				argv[i]);
			usage(argv[0]);
			return EXIT_FAILURE;
		}
	}

	if (dump_path != NULL)
		return dump_ppm(dump_path, dump_w, dump_h);

#ifdef HAVE_WAYLAND
	if (use_wayland)
		return run_wayland();
#else
	if (use_wayland) {
		fprintf(stderr,
			PROGRAM_NAME
			": built without Wayland support\n");
		return EXIT_FAILURE;
	}
#endif
	if (use_tty)
		return run_tty();
	if (wid != 0)
		return run_x11((Window)wid);
	if (use_root)
		return run_x11(0);
	if (!backend_forced && getenv("WAYLAND_DISPLAY") != NULL) {
#ifdef HAVE_WAYLAND
		return run_wayland();
#else
		fprintf(stderr,
			PROGRAM_NAME
			": Wayland session but built without Wayland support\n");
		return EXIT_FAILURE;
#endif
	}
	return run_x11(0);
}
