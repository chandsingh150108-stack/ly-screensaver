/*
 * ly-screensaver X11 backend: blit real console-font glyphs into a
 * fullscreen override-redirect window or an existing preview window.
 *
 * SPDX-License-Identifier: GPL-2.0-only
 */

#include "x11.h"
#include "shared.h"
#include "signals.h"

#include <X11/Xlib.h>
#include <X11/Xutil.h>
#include <X11/keysym.h>

#include <errno.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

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
static int run_x11_window(Window parent)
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
	if (signals_install() != 0) {
		fprintf(stderr, PROGRAM_NAME ": cannot install signal handlers: %s\n",
			strerror(errno));
		goto out;
	}
	x11_draw(&ctx, width, height, &st);

	while (!signals_pending() && locked) {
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
		if (signals_pending() || !locked)
			break;

		afd = locker_auth_fd(&st);
		pfds[0].fd = xfd;
		pfds[0].events = POLLIN;
		pfds[0].revents = 0;
		pfds[1].fd = signals_fd();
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
			signals_drain();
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

out:
	state_release(&st);
	signals_uninstall();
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


int run_x11_root(void)
{
	return run_x11_window(0);
}

int run_x11_preview(unsigned long window_id)
{
	return run_x11_window((Window)window_id);
}
