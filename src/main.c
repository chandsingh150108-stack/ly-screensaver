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
 *
 * Authentication is done via PAM (service "ly-screensaver", installed
 * as /etc/pam.d/ly-screensaver, falling back to "login").
 * On success the program exits 0. No other key exits the locker;
 * --tty additionally honors Ctrl-C for testing convenience.
 */

#define TB_IMPL
#include "../vendor/termbox2.h"

#include <X11/Xlib.h>
#include <X11/Xutil.h>
#include <X11/keysym.h>
#include <zlib.h>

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
#define PROGRAM_VERSION "0.4.0"

/*
 * Geometry mirrors ly exactly (see ly src/main.zig + ly-ui Box.zig):
 *   inner width  = 2*margin_h + input_len + 1 + labels_max_length = 47
 *   inner height = 7 + 2*margin_v = 9
 * Borders are drawn one cell outside the inner box, so on screen the
 * whole thing spans 49x11 cells. Content rows live at inner origin +
 * (margin_h, margin_v); each row is labels_max_length + 1 + input_len
 * = 43 cells. With the stock en labels ("password" is longest at 8):
 *   row 0: hostname (info line; red error text on failure)
 *   row 1: "x11      <session>"
 *   row 2: "login    <user>"
 *   row 3: "password <****>" + hardware cursor
 *   rows 4-6: blank
 */
#define INPUT_LEN 34
#define MARGIN_H 2
#define MARGIN_V 1
#define LABELS_MAX 8
#define CONTENT_W (LABELS_MAX + 1 + INPUT_LEN) /* 43 */
#define INNER_W (CONTENT_W + (MARGIN_H * 2))   /* 47 */
#define INNER_H (7 + (MARGIN_V * 2))           /* 9 */
#define MAX_PASSWORD 256
#define MAX_LOGIN 64
#define MAX_HOST 256

/* Blitted console glyphs are always 8x16 cells, exactly like ly. */

typedef struct {
	char login[MAX_LOGIN];
	char password[MAX_PASSWORD + 1];
	size_t password_len;
	bool show_password;
	char hostname[MAX_HOST];
	const char *session;
	const char *error;
} saver_state_t;

static volatile sig_atomic_t g_terminate = 0;
static const char *g_consolefont = NULL;
static const char *g_session = "xfce";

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

static void format_row(char *buf, const char *label, const char *value)
{
	size_t n = 0;

	for (size_t i = 0; label[i] != '\0' && n < LABELS_MAX; i++)
		buf[n++] = label[i];
	while (n < LABELS_MAX)
		buf[n++] = ' ';
	buf[n++] = ' ';
	for (size_t i = 0; i < INPUT_LEN && value[i] != '\0'; i++)
		buf[n++] = value[i];
	while (n < CONTENT_W)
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
	if (gethostname(st->hostname, sizeof(st->hostname)) != 0)
		snprintf(st->hostname, sizeof(st->hostname), "%s", "localhost");
	st->hostname[sizeof(st->hostname) - 1] = '\0';
	st->session = g_session;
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
	if (pam_try_service("ly-screensaver", st) == PAM_SUCCESS)
		return true;
	return pam_try_service("login", st) == PAM_SUCCESS;
}

/* Copy text padded/truncated to width cells. */
static void pad_copy(char *buf, size_t width, const char *text)
{
	size_t n = 0;

	while (n < width && text[n] != '\0') {
		buf[n] = text[n];
		n++;
	}
	while (n < width)
		buf[n++] = ' ';
	buf[n] = '\0';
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
		} else if (ev.key == TB_KEY_F1 || ev.key == TB_KEY_F2 ||
			   ev.key == TB_KEY_F5 || ev.key == TB_KEY_F6) {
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

/* Linux console (PSF) bitmap font, blitted verbatim. This is the same
 * file the kernel console (and ly) uses, so glyphs match pixel for
 * pixel. Only width-8 fonts are used for drawing; anything else is
 * refused. Glyphs beyond the table fall back to '?' (ly shows blanks
 * for missing cells; '?' keeps ASCII test output readable). */
typedef struct {
	uint8_t *glyphs;    /* nglyphs * charsize bytes */
	uint32_t nglyphs;
	uint32_t charsize;  /* bytes per glyph */
	uint32_t gh;        /* glyph height in pixels (16) */
	int box[6];         /* glyph indices for U+2500,2502,250C,2510,2514,2518 */
	bool ascii_box;     /* no unicode box in font: use +-| like ly */
} psf_t;

/* Box glyph order: H V UL UR LL LR. */
static const uint32_t box_cps[6] = {
	0x2500, 0x2502, 0x250C, 0x2510, 0x2514, 0x2518
};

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

static uint32_t rd32le(const uint8_t *p)
{
	return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
	       ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

/* Decode one UTF-8 codepoint. Returns bytes consumed, 0 on error. */
static size_t utf8_decode(const uint8_t *p, size_t left, uint32_t *cp)
{
	if (left == 0)
		return 0;
	if (p[0] < 0x80) {
		*cp = p[0];
		return 1;
	}
	if ((p[0] & 0xE0) == 0xC0 && left >= 2 &&
	    (p[1] & 0xC0) == 0x80) {
		*cp = ((uint32_t)(p[0] & 0x1F) << 6) |
		      (uint32_t)(p[1] & 0x3F);
		return 2;
	}
	if ((p[0] & 0xF0) == 0xE0 && left >= 3 &&
	    (p[1] & 0xC0) == 0x80 && (p[2] & 0xC0) == 0x80) {
		*cp = ((uint32_t)(p[0] & 0x0F) << 12) |
		      ((uint32_t)(p[1] & 0x3F) << 6) |
		      (uint32_t)(p[2] & 0x3F);
		return 3;
	}
	if ((p[0] & 0xF8) == 0xF0 && left >= 4 &&
	    (p[1] & 0xC0) == 0x80 && (p[2] & 0xC0) == 0x80 &&
	    (p[3] & 0xC0) == 0x80) {
		*cp = ((uint32_t)(p[0] & 0x07) << 18) |
		      ((uint32_t)(p[1] & 0x3F) << 12) |
		      ((uint32_t)(p[2] & 0x3F) << 6) |
		      (uint32_t)(p[3] & 0x3F);
		return 4;
	}
	return 0;
}

static void psf_free(psf_t *f)
{
	free(f->glyphs);
	memset(f, 0, sizeof(*f));
	for (size_t i = 0; i < 6; i++)
		f->box[i] = -1;
}

/*
 * Load a Linux console font (.psf/.psfu, plain or gzipped). PSF2 with a
 * unicode table gives the real ┌─┐│└┘ glyphs; anything without a table
 * uses ly's ASCII (+-|) fallback.
 */
static int psf_load(psf_t *f, const char *path)
{
	uint8_t *raw = NULL;
	size_t raw_len = 0, raw_cap = 0;
	gzFile gz;
	bool have_table = false;
	const uint8_t *table = NULL;
	size_t table_len = 0;

	memset(f, 0, sizeof(*f));
	for (size_t i = 0; i < 6; i++)
		f->box[i] = -1;

	gz = gzopen(path, "rb");
	if (gz == NULL)
		return -1;
	for (;;) {
		if (raw_len == raw_cap) {
			size_t ncap = raw_cap != 0 ? raw_cap * 2 : 65536;
			uint8_t *nraw = realloc(raw, ncap);

			if (nraw == NULL) {
				free(raw);
				gzclose(gz);
				return -1;
			}
			raw = nraw;
			raw_cap = ncap;
		}
		int n = gzread(gz, raw + raw_len,
			       (unsigned int)(raw_cap - raw_len));

		if (n < 0) {
			free(raw);
			gzclose(gz);
			return -1;
		}
		if (n == 0)
			break;
		raw_len += (size_t)n;
	}
	gzclose(gz);

	if (raw_len >= 32 && raw[0] == 0x72 && raw[1] == 0xB5 &&
	    raw[2] == 0x4A && raw[3] == 0x86) {
		uint32_t headersize = rd32le(raw + 8);
		uint32_t flags = rd32le(raw + 12);
		uint32_t width, bpr;

		f->nglyphs = rd32le(raw + 16);
		f->charsize = rd32le(raw + 20);
		f->gh = rd32le(raw + 24);
		width = rd32le(raw + 28);
		if (width != 8 || f->gh == 0 || f->gh > 64 ||
		    f->nglyphs == 0 || f->nglyphs > 512 ||
		    f->charsize == 0) {
			free(raw);
			return -1;
		}
		bpr = (width + 7) / 8;
		if (f->charsize < bpr * f->gh) {
			free(raw);
			return -1;
		}
		if (headersize + (size_t)f->nglyphs * f->charsize >
		    raw_len) {
			free(raw);
			return -1;
		}
		f->glyphs = malloc((size_t)f->nglyphs * f->charsize);
		if (f->glyphs == NULL) {
			free(raw);
			return -1;
		}
		memcpy(f->glyphs, raw + headersize,
		       (size_t)f->nglyphs * f->charsize);
		if ((flags & 1) != 0) {
			have_table = true;
			table = raw + headersize +
				(size_t)f->nglyphs * f->charsize;
			table_len = raw_len - (size_t)(table - raw);
		}
	} else if (raw_len >= 4 && raw[0] == 0x36 && raw[1] == 0x04) {
		uint32_t mode = raw[2];

		f->nglyphs = (mode & 1) != 0 ? 512 : 256;
		f->charsize = raw[3];
		f->gh = f->charsize;
		if (f->charsize == 0 || f->charsize > 64 ||
		    4 + (size_t)f->nglyphs * f->charsize > raw_len) {
			free(raw);
			return -1;
		}
		f->glyphs = malloc((size_t)f->nglyphs * f->charsize);
		if (f->glyphs == NULL) {
			free(raw);
			return -1;
		}
		memcpy(f->glyphs, raw + 4,
		       (size_t)f->nglyphs * f->charsize);
	} else {
		free(raw);
		return -1;
	}

	if (have_table) {
		uint32_t glyph = 0;
		size_t i = 0;

		while (i < table_len && glyph < f->nglyphs) {
			if (table[i] == 0xFF) {
				glyph++;
				i++;
				continue;
			}
			uint32_t cp = 0;
			size_t n = utf8_decode(table + i, table_len - i,
					       &cp);

			if (n == 0) {
				i++;
				continue;
			}
			for (size_t b = 0; b < 6; b++) {
				if (cp == box_cps[b] && f->box[b] < 0)
					f->box[b] = (int)glyph;
			}
			i += n;
		}
	}

	free(raw);
	f->ascii_box = f->box[0] < 0;
	return 0;
}

/* Blit one glyph (8x16) at pixel position (x, y). color: 0 white, 1 red. */
static void x11_blit(x11_ctx_t *ctx, uint32_t glyph, int x, int y, int color)
{
	if (glyph >= ctx->font.nglyphs || glyph >= 512)
		glyph = '?'; /* ASCII fallback, always present */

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
static int font_in_dirs(char *buf, size_t len, const char *name)
{
	static const char *const dirs[] = {
		"/usr/share/kbd/consolefonts",
		"/usr/share/consolefonts",
		"/usr/lib/kbd/consolefonts",
		NULL,
	};
	static const char *const exts[] = {
		".psfu.gz",
		".psf.gz",
		".gz",
		NULL,
	};

	for (size_t d = 0; dirs[d] != NULL; d++) {
		for (size_t e = 0; exts[e] != NULL; e++) {
			int n = snprintf(buf, len, "%s/%s%s", dirs[d],
					 name, exts[e]);

			if (n > 0 && (size_t)n < len && access(buf, R_OK) == 0)
				return 0;
		}
	}
	return -1;
}

static int console_font_path(char *buf, size_t len)
{
	FILE *fp = fopen("/etc/vconsole.conf", "r");
	char name[128] = "";

	if (fp != NULL) {
		char line[256];

		while (fgets(line, sizeof(line), fp) != NULL) {
			if (strncmp(line, "FONT=", 5) == 0) {
				size_t n = 0;

				for (size_t i = 5; line[i] != '\0' &&
				     line[i] != '\n' && n + 1 <
				     sizeof(name); i++) {
					if (line[i] != '"' && line[i] != '\'')
						name[n++] = line[i];
				}
				name[n] = '\0';
				break;
			}
		}
		fclose(fp);
	}

	if (name[0] != '\0' && font_in_dirs(buf, len, name) == 0)
		return 0;

	static const char *const fallbacks[] = {
		"default8x16",
		"latarcyrheb-sun16",
		NULL,
	};

	for (size_t i = 0; fallbacks[i] != NULL; i++) {
		if (font_in_dirs(buf, len, fallbacks[i]) == 0)
			return 0;
	}
	return -1;
}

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
			} else if (sym == XK_F1 || sym == XK_F2 ||
				   sym == XK_F5 || sym == XK_F6) {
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

static void usage(const char *argv0)
{
	printf("Usage: %s [--tty | -root | -window-id ID] [options]\n"
	       "  --tty             termbox2 fullscreen (testing, Ctrl-C exits)\n"
	       "  -root             X11 fullscreen standalone lock\n"
	       "  -window-id W      X11 preview into window W\n"
	       "  --consolefont P   console .psf(.gz) to blit "
	       "(default: distro console font)\n"
	       "  --session NAME    session label shown in the box "
	       "(default: xfce)\n",
	       argv0);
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
		} else if ((strcmp(argv[i], "--consolefont") == 0 ||
			    strcmp(argv[i], "--font") == 0) && i + 1 < argc) {
			g_consolefont = argv[++i];
		} else if (strcmp(argv[i], "--session") == 0 && i + 1 < argc) {
			g_session = argv[++i];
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
