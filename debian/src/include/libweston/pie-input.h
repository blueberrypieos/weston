/* SPDX-License-Identifier: BSD-2-Clause
 * Copyright (c) 2026 The Blueberry Pie OS Authors
 */
#ifndef WESTON_PIE_INPUT_H
#define WESTON_PIE_INPUT_H
#include <libweston/libweston.h>
#include <sys/types.h>
struct weston_pie_identity { pid_t pid; uint32_t version; uint64_t unique; };
int weston_pie_input_open(struct weston_compositor *, const char *, int);
void weston_pie_input_close(struct weston_compositor *, int);
int weston_pie_input_start(struct weston_seat *);
bool weston_pie_input_switcher(struct weston_keyboard *, struct weston_keyboard_grab *);
bool weston_pie_input_event(struct weston_compositor *, unsigned, unsigned, int);
void weston_pie_input_focus(struct weston_compositor *, struct weston_pie_identity);
void weston_pie_input_default_focus(struct weston_compositor *, struct weston_surface *);
bool weston_pie_identity_pid(pid_t, struct weston_pie_identity *);
bool weston_pie_identity_client(struct wl_client *, struct weston_pie_identity *);
bool weston_pie_gamepad(int);
#endif
