/* SPDX-License-Identifier: BSD-2-Clause */
/* Copyright (c) 2026 The Blueberry Pie OS Authors */
/* Usage: weston-simple-iosurface [--size WxH] [--frames N] */

#include "config.h"

#include <CoreFoundation/CoreFoundation.h>
#include <IOSurface/IOSurface.h>
#include <IOSurface/IOSurfacePIE.h>
#include <errno.h>
#include <inttypes.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <wayland-client.h>

#include "presentation-time-client-protocol.h"
#include "viewporter-client-protocol.h"
#include "xdg-shell-client-protocol.h"
#include "pie/pie-iosurface-client.h"
#include "../libweston/backend-pie/scanout-geometry.h"

struct app;

struct buffer {
	struct wl_list link;
	struct app *app;
	IOSurfaceRef surface;
	struct wl_buffer *buffer;
	bool busy, retired;
};

struct app {
	struct wl_display *display;
	struct wl_registry *registry;
	struct wl_compositor *compositor;
	struct xdg_wm_base *wm;
	struct wp_viewporter *viewporter;
	struct wp_presentation *presentation;
	struct pie_iosurface *iosurface;
	struct wl_surface *surface;
	struct xdg_surface *xdg_surface;
	struct xdg_toplevel *toplevel;
	struct wp_viewport *viewport;
	struct wl_callback *callback;
	struct wl_list buffers;
	int width, height, logical_width, logical_height;
	int requested_width, requested_height, configured_width, configured_height;
	uint64_t frames, limit, presented, discarded, zero_copy, first_stamp, last_stamp;
	uint64_t total_presented, total_discarded, total_zero_copy;
	bool configured, ready, failed, closed;
};

static volatile sig_atomic_t running = 1;

static void draw(struct app *app);

static void
signal_handler(int signal)
{
	running = 0;
}

static void
buffer_destroy(struct buffer *buffer)
{
	wl_list_remove(&buffer->link);
	wl_buffer_destroy(buffer->buffer);
	CFRelease(buffer->surface);
	free(buffer);
}

static void
buffer_release(void *data, struct wl_buffer *wl_buffer)
{
	struct buffer *buffer = data;
	struct app *app = buffer->app;
	buffer->busy = false;
	if (buffer->retired)
		buffer_destroy(buffer);
	if (app->ready)
		draw(app);
}

static const struct wl_buffer_listener buffer_listener = {
	.release = buffer_release,
};

static bool
buffer_create(struct app *app)
{
	const void *keys[] = { kIOSurfaceWidth, kIOSurfaceHeight, kIOSurfaceBytesPerRow,
		kIOSurfaceBytesPerElement, kIOSurfacePixelFormat, kIOSurfacePIEScanout };
	int64_t numbers[] = { app->width, app->height, (app->width * 4 + 63) & ~63,
		4, kIOSurfacePIEPixelFormatXRGB8888 };
	const void *values[6];
	CFDictionaryRef properties;
	struct buffer *buffer;
	unsigned int i;

	buffer = calloc(1, sizeof(*buffer));
	if (!buffer)
		return false;
	for (i = 0; i < 5; i++) {
		values[i] = CFNumberCreate(NULL, kCFNumberSInt64Type, &numbers[i]);
		if (!values[i]) {
			while (i)
				CFRelease(values[--i]);
			free(buffer);
			return false;
		}
	}
	values[5] = kCFBooleanTrue;
	properties = CFDictionaryCreate(NULL, keys, values, 6,
		&kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
	for (i = 0; i < 5; i++)
		CFRelease(values[i]);
	if (properties) {
		buffer->surface = IOSurfaceCreate(properties);
		CFRelease(properties);
	}
	if (buffer->surface)
		buffer->buffer = pie_iosurface_create_buffer(app->iosurface, buffer->surface);
	if (!buffer->buffer) {
		if (buffer->surface)
			CFRelease(buffer->surface);
		free(buffer);
		return false;
	}
	buffer->app = app;
	wl_buffer_add_listener(buffer->buffer, &buffer_listener, buffer);
	wl_list_insert(app->buffers.prev, &buffer->link);
	return true;
}

static void
feedback_output(void *data, struct wp_presentation_feedback *feedback, struct wl_output *output)
{
}

static void
feedback_presented(void *data, struct wp_presentation_feedback *feedback,
	uint32_t sec_hi, uint32_t sec_lo, uint32_t nsec, uint32_t refresh,
	uint32_t seq_hi, uint32_t seq_lo, uint32_t flags)
{
	struct app *app = data;
	uint64_t stamp = (((uint64_t)sec_hi << 32) | sec_lo) * 1000000000ULL + nsec;
	app->presented++;
	app->total_presented++;
	if (flags & WP_PRESENTATION_FEEDBACK_KIND_ZERO_COPY) {
		app->zero_copy++;
		app->total_zero_copy++;
	}
	if (!app->first_stamp)
		app->first_stamp = stamp;
	app->last_stamp = stamp;
	if (stamp - app->first_stamp >= 2000000000ULL) {
		printf("presentation: %.2f fps, presented=%" PRIu64 ", zero-copy=%" PRIu64 ", discarded=%" PRIu64 ", refresh=%u ns\n",
			(app->presented - 1) * 1000000000.0 / (stamp - app->first_stamp),
			app->presented, app->zero_copy, app->discarded, refresh);
		fflush(stdout);
		app->first_stamp = stamp;
		app->presented = 1;
		app->zero_copy = !!(flags & WP_PRESENTATION_FEEDBACK_KIND_ZERO_COPY);
		app->discarded = 0;
	}
	wp_presentation_feedback_destroy(feedback);
	if (app->limit && app->total_presented + app->total_discarded >= app->limit)
		app->closed = true;
}

static void
feedback_discarded(void *data, struct wp_presentation_feedback *feedback)
{
	struct app *app = data;
	app->discarded++;
	app->total_discarded++;
	wp_presentation_feedback_destroy(feedback);
	if (app->limit && app->total_presented + app->total_discarded >= app->limit)
		app->closed = true;
}

static const struct wp_presentation_feedback_listener feedback_listener = {
	.sync_output = feedback_output,
	.presented = feedback_presented,
	.discarded = feedback_discarded,
};

static void
frame_done(void *data, struct wl_callback *callback, uint32_t time)
{
	struct app *app = data;
	wl_callback_destroy(callback);
	app->callback = NULL;
	app->ready = true;
	draw(app);
}

static const struct wl_callback_listener frame_listener = {
	.done = frame_done,
};

static void
draw(struct app *app)
{
	struct buffer *buffer, *available = NULL;
	struct wp_presentation_feedback *feedback;
	struct wl_region *opaque;
	uint32_t *pixels;
	size_t stride;
	unsigned int x, y, phase;

	if (!app->configured || !app->ready || app->closed || app->failed ||
	    (app->limit && app->frames >= app->limit))
		return;
	wl_list_for_each(buffer, &app->buffers, link)
		if (!buffer->busy && !buffer->retired) {
			available = buffer;
			break;
		}
	if (!available)
		return;
	buffer = available;
	if (IOSurfaceLock(buffer->surface, 0, NULL) != KERN_SUCCESS) {
		app->failed = true;
		return;
	}
	pixels = IOSurfaceGetBaseAddress(buffer->surface);
	if (!pixels) {
		IOSurfaceUnlock(buffer->surface, 0, NULL);
		app->failed = true;
		return;
	}
	stride = IOSurfaceGetBytesPerRow(buffer->surface) / 4;
	phase = app->frames * 4;
	for (y = 0; y < (unsigned int)app->height; y++)
		for (x = 0; x < (unsigned int)app->width; x++)
			pixels[y * stride + x] =
				0xff000000U | (((x + phase) & 255) << 16) |
				(((y + phase) & 255) << 8) | (((x / 32 + y / 32 + phase / 16) & 1) ? 255 : 32);
	if (IOSurfaceUnlock(buffer->surface, 0, NULL) != KERN_SUCCESS) {
		app->failed = true;
		return;
	}
	buffer->busy = true;
	app->ready = false;
	wp_viewport_set_destination(app->viewport, app->logical_width, app->logical_height);
	opaque = wl_compositor_create_region(app->compositor);
	wl_region_add(opaque, 0, 0, app->logical_width, app->logical_height);
	wl_surface_set_opaque_region(app->surface, opaque);
	wl_region_destroy(opaque);
	wl_surface_attach(app->surface, buffer->buffer, 0, 0);
	wl_surface_damage_buffer(app->surface, 0, 0, app->width, app->height);
	feedback = wp_presentation_feedback(app->presentation, app->surface);
	wp_presentation_feedback_add_listener(feedback, &feedback_listener, app);
	app->callback = wl_surface_frame(app->surface);
	wl_callback_add_listener(app->callback, &frame_listener, app);
	wl_surface_commit(app->surface);
	app->frames++;
}

static void
surface_configure(void *data, struct xdg_surface *surface, uint32_t serial)
{
	struct app *app = data;
	struct buffer *buffer, *next;
	int width, height;
	struct pie_scanout_rect rect;
	unsigned int i;

	xdg_surface_ack_configure(surface, serial);
	if (app->configured_width <= 0 || app->configured_height <= 0) {
		fprintf(stderr, "The compositor did not configure a fullscreen size\n");
		app->failed = true;
		return;
	}
	width = app->requested_width ? app->requested_width : app->configured_width;
	height = app->requested_height ? app->requested_height : app->configured_height;
	if (width != app->width || height != app->height) {
		wl_list_for_each_safe(buffer, next, &app->buffers, link) {
			buffer->retired = true;
			if (!buffer->busy)
				buffer_destroy(buffer);
		}
		app->width = width;
		app->height = height;
		for (i = 0; i < 3; i++)
			if (!buffer_create(app)) {
				fprintf(stderr, "Cannot allocate or share a scanout IOSurface\n");
				app->failed = true;
				return;
			}
	}
	if (!pie_scanout_fit(app->width, app->height, app->configured_width, app->configured_height, &rect)) {
		app->failed = true;
		return;
	}
	app->logical_width = rect.width;
	app->logical_height = rect.height;
	if (!app->configured)
		printf("fullscreen: output %dx%d, scanout buffers %dx%d, destination %dx%d\n",
			app->configured_width, app->configured_height, app->width, app->height,
			app->logical_width, app->logical_height);
	app->configured = true;
	app->ready = !app->callback;
	draw(app);
}

static const struct xdg_surface_listener surface_listener = {
	.configure = surface_configure,
};

static void
toplevel_configure(void *data, struct xdg_toplevel *toplevel,
	int32_t width, int32_t height, struct wl_array *states)
{
	struct app *app = data;
	app->configured_width = width;
	app->configured_height = height;
}

static void
toplevel_close(void *data, struct xdg_toplevel *toplevel)
{
	struct app *app = data;
	app->closed = true;
}

static const struct xdg_toplevel_listener toplevel_listener = {
	.configure = toplevel_configure,
	.close = toplevel_close,
};

static void
wm_ping(void *data, struct xdg_wm_base *wm, uint32_t serial)
{
	xdg_wm_base_pong(wm, serial);
}

static const struct xdg_wm_base_listener wm_listener = {
	.ping = wm_ping,
};

static void
presentation_clock(void *data, struct wp_presentation *presentation, uint32_t clock)
{
	printf("presentation clock: %u\n", clock);
}

static const struct wp_presentation_listener presentation_listener = {
	.clock_id = presentation_clock,
};

static void
registry_global(void *data, struct wl_registry *registry, uint32_t name,
	const char *interface, uint32_t version)
{
	struct app *app = data;
	if (strcmp(interface, "wl_compositor") == 0 && version >= 4)
		app->compositor = wl_registry_bind(registry, name, &wl_compositor_interface, 4);
	else if (strcmp(interface, "xdg_wm_base") == 0) {
		app->wm = wl_registry_bind(registry, name, &xdg_wm_base_interface, 1);
		xdg_wm_base_add_listener(app->wm, &wm_listener, app);
	} else if (strcmp(interface, "wp_viewporter") == 0)
		app->viewporter = wl_registry_bind(registry, name, &wp_viewporter_interface, 1);
	else if (strcmp(interface, "wp_presentation") == 0) {
		app->presentation = wl_registry_bind(registry, name, &wp_presentation_interface, 1);
		wp_presentation_add_listener(app->presentation, &presentation_listener, app);
	} else if (strcmp(interface, "pie_iosurface_manager_v1") == 0)
		app->iosurface = pie_iosurface_bind(app->display, registry, name, version);
}

static void
registry_remove(void *data, struct wl_registry *registry, uint32_t name)
{
}

static const struct wl_registry_listener registry_listener = {
	.global = registry_global,
	.global_remove = registry_remove,
};

int
main(int argc, char **argv)
{
	struct app app = { 0 };
	struct buffer *buffer, *next;
	int i, n;
	char tail;
	const char *arg;

	wl_list_init(&app.buffers);
	for (i = 1; i < argc; i++) {
		arg = argv[i];
		if (strcmp(arg, "--size") == 0 && i + 1 < argc)
			arg = argv[++i];
		else if (strncmp(arg, "--size=", 7) == 0)
			arg += 7;
		else if (strcmp(arg, "--frames") == 0 && i + 1 < argc) {
			app.limit = strtoull(argv[++i], NULL, 10);
			if (app.limit)
				continue;
			goto usage;
		} else if (strncmp(arg, "--frames=", 9) == 0) {
			app.limit = strtoull(arg + 9, NULL, 10);
			if (app.limit)
				continue;
			goto usage;
		} else
			goto usage;
		n = sscanf(arg, "%dx%d%c", &app.requested_width, &app.requested_height, &tail);
		if (n != 2 || app.requested_width < 1 || app.requested_height < 1 ||
		    app.requested_width > 8192 || app.requested_height > 8192)
			goto usage;
	}
	signal(SIGINT, signal_handler);
	signal(SIGTERM, signal_handler);
	app.display = wl_display_connect(NULL);
	if (!app.display) {
		fprintf(stderr, "Cannot connect to Wayland: %s\n", strerror(errno));
		return 1;
	}
	app.registry = wl_display_get_registry(app.display);
	wl_registry_add_listener(app.registry, &registry_listener, &app);
	if (wl_display_roundtrip(app.display) < 0 || !app.compositor || !app.wm ||
	    !app.viewporter || !app.presentation || !app.iosurface || !pie_iosurface_ready(app.iosurface)) {
		fprintf(stderr, "Need xdg-shell, viewporter, presentation and IOSurface globals\n");
		wl_display_disconnect(app.display);
		return 1;
	}
	app.surface = wl_compositor_create_surface(app.compositor);
	app.viewport = wp_viewporter_get_viewport(app.viewporter, app.surface);
	app.xdg_surface = xdg_wm_base_get_xdg_surface(app.wm, app.surface);
	xdg_surface_add_listener(app.xdg_surface, &surface_listener, &app);
	app.toplevel = xdg_surface_get_toplevel(app.xdg_surface);
	xdg_toplevel_add_listener(app.toplevel, &toplevel_listener, &app);
	xdg_toplevel_set_title(app.toplevel, "PIE IOSurface pattern");
	xdg_toplevel_set_app_id(app.toplevel, "pie.simple-iosurface");
	xdg_toplevel_set_fullscreen(app.toplevel, NULL);
	wl_surface_commit(app.surface);
	while (running && !app.closed && !app.failed)
		if (wl_display_dispatch(app.display) < 0) {
			if (running)
				app.failed = true;
			break;
		}
	printf("submitted=%" PRIu64 ", presented=%" PRIu64 ", zero-copy=%" PRIu64 ", discarded=%" PRIu64 "\n",
		app.frames, app.total_presented, app.total_zero_copy, app.total_discarded);
	if (app.callback)
		wl_callback_destroy(app.callback);
	xdg_toplevel_destroy(app.toplevel);
	xdg_surface_destroy(app.xdg_surface);
	wp_viewport_destroy(app.viewport);
	wl_surface_destroy(app.surface);
	wl_list_for_each_safe(buffer, next, &app.buffers, link)
		buffer_destroy(buffer);
	pie_iosurface_destroy(app.iosurface);
	wp_presentation_destroy(app.presentation);
	wp_viewporter_destroy(app.viewporter);
	xdg_wm_base_destroy(app.wm);
	wl_compositor_destroy(app.compositor);
	wl_registry_destroy(app.registry);
	wl_display_flush(app.display);
	wl_display_disconnect(app.display);
	return app.failed ? 1 : 0;
usage:
	fprintf(stderr, "Usage: %s [--size WxH] [--frames N]\n", argv[0]);
	return 2;
}
