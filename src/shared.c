/*
 * ly-screensaver shared core. See shared.h.
 *
 * SPDX-License-Identifier: GPL-2.0-only
 */

#include "shared.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <pwd.h>
#include <security/pam_appl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>
#include <zlib.h>

/* Box glyph order: H V UL UR LL LR. */
const uint32_t box_cps[6] = {
	0x2500, 0x2502, 0x250C, 0x2510, 0x2514, 0x2518
};

/* Securely erase a password buffer. */
static void password_wipe(saver_state_t *st)
{
	volatile char *p = (volatile char *)st->password;
	for (size_t i = 0; i < sizeof(st->password); i++)
		p[i] = '\0';
	st->password_len = 0;
}

void format_row(char *buf, const char *label, const char *value)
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

void state_init(saver_state_t *st)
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

void state_release(saver_state_t *st)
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

bool authenticate(saver_state_t *st)
{
	if (pam_try_service("ly-screensaver", st) == PAM_SUCCESS)
		return true;
	return pam_try_service("login", st) == PAM_SUCCESS;
}

/* Run argv[0] (looked up in PATH), discarding its output. Returns true
 * only when it exits 0. */
static bool run_silent(char *const argv[])
{
	pid_t pid = fork();
	int status;

	if (pid < 0)
		return false;
	if (pid == 0) {
		int devnull = open("/dev/null", O_RDWR);

		if (devnull >= 0) {
			(void)dup2(devnull, STDIN_FILENO);
			(void)dup2(devnull, STDOUT_FILENO);
			(void)dup2(devnull, STDERR_FILENO);
			if (devnull > STDERR_FILENO)
				close(devnull);
		}
		execvp(argv[0], argv);
		_exit(127);
	}
	while (waitpid(pid, &status, 0) < 0) {
		if (errno != EINTR)
			return false;
	}
	return WIFEXITED(status) && WEXITSTATUS(status) == 0;
}

static long read_long_file(const char *path)
{
	FILE *fp = fopen(path, "r");
	long value = -1;

	if (fp == NULL)
		return -1;
	if (fscanf(fp, "%ld", &value) != 1)
		value = -1;
	fclose(fp);
	return value;
}

/* Fallback when brightnessctl is not installed: step the first usable
 * /sys/class/backlight device by 10% of its maximum. */
static bool sysfs_brightness_step(bool up)
{
	DIR *dir = opendir("/sys/class/backlight");
	struct dirent *ent;
	bool ok = false;

	if (dir == NULL)
		return false;
	while (!ok && (ent = readdir(dir)) != NULL) {
		char path[512];
		long maximum, current, step, next;
		FILE *fp;

		if (ent->d_name[0] == '.')
			continue;
		(void)snprintf(path, sizeof(path),
			       "/sys/class/backlight/%s/max_brightness",
			       ent->d_name);
		maximum = read_long_file(path);
		if (maximum <= 0)
			continue;
		(void)snprintf(path, sizeof(path),
			       "/sys/class/backlight/%s/brightness",
			       ent->d_name);
		current = read_long_file(path);
		if (current < 0)
			continue;
		step = maximum / 10;
		if (step < 1)
			step = 1;
		next = up ? current + step : current - step;
		if (next < 1)
			next = 1;
		if (next > maximum)
			next = maximum;
		fp = fopen(path, "w");
		if (fp != NULL) {
			int rc = fprintf(fp, "%ld\n", next);

			if (fclose(fp) == 0 && rc > 0)
				ok = true;
		}
	}
	closedir(dir);
	return ok;
}

static bool change_brightness(bool up)
{
	char *const argv[] = {
		"brightnessctl", "-q", "-n", "s",
		up ? "+10%" : "10%-", NULL
	};

	if (run_silent(argv))
		return true;
	return sysfs_brightness_step(up);
}

static bool run_power_action(bool reboot)
{
	if (reboot) {
		char *const sc[] = { "systemctl", "--no-ask-password",
				     "reboot", NULL };
		char *const lc[] = { "loginctl", "reboot", NULL };
		char *const sd[] = { "shutdown", "-r", "now", NULL };

		if (run_silent(sc))
			return true;
		if (run_silent(lc))
			return true;
		return run_silent(sd);
	} else {
		char *const sc[] = { "systemctl", "--no-ask-password",
				     "poweroff", NULL };
		char *const lc[] = { "loginctl", "poweroff", NULL };
		char *const sd[] = { "shutdown", "-h", "now", NULL };

		if (run_silent(sc))
			return true;
		if (run_silent(lc))
			return true;
		return run_silent(sd);
	}
}

bool locker_keypress(saver_state_t *st, uint32_t keysym, uint32_t ch)
{
	if (keysym == LK_RETURN || keysym == LK_KP_ENTER) {
		if (authenticate(st))
			return true;
		st->error = "authentication error";
	} else if (keysym == LK_BACKSPACE) {
		if (st->password_len > 0) {
			st->password[--st->password_len] = '\0';
			st->error = NULL;
		}
	} else if (keysym == LK_ESCAPE) {
		st->error = NULL;
	} else if (keysym == LK_F7) {
		st->show_password = !st->show_password;
	} else if (keysym == LK_F1) {
		if (!run_power_action(false))
			st->error = "failed to shut down";
	} else if (keysym == LK_F2) {
		if (!run_power_action(true))
			st->error = "failed to reboot";
	} else if (keysym == LK_F5 || keysym == LK_F6) {
		if (change_brightness(keysym == LK_F6))
			st->error = NULL;
		else
			st->error = "failed to change brightness";
	} else if (ch >= 32 && ch < 127) {
		if (st->password_len < MAX_PASSWORD) {
			st->password[st->password_len++] = (char)ch;
			st->password[st->password_len] = '\0';
			st->error = NULL;
		}
	}
	return false;
}

/* Copy text padded/truncated to width cells. */
void pad_copy(char *buf, size_t width, const char *text)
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

void psf_free(psf_t *f)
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
int psf_load(psf_t *f, const char *path)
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

int console_font_path(char *buf, size_t len)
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

/* --- software rendering into XRGB8888 (backend-neutral) --- */

#define SW_WHITE 0x00ffffffu
#define SW_RED 0x00ff0000u

static void sw_cell(uint32_t *px, int width, int height, int x, int y,
		    const psf_t *font, uint32_t glyph, uint32_t color)
{
	const uint8_t *g;

	if (glyph >= font->nglyphs || glyph >= 512)
		glyph = '?'; /* ASCII fallback, always present */
	g = font->glyphs + (size_t)glyph * font->charsize;
	for (uint32_t row = 0; row < CELL_H; row++) {
		uint8_t bits = g[row];

		for (uint32_t col = 0; col < CELL_W; col++) {
			int xx = x + (int)col, yy = y + (int)row;

			if (xx < 0 || yy < 0 || xx >= width || yy >= height)
				continue;
			if ((bits & (uint8_t)(0x80 >> col)) != 0)
				px[(size_t)yy * (size_t)width +
				   (size_t)xx] = color;
		}
	}
}

static void sw_text(uint32_t *px, int width, int height, const psf_t *font,
		    const char *text, size_t len, int x, int y, uint32_t color)
{
	for (size_t i = 0; i < len; i++) {
		uint8_t c = (uint8_t)text[i];
		uint32_t glyph = c < 32 || c > 126 ? (uint32_t)'?' : c;

		sw_cell(px, width, height, x + (int)i * CELL_W, y, font,
			glyph, color);
	}
}

/* kind: 0 H, 1 V, 2 UL, 3 UR, 4 LL, 5 LR */
static void sw_box_cell(uint32_t *px, int width, int height,
			const psf_t *font, int kind, int x, int y)
{
	static const char ascii[6] = { '-', '|', '+', '+', '+', '+' };

	if (font->ascii_box)
		sw_text(px, width, height, font, &ascii[kind], 1, x, y,
			SW_WHITE);
	else
		sw_cell(px, width, height, x, y, font,
			(uint32_t)font->box[kind], SW_WHITE);
}

void sw_render(const saver_state_t *st, const psf_t *font, uint32_t *px,
	       int width, int height)
{
	char line[CONTENT_W + 1];
	char masked[MAX_PASSWORD + 1];
	char ver[64];
	int cols = width / CELL_W;
	int rows = height / CELL_H;
	/* ly centers the inner box; borders extend one cell beyond it. */
	int bx = (width - INNER_W * CELL_W) / 2;
	int by = (height - INNER_H * CELL_H) / 2;
	int r;
	static const char hints[] =
		"F1 shutdown F2 reboot F6 increase brightness "
		"F5 decrease brightness F7 toggle password";

	for (int i = 0; i < width * height; i++)
		px[i] = 0;

	if (bx < CELL_W)
		bx = CELL_W;
	if (by < CELL_H)
		by = CELL_H;

	/* Top/bottom edges with corners. */
	sw_box_cell(px, width, height, font, 2, bx - CELL_W, by - CELL_H);
	for (int x = 0; x < INNER_W; x++)
		sw_box_cell(px, width, height, font, 0, bx + x * CELL_W,
			    by - CELL_H);
	sw_box_cell(px, width, height, font, 3, bx + INNER_W * CELL_W,
		    by - CELL_H);
	for (int y = 0; y < INNER_H; y++) {
		sw_box_cell(px, width, height, font, 1, bx - CELL_W,
			    by + y * CELL_H);
		sw_box_cell(px, width, height, font, 1,
			    bx + INNER_W * CELL_W, by + y * CELL_H);
	}
	sw_box_cell(px, width, height, font, 4, bx - CELL_W,
		    by + INNER_H * CELL_H);
	for (int x = 0; x < INNER_W; x++)
		sw_box_cell(px, width, height, font, 0, bx + x * CELL_W,
			    by + INNER_H * CELL_H);
	sw_box_cell(px, width, height, font, 5, bx + INNER_W * CELL_W,
		    by + INNER_H * CELL_H);

	r = MARGIN_V;

	/* Row 0: hostname, replaced by the red error on failure. */
	if (st->error != NULL) {
		pad_copy(line, CONTENT_W, st->error);
		for (size_t i = 0; i < CONTENT_W; i++) {
			uint8_t c = (uint8_t)line[i];

			sw_cell(px, width, height,
				bx + MARGIN_H * CELL_W + (int)i * CELL_W,
				by + r * CELL_H, font,
				c < 32 || c > 126 ? (uint32_t)'?' : c,
				SW_RED);
		}
		r++;
	} else {
		pad_copy(line, CONTENT_W, st->hostname);
		sw_text(px, width, height, font, line, CONTENT_W,
			bx + MARGIN_H * CELL_W, by + r * CELL_H, SW_WHITE);
		r++;
	}

	/* Row 1: session. Row 2: login. */
	format_row(line, "x11", st->session);
	sw_text(px, width, height, font, line, CONTENT_W,
		bx + MARGIN_H * CELL_W, by + r * CELL_H, SW_WHITE);
	r++;
	format_row(line, "login", st->login);
	sw_text(px, width, height, font, line, CONTENT_W,
		bx + MARGIN_H * CELL_W, by + r * CELL_H, SW_WHITE);
	r++;

	/* Row 3: password with asterisk mask. Rows 4-6 stay blank. */
	if (st->show_password) {
		format_row(line, "password", st->password);
	} else {
		for (size_t i = 0; i < st->password_len; i++)
			masked[i] = '*';
		masked[st->password_len] = '\0';
		format_row(line, "password", masked);
	}
	sw_text(px, width, height, font, line, CONTENT_W,
		bx + MARGIN_H * CELL_W, by + r * CELL_H, SW_WHITE);
	{
		/* Hardware-cursor equivalent: solid block after input. */
		int cx = bx + (MARGIN_H + LABELS_MAX + 1 +
			       (int)st->password_len) * CELL_W;
		int cy = by + r * CELL_H;

		if (cx < bx + (MARGIN_H + CONTENT_W) * CELL_W) {
			for (int yy = 0; yy < CELL_H; yy++) {
				for (int xx = 0; xx < CELL_W; xx++) {
					int pxx = cx + xx, pyy = cy + yy;

					if (pxx < width && pyy < height)
						px[(size_t)pyy *
						   (size_t)width +
						   (size_t)pxx] = SW_WHITE;
				}
			}
		}
	}

	/* Corners, exactly like ly: hints top-left, version bottom-left. */
	if (cols > 0) {
		size_t n = sizeof(hints) - 1;

		if (n > (size_t)cols)
			n = (size_t)cols;
		sw_text(px, width, height, font, hints, n, 0, 0, SW_WHITE);
	}
	if (rows > 0) {
		snprintf(ver, sizeof(ver), "%s %s", PROGRAM_NAME,
			 PROGRAM_VERSION);
		sw_text(px, width, height, font, ver, strlen(ver), 0,
			(rows - 1) * CELL_H, SW_WHITE);
	}
}
