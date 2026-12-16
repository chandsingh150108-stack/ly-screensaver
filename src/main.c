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
 *   --delegate    ask desktop's native locker to lock (GNOME/loginctl)
 *
 * Authentication is done via PAM (service "ly-screensaver", installed
 * as /etc/pam.d/ly-screensaver, falling back to "login").
 * On success the program exits 0. No other key exits the locker;
 * --tty additionally honors Ctrl-C for testing convenience.
 */

#define TB_IMPL
#include "../vendor/termbox2.h"

#include "shared.h"
#include "signals.h"
#include "x11.h"
#ifdef HAVE_WAYLAND
#include "wayland.h"
#endif

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

const char *g_consolefont = NULL;
const char *g_session = "xfce";
char *g_poweroff_cmd = NULL;
char *g_reboot_cmd = NULL;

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
	bool terminated;

	state_init(&st);
	if (tb_init() != 0) {
		fprintf(stderr, PROGRAM_NAME ": cannot initialize terminal\n");
		state_release(&st);
		return EXIT_FAILURE;
	}
	if (signals_install() != 0) {
		fprintf(stderr, PROGRAM_NAME ": cannot install signal handlers: %s\n",
			strerror(errno));
		state_release(&st);
		tb_shutdown();
		return EXIT_FAILURE;
	}

	while (!signals_pending()) {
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

	terminated = signals_pending();
	state_release(&st);
	signals_uninstall();
	tb_shutdown();
	if (unlocked)
		return EXIT_SUCCESS;
	return terminated ? EXIT_FAILURE : EXIT_SUCCESS;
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

	if (console_font_load(&font) != 0) {
		if (g_consolefont != NULL)
			fprintf(stderr, PROGRAM_NAME ": cannot load '%s'\n",
				g_consolefont);
		else
			fprintf(stderr,
				PROGRAM_NAME ": cannot load console font\n");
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

static void usage(const char *argv0)
{
	printf("Usage: %s [--tty | -root | -window-id ID | --wayland] [options]\n"
	       "  --tty             termbox2 fullscreen (testing, Ctrl-C exits)\n"
#ifdef HAVE_X11
	       "  -root             X11 fullscreen standalone lock\n"
	       "  -window-id W      X11 preview into window W\n"
#endif
#ifdef HAVE_WAYLAND
	       "  --wayland         Wayland fullscreen lock (ext-session-lock)\n"
#endif
	       "  --delegate        ask the desktop native locker to lock "
	       "(GNOME/loginctl)\n"
	       "  --consolefont P   console .psf(.gz) to blit "
	       "(default: console font, else built-in 8x16)\n"
	       "  --session NAME    session label shown in the box "
	       "(default: xfce)\n"
	       "  --poweroff-cmd P  executable used by F1 instead of built-ins\n"
	       "  --reboot-cmd P    executable used by F2 instead of built-ins\n"
	       "  --dump-ppm F [WxH] render the lock screen to a PPM file\n"
	       "                    and exit (self-test, no display needed)\n",
	       argv0);
}


int main(int argc, char *argv[])
{
	bool use_tty = false;
	bool use_root = false;
	bool use_wayland = false;
	bool use_delegate = false;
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
			if (end == argv[i] || *end != '\0' || wid == 0) {
				fprintf(stderr,
					PROGRAM_NAME ": invalid window id\n");
				return EXIT_FAILURE;
			}
			backend_forced = true;
		} else if (strcmp(argv[i], "--wayland") == 0) {
			use_wayland = true;
			backend_forced = true;
		} else if (strcmp(argv[i], "--delegate") == 0) {
			use_delegate = true;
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
		} else if (strcmp(argv[i], "--poweroff-cmd") == 0 ||
			   strcmp(argv[i], "--reboot-cmd") == 0) {
			bool poweroff = strcmp(argv[i], "--poweroff-cmd") == 0;

			if (i + 1 >= argc) {
				fprintf(stderr,
					PROGRAM_NAME ": %s requires PATH\n",
					argv[i]);
				return EXIT_FAILURE;
			}
			if (argv[i + 1][0] == '\0') {
				fprintf(stderr,
					PROGRAM_NAME ": %s PATH is empty\n",
					argv[i]);
				return EXIT_FAILURE;
			}
			if (poweroff)
				g_poweroff_cmd = argv[++i];
			else
				g_reboot_cmd = argv[++i];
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

	if (use_delegate) {
		if (use_tty || use_root || use_wayland || wid != 0) {
			fprintf(stderr, PROGRAM_NAME ": --delegate cannot be "
				"combined with other backend options\n");
			return EXIT_FAILURE;
		}
		return native_lock_delegate() ? EXIT_SUCCESS : EXIT_FAILURE;
	}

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
	if (wid != 0 || use_root) {
#ifdef HAVE_X11
		if (wid != 0)
			return run_x11_preview(wid);
		return run_x11_root();
#else
		fprintf(stderr,
			PROGRAM_NAME ": built without X11 support\n");
		return EXIT_FAILURE;
#endif
	}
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
#ifdef HAVE_X11
	return run_x11_root();
#else
	fprintf(stderr,
		PROGRAM_NAME ": no display backend available "
		"(built without X11 and WAYLAND_DISPLAY is unset)\n");
	return EXIT_FAILURE;
#endif
}
