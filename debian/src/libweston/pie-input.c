/* SPDX-License-Identifier: BSD-2-Clause
 * Copyright (c) 2026 The Blueberry Pie OS Authors
 */
#include "config.h"
#include <libweston/pie-input.h>
#include <libweston/desktop.h>
#include <libweston/shell-utils.h>
#include "backend.h"
#include "libweston-internal.h"
#include "shared/timespec-util.h"
#include <math.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/ioctl.h>
#include <sys/proc_info_private.h>
#include <dev/evdev/input.h>
#include <bsm/libbsm.h>
#include <libproc.h>
#include <glob.h>
#include <errno.h>
#include <fcntl.h>
#include <unistd.h>
#include <stdlib.h>
#include <string.h>

#ifndef EVIOCPIECLAIM
struct evdev_pie_focus { int32_t pid; uint32_t pidversion; };
#define EVDEV_PIE_KEY_BYTES ((KEY_CNT + 7) / 8)
#define EVIOCPIECLAIM _IOW(EVDEV_IOC_MAGIC, 0xd0, int)
#define EVIOCPIEFOCUS _IOW(EVDEV_IOC_MAGIC, 0xd1, struct evdev_pie_focus)
#define EVIOCPIERESERVE _IOW(EVDEV_IOC_MAGIC, 0xd2, uint8_t[EVDEV_PIE_KEY_BYTES])
#endif

struct pad_pointer {
	int x, y, hat_x, hat_y;
	int stick_step;
	bool left, right, up, down, south, east, tl, tr;
	int64_t started, last, scroll;
};

struct pie_device {
	struct wl_list link;
	struct weston_pie_input *input;
	int fd;
	char *path;
	bool owned, gated;
	bool has_mode, select, start, dropped;
	struct pad_pointer pad;
	struct wl_event_source *tick;
	struct wl_event_source *source;
};
struct weston_pie_input {
	struct weston_compositor *compositor;
	struct wl_list devices;
	struct wl_listener destroy;
	struct wl_event_source *scan;
	struct weston_pie_identity focus;
	bool ungated_logged;
	struct weston_seat *seat;
	struct wl_event_source *mode_timer;
	struct pie_device *mode_device;
	struct timespec mode_start;
	bool mode_down;
	bool opening_switcher;
	unsigned button_depth;
	bool reset_pending;
	struct weston_keyboard_grab *switcher;
};

WL_EXPORT bool
weston_pie_identity_pid(pid_t pid, struct weston_pie_identity *out)
{
	struct proc_uniqidentifierinfo info;
	if (pid <= 0 || proc_pidinfo(pid, PROC_PIDUNIQIDENTIFIERINFO, 0,
		&info, sizeof info) != sizeof info)
		return false;
	*out = (struct weston_pie_identity){ pid, (uint32_t)info.p_idversion, info.p_uniqueid };
	return true;
}

WL_EXPORT bool
weston_pie_identity_client(struct wl_client *client, struct weston_pie_identity *out)
{
	audit_token_t token;
	socklen_t len = sizeof token;
	pid_t pid;
	static bool fallback_logged;
	*out = (struct weston_pie_identity){0};
	if (getsockopt(wl_client_get_fd(client), SOL_LOCAL, LOCAL_PEERTOKEN,
		&token, &len) == 0 && len == sizeof token) {
		*out = (struct weston_pie_identity){ audit_token_to_pid(token),
			(uint32_t)audit_token_to_pidversion(token) };
		struct weston_pie_identity current;
		if (!weston_pie_identity_pid(out->pid, &current) || current.version != out->version) {
			*out = (struct weston_pie_identity){0};
			return false;
		}
		out->unique = current.unique;
		return out->pid > 0;
	}
	wl_client_get_credentials(client, &pid, NULL, NULL);
	if (!fallback_logged) {
		weston_log("pie-input: peer token unavailable; using proc_pidinfo for pid=%d\n", pid);
		fallback_logged = true;
	}
	return weston_pie_identity_pid(pid, out);
}

WL_EXPORT bool
weston_pie_gamepad(int fd)
{
	uint8_t keys[(KEY_CNT + 7) / 8] = {0};
	uint8_t axes[(ABS_CNT + 7) / 8] = {0};
#define BIT(a, b) ((a)[(b) / 8] & (1u << ((b) % 8)))
	if (ioctl(fd, EVIOCGBIT(EV_KEY, sizeof keys), keys) < 0)
		return false;
	if (BIT(keys, BTN_SOUTH))
		return true;
	ioctl(fd, EVIOCGBIT(EV_ABS, sizeof axes), axes);
	return BIT(axes, ABS_X) && (BIT(keys, BTN_TL) || BIT(keys, BTN_START) || BIT(keys, BTN_MODE));
#undef BIT
}

static void
switcher_press(struct weston_pie_input *input, uint32_t key)
{
	struct weston_keyboard *kbd = weston_seat_get_keyboard(input->seat);
	struct weston_key_event event;
	struct timespec now;

	if (!kbd || kbd->grab != input->switcher || !input->compositor->session_active)
		return;
	clock_gettime(CLOCK_MONOTONIC, &now);
	weston_compositor_wake(input->compositor);
	weston_key_event_init(&event, &now, input->seat, key,
			      WL_KEYBOARD_KEY_STATE_PRESSED, STATE_UPDATE_NONE);
	kbd->grab->interface->key(kbd->grab, &event);
}

static void
desktop_binding(struct weston_pie_input *input, uint32_t key)
{
	struct weston_seat *seat = input->seat;
	struct weston_keyboard *kbd = weston_seat_get_keyboard(seat);
	struct weston_keyboard_grab *previous;
	enum weston_keyboard_modifier saved = seat->modifier_state;
	enum weston_keyboard_modifier mod = input->compositor->pie_binding_modifier;
	struct weston_key_event event;
	struct timespec now;

	if (!kbd || !input->compositor->session_active)
		return;
	if (input->switcher) {
		if (key == KEY_TAB) {
			switcher_press(input, KEY_TAB);
			return;
		}
		switcher_press(input, KEY_ESC);
	}
	previous = kbd->grab;
	if (previous != &kbd->default_grab && previous != &kbd->input_method_grab)
		return;

	clock_gettime(CLOCK_MONOTONIC, &now);
	weston_compositor_wake(input->compositor);
	seat->modifier_state = mod;
	input->opening_switcher = key == KEY_TAB;
	weston_compositor_run_key_binding(input->compositor, kbd, &now, key,
					  WL_KEYBOARD_KEY_STATE_PRESSED);
	input->opening_switcher = false;
	if (kbd->grab != previous && kbd->grab != input->switcher) {
		kbd->grab->interface->cancel(kbd->grab);
		kbd->grab = previous;
	}
	if (kbd->grab != previous) {
		weston_key_event_init(&event, &now, seat, key,
				      WL_KEYBOARD_KEY_STATE_PRESSED, STATE_UPDATE_NONE);
		kbd->grab->interface->key(kbd->grab, &event);
	}
	if (kbd->grab != previous) {
		weston_key_event_init(&event, &now, seat, key,
				      WL_KEYBOARD_KEY_STATE_RELEASED, STATE_UPDATE_NONE);
		kbd->grab->interface->key(kbd->grab, &event);
	}
	seat->modifier_state = saved & ~mod;
	if (kbd->grab != previous && kbd->grab != &kbd->default_grab &&
	    kbd->grab != &kbd->input_method_grab)
		kbd->grab->interface->modifiers(kbd->grab,
			wl_display_next_serial(input->compositor->wl_display),
			kbd->modifiers.mods_depressed, kbd->modifiers.mods_latched,
			kbd->modifiers.mods_locked, kbd->modifiers.group);
	seat->modifier_state = saved;
}

static void
cancel_mode(struct weston_pie_input *input)
{
	if (input->mode_down)
		wl_event_source_timer_update(input->mode_timer, 0);
	input->mode_down = false;
	input->mode_device = NULL;
}

static int
mode_timeout(void *data)
{
	struct weston_pie_input *input = data;

	if (input->mode_down) {
		struct timespec now;
		clock_gettime(CLOCK_MONOTONIC, &now);
		int64_t remaining = 1000 - timespec_sub_to_msec(&now, &input->mode_start);
		if (remaining > 0) {
			wl_event_source_timer_update(input->mode_timer, remaining);
			return 0;
		}
		cancel_mode(input);
		desktop_binding(input, KEY_K);
	}
	return 0;
}

static void
mode_event(struct weston_pie_input *input, struct pie_device *d, int value)
{
	struct timespec now;

	if (!input->mode_timer)
		return;
	if (!input->compositor->session_active) {
		cancel_mode(input);
		return;
	}
	clock_gettime(CLOCK_MONOTONIC, &now);
	if (value == 1 && !input->mode_down) {
		input->mode_down = true;
		input->mode_device = d;
		input->mode_start = now;
		wl_event_source_timer_update(input->mode_timer, 1000);
	} else if (value == 0 && input->mode_down && input->mode_device == d) {
		cancel_mode(input);
		desktop_binding(input, timespec_sub_to_msec(&now, &input->mode_start)
				< 1000 ? KEY_TAB : KEY_K);
	}
}

static bool
pointer_paused(struct weston_pie_input *input)
{
	struct weston_keyboard *kbd = weston_seat_get_keyboard(input->seat);
	struct weston_desktop_surface *surface;

	if (!input->compositor->session_active ||
	    wl_list_empty(&input->compositor->output_list))
		return true;
	surface = kbd && kbd->focus ? weston_surface_get_desktop_surface(kbd->focus) : NULL;
	return surface && weston_desktop_surface_get_fullscreen(surface);
}

static void
pad_button(struct pie_device *d, uint32_t button, bool pressed)
{
	bool *state = button == BTN_LEFT ? &d->pad.south : &d->pad.east;
	struct weston_pointer_button_event event;
	struct timespec now;
	struct pie_device *other;

	if (*state == pressed)
		return;
	*state = pressed;
	wl_list_for_each(other, &d->input->devices, link) {
		if (other != d && (button == BTN_LEFT ? other->pad.south : other->pad.east))
			return;
	}
	clock_gettime(CLOCK_MONOTONIC, &now);
	weston_pointer_button_event_init(&event, &now, d->input->seat, button,
			pressed ? WL_POINTER_BUTTON_STATE_PRESSED : WL_POINTER_BUTTON_STATE_RELEASED);
	notify_button(&event);
	notify_pointer_frame(d->input->seat);
}

static void
pad_reset(struct pie_device *d)
{
	pad_button(d, BTN_LEFT, false);
	pad_button(d, BTN_RIGHT, false);
	d->pad = (struct pad_pointer){0};
	wl_event_source_timer_update(d->tick, 0);
}

static void
reset_gamepads(struct weston_pie_input *input)
{
	struct pie_device *d;

	if (input->button_depth) {
		input->reset_pending = true;
		return;
	}
	input->reset_pending = false;
	wl_list_for_each(d, &input->devices, link)
		if (d->tick) pad_reset(d);
}

void
weston_pie_input_button_dispatch(struct weston_pie_input *input, bool begin)
{
	if (begin)
		input->button_depth++;
	else if (!--input->button_depth && input->reset_pending)
		reset_gamepads(input);
}

WL_EXPORT bool
weston_pie_input_switcher(struct weston_keyboard *keyboard,
			  struct weston_keyboard_grab *grab)
{
	struct weston_pie_input *input = keyboard->seat->compositor->pie_input;
	struct pie_device *d;

	keyboard->pie_switcher = grab;
	if (!input || keyboard->seat != input->seat)
		return false;
	cancel_mode(input);
	wl_list_for_each(d, &input->devices, link) {
		if (d->tick) {
			pad_reset(d);
			d->select = d->start = false;
		}
	}
	input->switcher = grab;
	return input->opening_switcher;
}

static void
switcher_stick_step(struct pie_device *d)
{
	wl_event_source_timer_update(d->tick, 250);
	switcher_press(d->input, d->pad.stick_step > 0 ? KEY_RIGHT : KEY_LEFT);
}

static void
switcher_pad_event(struct pie_device *d, const struct input_event *event)
{
	struct pad_pointer *pad = &d->pad;
	int value = event->value;
	int axis, step;

	if (event->type == EV_KEY) {
		if (value != 1)
			return;
		switch (event->code) {
		case BTN_DPAD_RIGHT:
		case BTN_DPAD_DOWN:
			switcher_press(d->input, KEY_RIGHT);
			break;
		case BTN_DPAD_LEFT:
		case BTN_DPAD_UP:
			switcher_press(d->input, KEY_LEFT);
			break;
		case BTN_SOUTH:
			switcher_press(d->input, KEY_ENTER);
			break;
		case BTN_EAST:
			switcher_press(d->input, KEY_ESC);
			break;
		}
		return;
	}

	if (event->code == ABS_HAT0X || event->code == ABS_HAT0Y) {
		int *hat = event->code == ABS_HAT0X ? &pad->hat_x : &pad->hat_y;

		if (value != *hat && value)
			switcher_press(d->input, value > 0 ? KEY_RIGHT : KEY_LEFT);
		*hat = value;
		return;
	}

	if (event->code == ABS_X)
		pad->x = value;
	else if (event->code == ABS_Y)
		pad->y = value;
	else
		return;

	axis = abs(pad->x) >= abs(pad->y) ? pad->x : pad->y;
	if (abs(axis) < 12000)
		step = 0;
	else if (abs(axis) >= 16384)
		step = axis > 0 ? 1 : -1;
	else
		return;
	if (step == pad->stick_step)
		return;
	pad->stick_step = step;
	if (step)
		switcher_stick_step(d);
	else
		wl_event_source_timer_update(d->tick, 0);
}

static double
stick_axis(int value)
{
	const int dead = 6000;
	if (value >= -dead && value <= dead)
		return 0;
	return (value > 0 ? value - dead : value + dead) / (32768.0 - dead);
}

static struct weston_coord
pad_direction(const struct pad_pointer *pad)
{
	double x = pad->right - pad->left, y = pad->down - pad->up;

	if (!x && !y) {
		x = pad->hat_x;
		y = pad->hat_y;
	}
	if (!x && !y) {
		x = stick_axis(pad->x);
		y = stick_axis(pad->y);
	}
	double length = fmax(1, hypot(x, y));
	return weston_coord(x / length, y / length);
}

static int
pad_tick(void *data)
{
	struct pie_device *d = data;
	struct pad_pointer *pad = &d->pad;
	struct weston_seat *seat = d->input->seat;
	struct weston_coord direction = pad_direction(pad);
	int scroll = pad->tr - pad->tl;
	struct timespec now;
	int64_t ms;
	bool frame = false;

	if (pointer_paused(d->input)) {
		pad_reset(d);
		return 0;
	}
	if (d->input->switcher) {
		if (pad->stick_step)
			switcher_stick_step(d);
		return 0;
	}
	clock_gettime(CLOCK_MONOTONIC, &now);
	ms = timespec_to_msec(&now);
	if (direction.x || direction.y) {
		struct weston_output *output = weston_shell_utils_get_focused_output(seat->compositor);
		struct weston_pointer_motion_event event;
		struct weston_coord delta;

		if (!output)
			output = weston_shell_utils_get_default_output(seat->compositor);
		double top = fmax(540, 0.8 * fmax(output->width, output->height));
		double ramp = fmin(1, (ms - pad->started) / 600.0);
		double step = (88 + (top - 88) * ramp) * fmin(50, ms - pad->last) / 1000;
		delta = weston_coord(direction.x * step, direction.y * step);
		weston_pointer_motion_event_init(&event, &now, seat,
				WESTON_POINTER_MOTION_REL | WESTON_POINTER_MOTION_REL_UNACCEL,
				NULL, &delta, &delta);
		notify_motion(&event);
		frame = true;
	}
	if (scroll && ms >= pad->scroll) {
		struct weston_pointer_axis_event event;
		notify_axis_source(seat, WL_POINTER_AXIS_SOURCE_WHEEL);
		weston_pointer_axis_event_init(&event, &now, seat,
				WL_POINTER_AXIS_VERTICAL_SCROLL, 10 * scroll, true, scroll);
		notify_axis(&event);
		pad->scroll = ms + (pad->scroll ? 90 : 320);
		frame = true;
	}
	if (frame)
		notify_pointer_frame(seat);
	pad->last = ms;
	if (direction.x || direction.y || scroll || pad->south || pad->east)
		wl_event_source_timer_update(d->tick, 16);
	return 0;
}

static void
pad_event(struct pie_device *d, const struct input_event *event)
{
	struct pad_pointer *pad = &d->pad;
	struct weston_coord before, after;
	int value = event->value;
	struct timespec now;

	if (event->type == EV_KEY) {
		if (value != 0 && value != 1)
			return;
		if (event->code == BTN_MODE) {
			mode_event(d->input, d, value);
			return;
		}
		if (event->code == BTN_SELECT || event->code == BTN_START) {
			bool chord = d->select && d->start;
			if (event->code == BTN_SELECT)
				d->select = value;
			else
				d->start = value;
			if (!d->has_mode && chord && !value)
				desktop_binding(d->input, KEY_TAB);
			return;
		}
	}
	if (pointer_paused(d->input)) {
		pad_reset(d);
		return;
	}
	if (d->input->switcher) {
		switcher_pad_event(d, event);
		return;
	}
	before = pad_direction(pad);
	if (event->type == EV_ABS) {
		switch (event->code) {
		case ABS_X: pad->x = value; break;
		case ABS_Y: pad->y = value; break;
		case ABS_HAT0X: pad->hat_x = value; break;
		case ABS_HAT0Y: pad->hat_y = value; break;
		default: return;
		}
	} else {
		switch (event->code) {
		case BTN_DPAD_LEFT: pad->left = value; break;
		case BTN_DPAD_RIGHT: pad->right = value; break;
		case BTN_DPAD_UP: pad->up = value; break;
		case BTN_DPAD_DOWN: pad->down = value; break;
		case BTN_SOUTH: pad_button(d, BTN_LEFT, value); break;
		case BTN_EAST: pad_button(d, BTN_RIGHT, value); break;
		case BTN_TL: pad->tl = value; pad->scroll = 0; break;
		case BTN_TR: pad->tr = value; pad->scroll = 0; break;
		default: return;
		}
	}
	after = pad_direction(pad);
	if ((after.x || after.y) && before.x * after.x + before.y * after.y <= 0) {
		clock_gettime(CLOCK_MONOTONIC, &now);
		pad->started = timespec_to_msec(&now);
		pad->last = pad->started - 16;
		pad_tick(d);
	} else if (event->type == EV_KEY && value) {
		pad_tick(d);
	}
}

static bool
pad_enable(struct pie_device *d)
{
	struct weston_pie_input *input = d->input;
	struct wl_event_loop *loop = wl_display_get_event_loop(input->compositor->wl_display);
	uint8_t keys[(KEY_CNT + 7) / 8] = {0};

	if (d->tick || !input->seat)
		return true;
	d->tick = wl_event_loop_add_timer(loop, pad_tick, d);
	if (!d->tick)
		return false;
	if (weston_seat_init_keyboard(input->seat, NULL) < 0)
		goto fail;
	if (weston_seat_init_pointer(input->seat) < 0) {
		weston_seat_release_keyboard(input->seat);
		goto fail;
	}
	if (ioctl(d->fd, EVIOCGBIT(EV_KEY, sizeof keys), keys) >= 0)
		d->has_mode = keys[BTN_MODE / 8] & (1u << (BTN_MODE % 8));
	return true;

fail:
	wl_event_source_remove(d->tick);
	d->tick = NULL;
	return false;
}

static void
pad_disable(struct pie_device *d)
{
	if (!d->tick)
		return;
	if (d->input->mode_device == d)
		cancel_mode(d->input);
	if (d->input->seat) {
		pad_reset(d);
		weston_seat_release_pointer(d->input->seat);
		weston_seat_release_keyboard(d->input->seat);
	}
	wl_event_source_remove(d->tick);
	d->tick = NULL;
	d->select = d->start = d->dropped = false;
}

static void
device_drop(struct pie_device *d, const char *reason)
{
	weston_log("pie-input: released path=%s fd=%d owner=%s reason=%s\n",
		d->path, d->fd, d->owned ? "gamepad" : "libseat", reason);
	pad_disable(d);
	if (d->source)
		wl_event_source_remove(d->source);
	if (d->owned)
		close(d->fd);
	wl_list_remove(&d->link);
	free(d->path);
	free(d);
}

static int
apply_focus(struct pie_device *d)
{
	if (!d->gated) return 0;
	struct evdev_pie_focus f = { d->input->focus.pid, d->input->focus.version };
	if (ioctl(d->fd, EVIOCPIEFOCUS, &f) == 0)
		return 0;
	weston_log("pie-input: focus failed path=%s pid=%d: %s\n", d->path, f.pid, strerror(errno));
	f = (struct evdev_pie_focus){0};
	ioctl(d->fd, EVIOCPIEFOCUS, &f);
	return -1;
}

static int
read_gamepad(int fd, uint32_t mask, void *data)
{
	struct pie_device *d = data;
	struct input_event events[32];
	ssize_t n;
	if (mask & (WL_EVENT_HANGUP | WL_EVENT_ERROR)) {
		device_drop(d, "disconnect");
		return 0;
	}
	while ((n = read(fd, events, sizeof events)) > 0) {
		for (size_t i = 0; i < (size_t)n / sizeof events[0]; i++) {
			struct input_event *e = &events[i];

			if (d->tick && e->type == EV_SYN) {
				if (e->code == SYN_DROPPED) {
					if (d->input->mode_device == d)
						cancel_mode(d->input);
					pad_reset(d);
					d->select = d->start = false;
					d->dropped = true;
				} else if (e->code == SYN_REPORT) {
					d->dropped = false;
				}
			}
			if (d->dropped || (e->type != EV_KEY && e->type != EV_ABS))
				continue;
			if (d->tick)
				pad_event(d, e);
		}
	}
	if (n == 0 || (n < 0 && errno != EAGAIN && errno != EINTR))
		device_drop(d, "read-end");
	return 0;
}

static void
destroy_input(struct wl_listener *listener, void *data)
{
	struct weston_pie_input *input = wl_container_of(listener, input, destroy);
	struct pie_device *d, *next;
	input->seat = NULL;
	if (input->scan)
		wl_event_source_remove(input->scan);
	wl_list_for_each_safe(d, next, &input->devices, link)
		device_drop(d, "shutdown");
	if (input->mode_timer)
		wl_event_source_remove(input->mode_timer);
	wl_list_remove(&input->destroy.link);
	input->compositor->pie_input = NULL;
	free(input);
}

static struct weston_pie_input *
get_input(struct weston_compositor *compositor)
{
	struct weston_pie_input *input = compositor->pie_input;
	if (input)
		return input;
	if (compositor->shutting_down)
		return NULL;
	input = calloc(1, sizeof *input);
	if (!input)
		return NULL;
	input->compositor = compositor;
	wl_list_init(&input->devices);
	input->destroy.notify = destroy_input;
	wl_signal_add(&compositor->destroy_signal, &input->destroy);
	compositor->pie_input = input;
	weston_log("pie-input: pidversion=LOCAL_PEERTOKEN/libbsm; proc_pidinfo fallback\n");
	return input;
}

static int
claim_device(struct weston_compositor *compositor, const char *path, int fd, bool owned)
{
	struct weston_pie_input *input;
	struct pie_device *d, *old, *next;
	uint8_t keys[EVDEV_PIE_KEY_BYTES] = {0};
	int claim = 1;
	if (strncmp(path, "/dev/input/event", 16) != 0)
		return 0;
	input = get_input(compositor);
	if (!input)
		return -1;
	wl_list_for_each_safe(old, next, &input->devices, link) {
		if (strcmp(old->path, path))
			continue;
		if (old->fd == fd || owned)
			return 0;
		if (old->owned)
			device_drop(old, "libseat-handoff");
	}
	bool gated = ioctl(fd, EVIOCPIECLAIM, &claim) == 0;
	if (!gated) {
		if (errno == ENOTTY || errno == EINVAL || (owned && errno == ENOTSUP)) {
			if (!input->ungated_logged) {
				weston_log("pie-input: kernel focus gating unavailable; direct evdev readers receive input regardless of focus\n");
				input->ungated_logged = true;
			}
		} else if (errno == ENOTSUP) {
			weston_log("pie-input: unclaimed touch path=%s\n", path);
			return 0;
		} else {
			weston_log("pie-input: claim failed path=%s: %s\n", path, strerror(errno));
			return -1;
		}
	}
	if (gated) {
		keys[KEY_ESC / 8] |= 1u << (KEY_ESC % 8);
		keys[BTN_MODE / 8] |= 1u << (BTN_MODE % 8);
		if (ioctl(fd, EVIOCPIERESERVE, keys) < 0) return -1;
	}
	d = calloc(1, sizeof *d);
	if (!d)
		return -1;
	d->path = strdup(path);
	d->fd = fd;
	d->input = input;
	d->owned = owned;
	d->gated = gated;
	if (!d->path) { free(d); return -1; }
	wl_list_insert(&input->devices, &d->link);
	apply_focus(d);
	weston_log("pie-input: opened path=%s fd=%d owner=%s gated=%u\n", path, fd,
		d->owned ? "gamepad" : "libseat", d->gated);
	return 0;
}

WL_EXPORT int
weston_pie_input_open(struct weston_compositor *compositor, const char *path, int fd)
{
	return claim_device(compositor, path, fd, false);
}

WL_EXPORT void
weston_pie_input_close(struct weston_compositor *compositor, int fd)
{
	struct pie_device *d, *next;
	if (!compositor->pie_input)
		return;
	wl_list_for_each_safe(d, next, &compositor->pie_input->devices, link)
		if (d->fd == fd)
			device_drop(d, "libseat-close");
}

static int
scan_gamepads(void *data)
{
	struct weston_pie_input *input = data;
	struct pie_device *d;
	glob_t paths = {0};
	glob("/dev/input/event*", 0, NULL, &paths);
	for (size_t i = 0; i < paths.gl_pathc; i++) {
		bool known = false;
		int fd;
		wl_list_for_each(d, &input->devices, link)
			if (!strcmp(d->path, paths.gl_pathv[i]))
				known = true;
		if (known)
			continue;
		fd = open(paths.gl_pathv[i], O_RDONLY | O_NONBLOCK | O_CLOEXEC);
		if (fd < 0)
			continue;
		if (!weston_pie_gamepad(fd) || claim_device(input->compositor, paths.gl_pathv[i], fd, true) < 0) {
			close(fd);
			continue;
		}
		bool found = false;
		wl_list_for_each(d, &input->devices, link)
			if (d->fd == fd) {
				found = true;
				d->source = wl_event_loop_add_fd(wl_display_get_event_loop(input->compositor->wl_display),
					fd, WL_EVENT_READABLE, read_gamepad, d);
				if (!d->source || !pad_enable(d))
					device_drop(d, "event-source-failed");
				break;
			}
		if (!found)
			close(fd);
	}
	globfree(&paths);
	wl_event_source_timer_update(input->scan, 2000);
	return 0;
}

WL_EXPORT int
weston_pie_input_start(struct weston_seat *seat)
{
	struct weston_compositor *compositor = seat->compositor;
	struct wl_event_loop *loop = wl_display_get_event_loop(compositor->wl_display);
	struct weston_pie_input *input = get_input(compositor);

	if (!input)
		return -1;
	input->seat = seat;
	input->mode_timer = wl_event_loop_add_timer(loop, mode_timeout, input);
	input->scan = wl_event_loop_add_timer(loop, scan_gamepads, input);
	if (!input->mode_timer || !input->scan)
		return -1;
	return wl_event_source_timer_update(input->scan, 1);
}

WL_EXPORT bool
weston_pie_input_event(struct weston_compositor *compositor, unsigned type, unsigned code, int value)
{
	struct weston_pie_input *input = compositor->pie_input;

	if (!input)
		return false;
	if (type == EV_KEY && code == BTN_MODE) {
		mode_event(input, NULL, value);
		return true;
	}
	return false;
}

WL_EXPORT void
weston_pie_input_focus(struct weston_compositor *compositor, struct weston_pie_identity focus)
{
	struct weston_pie_input *input = get_input(compositor);
	struct pie_device *d;
	if (!input)
		return;
	input->focus = focus;
	wl_list_for_each(d, &input->devices, link)
		apply_focus(d);
	weston_log("pie-input: focus pid=%d pidversion=%u\n", focus.pid, focus.version);
}

WL_EXPORT void
weston_pie_input_default_focus(struct weston_compositor *compositor, struct weston_surface *surface)
{
	struct weston_pie_identity focus = {0};
	if (compositor->state == WESTON_COMPOSITOR_OFFSCREEN)
		return;
	struct weston_desktop_surface *desktop =
		surface ? weston_surface_get_desktop_surface(surface) : NULL;
	if (desktop && weston_desktop_surface_get_fullscreen(desktop) && compositor->pie_input)
		reset_gamepads(compositor->pie_input);
	if (surface && surface->resource)
		weston_pie_identity_client(wl_resource_get_client(surface->resource), &focus);
	weston_pie_input_focus(compositor, focus);
}
