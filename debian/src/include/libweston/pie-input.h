/* SPDX-License-Identifier: BSD-2-Clause
 * Copyright (c) 2026 The Blueberry Pie OS Authors
 */
#ifndef WESTON_PIE_INPUT_H
#define WESTON_PIE_INPUT_H
#include <libweston/libweston.h>
int weston_pie_input_open(struct weston_compositor *, const char *, int);
void weston_pie_input_close(struct weston_compositor *, int);
int weston_pie_input_start(struct weston_seat *);
bool weston_pie_input_switcher(struct weston_keyboard *, struct weston_keyboard_grab *);
bool weston_pie_input_event(struct weston_compositor *, unsigned, unsigned, int);
struct weston_surface *weston_pie_input_fallback(struct weston_seat *);
void weston_pie_input_grab_change(struct weston_seat *, bool);
void weston_pie_input_busy_cursor(struct weston_seat *, const struct weston_pointer_grab_interface *);
bool weston_pie_gamepad(int);
#endif
