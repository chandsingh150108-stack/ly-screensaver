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
 *   -root         X11 fullscreen override-redirect window
 *                 (xfce4-screensaver / xscreensaver compatible)
 *   -window-id W  draw into an existing X window W (preferences preview)
 *
 * Authentication is done via PAM (service "xfce4-screensaver",
 * falling back to "login"). On success the program exits 0 so the
 * screensaver daemon deactivates. No other key exits the locker;
 * --tty additionally honors Ctrl-C for testing convenience.
 */

#define TB_IMPL
#include "../vendor/termbox2.h"

#include <X11/Xlib.h>
#include <X11/Xutil.h>
#include <X11/Xft/Xft.h>
#include <X11/keysym.h>
#include <fontconfig/fontconfig.h>

#include <pwd.h>
#include <security/pam_appl.h>
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#define PROGRAM_NAME "ly-screensaver"
#define PROGRAM_VERSION "0.2.0"
#define DEFAULT_FONT "monospace"
#define DEFAULT_FONT_SIZE 22.0

/* Visuals mirror ly's defaults in /etc/ly/config.ini. */
#define INPUT_LEN 34
#define MARGIN_H 2
#define MARGIN_V 1
#define BOX_W (INPUT_LEN + (MARGIN_H * 2) + 2)
#define BOX_H 9
#define MAX_PASSWORD 256
#define MAX_LOGIN 64

typedef struct {
	char login[MAX_LOGIN];
	char password[MAX_PASSWORD + 1];
	size_t password_len;
	bool show_password;
	const char *session;
	const char *error;
} saver_state_t;

static volatile sig_atomic_t g_terminate = 0;
static double g_font_size = DEFAULT_FONT_SIZE;
static const char *g_font_name = DEFAULT_FONT;

static void on_signal(int sig)
{
	(void)sig;
	g_terminate = 1;
}

/* Securely erase a password buffer. */
static void password_wipe(saver_state_t *st)
{
	volatile char *p = (volatile char *)st->password;
	for (size_t i = 0; i < sizeof(st->password); i++)
		p[i] = '\0';
	st->password_len = 0;
}

/* Left-align "label+value", pad/truncate to INPUT_LEN. buf must fit INPUT_LEN+1. */
static void format_field(char *buf, const char *label, const char *value)
{
	size_t n = 0;

	while (*label != '\0' && n < INPUT_LEN)
		buf[n++] = *label++;
	while (*value != '\0' && n < INPUT_LEN)
		buf[n++] = *value++;
	while (n < INPUT_LEN)
		buf[n++] = ' ';
	buf[n] = '\0';
}

static void state_init(saver_state_t *st)
{
	struct passwd *pw;

	memset(st, 0, sizeof(*st));
	pw = getpwuid(getuid());
	if (pw != NULL && pw->pw_name != NULL)
		snprintf(st->login, sizeof(st->login), "%s", pw->pw_name);
	else
		snprintf(st->login, sizeof(st->login), "%s", "user");
	st->session = "xfce";
	st->error = NULL;
	/* Best effort: keep the secret out of swap. */
	(void)mlock(st->password, sizeof(st->password));
}

static void state_release(saver_state_t *st)
{
	password_wipe(st);
	(void)munlock(st->password, sizeof(st->password));
}

/* --- PAM authentication --- */

struct pam_closure {
	saver_state_t *state;
};

static int pam_converse(int nmsg, const struct pam_message **msg,
			struct pam_response **resp, void *appdata)
{
	struct pam_closure *closure = (struct pam_closure *)appdata;
	struct pam_response *answers;

	if (closure == NULL || closure->state == NULL)
		return PAM_CONV_ERR;

	answers = calloc((size_t)nmsg, sizeof(*answers));
	if (answers == NULL)
		return PAM_CONV_ERR;

	for (int i = 0; i < nmsg; i++) {
		if (msg[i]->msg_style == PAM_PROMPT_ECHO_OFF ||
		    msg[i]->msg_style == PAM_PROMPT_ECHO_ON) {
			answers[i].resp = strdup(closure->state->password);
			if (answers[i].resp == NULL) {
				for (int j = 0; j < i; j++)
					free(answers[j].resp);
				free(answers);
				return PAM_CONV_ERR;
			}
		} else {
			answers[i].resp = NULL;
		}
	}

	*resp = answers;
	return PAM_SUCCESS;
}

static int pam_try_service(const char *service, saver_state_t *st)
{
	pam_handle_t *pamh = NULL;
	struct pam_closure closure = { .state = st };
	struct pam_conv conv = { .conv = pam_converse, .appdata_ptr = &closure };
	int rc;

	rc = pam_start(service, st->login, &conv, &pamh);
	if (rc != PAM_SUCCESS)
		return rc;
	rc = pam_authenticate(pamh, 0);
	if (rc == PAM_SUCCESS)
		rc = pam_acct_mgmt(pamh, 0);
	pam_end(pamh, rc);
	return rc;
}

static bool authenticate(saver_state_t *st)
{
	if (pam_try_service("xfce4-screensaver", st) == PAM_SUCCESS)
		return true;
	return pam_try_service("login", st) == PAM_SUCCESS;
}

/* --- termbox2 (TTY) backend --- */

static void tty_draw_box(const saver_state_t *st, int width, int height)
{
	char line[INPUT_LEN + 1];
	char masked[MAX_PASSWORD + 1];
	const uint32_t fg = TB_WHITE;
	const uint32_t bg = TB_BLACK;
	const uint32_t err_fg = (uint32_t)(TB_RED | TB_BOLD);
	int x0 = (width - BOX_W) / 2;
	int y0 = (height - BOX_H) / 2;
	int row;
	int col;

	tb_clear();
	if (x0 < 0)
		x0 = 0;
	if (y0 < 0)
		y0 = 0;

	for (int x = 0; x < BOX_W; x++) {
		tb_set_cell(x0 + x, y0, 0x2500, fg, bg);
		tb_set_cell(x0 + x, y0 + BOX_H - 1, 0x2500, fg, bg);
	}
	for (int y = 0; y < BOX_H; y++) {
		tb_set_cell(x0, y0 + y, 0x2502, fg, bg);
		tb_set_cell(x0 + BOX_W - 1, y0 + y, 0x2502, fg, bg);
	}
	tb_set_cell(x0, y0, 0x250C, fg, bg);
	tb_set_cell(x0 + BOX_W - 1, y0, 0x2510, fg, bg);
	tb_set_cell(x0, y0 + BOX_H - 1, 0x2514, fg, bg);
	tb_set_cell(x0 + BOX_W - 1, y0 + BOX_H - 1, 0x2518, fg, bg);

	row = y0 + 1 + MARGIN_V;
	col = x0 + 1 + MARGIN_H;

	format_field(line, "login: ", st->login);
	for (int i = 0; i < INPUT_LEN; i++)
		tb_set_cell(col + i, row, (uint32_t)line[i], fg, bg);
	row++;

	if (st->show_password) {
		format_field(line, "password: ", st->password);
	} else {
		for (size_t i = 0; i < st->password_len; i++)
			masked[i] = '*';
		masked[st->password_len] = '\0';
		format_field(line, "password: ", masked);
	}
	for (int i = 0; i < INPUT_LEN; i++)
		tb_set_cell(col + i, row, (uint32_t)line[i], fg, bg);
	{
		int cx = col + (int)strlen("password: ") + (int)st->password_len;

		if (cx < col + INPUT_LEN)
			tb_set_cursor(cx, row);
	}
	row++;

	format_field(line, "session: ", st->session);
	for (int i = 0; i < INPUT_LEN; i++)
		tb_set_cell(col + i, row, (uint32_t)line[i], fg, bg);
	row++;

	format_field(line, "", st->error != NULL ? st->error : "");
	for (int i = 0; i < INPUT_LEN; i++) {
		uint32_t color = st->error != NULL ? err_fg : fg;

		tb_set_cell(col + i, row, (uint32_t)line[i], color, bg);
	}
	row++;

	format_field(line, "", "F1 shutdown  F2 reboot  F7 show");
	for (int i = 0; i < INPUT_LEN; i++)
		tb_set_cell(col + i, row, (uint32_t)line[i], fg, bg);

	tb_present();
}

static int run_tty(void)
{
	saver_state_t st;
	struct tb_event ev;

	state_init(&st);
	if (tb_init() != 0) {
		fprintf(stderr, PROGRAM_NAME ": cannot initialize terminal\n");
		state_release(&st);
		return EXIT_FAILURE;
	}

	for (;;) {
		tty_draw_box(&st, tb_width(), tb_height());
		if (tb_poll_event(&ev) != 0)
			continue;
		if (ev.type == TB_EVENT_RESIZE)
			continue;
		if (ev.type != TB_EVENT_KEY)
			continue;
		if (ev.key == TB_KEY_CTRL_C) {
			break; /* testing escape hatch; X11 mode has none */
		} else if (ev.key == TB_KEY_ENTER) {
			if (authenticate(&st))
				break;
			st.error = "authentication error";
		} else if (ev.key == TB_KEY_BACKSPACE || ev.key == TB_KEY_BACKSPACE2) {
			if (st.password_len > 0) {
				st.password[--st.password_len] = '\0';
				st.error = NULL;
			}
		} else if (ev.key == TB_KEY_ESC) {
			st.error = NULL;
		} else if (ev.key == TB_KEY_F7) {
			st.show_password = !st.show_password;
		} else if (ev.key == TB_KEY_F1 || ev.key == TB_KEY_F2) {
			st.error = "disabled in saver";
		} else if (ev.ch >= 32 && ev.ch < 127) {
			if (st.password_len < MAX_PASSWORD) {
				st.password[st.password_len++] = (char)ev.ch;
				st.password[st.password_len] = '\0';
				st.error = NULL;
			}
		}
	}

	state_release(&st);
	tb_shutdown();
	return EXIT_SUCCESS;
}

/* --- X11 backend (-root / -window-id) --- */

typedef struct {
	Display *dpy;
	int screen;
	Window win;
	GC gc;
	XftDraw *draw;
	XftFont *font;
	XftColor white;
	XftColor red;
	int cell_w;
	int cell_h;
} x11_ctx_t;

static void x11_draw_row(x11_ctx_t *ctx, int x0, int y0, int index,
			 const char *text, bool is_error)
{
	char row[BOX_W + 1];
	int baseline = y0 + (index + 1) * ctx->cell_h -
		       (int)ctx->font->descent;
	const FcChar8 *str;
	XftColor *color = is_error ? &ctx->red : &ctx->white;

	row[0] = '|';
	row[1] = ' ';
	row[2] = ' ';
	memcpy(row + 3, text, INPUT_LEN);
	row[3 + INPUT_LEN] = ' ';
	row[3 + INPUT_LEN + 1] = ' ';
	row[3 + INPUT_LEN + 2] = '|';
	row[BOX_W] = '\0';

	str = (const FcChar8 *)row;
	XftDrawStringUtf8(ctx->draw, color, ctx->font, x0, baseline, str,
			  BOX_W);
}

static void x11_draw(x11_ctx_t *ctx, int width, int height,
		     const saver_state_t *st)
{
	char line[INPUT_LEN + 1];
	char masked[MAX_PASSWORD + 1];
	int box_w = BOX_W * ctx->cell_w;
	int box_h = BOX_H * ctx->cell_h;
	int x0 = (width - box_w) / 2;
	int y0 = (height - box_h) / 2;
	int r;

	XSetForeground(ctx->dpy, ctx->gc,
		       BlackPixel(ctx->dpy, ctx->screen));
	XFillRectangle(ctx->dpy, ctx->win, ctx->gc, 0, 0,
		       (unsigned int)width, (unsigned int)height);
	XSetForeground(ctx->dpy, ctx->gc,
		       WhitePixel(ctx->dpy, ctx->screen));

	if (x0 < 0)
		x0 = 0;
	if (y0 < 0)
		y0 = 0;

	XSetLineAttributes(ctx->dpy, ctx->gc, 2, LineSolid, CapButt,
			   JoinMiter);
	XDrawRectangle(ctx->dpy, ctx->win, ctx->gc, x0, y0,
		       (unsigned int)(box_w - 1),
		       (unsigned int)(box_h - 1));

	r = 1 + MARGIN_V;

	format_field(line, "login: ", st->login);
	x11_draw_row(ctx, x0, y0, r++, line, false);

	if (st->show_password) {
		format_field(line, "password: ", st->password);
	} else {
		for (size_t i = 0; i < st->password_len; i++)
			masked[i] = '*';
		masked[st->password_len] = '\0';
		format_field(line, "password: ", masked);
	}
	x11_draw_row(ctx, x0, y0, r++, line, false);

	format_field(line, "session: ", st->session);
	x11_draw_row(ctx, x0, y0, r++, line, false);

	format_field(line, "", st->error != NULL ? st->error : "");
	x11_draw_row(ctx, x0, y0, r++, line, st->error != NULL);

	format_field(line, "", "F1 shutdown  F2 reboot  F7 show");
	x11_draw_row(ctx, x0, y0, r++, line, false);

	XFlush(ctx->dpy);
}

static int x11_measure_cells(Display *dpy, XftFont *font, int *cell_w,
			     int *cell_h)
{
	XGlyphInfo extents;
	const FcChar8 *sample = (const FcChar8 *)"M";

	XftTextExtentsUtf8(dpy, font, sample, 1, &extents);
	*cell_w = (int)extents.xOff;
	*cell_h = (int)(font->ascent + font->descent);
	if (*cell_w <= 0 || *cell_h <= 0)
		return -1;
	return 0;
}

static int run_x11(Window parent)
{
	Display *dpy = XOpenDisplay(NULL);
	saver_state_t st;
	x11_ctx_t ctx;
	char pattern[256];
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
	snprintf(pattern, sizeof(pattern), "%s:size=%.1f", g_font_name,
		 g_font_size);
	ctx.font = XftFontOpenName(dpy, screen, pattern);
	if (ctx.font == NULL) {
		fprintf(stderr, PROGRAM_NAME ": cannot load font '%s'\n",
			pattern);
		if (parent == 0)
			XDestroyWindow(dpy, win);
		XCloseDisplay(dpy);
		return EXIT_FAILURE;
	}
	if (x11_measure_cells(dpy, ctx.font, &ctx.cell_w, &ctx.cell_h) != 0) {
		fprintf(stderr, PROGRAM_NAME ": cannot measure font\n");
		XftFontClose(dpy, ctx.font);
		if (parent == 0)
			XDestroyWindow(dpy, win);
		XCloseDisplay(dpy);
		return EXIT_FAILURE;
	}

	ctx.gc = XCreateGC(dpy, win, 0, NULL);
	XSetForeground(dpy, ctx.gc, WhitePixel(dpy, screen));
	XSetBackground(dpy, ctx.gc, BlackPixel(dpy, screen));
	ctx.draw = XftDrawCreate(dpy, win,
				 DefaultVisual(dpy, screen),
				 DefaultColormap(dpy, screen));
	if (ctx.draw == NULL) {
		fprintf(stderr, PROGRAM_NAME ": cannot create Xft draw\n");
		XFreeGC(dpy, ctx.gc);
		XftFontClose(dpy, ctx.font);
		if (parent == 0)
			XDestroyWindow(dpy, win);
		XCloseDisplay(dpy);
		return EXIT_FAILURE;
	}
	if (!XftColorAllocName(dpy, DefaultVisual(dpy, screen),
			       DefaultColormap(dpy, screen), "white",
			       &ctx.white) ||
	    !XftColorAllocName(dpy, DefaultVisual(dpy, screen),
			       DefaultColormap(dpy, screen), "red",
			       &ctx.red)) {
		fprintf(stderr, PROGRAM_NAME ": cannot allocate colors\n");
		XftDrawDestroy(ctx.draw);
		XFreeGC(dpy, ctx.gc);
		XftFontClose(dpy, ctx.font);
		if (parent == 0)
			XDestroyWindow(dpy, win);
		XCloseDisplay(dpy);
		return EXIT_FAILURE;
	}

	XSelectInput(dpy, win, ExposureMask | KeyPressMask | StructureNotifyMask);

	signal(SIGTERM, on_signal);
	signal(SIGINT, on_signal);

	state_init(&st);
	x11_draw(&ctx, width, height, &st);

	while (!g_terminate && locked) {
		XEvent ev;

		XNextEvent(dpy, &ev);
		if (ev.type == Expose || ev.type == ConfigureNotify) {
			if (ev.type == ConfigureNotify) {
				width = ((XConfigureEvent *)&ev)->width;
				height = ((XConfigureEvent *)&ev)->height;
			}
			x11_draw(&ctx, width, height, &st);
		} else if (ev.type == KeyPress) {
			KeySym sym = XLookupKeysym(&ev.xkey, 0);
			char buf[32];
			int n = XLookupString(&ev.xkey, buf, sizeof(buf), NULL,
					      NULL);

			if (sym == XK_Return || sym == XK_KP_Enter) {
				if (authenticate(&st)) {
					locked = false;
					status = EXIT_SUCCESS;
				} else {
					st.error = "authentication error";
				}
			} else if (sym == XK_BackSpace) {
				if (st.password_len > 0) {
					st.password[--st.password_len] = '\0';
					st.error = NULL;
				}
			} else if (sym == XK_Escape) {
				st.error = NULL;
			} else if (sym == XK_F7) {
				st.show_password = !st.show_password;
			} else if (sym == XK_F1 || sym == XK_F2) {
				st.error = "disabled in saver";
			} else if (n == 1 && buf[0] >= 32 && buf[0] < 127) {
				if (st.password_len < MAX_PASSWORD) {
					st.password[st.password_len++] = buf[0];
					st.password[st.password_len] = '\0';
					st.error = NULL;
				}
			}
			x11_draw(&ctx, width, height, &st);
		}
	}

	state_release(&st);
	XftColorFree(dpy, DefaultVisual(dpy, screen),
		     DefaultColormap(dpy, screen), &ctx.white);
	XftColorFree(dpy, DefaultVisual(dpy, screen),
		     DefaultColormap(dpy, screen), &ctx.red);
	XftDrawDestroy(ctx.draw);
	XFreeGC(dpy, ctx.gc);
	XftFontClose(dpy, ctx.font);
	if (parent == 0) {
		XUngrabKeyboard(dpy, CurrentTime);
		XUngrabPointer(dpy, CurrentTime);
		XDestroyWindow(dpy, win);
	}
	XCloseDisplay(dpy);
	return status;
}

/* --- entry point --- */

static void usage(const char *argv0)
{
	printf("Usage: %s [--tty | -root | -window-id ID] [options]\n"
	       "  --tty             termbox2 fullscreen (testing, Ctrl-C exits)\n"
	       "  -root             X11 fullscreen saver (xfce4-screensaver)\n"
	       "  -window-id W      X11 preview into window W\n"
	       "  --font NAME       Xft font (default: %s)\n"
	       "  --font-size PTS   Xft size in points (default: %.1f)\n",
	       argv0, DEFAULT_FONT, DEFAULT_FONT_SIZE);
}

int main(int argc, char *argv[])
{
	bool use_tty = false;
	bool use_root = false;
	unsigned long wid = 0;

	for (int i = 1; i < argc; i++) {
		if (strcmp(argv[i], "--tty") == 0) {
			use_tty = true;
		} else if (strcmp(argv[i], "-root") == 0) {
			use_root = true;
		} else if (strcmp(argv[i], "-window-id") == 0 && i + 1 < argc) {
			char *end = NULL;

			wid = strtoul(argv[++i], &end, 0);
			if (end == argv[i] || *end != '\0') {
				fprintf(stderr,
					PROGRAM_NAME ": invalid window id\n");
				return EXIT_FAILURE;
			}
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
		} else if (strcmp(argv[i], "--font") == 0 && i + 1 < argc) {
			g_font_name = argv[++i];
		} else if (strcmp(argv[i], "--font-size") == 0 &&
			   i + 1 < argc) {
			char *end = NULL;

			g_font_size = strtod(argv[++i], &end);
			if (end == argv[i] || *end != '\0' ||
			    g_font_size < 6.0 || g_font_size > 72.0) {
				fprintf(stderr,
					PROGRAM_NAME ": invalid font size\n");
				return EXIT_FAILURE;
			}
		} else {
			fprintf(stderr, PROGRAM_NAME ": unknown option '%s'\n",
				argv[i]);
			usage(argv[0]);
			return EXIT_FAILURE;
		}
	}

	if (use_tty)
		return run_tty();
	if (wid != 0)
		return run_x11((Window)wid);
	if (use_root)
		return run_x11(0);
	if (isatty(STDOUT_FILENO))
		return run_tty();
	return run_x11(0);
}
