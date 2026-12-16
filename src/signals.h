/*
 * Signal handling for the TTY, X11 and Wayland frontends: a non-blocking
 * self-pipe so poll/select loops wake immediately on SIGTERM/SIGINT.
 *
 * SPDX-License-Identifier: GPL-2.0-only
 */
#ifndef LY_SCREENSAVER_SIGNALS_H
#define LY_SCREENSAVER_SIGNALS_H

#include <stdbool.h>

/* Create the self-pipe and install SIGTERM/SIGINT handlers. 0 on success. */
int signals_install(void);

/* Close the pipe and restore default signal dispositions. */
void signals_uninstall(void);

/* Read end of the self-pipe, or -1 when not installed. */
int signals_fd(void);

/* True once SIGTERM or SIGINT has been received. */
bool signals_pending(void);

/* Drain all pending bytes from the self-pipe without blocking. */
void signals_drain(void);

#endif /* LY_SCREENSAVER_SIGNALS_H */
