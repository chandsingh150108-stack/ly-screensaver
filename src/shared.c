/*
 * ly-screensaver shared core. See shared.h.
 *
 * SPDX-License-Identifier: GPL-2.0-only
 */

#include "shared.h"
#include "builtin_font.h"

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <pwd.h>
#include <security/pam_appl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include <zlib.h>

/* Box glyph order: H V UL UR LL LR. */
const uint32_t box_cps[6] = {
	0x2500, 0x2502, 0x250C, 0x2510, 0x2514, 0x2518
};

#define AUTH_TIMEOUT_SEC 30
#define CMD_TIMEOUT_MS 5000

static void auth_cancel(saver_state_t *st);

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
	st->auth_pid = -1;
	st->auth_fd = -1;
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
	auth_cancel(st);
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

/* Does a PAM service file exist in the standard Linux-PAM config dirs? */
static bool pam_service_exists(const char *service)
{
	static const char *const dirs[] = {
		"/etc/pam.d",
		"/usr/lib/pam.d",
		NULL,
	};
	char path[512];

	for (size_t i = 0; dirs[i] != NULL; i++) {
		int n = snprintf(path, sizeof(path), "%s/%s", dirs[i], service);

		if (n > 0 && (size_t)n < sizeof(path) && access(path, R_OK) == 0)
			return true;
	}
	return false;
}

bool authenticate(saver_state_t *st)
{
	/*
	 * Only fall back to the login stack when our own service is not
	 * installed. Falling back after PAM_AUTH_ERR would attempt a wrong
	 * password twice (doubling delay and failed-login accounting).
	 */
	if (pam_service_exists("ly-screensaver"))
		return pam_try_service("ly-screensaver", st) == PAM_SUCCESS;
	return pam_try_service("login", st) == PAM_SUCCESS;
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

static void auth_cancel(saver_state_t *st)
{
	int status;

	if (st->auth_fd >= 0) {
		close(st->auth_fd);
		st->auth_fd = -1;
	}
	if (st->auth_pid > 0) {
		(void)kill(st->auth_pid, SIGKILL);
		while (waitpid(st->auth_pid, &status, 0) < 0 &&
		       errno == EINTR)
			;
		st->auth_pid = -1;
	}
	st->auth_pending = false;
}

static bool auth_start(saver_state_t *st)
{
	int fds[2];
	pid_t pid;

	if (pipe(fds) != 0) {
		fprintf(stderr, PROGRAM_NAME ": cannot create auth pipe: %s\n",
			strerror(errno));
		st->error = "authentication error";
		return false;
	}
	if (!set_cloexec(fds[0]) || !set_cloexec(fds[1]) ||
	    !set_nonblock(fds[0])) {
		fprintf(stderr, PROGRAM_NAME ": cannot configure auth pipe: %s\n",
			strerror(errno));
		close(fds[0]);
		close(fds[1]);
		st->error = "authentication error";
		return false;
	}
	pid = fork();
	if (pid < 0) {
		fprintf(stderr, PROGRAM_NAME ": cannot fork authenticator: %s\n",
			strerror(errno));
		close(fds[0]);
		close(fds[1]);
		st->error = "authentication error";
		return false;
	}
	if (pid == 0) {
		char result = '0';
		bool ok;
		ssize_t n;

		close(fds[0]);
		signal(SIGINT, SIG_DFL);
		signal(SIGTERM, SIG_DFL);
		signal(SIGPIPE, SIG_DFL);
		signal(SIGWINCH, SIG_DFL);
		alarm(AUTH_TIMEOUT_SEC);
		ok = authenticate(st);
		password_wipe(st);
		if (ok)
			result = '1';
		do {
			n = write(fds[1], &result, 1);
		} while (n < 0 && errno == EINTR);
		close(fds[1]);
		_exit(0);
	}
	close(fds[1]);
	st->auth_pid = pid;
	st->auth_fd = fds[0];
	st->auth_pending = true;
	return true;
}

int locker_auth_fd(const saver_state_t *st)
{
	return st->auth_pending ? st->auth_fd : -1;
}

bool locker_auth_poll(saver_state_t *st)
{
	char result = '0';
	ssize_t n;
	bool success;
	int status;

	if (!st->auth_pending || st->auth_fd < 0)
		return false;
	do {
		n = read(st->auth_fd, &result, 1);
	} while (n < 0 && errno == EINTR);
	if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK))
		return false;
	success = n == 1 && result == '1';
	close(st->auth_fd);
	st->auth_fd = -1;
	if (st->auth_pid > 0) {
		while (waitpid(st->auth_pid, &status, 0) < 0 &&
		       errno == EINTR)
			;
		st->auth_pid = -1;
	}
	st->auth_pending = false;
	if (success)
		return true;
	st->error = "authentication error";
	return false;
}

struct cmd_result {
	bool ok;
	bool timed_out;
	int err;
	int status;
};

struct cmd_entry {
	const char *name;
	char *const *argv;
};

#define CMD_CHAIN_MAX 8

static long long monotonic_ms(void)
{
	struct timespec ts;

	if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0)
		return -1;
	return (long long)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static void sleep_ms(long ms)
{
	struct timespec ts;

	ts.tv_sec = ms / 1000;
	ts.tv_nsec = (ms % 1000) * 1000000L;
	while (nanosleep(&ts, &ts) != 0 && errno == EINTR)
		;
}

static void terminate_child(pid_t pid)
{
	int status;

	(void)kill(pid, SIGTERM);
	for (int i = 0; i < 20; i++) {
		pid_t r = waitpid(pid, &status, WNOHANG);

		if (r == pid || (r < 0 && errno != EINTR))
			return;
		sleep_ms(10);
	}
	(void)kill(pid, SIGKILL);
	while (waitpid(pid, &status, 0) < 0 && errno == EINTR)
		;
}

static void log_cmd_failure(const char *name, const struct cmd_result *res)
{
	if (res->timed_out)
		fprintf(stderr, PROGRAM_NAME ": %s timed out\n", name);
	else if (res->err != 0)
		fprintf(stderr, PROGRAM_NAME ": %s: %s\n", name,
			strerror(res->err));
	else if (WIFEXITED(res->status))
		fprintf(stderr, PROGRAM_NAME ": %s exited with status %d\n",
			name, WEXITSTATUS(res->status));
	else if (WIFSIGNALED(res->status))
		fprintf(stderr, PROGRAM_NAME ": %s killed by signal %d\n",
			name, WTERMSIG(res->status));
	else
		fprintf(stderr, PROGRAM_NAME ": %s failed\n", name);
}

/* Run argv[0] (looked up in PATH), discarding its output, with a timeout
 * so a stuck helper can never freeze the locked UI indefinitely. */
static struct cmd_result run_silent(char *const argv[], int timeout_ms)
{
	struct cmd_result res = { .ok = false, .timed_out = false,
				  .err = 0, .status = 0 };
	long long start;
	pid_t pid = fork();

	if (pid < 0) {
		res.err = errno;
		return res;
	}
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
	start = monotonic_ms();
	for (;;) {
		pid_t r = waitpid(pid, &res.status, WNOHANG);

		if (r == pid) {
			res.ok = WIFEXITED(res.status) &&
				 WEXITSTATUS(res.status) == 0;
			return res;
		}
		if (r < 0) {
			if (errno == EINTR)
				continue;
			res.err = errno;
			return res;
		}
		if (timeout_ms >= 0 && start >= 0) {
			long long now = monotonic_ms();

			if (now >= 0 && now - start >= timeout_ms) {
				res.timed_out = true;
				terminate_child(pid);
				return res;
			}
		}
		sleep_ms(5);
	}
}

static bool run_cmd_chain(const struct cmd_entry *entries, size_t count)
{
	struct cmd_result results[CMD_CHAIN_MAX];
	size_t n = count < CMD_CHAIN_MAX ? count : CMD_CHAIN_MAX;

	for (size_t i = 0; i < n; i++) {
		results[i] = run_silent(entries[i].argv, CMD_TIMEOUT_MS);
		if (results[i].ok)
			return true;
	}
	for (size_t i = 0; i < n; i++)
		log_cmd_failure(entries[i].name, &results[i]);
	return false;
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
	struct cmd_result res = run_silent(argv, CMD_TIMEOUT_MS);

	if (res.ok)
		return true;
	if (sysfs_brightness_step(up))
		return true;
	log_cmd_failure("brightnessctl", &res);
	fprintf(stderr, PROGRAM_NAME ": sysfs backlight fallback failed\n");
	return false;
}

static bool run_power_action(bool reboot)
{
	const char *action = reboot ? "reboot" : "poweroff";
	char *const custom_argv[] = {
		reboot ? g_reboot_cmd : g_poweroff_cmd, NULL
	};

	if (custom_argv[0] != NULL) {
		struct cmd_entry custom[] = {
			{ custom_argv[0], custom_argv }
		};

		if (run_cmd_chain(custom, 1))
			return true;
		fprintf(stderr, PROGRAM_NAME ": --%s-cmd failed; configure a "
			"working helper or clear it to use the built-in chain\n",
			action);
		return false;
	}
	{
		char *const sc[] = { "systemctl", "--no-ask-password",
				     reboot ? "reboot" : "poweroff", NULL };
		char *const lc[] = { "loginctl",
				     reboot ? "reboot" : "poweroff", NULL };
		char *const sd[] = { "shutdown", reboot ? "-r" : "-h",
				     "now", NULL };
		char *const init[] = { reboot ? "reboot" : "poweroff",
				       NULL };
		struct cmd_entry entries[] = {
			{ "systemctl", sc },
			{ "loginctl", lc },
			{ "shutdown", sd },
			{ action, init },
		};

		if (run_cmd_chain(entries,
				  sizeof(entries) / sizeof(entries[0])))
			return true;
	}
	fprintf(stderr, PROGRAM_NAME ": no unprivileged %s method worked; "
		"install/use elogind or loginctl, configure polkit/sudoers "
		"for the exact command, or pass --%s-cmd PATH\n",
		action, action);
	return false;
}

static bool ci_contains(const char *haystack, const char *needle)
{
	size_t nlen;

	if (haystack == NULL || needle == NULL)
		return false;
	nlen = strlen(needle);
	if (nlen == 0)
		return true;
	for (const char *p = haystack; *p != '\0'; p++) {
		size_t i = 0;

		while (i < nlen && p[i] != '\0' &&
		       tolower((unsigned char)p[i]) ==
		       tolower((unsigned char)needle[i]))
			i++;
		if (i == nlen)
			return true;
	}
	return false;
}

bool native_lock_delegate(void)
{
	char *const gnome_argv[] = {
		"gdbus", "call", "--session",
		"--dest", "org.gnome.ScreenSaver",
		"--object-path", "/org/gnome/ScreenSaver",
		"--method", "org.gnome.ScreenSaver.Lock",
		NULL
	};
	char *const loginctl_argv[] = { "loginctl", "lock-session", NULL };
	struct cmd_entry gnome = { "gdbus org.gnome.ScreenSaver.Lock",
				   gnome_argv };
	struct cmd_entry loginctl = { "loginctl lock-session", loginctl_argv };
	struct cmd_entry entries[2];
	const char *desktop = getenv("XDG_CURRENT_DESKTOP");
	const char *session = getenv("XDG_SESSION_DESKTOP");
	bool is_gnome = ci_contains(desktop, "gnome") ||
			ci_contains(session, "gnome");

	if (is_gnome) {
		entries[0] = gnome;
		entries[1] = loginctl;
	} else {
		entries[0] = loginctl;
		entries[1] = gnome;
	}
	if (run_cmd_chain(entries, 2))
		return true;
	fprintf(stderr, PROGRAM_NAME ": cannot invoke the desktop native "
		"lock; use its lock shortcut or `loginctl lock-session`\n");
	return false;
}

void locker_keypress(saver_state_t *st, uint32_t keysym, uint32_t ch)
{
	if (st->auth_pending)
		return;
	if (keysym == LK_RETURN || keysym == LK_KP_ENTER) {
		st->error = NULL;
		(void)auth_start(st);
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

static void psf_init(psf_t *f)
{
	memset(f, 0, sizeof(*f));
	for (size_t i = 0; i < 6; i++)
		f->box[i] = -1;
}

void psf_free(psf_t *f)
{
	free(f->glyphs);
	psf_init(f);
}

static int psf_parse(psf_t *f, const uint8_t *raw, size_t raw_len)
{
	bool have_table = false;
	const uint8_t *table = NULL;
	size_t table_len = 0;

	if (raw_len >= 32 && raw[0] == 0x72 && raw[1] == 0xB5 &&
	    raw[2] == 0x4A && raw[3] == 0x86) {
		uint32_t headersize = rd32le(raw + 8);
		uint32_t flags = rd32le(raw + 12);
		uint32_t width, bpr;
		size_t glyph_bytes;

		f->nglyphs = rd32le(raw + 16);
		f->charsize = rd32le(raw + 20);
		f->gh = rd32le(raw + 24);
		width = rd32le(raw + 28);
		if (width != 8 || f->gh != CELL_H ||
		    f->nglyphs == 0 || f->nglyphs > 512 ||
		    f->charsize == 0 || f->charsize > 1024) {
			return -1;
		}
		bpr = (width + 7) / 8;
		if (f->charsize < bpr * f->gh ||
		    headersize < 32 || headersize > raw_len) {
			return -1;
		}
		glyph_bytes = (size_t)f->nglyphs * f->charsize;
		if (glyph_bytes > raw_len - headersize)
			return -1;
		f->glyphs = malloc(glyph_bytes);
		if (f->glyphs == NULL)
			return -1;
		memcpy(f->glyphs, raw + headersize, glyph_bytes);
		if ((flags & 1) != 0) {
			have_table = true;
			table = raw + headersize + glyph_bytes;
			table_len = raw_len - (size_t)(table - raw);
		}
	} else if (raw_len >= 4 && raw[0] == 0x36 && raw[1] == 0x04) {
		uint32_t mode = raw[2];
		size_t glyph_bytes;

		f->nglyphs = (mode & 1) != 0 ? 512 : 256;
		f->charsize = raw[3];
		f->gh = f->charsize;
		if (f->charsize != CELL_H)
			return -1;
		glyph_bytes = (size_t)f->nglyphs * f->charsize;
		if (glyph_bytes > raw_len - 4)
			return -1;
		f->glyphs = malloc(glyph_bytes);
		if (f->glyphs == NULL)
			return -1;
		memcpy(f->glyphs, raw + 4, glyph_bytes);
	} else {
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

	f->ascii_box = f->box[0] < 0;
	return 0;
}

/*
 * Load a Linux console font from memory (.psf/.psfu bytes, uncompressed).
 */
int psf_load_mem(psf_t *f, const uint8_t *data, size_t len)
{
	if (f == NULL)
		return -1;
	psf_init(f);
	if (data == NULL)
		return -1;
	return psf_parse(f, data, len);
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
	int rc;

	if (f == NULL || path == NULL)
		return -1;
	psf_init(f);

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

	rc = psf_parse(f, raw, raw_len);
	free(raw);
	return rc;
}

static int font_in_dir(char *buf, size_t len, const char *dir,
		       const char *name)
{
	static const char *const exts[] = {
		".psfu.gz",
		".psf.gz",
		".gz",
		"",
		".psf",
		".psfu",
		NULL,
	};

	for (size_t e = 0; exts[e] != NULL; e++) {
		int n = snprintf(buf, len, "%s/%s%s", dir, name, exts[e]);

		if (n > 0 && (size_t)n < len && access(buf, R_OK) == 0)
			return 0;
	}
	return -1;
}

static int font_in_dirs(char *buf, size_t len, const char *name)
{
	static const char *const dirs[] = {
		"/usr/share/kbd/consolefonts",
		"/usr/share/consolefonts",
		"/usr/lib/kbd/consolefonts",
		NULL,
	};
	const char *env = getenv("LY_SCREENSAVER_FONT_DIRS");

	if (env != NULL) {
		const char *p = env;

		while (*p != '\0') {
			const char *end = strchr(p, ':');
			size_t dlen = end != NULL ? (size_t)(end - p) :
						    strlen(p);

			if (dlen > 0 && dlen < 256) {
				char dir[256];

				memcpy(dir, p, dlen);
				dir[dlen] = '\0';
				if (font_in_dir(buf, len, dir, name) == 0)
					return 0;
			}
			if (end == NULL)
				break;
			p = end + 1;
		}
		return -1;
	}

	for (size_t d = 0; dirs[d] != NULL; d++) {
		if (font_in_dir(buf, len, dirs[d], name) == 0)
			return 0;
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

/*
 * Load the configured console font: --consolefont if requested (must be
 * valid), otherwise vconsole.conf/distro fonts, otherwise the embedded
 * 8x16 fallback. Returns 0 on success.
 */
int console_font_load(psf_t *f)
{
	char path[512];

	if (g_consolefont != NULL)
		return psf_load(f, g_consolefont);
	if (console_font_path(path, sizeof(path)) == 0 &&
	    psf_load(f, path) == 0)
		return 0;
	return psf_load_mem(f, ly_builtin_font, ly_builtin_font_len);
}

/* --- software rendering into XRGB8888 (backend-neutral) --- */

#define SW_WHITE 0x00ffffffu
#define SW_RED 0x00ff0000u

static void sw_cell(uint32_t *px, int width, int height, int x, int y,
		    const psf_t *font, uint32_t glyph, uint32_t color)
{
	const uint8_t *g;

	if (font->glyphs == NULL || font->nglyphs == 0)
		return;
	if (glyph >= font->nglyphs || glyph >= 512) {
		glyph = (uint32_t)'?';
		if (glyph >= font->nglyphs)
			glyph = 0;
	}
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
