/*
 * Signal handling for the TTY, X11 and Wayland frontends.
 *
 * SPDX-License-Identifier: GPL-2.0-only
 */

#include "signals.h"

#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <string.h>
#include <unistd.h>

static int sig_pipe[2] = { -1, -1 };
static volatile sig_atomic_t sig_seen = 0;

static void on_signal(int sig)
{
	char c = (char)sig;

	sig_seen = 1;
	if (sig_pipe[1] >= 0) {
		ssize_t n = write(sig_pipe[1], &c, 1);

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

static void close_pipe(void)
{
	if (sig_pipe[0] >= 0)
		close(sig_pipe[0]);
	if (sig_pipe[1] >= 0)
		close(sig_pipe[1]);
	sig_pipe[0] = -1;
	sig_pipe[1] = -1;
}

int signals_install(void)
{
	struct sigaction sa;

	if (sig_pipe[0] >= 0 || sig_pipe[1] >= 0)
		return -1;
	if (pipe(sig_pipe) != 0)
		return -1;
	if (!set_cloexec(sig_pipe[0]) || !set_cloexec(sig_pipe[1]) ||
	    !set_nonblock(sig_pipe[0]) || !set_nonblock(sig_pipe[1])) {
		int saved = errno;

		close_pipe();
		errno = saved;
		return -1;
	}
	memset(&sa, 0, sizeof(sa));
	sa.sa_handler = on_signal;
	sigemptyset(&sa.sa_mask);
	sa.sa_flags = 0;
	if (sigaction(SIGTERM, &sa, NULL) != 0 ||
	    sigaction(SIGINT, &sa, NULL) != 0) {
		int saved = errno;

		close_pipe();
		errno = saved;
		return -1;
	}
	sig_seen = 0;
	return 0;
}

void signals_uninstall(void)
{
	struct sigaction sa;

	close_pipe();
	memset(&sa, 0, sizeof(sa));
	sa.sa_handler = SIG_DFL;
	sigemptyset(&sa.sa_mask);
	(void)sigaction(SIGTERM, &sa, NULL);
	(void)sigaction(SIGINT, &sa, NULL);
}

int signals_fd(void)
{
	return sig_pipe[0];
}

bool signals_pending(void)
{
	return sig_seen != 0;
}

void signals_drain(void)
{
	char buf[32];

	if (sig_pipe[0] < 0)
		return;
	for (;;) {
		ssize_t n = read(sig_pipe[0], buf, sizeof(buf));

		if (n > 0)
			continue;
		if (n < 0 && errno == EINTR)
			continue;
		break;
	}
}
