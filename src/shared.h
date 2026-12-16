/*
 * ly-screensaver shared core: layout, state, PAM auth, PSF console
 * fonts, key handling and software rendering. Backend-neutral so the
 * TTY, X11 and Wayland frontends draw exactly the same screen.
 *
 * SPDX-License-Identifier: GPL-2.0-only
 */
#ifndef LY_SCREENSAVER_SHARED_H
#define LY_SCREENSAVER_SHARED_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>

#define PROGRAM_NAME "ly-screensaver"
#define PROGRAM_VERSION "0.5.0"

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

/* Glyph cells are always 8x16, exactly like ly on the console. */
#define CELL_W 8
#define CELL_H 16

/* Backend-neutral key values (same numbering as X11/XKB keysyms). */
#define LK_RETURN 0xff0d
#define LK_KP_ENTER 0xff8d
#define LK_BACKSPACE 0xff08
#define LK_ESCAPE 0xff1b
#define LK_F1 0xffbe
#define LK_F2 0xffbf
#define LK_F5 0xffc2
#define LK_F6 0xffc3
#define LK_F7 0xffc4

typedef struct {
	char login[MAX_LOGIN];
	char password[MAX_PASSWORD + 1];
	size_t password_len;
	bool show_password;
	char hostname[MAX_HOST];
	const char *session;
	const char *error;
	/* Asynchronous PAM authentication state (helper process + pipe). */
	pid_t auth_pid;
	int auth_fd;
	bool auth_pending;
} saver_state_t;

/* Set by argv parsing in main.c; read by backends/core. */
extern const char *g_consolefont;
extern const char *g_session;
extern char *g_poweroff_cmd;
extern char *g_reboot_cmd;

/* Blitted console glyphs are always 8x16 cells, exactly like ly. */
typedef struct {
	uint8_t *glyphs;    /* nglyphs * charsize bytes */
	uint32_t nglyphs;
	uint32_t charsize;  /* bytes per glyph */
	uint32_t gh;        /* glyph height in pixels (16) */
	int box[6];         /* glyph indices for U+2500,2502,250C,2510,2514,2518 */
	bool ascii_box;     /* no unicode box in font: use +-| like ly */
} psf_t;

/* Box glyph order: H V UL UR LL LR. */
extern const uint32_t box_cps[6];

void state_init(saver_state_t *st);
void state_release(saver_state_t *st);
bool authenticate(saver_state_t *st);

/* Left-align "label+value", pad/truncate to INPUT_LEN. buf: INPUT_LEN+1. */
void format_field(char *buf, const char *label, const char *value);

/*
 * One box content row: label padded to LABELS_MAX, one space, value
 * clipped to INPUT_LEN. Total CONTENT_W cells. buf: CONTENT_W+1.
 */
void format_row(char *buf, const char *label, const char *value);

/* Copy text padded/truncated to width cells. buf: width+1. */
void pad_copy(char *buf, size_t width, const char *text);

void psf_free(psf_t *f);

/*
 * Load a Linux console font (.psf/.psfu, plain or gzipped, or raw PSF
 * bytes from memory). PSF2 with a unicode table gives the real ┌─┐│└┘
 * glyphs; anything without a table uses ly's ASCII (+-|) fallback.
 * Only 8x16 glyph cells are accepted. Returns 0 on success.
 */
int psf_load(psf_t *f, const char *path);
int psf_load_mem(psf_t *f, const uint8_t *data, size_t len);

/* Resolve the console font ly uses (vconsole.conf + distro dirs). */
int console_font_path(char *buf, size_t len);

/*
 * Load the configured console font: --consolefont if set (must be
 * valid), otherwise vconsole.conf/distro fonts, otherwise the embedded
 * 8x16 fallback. Returns 0 on success.
 */
int console_font_load(psf_t *f);

/*
 * Feed one backend-neutral keypress into the locker state. keysym is an
 * LK_* value, ch a printable ASCII code (0 if none). Enter starts PAM
 * authentication asynchronously in a helper process; the UI loop must
 * poll locker_auth_fd() and call locker_auth_poll() when it is readable.
 * Keys are ignored while authenticating.
 */
void locker_keypress(saver_state_t *st, uint32_t keysym, uint32_t ch);

/*
 * Read end of the authentication result pipe, or -1 if no authentication
 * is pending. Poll it for POLLIN.
 */
int locker_auth_fd(const saver_state_t *st);

/*
 * Collect an authentication result when the fd is readable. Returns true
 * when authentication succeeded (caller should unlock and exit); returns
 * false while still pending or on failure (failure sets st->error).
 */
bool locker_auth_poll(saver_state_t *st);

/*
 * Ask the desktop's native locker to lock (GNOME ScreenSaver via gdbus,
 * or loginctl lock-session). Used only by explicit --delegate; the UI is
 * the desktop's, not ly-screensaver's. Returns true if a request succeeded.
 */
bool native_lock_delegate(void);

/*
 * Render the whole screen into a 32-bit XRGB8888 buffer (white =
 * 0x00ffffff, red = 0x00ff0000, black = 0). Used by the Wayland
 * backend and the --dump-ppm self-test.
 */
void sw_render(const saver_state_t *st, const psf_t *font, uint32_t *px,
	       int width, int height);

#endif /* LY_SCREENSAVER_SHARED_H */
