/* SPDX-License-Identifier: BSD-2-Clause
 * Copyright (c) 2026 The Blueberry Pie OS Authors
 */
#include "config.h"
#include <libweston/pie-input.h>
#include "pie-gamepad-v1-server-protocol.h"
#include <libweston/shell-utils.h>
#include "backend.h"
#include "launcher-impl.h"
#include "libweston-internal.h"
#include "shared/timespec-util.h"
#include <math.h>
#include <sys/ioctl.h>
#include <dev/evdev/input.h>
#include <glob.h>
#include <errno.h>
#include <fcntl.h>
#include <unistd.h>
#include <stdlib.h>
#include <string.h>

struct gamepad_seat {
	struct weston_pie_input *input;
	struct wl_resource *resource;
	struct wl_listener release;
};

struct gamepad {
	struct wl_list link;
	struct wl_resource *resource, *seat, *surface;
	int64_t enter_usec;
	uint8_t pressed[(KEY_CNT + 7) / 8];
	int32_t axis[ABS_CNT];
	uint32_t last_time;
	bool changed;
};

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
	bool owned;
	struct wl_list gamepads;
	char name[256];
	struct input_id id;
	uint8_t keys[(KEY_CNT + 7) / 8], down[(KEY_CNT + 7) / 8];
	uint8_t axes[(ABS_CNT + 7) / 8];
	struct input_absinfo abs[ABS_CNT];
	bool has_mode, chord, dropped;
	struct input_event pending;
	struct pad_pointer pad;
	struct wl_event_source *tick;
	struct wl_event_source *source;
};
struct weston_pie_input {
	struct weston_compositor *compositor;
	struct wl_list devices;
	struct wl_listener destroy;
	struct wl_event_source *scan;
	struct wl_global *manager;
	struct wl_list managers, seats;
	struct wl_listener session;
	struct wl_listener caps;
	struct weston_surface *fallback;
	struct wl_listener fallback_destroy, fallback_unmap;
	struct wl_resource *target, *surface;
	int64_t pointer_resume_usec;
	bool subscribed, suspended, grabbed, pointer_grabbed, opening_pad, pad_keyboard;
	const struct weston_pointer_grab_interface *pointer_grab, *busy_cursor;
	bool any_grab;
	unsigned grab_changes;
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

static void reset_gamepads(struct weston_pie_input *input);

static bool
pad_bit(const uint8_t *bits, unsigned code)
{
	return bits[code / 8] & (1u << (code % 8));
}

static void
pad_set_bit(uint8_t *bits, unsigned code, bool value)
{
	if (value)
		bits[code / 8] |= 1u << (code % 8);
	else
		bits[code / 8] &= ~(1u << (code % 8));
}

static int32_t
axis_rest(unsigned code, const struct input_absinfo *a)
{
	if (code == ABS_X || code == ABS_Y || code == ABS_RX || code == ABS_RY ||
	    (code >= ABS_HAT0X && code <= ABS_HAT3Y))
		return ((int64_t)a->minimum + a->maximum) / 2;
	return a->minimum;
}

static int32_t
axis_value(const struct input_absinfo *a, int32_t value)
{
	return value < a->minimum ? a->minimum :
		value > a->maximum ? a->maximum : value;
}

static bool
pad_snapshot(struct pie_device *d)
{
	if (ioctl(d->fd, EVIOCGKEY(sizeof d->down), d->down) < 0)
		return false;
	for (unsigned i = 0; i < ABS_CNT; i++) {
		struct input_absinfo a;

		if (!pad_bit(d->axes, i))
			continue;
		if (ioctl(d->fd, EVIOCGABS(i), &a) < 0 || a.minimum > a.maximum)
			return false;
		if (!d->tick)
			d->abs[i] = a;
		else
			d->abs[i].value = axis_value(&d->abs[i], a.value);
	}
	return true;
}

static void
pad_name(char *name)
{
	unsigned char *p = (unsigned char *)name;

	while (*p) {
		unsigned char *start = p;
		unsigned c = *p++;
		unsigned n;

		if (c < 0x80)
			continue;
		if (c < 0xc2 || c > 0xf4 ||
		    (c == 0xe0 && *p < 0xa0) || (c == 0xed && *p >= 0xa0) ||
		    (c == 0xf0 && *p < 0x90) || (c == 0xf4 && *p >= 0x90)) {
			*start = 0;
			return;
		}
		n = c < 0xe0 ? 1 : c < 0xf0 ? 2 : 3;
		while (n--) {
			if ((*p++ & 0xc0) != 0x80) {
				*start = 0;
				return;
			}
		}
	}
}

static bool
pad_describe(struct pie_device *d)
{
	if (ioctl(d->fd, EVIOCGID, &d->id) < 0 ||
	    ioctl(d->fd, EVIOCGBIT(EV_KEY, sizeof d->keys), d->keys) < 0 ||
	    ioctl(d->fd, EVIOCGBIT(EV_ABS, sizeof d->axes), d->axes) < 0)
		return false;
	if (ioctl(d->fd, EVIOCGNAME(sizeof d->name), d->name) < 0)
		d->name[0] = '\0';
	d->name[sizeof d->name - 1] = '\0';
	pad_name(d->name);
	d->has_mode = pad_bit(d->keys, BTN_MODE);
	pad_set_bit(d->keys, BTN_MODE, false);
	return pad_snapshot(d);
}

static void
gamepad_axes(struct pie_device *d, struct gamepad *pad, uint32_t time, bool entering)
{
	for (unsigned i = 0; i < ABS_CNT; i++) {
		const struct input_absinfo *a = &d->abs[i];
		int rest = axis_rest(i, a);

		if (!pad_bit(d->axes, i))
			continue;
		if (entering) {
			struct input_absinfo current;
			pad->axis[i] = axis_value(a, ioctl(d->fd, EVIOCGABS(i), &current) < 0 ?
						  a->value : current.value);
		}
		if (pad->axis[i] != rest)
			pie_gamepad_v1_send_axis(pad->resource, time, i,
						 entering ? pad->axis[i] : rest);
	}
	pie_gamepad_v1_send_frame(pad->resource, time);
	pad->changed = false;
}

static int64_t
gamepad_now(void)
{
	struct timespec now;

	clock_gettime(CLOCK_MONOTONIC, &now);
	return timespec_to_usec(&now);
}

static void
gamepad_flush(struct gamepad *pad, uint32_t time)
{
	if (pad->changed)
		pie_gamepad_v1_send_frame(pad->resource, time);
	pad->changed = false;
}

static void
gamepad_release(struct pie_device *d, struct gamepad *pad, int64_t usec)
{
	uint32_t time = usec / 1000;

	gamepad_flush(pad, pad->last_time);
	for (unsigned i = 0; i < KEY_CNT; i++)
		if (pad_bit(pad->pressed, i))
			pie_gamepad_v1_send_button(pad->resource, time, i,
						   PIE_GAMEPAD_V1_BUTTON_STATE_RELEASED);
	gamepad_axes(d, pad, time, false);
}

static void
gamepad_clear(struct gamepad *pad)
{
	pad->surface = NULL;
	pad->changed = false;
	memset(pad->pressed, 0, sizeof pad->pressed);
}

static void
gamepad_leave(struct pie_device *d, struct gamepad *pad, int64_t usec)
{
	if (!pad->surface)
		return;
	gamepad_release(d, pad, usec);
	pie_gamepad_v1_send_leave(pad->resource,
		wl_display_next_serial(d->input->compositor->wl_display), pad->surface);
	gamepad_clear(pad);
}

static void
gamepad_enter(struct pie_device *d, struct gamepad *pad, int64_t usec)
{
	struct wl_resource *surface = d->input->surface;

	if (pad->surface || !surface ||
	    wl_resource_get_client(surface) != wl_resource_get_client(pad->seat))
		return;
	pad->surface = surface;
	pad->enter_usec = usec;
	pie_gamepad_v1_send_enter(pad->resource,
		wl_display_next_serial(d->input->compositor->wl_display), surface);
	gamepad_axes(d, pad, usec / 1000, true);
}

static bool
gamepad_subscribed(struct weston_pie_input *input)
{
	struct wl_resource *seat;

	if (!input->target || input->pointer_grabbed || input->switcher)
		return false;
	wl_resource_for_each(seat, &input->seats)
		if (wl_resource_get_client(seat) == wl_resource_get_client(input->target))
			return true;
	return false;
}

static void
gamepad_update_pointer(struct weston_pie_input *input)
{
	bool was_subscribed = input->subscribed;

	input->subscribed = gamepad_subscribed(input);
	if (input->subscribed && !was_subscribed)
		reset_gamepads(input);
	else if (!input->subscribed && was_subscribed)
		input->pointer_resume_usec = gamepad_now();
}

static void
gamepad_set_focus(struct weston_pie_input *input, struct weston_surface *target, int64_t usec)
{
	struct wl_resource *surface;
	struct pie_device *d;
	struct gamepad *pad;

	input->target = target ? target->resource : NULL;
	surface = !input->suspended && !input->grabbed &&
		input->compositor->session_active ? input->target : NULL;
	if (input->surface != surface) {
		input->surface = surface;
		wl_list_for_each(d, &input->devices, link)
			wl_list_for_each(pad, &d->gamepads, link)
				gamepad_leave(d, pad, usec);
		wl_list_for_each(d, &input->devices, link)
			wl_list_for_each(pad, &d->gamepads, link)
				gamepad_enter(d, pad, usec);
	}
	gamepad_update_pointer(input);
}

static void
gamepad_focus(struct weston_pie_input *input)
{
	struct weston_keyboard *kbd = weston_seat_get_keyboard(input->seat);

	gamepad_set_focus(input, kbd ? kbd->focus : input->fallback, gamepad_now());
}

struct weston_pie_input *
weston_pie_input_for_seat(struct weston_seat *seat)
{
	struct weston_pie_input *input = seat->compositor->pie_input;

	return input && input->seat == seat ? input : NULL;
}

void
weston_pie_input_surface_destroyed(struct weston_seat *seat,
				   struct wl_resource *surface)
{
	struct weston_pie_input *input = weston_pie_input_for_seat(seat);
	struct pie_device *d;
	struct gamepad *pad;

	if (!input || input->target != surface)
		return;
	input->target = input->surface = NULL;
	wl_list_for_each(d, &input->devices, link)
		wl_list_for_each(pad, &d->gamepads, link)
			if (pad->surface == surface)
				gamepad_clear(pad);
	gamepad_update_pointer(input);
}

static void
clear_fallback(struct weston_pie_input *input)
{
	if (!input->fallback)
		return;
	wl_list_remove(&input->fallback_destroy.link);
	wl_list_remove(&input->fallback_unmap.link);
	input->fallback = NULL;
}

static void
fallback_destroyed(struct wl_listener *listener, void *data)
{
	struct weston_pie_input *input = wl_container_of(listener, input, fallback_destroy);

	clear_fallback(input);
	weston_pie_input_surface_destroyed(input->seat, data);
}

static void
fallback_unmapped(struct wl_listener *listener, void *data)
{
	struct weston_pie_input *input = wl_container_of(listener, input, fallback_unmap);

	clear_fallback(input);
	gamepad_focus(input);
}

static void
gamepad_caps(struct wl_listener *listener, void *data)
{
	struct weston_pie_input *input = wl_container_of(listener, input, caps);
	struct weston_surface *surface = input->fallback;

	if (surface && weston_seat_get_keyboard(input->seat)) {
		clear_fallback(input);
		weston_seat_set_keyboard_focus(input->seat, surface);
	}
}

WL_EXPORT struct weston_surface *
weston_pie_input_fallback(struct weston_seat *seat)
{
	struct weston_pie_input *input = weston_pie_input_for_seat(seat);

	return input ? input->fallback : NULL;
}

void
weston_pie_input_fallback_focus(struct weston_seat *seat, struct weston_surface *surface)
{
	struct weston_pie_input *input = weston_pie_input_for_seat(seat);

	if (!input || weston_seat_get_keyboard(seat))
		return;
	clear_fallback(input);
	if (surface && surface->resource) {
		input->fallback = surface;
		input->fallback_destroy.notify = fallback_destroyed;
		input->fallback_unmap.notify = fallback_unmapped;
		wl_resource_add_destroy_listener(surface->resource, &input->fallback_destroy);
		wl_signal_add(&surface->unmap_signal, &input->fallback_unmap);
	}
	gamepad_focus(input);
}

static void
gamepad_update_grab(struct weston_pie_input *input)
{
	bool pointer = input->pointer_grab && input->pointer_grab != input->busy_cursor;

	if (input->grab_changes ||
	    (input->grabbed == input->any_grab && input->pointer_grabbed == pointer))
		return;
	input->grabbed = input->any_grab;
	input->pointer_grabbed = pointer;
	gamepad_focus(input);
}

void
weston_pie_input_grab(struct weston_seat *seat, bool grabbed,
		      const struct weston_pointer_grab_interface *pointer)
{
	struct weston_pie_input *input = weston_pie_input_for_seat(seat);

	if (!input)
		return;
	input->any_grab = grabbed;
	input->pointer_grab = pointer;
	gamepad_update_grab(input);
}

WL_EXPORT void
weston_pie_input_grab_change(struct weston_seat *seat, bool begin)
{
	struct weston_pie_input *input = weston_pie_input_for_seat(seat);

	if (!input)
		return;
	if (begin)
		input->grab_changes++;
	else
		input->grab_changes--;
	gamepad_update_grab(input);
}

WL_EXPORT void
weston_pie_input_busy_cursor(struct weston_seat *seat,
			     const struct weston_pointer_grab_interface *interface)
{
	struct weston_pie_input *input = weston_pie_input_for_seat(seat);

	if (input)
		input->busy_cursor = interface;
}

static void
gamepad_destroy(struct wl_client *client, struct wl_resource *resource)
{
	wl_resource_destroy(resource);
}

static const struct pie_gamepad_v1_interface gamepad_impl = {
	.destroy = gamepad_destroy,
};

static void
gamepad_detach(struct wl_resource *resource)
{
	struct gamepad *pad = wl_resource_get_user_data(resource);
	if (!pad)
		return;
	wl_list_remove(&pad->link);
	wl_resource_set_user_data(resource, NULL);
	free(pad);
}

static void
gamepad_announce(struct pie_device *d, struct wl_resource *seat, int64_t usec)
{
	struct wl_client *client = wl_resource_get_client(seat);
	struct gamepad *pad = calloc(1, sizeof *pad);
	uint32_t codes[KEY_CNT];
	struct wl_array buttons = { .data = codes, .alloc = sizeof codes };

	if (!pad)
		goto fail;
	pad->resource = wl_resource_create(client, &pie_gamepad_v1_interface, 1, 0);
	if (!pad->resource) {
		free(pad);
		goto fail;
	}
	pad->seat = seat;
	wl_list_insert(&d->gamepads, &pad->link);
	wl_resource_set_implementation(pad->resource, &gamepad_impl, pad, gamepad_detach);
	pie_gamepad_seat_v1_send_gamepad(seat, pad->resource);
	pie_gamepad_v1_send_name(pad->resource, d->name);
	pie_gamepad_v1_send_id(pad->resource, d->id.bustype, d->id.vendor,
			       d->id.product, d->id.version);
	for (unsigned i = 0; i < KEY_CNT; i++) {
		if (pad_bit(d->keys, i)) {
			codes[buttons.size / sizeof *codes] = i;
			buttons.size += sizeof *codes;
		}
	}
	pie_gamepad_v1_send_buttons(pad->resource, &buttons);
	for (unsigned i = 0; i < ABS_CNT; i++) {
		const struct input_absinfo *a = &d->abs[i];
		if (pad_bit(d->axes, i))
			pie_gamepad_v1_send_axis_info(pad->resource, i, a->minimum,
				a->maximum, a->flat, a->fuzz, a->resolution);
	}
	pie_gamepad_v1_send_done(pad->resource);
	gamepad_enter(d, pad, usec);
	return;

fail:
	wl_client_post_no_memory(client);
}

static void
gamepad_remove(struct pie_device *d)
{
	struct gamepad *pad, *next;
	int64_t usec = gamepad_now();

	wl_list_for_each_safe(pad, next, &d->gamepads, link) {
		if (pad->surface)
			gamepad_release(d, pad, usec);
		pie_gamepad_v1_send_removed(pad->resource);
		gamepad_detach(pad->resource);
	}
}

static void
gamepad_seat_destroy(struct wl_resource *seat)
{
	struct gamepad_seat *sub = wl_resource_get_user_data(seat);
	struct weston_pie_input *input;
	struct pie_device *d;
	struct gamepad *pad, *next;

	if (!sub)
		return;
	input = sub->input;
	wl_list_remove(&sub->release.link);
	wl_list_remove(wl_resource_get_link(seat));
	wl_resource_set_user_data(seat, NULL);
	free(sub);
	wl_list_for_each(d, &input->devices, link) {
		wl_list_for_each_safe(pad, next, &d->gamepads, link) {
			if (pad->seat != seat)
				continue;
			gamepad_detach(pad->resource);
		}
	}
	gamepad_update_pointer(input);
}

static void
gamepad_seat_released(struct wl_listener *listener, void *data)
{
	struct gamepad_seat *sub = wl_container_of(listener, sub, release);

	gamepad_seat_destroy(sub->resource);
}

static const struct pie_gamepad_seat_v1_interface gamepad_seat_impl = {
	.destroy = gamepad_destroy,
};

static void
gamepad_get_seat(struct wl_client *client, struct wl_resource *manager,
		 uint32_t id, struct wl_resource *wl_seat)
{
	struct weston_pie_input *input = wl_resource_get_user_data(manager);
	struct wl_resource *seat = wl_resource_create(client, &pie_gamepad_seat_v1_interface, 1, id);
	struct gamepad_seat *sub;
	struct pie_device *d;
	int64_t usec = gamepad_now();

	if (!seat) {
		wl_client_post_no_memory(client);
		return;
	}
	if (!input->seat || wl_resource_get_user_data(wl_seat) != input->seat) {
		wl_resource_set_implementation(seat, &gamepad_seat_impl, NULL, NULL);
		return;
	}
	sub = calloc(1, sizeof *sub);
	if (!sub) {
		wl_client_post_no_memory(client);
		return;
	}
	sub->resource = seat;
	sub->input = input;
	sub->release.notify = gamepad_seat_released;
	wl_resource_add_destroy_listener(wl_seat, &sub->release);
	wl_resource_set_implementation(seat, &gamepad_seat_impl, sub, gamepad_seat_destroy);
	wl_list_insert(&input->seats, wl_resource_get_link(seat));
	wl_list_for_each(d, &input->devices, link)
		if (d->tick)
			gamepad_announce(d, seat, usec);
	gamepad_update_pointer(input);
}

static const struct pie_gamepad_manager_v1_interface gamepad_manager_impl = {
	.destroy = gamepad_destroy,
	.get_seat = gamepad_get_seat,
};

static void
gamepad_manager_destroy(struct wl_resource *manager)
{
	wl_list_remove(wl_resource_get_link(manager));
}

static void
gamepad_bind(struct wl_client *client, void *data, uint32_t version, uint32_t id)
{
	struct weston_pie_input *input = data;
	struct wl_resource *manager = wl_resource_create(client, &pie_gamepad_manager_v1_interface,
							 version, id);
	if (!manager) {
		wl_client_post_no_memory(client);
		return;
	}
	wl_resource_set_implementation(manager, &gamepad_manager_impl, input, gamepad_manager_destroy);
	wl_list_insert(&input->managers, wl_resource_get_link(manager));
}

static int64_t
pad_event_usec(const struct input_event *e)
{
	return (int64_t)e->input_event_sec * 1000000 + e->input_event_usec;
}

static void
gamepad_send(struct pie_device *d, const struct input_event *e,
	     const struct input_event *tap_release)
{
	struct gamepad *pad;
	unsigned code = e->code;
	int64_t usec = pad_event_usec(e);
	uint32_t time = (tap_release ? pad_event_usec(tap_release) : usec) / 1000;

	wl_list_for_each(pad, &d->gamepads, link) {
		if (!pad->surface || usec <= pad->enter_usec)
			continue;
		if (tap_release)
			gamepad_flush(pad, pad->last_time);
		if (e->type == EV_KEY) {
			if (!e->value && !pad_bit(pad->pressed, code))
				continue;
			pad_set_bit(pad->pressed, code, e->value);
			pie_gamepad_v1_send_button(pad->resource, time, code, e->value);
		} else if (e->type == EV_ABS) {
			if (pad->axis[code] == d->abs[code].value)
				continue;
			pad->axis[code] = d->abs[code].value;
			pie_gamepad_v1_send_axis(pad->resource, time, code, pad->axis[code]);
		} else {
			gamepad_flush(pad, time);
			continue;
		}
		pad->last_time = time;
		pad->changed = true;
		if (tap_release)
			gamepad_flush(pad, time);
	}
}

static void
gamepad_event(struct pie_device *d, const struct input_event *e)
{
	unsigned code = e->code;

	if (e->type == EV_KEY) {
		if (code >= KEY_CNT || !pad_bit(d->keys, code) ||
		    (e->value != 0 && e->value != 1) || pad_bit(d->down, code) == e->value)
			return;
		pad_set_bit(d->down, code, e->value);
	} else if (e->type == EV_ABS) {
		if (code >= ABS_CNT || !pad_bit(d->axes, code))
			return;
		d->abs[code].value = axis_value(&d->abs[code], e->value);
	} else if (e->type != EV_SYN || code != SYN_REPORT) {
		return;
	}
	gamepad_send(d, e, NULL);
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
		clock_gettime(CLOCK_UPTIME_RAW, &now);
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
	clock_gettime(CLOCK_UPTIME_RAW, &now);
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
	return input->subscribed || !input->compositor->session_active ||
		wl_list_empty(&input->compositor->output_list);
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
	if (begin) {
		input->button_depth++;
	} else if (!--input->button_depth && input->reset_pending) {
		input->reset_pending = false;
		if (input->subscribed)
			reset_gamepads(input);
	}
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
			d->pending.code = 0;
			d->chord = false;
		}
	}
	input->switcher = grab;
	gamepad_update_pointer(input);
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
pad_chord(struct pie_device *d, const struct input_event *event)
{
	unsigned other = event->code == BTN_SELECT ? BTN_START : BTN_SELECT;

	if (pad_bit(d->down, event->code) == event->value)
		return;
	pad_set_bit(d->down, event->code, event->value);
	if (event->value) {
		if (pad_bit(d->down, other)) {
			d->pending.code = 0;
			d->chord = true;
		} else {
			d->pending = *event;
		}
	} else if (d->chord) {
		d->chord = false;
		desktop_binding(d->input, KEY_TAB);
	} else if (d->pending.code == event->code) {
		gamepad_send(d, &d->pending, event);
		gamepad_send(d, event, NULL);
		d->pending.code = 0;
	}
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
		if (!d->has_mode && (event->code == BTN_SELECT || event->code == BTN_START) &&
		    pad_bit(d->keys, BTN_SELECT) && pad_bit(d->keys, BTN_START)) {
			pad_chord(d, event);
			return;
		}
	}
	gamepad_event(d, event);
	if (pad_event_usec(event) <= d->input->pointer_resume_usec)
		return;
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
	struct wl_resource *seat;
	int64_t usec;

	if (d->tick || !input->seat)
		return true;
	if (!pad_describe(d))
		return false;
	d->tick = wl_event_loop_add_timer(loop, pad_tick, d);
	if (!d->tick)
		return false;
	if (weston_seat_init_pointer(input->seat) < 0)
		goto fail;
	if (!input->pad_keyboard && weston_seat_init_keyboard(input->seat, NULL) == 0)
		input->pad_keyboard = true;
	usec = gamepad_now();
	wl_resource_for_each(seat, &input->seats)
		gamepad_announce(d, seat, usec);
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
	gamepad_remove(d);
	if (d->input->mode_device == d)
		cancel_mode(d->input);
	if (d->input->seat) {
		pad_reset(d);
		weston_seat_release_pointer(d->input->seat);
	}
	wl_event_source_remove(d->tick);
	d->tick = NULL;
	d->pending.code = 0;
	d->chord = d->dropped = false;
}

static void
pad_close(struct pie_device *d)
{
	struct weston_launcher *launcher = d->input->compositor->launcher;

	if (d->source) {
		wl_event_source_remove(d->source);
		d->source = NULL;
	}
	if (d->fd >= 0) {
		launcher->iface->close(launcher, d->fd);
		d->fd = -1;
	}
}

static void
device_drop(struct pie_device *d, const char *reason)
{
	weston_log("pie-input: released path=%s fd=%d owner=%s reason=%s\n",
		d->path, d->fd, d->owned ? "gamepad" : "libinput", reason);
	pad_disable(d);
	if (d->owned)
		pad_close(d);
	wl_list_remove(&d->link);
	free(d->path);
	free(d);
}

static bool
gamepad_resync(struct pie_device *d, const struct input_event *report)
{
	struct gamepad *pad;
	int64_t usec = pad_event_usec(report);
	int64_t now = gamepad_now();

	if (!pad_snapshot(d))
		return false;
	wl_list_for_each(pad, &d->gamepads, link)
		if (usec > pad->enter_usec)
			gamepad_leave(d, pad, now);
	wl_list_for_each(pad, &d->gamepads, link)
		gamepad_enter(d, pad, now);
	d->dropped = false;
	return true;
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
					d->pending.code = 0;
					d->chord = false;
					d->dropped = true;
				} else if (e->code == SYN_REPORT) {
					if (d->dropped) {
						if (!gamepad_resync(d, e)) {
							device_drop(d, "snapshot-failed");
							return 0;
						}
					} else {
						gamepad_event(d, e);
					}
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

void
weston_pie_input_seat_removed(struct weston_seat *seat)
{
	struct weston_pie_input *input = weston_pie_input_for_seat(seat);
	struct wl_resource *resource, *tmp;
	struct pie_device *d, *next;

	if (!input)
		return;
	wl_list_remove(&input->caps.link);
	clear_fallback(input);
	input->seat = NULL;
	input->target = input->surface = NULL;
	input->switcher = NULL;
	cancel_mode(input);
	wl_resource_for_each_safe(resource, tmp, &input->seats)
		gamepad_seat_destroy(resource);
	wl_list_for_each_safe(d, next, &input->devices, link)
		if (d->owned)
			device_drop(d, "seat-removed");
}

static void
destroy_input(struct wl_listener *listener, void *data)
{
	struct weston_pie_input *input = wl_container_of(listener, input, destroy);
	struct pie_device *d, *next;
	struct wl_resource *resource, *tmp;

	if (input->manager) {
		wl_list_remove(&input->session.link);
		wl_global_destroy(input->manager);
	}
	wl_resource_for_each_safe(resource, tmp, &input->managers)
		wl_resource_destroy(resource);
	if (input->seat) {
		struct weston_seat *seat = input->seat;

		weston_pie_input_seat_removed(seat);
		if (input->pad_keyboard)
			weston_seat_release_keyboard(seat);
	}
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
	wl_list_init(&input->managers);
	wl_list_init(&input->seats);
	input->destroy.notify = destroy_input;
	wl_signal_add(&compositor->destroy_signal, &input->destroy);
	compositor->pie_input = input;
	return input;
}

static struct pie_device *
track_device(struct weston_pie_input *input, const char *path, int fd, bool owned)
{
	struct pie_device *d = calloc(1, sizeof *d);
	if (!d)
		return NULL;
	d->path = strdup(path);
	if (!d->path) {
		free(d);
		return NULL;
	}
	d->fd = fd;
	d->input = input;
	d->owned = owned;
	wl_list_init(&d->gamepads);
	wl_list_insert(&input->devices, &d->link);
	weston_log("pie-input: opened path=%s fd=%d owner=%s\n", path, fd,
		d->owned ? "gamepad" : "libinput");
	return d;
}

WL_EXPORT int
weston_pie_input_open(struct weston_compositor *compositor, const char *path, int fd)
{
	struct weston_pie_input *input;
	struct pie_device *d, *next;
	int flags;

	if (strncmp(path, "/dev/input/event", 16) != 0)
		return 0;
	flags = fcntl(fd, F_GETFD);
	if (flags < 0 || (!(flags & FD_CLOEXEC) &&
			  fcntl(fd, F_SETFD, flags | FD_CLOEXEC) < 0))
		return -1;
	flags = fcntl(fd, F_GETFL);
	if (flags < 0 || (!(flags & O_NONBLOCK) &&
			  fcntl(fd, F_SETFL, flags | O_NONBLOCK) < 0))
		return -1;
	input = get_input(compositor);
	if (!input)
		return -1;
	if (input->opening_pad)
		return 0;
	wl_list_for_each_safe(d, next, &input->devices, link) {
		if (d->fd == fd)
			return 0;
		if (d->owned && d->fd >= 0 && !strcmp(d->path, path))
			device_drop(d, "libinput-handoff");
	}
	return track_device(input, path, fd, false) ? 0 : -1;
}

WL_EXPORT void
weston_pie_input_close(struct weston_compositor *compositor, int fd)
{
	struct pie_device *d, *next;
	if (!compositor->pie_input)
		return;
	wl_list_for_each_safe(d, next, &compositor->pie_input->devices, link)
		if (!d->owned && d->fd == fd)
			device_drop(d, "libinput-close");
}

static int
pad_open(struct weston_pie_input *input, const char *path)
{
	struct weston_launcher *launcher = input->compositor->launcher;
	struct pie_device *d;
	int clock_id = CLOCK_MONOTONIC;
	int fd;

	if (!input->compositor->session_active || !launcher)
		return -1;
	wl_list_for_each(d, &input->devices, link)
		if (d->fd >= 0 && !strcmp(d->path, path))
			return -1;
	input->opening_pad = true;
	fd = launcher->iface->open(launcher, path, O_RDWR | O_NONBLOCK | O_CLOEXEC);
	input->opening_pad = false;
	if (fd >= 0 && (!weston_pie_gamepad(fd) ||
		       ioctl(fd, EVIOCSCLOCKID, &clock_id) < 0)) {
		launcher->iface->close(launcher, fd);
		return -1;
	}
	return fd;
}

static bool
pad_watch(struct pie_device *d)
{
	struct wl_display *display = d->input->compositor->wl_display;
	d->source = wl_event_loop_add_fd(wl_display_get_event_loop(display),
		d->fd, WL_EVENT_READABLE, read_gamepad, d);
	return d->source != NULL;
}

static int
scan_gamepads(void *data)
{
	struct weston_pie_input *input = data;
	struct weston_launcher *launcher = input->compositor->launcher;
	glob_t paths = {0};

	if (!input->seat || !input->compositor->session_active || input->suspended)
		return 0;
	glob("/dev/input/event*", 0, NULL, &paths);
	for (size_t i = 0; i < paths.gl_pathc; i++) {
		const char *path = paths.gl_pathv[i];
		int fd = pad_open(input, path);
		struct pie_device *d;

		if (fd < 0)
			continue;
		d = track_device(input, path, fd, true);
		if (!d)
			launcher->iface->close(launcher, fd);
		else if (!pad_watch(d) || !pad_enable(d))
			device_drop(d, "setup-failed");
	}
	globfree(&paths);
	wl_event_source_timer_update(input->scan, 2000);
	return 0;
}

static bool
pad_resume(struct pie_device *d)
{
	struct pie_device current = {0};

	current.fd = d->fd = pad_open(d->input, d->path);
	if (d->fd < 0 || !pad_describe(&current) ||
	    strcmp(d->name, current.name) || memcmp(&d->id, &current.id, sizeof d->id) ||
	    d->has_mode != current.has_mode || memcmp(d->keys, current.keys, sizeof d->keys) ||
	    memcmp(d->axes, current.axes, sizeof d->axes))
		return false;
	for (unsigned i = 0; i < ABS_CNT; i++) {
		struct input_absinfo axis = current.abs[i];
		axis.value = d->abs[i].value;
		if (memcmp(&axis, &d->abs[i], sizeof axis))
			return false;
	}
	memcpy(d->abs, current.abs, sizeof d->abs);
	memcpy(d->down, current.down, sizeof d->down);
	return pad_watch(d);
}

static void
gamepad_session(struct wl_listener *listener, void *data)
{
	struct weston_pie_input *input = wl_container_of(listener, input, session);
	struct pie_device *d, *next;

	if (!input->seat)
		return;
	if (!input->compositor->session_active) {
		input->suspended = true;
		gamepad_focus(input);
		wl_event_source_timer_update(input->scan, 0);
		cancel_mode(input);
		wl_list_for_each(d, &input->devices, link) {
			if (!d->owned)
				continue;
			pad_reset(d);
			d->pending.code = 0;
			d->chord = d->dropped = false;
			pad_close(d);
		}
	} else if (input->suspended) {
		wl_list_for_each_safe(d, next, &input->devices, link)
			if (d->owned && !pad_resume(d))
				device_drop(d, "resume-failed");
		input->suspended = false;
		gamepad_focus(input);
		scan_gamepads(input);
	}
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
	input->caps.notify = gamepad_caps;
	wl_signal_add(&seat->updated_caps_signal, &input->caps);
	input->suspended = !compositor->session_active;
	input->manager = wl_global_create(compositor->wl_display,
			&pie_gamepad_manager_v1_interface, 1, input, gamepad_bind);
	if (!input->manager)
		return -1;
	input->session.notify = gamepad_session;
	wl_signal_add(&compositor->session_signal, &input->session);
	gamepad_focus(input);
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

	if (!input || !input->seat)
		return false;
	if (type == EV_KEY && code == BTN_MODE) {
		mode_event(input, NULL, value);
		return true;
	}
	return false;
}

void
weston_pie_input_keyboard_focus(struct weston_seat *seat, struct weston_surface *surface,
				const struct timespec *time)
{
	struct weston_pie_input *input = weston_pie_input_for_seat(seat);

	if (input)
		gamepad_set_focus(input, surface, timespec_to_usec(time));
}
