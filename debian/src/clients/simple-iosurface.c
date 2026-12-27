/* SPDX-License-Identifier: BSD-2-Clause */
/* Copyright (c) 2026 The Blueberry Pie OS Authors */
/* Usage: weston-simple-iosurface [OPTION...]
 *   --size WxH        buffer size, default the output or 1280x720 in a window
 *   --frames N        stop after N frames
 *   --window          show a window. The default is fullscreen
 *   --format FOURCC   show colour bars in a DRM format, for example NV12
 *   --matrix NAME     bt601, bt709 or bt2020, default bt709
 *   --range NAME      limited or full, default limited
 *   --colour PLACE    declare the matrix and range in the buffer, the
 *                     iosurface or the surface, default buffer
 *   --memory KIND     scanout, default or cached. The default is scanout for
 *                     fullscreen and cached for a window
 *   --rate N          commit N frames a second. The default is each refresh
 *   --still           keep the bars without the moving line
 */

#include "config.h"

#include <CoreFoundation/CoreFoundation.h>
#include <IOSurface/IOSurface.h>
#include <IOSurface/IOSurfacePIE.h>
#include <errno.h>
#include <inttypes.h>
#include <math.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <wayland-client.h>

#include "color-representation-v1-client-protocol.h"
#include "presentation-time-client-protocol.h"
#include "viewporter-client-protocol.h"
#include "xdg-shell-client-protocol.h"
#include "pie/pie-iosurface-client.h"
#include "pie-iosurface-layout.h"
#include "shared/helpers.h"
#include "../libweston/backend-pie/scanout-geometry.h"

#define BARS_BUFFERS 4

enum colour_place {
	COLOUR_BUFFER,
	COLOUR_IOSURFACE,
	COLOUR_SURFACE,
};

enum memory {
	MEMORY_UNSET,
	MEMORY_SCANOUT,
	MEMORY_DEFAULT,
	MEMORY_CACHED,
};

struct matrix {
	const char *name;
	uint32_t protocol, representation;
	IOSurfacePIEYCbCrMatrix iosurface;
	double kr, kb;
};

static const struct matrix matrices[] = {
	{ "bt709", PIE_IOSURFACE_MANAGER_V1_MATRIX_BT709,
	  WP_COLOR_REPRESENTATION_SURFACE_V1_COEFFICIENTS_BT709,
	  kIOSurfacePIEYCbCrMatrixBT709, 0.2126, 0.0722 },
	{ "bt601", PIE_IOSURFACE_MANAGER_V1_MATRIX_BT601,
	  WP_COLOR_REPRESENTATION_SURFACE_V1_COEFFICIENTS_BT601,
	  kIOSurfacePIEYCbCrMatrixBT601, 0.299, 0.114 },
	{ "bt2020", PIE_IOSURFACE_MANAGER_V1_MATRIX_BT2020,
	  WP_COLOR_REPRESENTATION_SURFACE_V1_COEFFICIENTS_BT2020,
	  kIOSurfacePIEYCbCrMatrixBT2020, 0.2627, 0.0593 },
};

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
	struct wp_color_representation_manager_v1 *representation;
	struct wp_color_representation_surface_v1 *surface_colour;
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
	const IOSurfacePIEFormat *format;
	const struct matrix *matrix;
	enum colour_place colour;
	enum memory memory;
	bool full_range, window, still;
	unsigned int buffer_count, rate;
	uint64_t next_frame;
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

static void
bars_colour(const struct app *app, unsigned int phase, unsigned int x, unsigned int y, double rgb[3])
{
	unsigned int line = (2 * phase + 1) * app->width / (2 * BARS_BUFFERS);
	unsigned int bar = x * 8 / app->width;

	if (!app->still && x / 8 == line / 8) {
		rgb[0] = rgb[1] = rgb[2] = 1.0;
	} else if (y >= (unsigned int)(app->height - app->height / 4)) {
		rgb[0] = rgb[1] = rgb[2] = app->width > 1 ? (double)x / (app->width - 1) : 0.0;
	} else {
		rgb[0] = bar & 2 ? 0.0 : 1.0;
		rgb[1] = bar & 4 ? 0.0 : 1.0;
		rgb[2] = bar & 1 ? 0.0 : 1.0;
	}
}

static double
bars_component(const struct app *app, int name, unsigned int depth, const double rgb[3])
{
	double maximum = (1U << depth) - 1, scale = (1U << depth) / 256.0;
	double luma = app->matrix->kr * rgb[0] +
		      (1.0 - app->matrix->kr - app->matrix->kb) * rgb[1] +
		      app->matrix->kb * rgb[2];
	double chroma;

	switch (name) {
	case kIOSurfaceComponentNameRed:
		return rgb[0] * maximum;
	case kIOSurfaceComponentNameGreen:
		return rgb[1] * maximum;
	case kIOSurfaceComponentNameBlue:
		return rgb[2] * maximum;
	case kIOSurfaceComponentNameLuma:
		return app->full_range ? luma * maximum : (16.0 + 219.0 * luma) * scale;
	case kIOSurfaceComponentNameChromaRed:
		chroma = (rgb[0] - luma) / (2.0 * (1.0 - app->matrix->kr));
		break;
	case kIOSurfaceComponentNameChromaBlue:
		chroma = (rgb[2] - luma) / (2.0 * (1.0 - app->matrix->kb));
		break;
	default:
		return maximum;
	}
	return 128.0 * scale + chroma * (app->full_range ? maximum : 224.0 * scale);
}

static uint64_t
half_float(double value)
{
	int exponent;
	double fraction = frexp(value, &exponent);

	if (value <= 0.0 || exponent < -13)
		return 0;
	return (uint64_t)(exponent + 14) << 10 | (uint64_t)((fraction * 2.0 - 1.0) * 1024.0);
}

static uint64_t
bars_code(double value, unsigned int depth)
{
	uint64_t maximum = (1U << depth) - 1;

	return value <= 0.0 ? 0 : MIN((uint64_t)(value + 0.5), maximum);
}

static bool
bars_draw(struct app *app, IOSurfaceRef surface, unsigned int phase)
{
	const IOSurfacePIEFormat *format = app->format;
	bool planar = IOSurfaceGetPlaneCount(surface) > 0;
	static const int8_t p030[6] = {
		kIOSurfaceComponentNameChromaBlue, kIOSurfaceComponentNameChromaRed,
		kIOSurfaceComponentNameChromaBlue, kIOSurfaceComponentNameChromaRed,
		kIOSurfaceComponentNameChromaBlue, kIOSurfaceComponentNameChromaRed,
	};
	static const uint8_t p030_offsets[6] = { 0, 10, 20, 32, 42, 52 };

	if (IOSurfaceLock(surface, 0, NULL) != KERN_SUCCESS)
		return false;
	for (unsigned int i = 0; i < (format->planeCount ? format->planeCount : 1); i++) {
		const IOSurfacePIEPlaneFormat *plane = &format->planes[i];
		uint8_t *base = planar ? IOSurfaceGetBaseAddressOfPlane(surface, i) : IOSurfaceGetBaseAddress(surface);
		size_t pitch = planar ? IOSurfaceGetBytesPerRowOfPlane(surface, i) : IOSurfaceGetBytesPerRow(surface);
		unsigned int width = (app->width + (1 << plane->widthShift) - 1) >> plane->widthShift;
		unsigned int height = (app->height + (1 << plane->heightShift) - 1) >> plane->heightShift;
		unsigned int count = plane->componentCount ? plane->componentCount : 6;

		for (unsigned int y = 0; y < height; y++)
			for (unsigned int x = 0; x * plane->elementWidth < width; x++) {
				unsigned int seen[256] = { 0 };
				uint64_t element = 0;

				for (unsigned int c = 0; c < count; c++) {
					int name = plane->componentCount ? plane->components[c].name : p030[c];
					unsigned int depth = plane->componentCount ? plane->components[c].bitDepth : 10;
					unsigned int offset = plane->componentCount ? plane->components[c].bitOffset :
									 p030_offsets[c];
					unsigned int px = x * plane->elementWidth + seen[name & 255]++;
					double rgb[3], value;

					px = MIN(px, width - 1) << plane->widthShift;
					bars_colour(app, phase, px, MIN(y << plane->heightShift, (unsigned int)app->height - 1), rgb);
					value = bars_component(app, name, depth, rgb);
					element |= (plane->componentCount &&
						    plane->components[c].type == kIOSurfaceComponentTypeFloat ?
						    half_float(value / 65535.0) : bars_code(value, depth)) << offset;
				}
				memcpy(base + y * pitch + x * plane->bytesPerElement, &element, plane->bytesPerElement);
			}
	}
	return IOSurfaceUnlock(surface, 0, NULL) == KERN_SUCCESS;
}

static struct wl_buffer *
buffer_share(struct app *app, IOSurfaceRef surface)
{
	if (app->format && pie_iosurface_format_is_ycbcr(app->format)) {
		if (app->colour == COLOUR_BUFFER)
			return pie_iosurface_create_ycbcr_buffer(app->iosurface, surface, app->matrix->protocol,
				app->full_range ? PIE_IOSURFACE_MANAGER_V1_RANGE_FULL :
						  PIE_IOSURFACE_MANAGER_V1_RANGE_LIMITED,
				PIE_IOSURFACE_MANAGER_V1_CHROMA_LOCATION_TYPE_0);
		if (app->colour == COLOUR_IOSURFACE &&
		    (IOSurfacePIESetYCbCrMatrix(surface, app->matrix->iosurface) != KERN_SUCCESS ||
		     IOSurfacePIESetYCbCrRange(surface, app->full_range ? kIOSurfaceComponentRangeFullRange :
							kIOSurfaceComponentRangeVideoRange) != KERN_SUCCESS))
			return NULL;
	}
	return pie_iosurface_create_buffer(app->iosurface, surface);
}

static bool
buffer_create(struct app *app, unsigned int phase)
{
	const void *keys[6] = { kIOSurfaceWidth, kIOSurfaceHeight, kIOSurfacePixelFormat };
	const void *values[6];
	int64_t numbers[6] = { app->width, app->height,
		app->format ? app->format->pixelFormat : kIOSurfacePIEPixelFormatXRGB8888 };
	CFDictionaryRef properties;
	struct buffer *buffer;
	unsigned int count = 3, i;

	buffer = calloc(1, sizeof(*buffer));
	if (!buffer)
		return false;
	if (!app->format) {
		keys[count] = kIOSurfaceBytesPerRow;
		numbers[count++] = (app->width * 4 + 63) & ~63;
		keys[count] = kIOSurfaceBytesPerElement;
		numbers[count++] = 4;
	}
	if (app->memory != MEMORY_DEFAULT) {
		keys[count] = app->memory == MEMORY_SCANOUT ? kIOSurfacePIEScanout : kIOSurfaceCacheMode;
		numbers[count++] = app->memory == MEMORY_SCANOUT ? 1 : kIOSurfaceCopybackCache;
	}
	for (i = 0; i < count; i++) {
		values[i] = CFNumberCreate(NULL, kCFNumberSInt64Type, &numbers[i]);
		if (!values[i]) {
			while (i)
				CFRelease(values[--i]);
			free(buffer);
			return false;
		}
	}
	properties = CFDictionaryCreate(NULL, keys, values, count,
		&kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
	for (i = 0; i < count; i++)
		CFRelease(values[i]);
	if (properties) {
		buffer->surface = IOSurfaceCreate(properties);
		CFRelease(properties);
	}
	if (buffer->surface && (!app->format || bars_draw(app, buffer->surface, phase)))
		buffer->buffer = buffer_share(app, buffer->surface);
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

static bool
pattern_draw(struct app *app, IOSurfaceRef surface)
{
	uint32_t *pixels;
	size_t stride;
	unsigned int x, y, phase = app->frames * 4;

	if (IOSurfaceLock(surface, 0, NULL) != KERN_SUCCESS)
		return false;
	pixels = IOSurfaceGetBaseAddress(surface);
	if (!pixels) {
		IOSurfaceUnlock(surface, 0, NULL);
		return false;
	}
	stride = IOSurfaceGetBytesPerRow(surface) / 4;
	for (y = 0; y < (unsigned int)app->height; y++)
		for (x = 0; x < (unsigned int)app->width; x++)
			pixels[y * stride + x] =
				0xff000000U | (((x + phase) & 255) << 16) |
				(((y + phase) & 255) << 8) | (((x / 32 + y / 32 + phase / 16) & 1) ? 255 : 32);
	return IOSurfaceUnlock(surface, 0, NULL) == KERN_SUCCESS;
}

static uint64_t
now_ns(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000000000ULL + ts.tv_nsec;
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
	uint64_t now;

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
	if (app->rate) {
		now = now_ns();
		if (now + 1000000 < app->next_frame)
			return;
		app->next_frame = now > app->next_frame + 1000000000ULL / app->rate ?
				  now + 1000000000ULL / app->rate :
				  app->next_frame + 1000000000ULL / app->rate;
	}
	if (!app->format && !pattern_draw(app, buffer->surface)) {
		app->failed = true;
		return;
	}
	if (app->format) {
		wl_list_remove(&buffer->link);
		wl_list_insert(app->buffers.prev, &buffer->link);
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
	if (app->window) {
		if (!app->requested_width) {
			app->requested_width = 1280;
			app->requested_height = 720;
		}
		app->configured_width = app->requested_width;
		app->configured_height = app->requested_height;
	}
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
		for (i = 0; i < app->buffer_count; i++)
			if (!buffer_create(app, i)) {
				fprintf(stderr, "Cannot allocate or share an IOSurface\n");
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
	if (!app->configured) {
		printf("%s: output %dx%d, %s buffers %dx%d, destination %dx%d\n",
			app->window ? "window" : "fullscreen",
			app->configured_width, app->configured_height,
			app->memory == MEMORY_SCANOUT ? "scanout" :
			app->memory == MEMORY_CACHED ? "cached" : "default",
			app->width, app->height,
			app->logical_width, app->logical_height);
		fflush(stdout);
	}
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
	} else if (strcmp(interface, "wp_color_representation_manager_v1") == 0)
		app->representation = wl_registry_bind(registry, name,
			&wp_color_representation_manager_v1_interface, 1);
	else if (strcmp(interface, "pie_iosurface_manager_v1") == 0)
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

static bool
parse_size(struct app *app, const char *arg)
{
	char tail;

	return sscanf(arg, "%dx%d%c", &app->requested_width, &app->requested_height, &tail) == 2 &&
	       app->requested_width >= 1 && app->requested_height >= 1 &&
	       app->requested_width <= 8192 && app->requested_height <= 8192;
}

static bool
parse_count(const char *arg, uint64_t maximum, uint64_t *value)
{
	char *end;

	*value = strtoull(arg, &end, 10);
	return end != arg && !*end && *value && *value <= maximum;
}

static bool
parse_format(struct app *app, const char *arg)
{
	char name[4] = { ' ', ' ', ' ', ' ' };
	uint32_t fourcc;

	if (!*arg || strlen(arg) > sizeof(name))
		return false;
	memcpy(name, arg, strlen(arg));
	memcpy(&fourcc, name, sizeof(fourcc));
	app->format = IOSurfacePIEFormatForDRMFormat(fourcc);
	return app->format != NULL;
}

static bool
parse_option(struct app *app, const char *name, const char *arg)
{
	uint64_t value;

	if (strcmp(name, "--size") == 0)
		return parse_size(app, arg);
	if (strcmp(name, "--frames") == 0)
		return parse_count(arg, UINT64_MAX, &app->limit);
	if (strcmp(name, "--rate") == 0) {
		if (!parse_count(arg, 1000, &value))
			return false;
		app->rate = value;
		return true;
	}
	if (strcmp(name, "--format") == 0)
		return parse_format(app, arg);
	if (strcmp(name, "--range") == 0) {
		app->full_range = strcmp(arg, "full") == 0;
		return app->full_range || strcmp(arg, "limited") == 0;
	}
	if (strcmp(name, "--matrix") == 0) {
		for (unsigned int i = 0; i < ARRAY_LENGTH(matrices); i++)
			if (strcmp(arg, matrices[i].name) == 0) {
				app->matrix = &matrices[i];
				return true;
			}
		return false;
	}
	if (strcmp(name, "--colour") == 0) {
		app->colour = strcmp(arg, "surface") == 0 ? COLOUR_SURFACE :
			      strcmp(arg, "iosurface") == 0 ? COLOUR_IOSURFACE : COLOUR_BUFFER;
		return app->colour != COLOUR_BUFFER || strcmp(arg, "buffer") == 0;
	}
	if (strcmp(name, "--memory") == 0) {
		app->memory = strcmp(arg, "scanout") == 0 ? MEMORY_SCANOUT :
			      strcmp(arg, "cached") == 0 ? MEMORY_CACHED :
			      strcmp(arg, "default") == 0 ? MEMORY_DEFAULT : MEMORY_UNSET;
		return app->memory != MEMORY_UNSET;
	}
	return false;
}

static bool
parse_arguments(struct app *app, int argc, char **argv)
{
	for (int i = 1; i < argc; i++) {
		char name[16];
		size_t length = strcspn(argv[i], "=");

		if (strcmp(argv[i], "--window") == 0) {
			app->window = true;
			continue;
		}
		if (strcmp(argv[i], "--still") == 0) {
			app->still = true;
			continue;
		}
		if (length >= sizeof(name))
			return false;
		memcpy(name, argv[i], length);
		name[length] = '\0';
		if (argv[i][length] == '=') {
			if (!parse_option(app, name, argv[i] + length + 1))
				return false;
		} else if (++i >= argc || !parse_option(app, name, argv[i])) {
			return false;
		}
	}
	return true;
}

static bool
set_surface_colour(struct app *app)
{
	if (!app->representation) {
		fprintf(stderr, "The compositor has no colour representation global\n");
		return false;
	}
	app->surface_colour =
		wp_color_representation_manager_v1_get_surface(app->representation, app->surface);
	wp_color_representation_surface_v1_set_coefficients_and_range(app->surface_colour,
		app->matrix->representation,
		app->full_range ? WP_COLOR_REPRESENTATION_SURFACE_V1_RANGE_FULL :
				  WP_COLOR_REPRESENTATION_SURFACE_V1_RANGE_LIMITED);
	return true;
}

static int
dispatch(struct app *app)
{
	struct timespec timeout;
	uint64_t now;

	if (!app->rate || !app->ready)
		return wl_display_dispatch(app->display);
	now = now_ns();
	now = app->next_frame > now ? app->next_frame - now : 0;
	timeout.tv_sec = now / 1000000000ULL;
	timeout.tv_nsec = now % 1000000000ULL;
	if (wl_display_dispatch_timeout(app->display, &timeout) < 0)
		return -1;
	draw(app);
	return 0;
}

int
main(int argc, char **argv)
{
	struct app app = { .matrix = &matrices[0] };
	struct buffer *buffer, *next;

	wl_list_init(&app.buffers);
	if (!parse_arguments(&app, argc, argv)) {
		fprintf(stderr, "Usage: %s [--size WxH] [--frames N] [--window] [--format FOURCC]\n"
			"\t[--matrix bt601|bt709|bt2020] [--range limited|full]\n"
			"\t[--colour buffer|iosurface|surface] [--memory scanout|default|cached]\n"
			"\t[--rate N] [--still]\n", argv[0]);
		return 2;
	}
	if (app.memory == MEMORY_UNSET)
		app.memory = app.window ? MEMORY_CACHED : MEMORY_SCANOUT;
	app.buffer_count = app.format ? BARS_BUFFERS : 3;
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
	if (app.format && pie_iosurface_format_is_ycbcr(app.format) &&
	    app.colour == COLOUR_SURFACE && !set_surface_colour(&app)) {
		wl_display_disconnect(app.display);
		return 1;
	}
	app.viewport = wp_viewporter_get_viewport(app.viewporter, app.surface);
	app.xdg_surface = xdg_wm_base_get_xdg_surface(app.wm, app.surface);
	xdg_surface_add_listener(app.xdg_surface, &surface_listener, &app);
	app.toplevel = xdg_surface_get_toplevel(app.xdg_surface);
	xdg_toplevel_add_listener(app.toplevel, &toplevel_listener, &app);
	xdg_toplevel_set_title(app.toplevel, "PIE IOSurface pattern");
	xdg_toplevel_set_app_id(app.toplevel, "pie.simple-iosurface");
	if (!app.window)
		xdg_toplevel_set_fullscreen(app.toplevel, NULL);
	wl_surface_commit(app.surface);
	while (running && !app.closed && !app.failed)
		if (dispatch(&app) < 0) {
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
	if (app.surface_colour)
		wp_color_representation_surface_v1_destroy(app.surface_colour);
	wl_surface_destroy(app.surface);
	wl_list_for_each_safe(buffer, next, &app.buffers, link)
		buffer_destroy(buffer);
	pie_iosurface_destroy(app.iosurface);
	if (app.representation)
		wp_color_representation_manager_v1_destroy(app.representation);
	wp_presentation_destroy(app.presentation);
	wp_viewporter_destroy(app.viewporter);
	xdg_wm_base_destroy(app.wm);
	wl_compositor_destroy(app.compositor);
	wl_registry_destroy(app.registry);
	wl_display_flush(app.display);
	wl_display_disconnect(app.display);
	return app.failed ? 1 : 0;
}
