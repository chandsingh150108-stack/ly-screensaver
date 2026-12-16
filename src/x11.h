/*
 * Optional X11 backend (-root and -window-id preview).
 *
 * SPDX-License-Identifier: GPL-2.0-only
 */
#ifndef LY_SCREENSAVER_X11_H
#define LY_SCREENSAVER_X11_H

/* Fullscreen override-redirect lock window on the default screen. */
int run_x11_root(void);

/* Draw into an existing X11 window (preview/testing). */
int run_x11_preview(unsigned long window_id);

#endif /* LY_SCREENSAVER_X11_H */
