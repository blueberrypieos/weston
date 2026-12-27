/* SPDX-License-Identifier: MIT
 * Copyright (c) 2026 The Blueberry Pie OS Authors
 *
 * Permission is hereby granted, free of charge, to any person obtaining
 * a copy of this software and associated documentation files (the
 * "Software"), to deal in the Software without restriction, including
 * without limitation the rights to use, copy, modify, merge, publish,
 * distribute, sublicense, and/or sell copies of the Software, and to
 * permit persons to whom the Software is furnished to do so, subject to
 * the following conditions:
 *
 * The above copyright notice and this permission notice (including the
 * next paragraph) shall be included in all copies or substantial
 * portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND,
 * EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF
 * MERCHANTABILITY, FITNESS FOR A PARTICULAR PURPOSE AND
 * NONINFRINGEMENT.  IN NO EVENT SHALL THE AUTHORS OR COPYRIGHT HOLDERS
 * BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER LIABILITY, WHETHER IN AN
 * ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM, OUT OF OR IN
 * CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
 * SOFTWARE.
 */

#ifndef WESTON_IOSURFACE_BUFFER_H
#define WESTON_IOSURFACE_BUFFER_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <wayland-util.h>

struct weston_color_representation;
struct weston_compositor;
struct weston_surface;
struct weston_surface_state;
struct weston_subsurface;
struct wl_resource;
struct pie_iosurface_client;

#define PIE_IOSURFACE_BUFFER_PLANES 3

struct pie_iosurface_buffer {
	unsigned int refs;
	struct wl_resource *resource;
	void *iosurface;
	int32_t width, height;
	uint32_t format;
	uint32_t stride;
	uint64_t modifier;

	unsigned int plane_count;
	uint32_t offsets[PIE_IOSURFACE_BUFFER_PLANES];
	uint32_t pitches[PIE_IOSURFACE_BUFFER_PLANES];
	bool ycbcr;
	int matrix, range, chroma_location;
	uint64_t commits;

	bool scanout;
	struct pie_iosurface_client *owner;
};

struct pie_iosurface_format_modifier {
	uint32_t format;
	uint64_t modifier;
};

struct pie_timeline;

struct weston_buffer;

struct pie_iosurface_renderer {
	uint64_t (*gpu_submitted)(void *data);
	uint64_t (*tiled_size)(void *data, uint32_t format, uint64_t modifier,
			       uint32_t width, uint32_t height, uint32_t pitch);
	void *gpu_timeline;
	uint32_t max_dimension;
	void *data;
};

struct pie_iosurface_hold;

struct pie_iosurface_hold *
pie_iosurface_hold_shown(struct weston_surface *surface);

void
weston_subsurface_cancel_updates(struct weston_subsurface *sub);

void
weston_subsurface_discard_cache(struct weston_subsurface *sub);

void
pie_iosurface_hold_drop(struct pie_iosurface_hold *hold);

struct pie_iosurface_feedback {
	struct wl_list resources;
	struct pie_iosurface_format_modifier *scanout_pairs;
	unsigned int scanout_count;

	int pending;
	uint64_t pending_since;
	uint64_t judged_at;
	bool latched;
	unsigned int composited;
	uint64_t backoff_until;
	unsigned int backoffs;
	unsigned int test_failures;

	char note[192];
};

struct pie_iosurface_feedback *
pie_iosurface_feedback_get(struct weston_surface *surface);

bool
pie_iosurface_feedback_offered(const struct pie_iosurface_feedback *fb);

void
pie_iosurface_feedback_send(struct weston_surface *surface,
			      const struct pie_iosurface_format_modifier *pairs,
			      unsigned int count);

void
pie_iosurface_feedback_note(struct weston_surface *surface,
			      const char *fmt, ...)
	__attribute__((format(printf, 2, 3)));

const struct pie_iosurface_format_modifier *
pie_iosurface_advertised_pairs(unsigned int *count);

int
pie_iosurface_setup(struct weston_compositor *ec,
		      const struct pie_iosurface_format_modifier *pairs,
		      unsigned int count);

void
pie_iosurface_set_renderer(const struct pie_iosurface_renderer *renderer);

void
pie_iosurface_gpu_completed(void);

void
pie_iosurface_renderer_destroyed(void);

struct pie_iosurface_gpu_hold;

struct pie_iosurface_gpu_hold *
pie_iosurface_gpu_hold_new(void);

void
pie_iosurface_gpu_hold_free(struct pie_iosurface_gpu_hold *hold);

bool
pie_iosurface_gpu_hold_buffer(struct weston_buffer *buffer,
			      struct pie_iosurface_gpu_hold **reserved);

void
pie_iosurface_shutdown(struct weston_compositor *compositor);

void
pie_iosurface_buffer_unref(struct pie_iosurface_buffer *buffer);

struct pie_iosurface_buffer *
pie_iosurface_buffer_get(struct wl_resource *resource);

struct weston_color_representation
pie_iosurface_color_representation(const struct weston_surface *surface,
				   const struct weston_buffer *buffer);

struct pie_timeline *
pie_timeline_ref(struct pie_timeline *timeline);

void
pie_timeline_unref(struct pie_timeline *timeline);

void *
pie_timeline_get_timeline(struct pie_timeline *timeline);

void
pie_timeline_signal(struct pie_timeline *timeline, uint64_t point);

void
pie_iosurface_state_move(struct weston_surface_state *dst,
			   struct weston_surface_state *src);

void
pie_iosurface_surface_apply(struct weston_surface *surface,
			      struct weston_surface_state *state);

void
pie_iosurface_state_fini(struct weston_surface_state *state);

void
pie_iosurface_surface_resource_destroyed(struct weston_surface *surface);

void
pie_iosurface_surface_fini(struct weston_surface *surface);

bool
pie_iosurface_validate_commit(struct weston_surface *surface);

bool
pie_iosurface_state_ready(struct weston_surface *surface,
			    struct weston_surface_state *state);

void
pie_iosurface_check_later(void);

#endif
