/* SPDX-License-Identifier: MIT */
/* Copyright (c) 2026 The Blueberry Pie OS Authors */
#ifndef PIE_IOSURFACE_CLIENT_H
#define PIE_IOSURFACE_CLIENT_H

#include <stdbool.h>
#include <stdint.h>
#include <mach/mach.h>
#include <IOSurface/IOSurfaceRef.h>
#include <IOSurface/IOSurfaceTimeline.h>
#include <wayland-client.h>

#include "pie-iosurface-v1-client-protocol.h"

#ifdef __cplusplus
extern "C" {
#endif

struct pie_iosurface;

#define PIE_IOSURFACE_KIND_SURFACE	1
#define PIE_IOSURFACE_KIND_TIMELINE	2

struct pie_iosurface *
pie_iosurface_bind(struct wl_display *display, struct wl_registry *registry,
		     uint32_t name, uint32_t version);

bool
pie_iosurface_ready(struct pie_iosurface *wi);

const char *
pie_iosurface_get_service_name(struct pie_iosurface *wi);

struct pie_iosurface_manager_v1 *
pie_iosurface_get_manager(struct pie_iosurface *wi);

uint32_t
pie_iosurface_get_version(struct pie_iosurface *wi);

void
pie_iosurface_destroy(struct pie_iosurface *wi);

bool
pie_iosurface_supports_format(struct pie_iosurface *wi, uint32_t format);

const uint32_t *
pie_iosurface_get_formats(struct pie_iosurface *wi, size_t *count);

bool
pie_iosurface_supports_modifier(struct pie_iosurface *wi, uint32_t format,
				  uint64_t modifier);

size_t
pie_iosurface_get_modifiers(struct pie_iosurface *wi, uint32_t format,
			      uint64_t *modifiers, size_t max);

int
pie_iosurface_register_port(struct pie_iosurface *wi, uint32_t kind,
			      mach_port_t port, uint64_t *token);

struct wl_buffer *
pie_iosurface_create_buffer(struct pie_iosurface *wi, IOSurfaceRef surface);

struct wl_buffer *
pie_iosurface_create_buffer_unchecked(struct pie_iosurface *wi,
					IOSurfaceRef surface);

struct wl_buffer *
pie_iosurface_create_ycbcr_buffer(struct pie_iosurface *wi, IOSurfaceRef surface,
				    uint32_t matrix, uint32_t range,
				    uint32_t chroma_location);

struct pie_iosurface_timeline_v1 *
pie_iosurface_import_timeline_port(struct pie_iosurface *wi,
				     mach_port_t timeline_port);

struct pie_iosurface_timeline_v1 *
pie_iosurface_import_timeline(struct pie_iosurface *wi,
				IOSurfaceTimelineRef timeline);

struct pie_iosurface_feedback;

#define PIE_IOSURFACE_TRANCHE_SCANOUT \
	PIE_IOSURFACE_FEEDBACK_V1_TRANCHE_FLAGS_SCANOUT

struct pie_iosurface_feedback *
pie_iosurface_get_feedback(struct pie_iosurface *wi,
			     struct wl_surface *surface,
			     void (*changed)(void *data,
					     struct pie_iosurface_feedback *fb),
			     void *data);

void
pie_iosurface_feedback_destroy(struct pie_iosurface_feedback *fb);

bool
pie_iosurface_feedback_ready(struct pie_iosurface_feedback *fb);

size_t
pie_iosurface_feedback_tranche_count(struct pie_iosurface_feedback *fb);

size_t
pie_iosurface_feedback_tranche(struct pie_iosurface_feedback *fb, size_t i,
				 uint32_t *flags, uint32_t *formats,
				 uint64_t *modifiers, size_t max);

bool
pie_iosurface_feedback_scanout(struct pie_iosurface_feedback *fb,
				 uint32_t format);

static inline void
pie_iosurface_set_acquire_point(struct pie_iosurface_surface_v1 *sync,
				  struct pie_iosurface_timeline_v1 *timeline,
				  uint64_t point)
{
	pie_iosurface_surface_v1_set_acquire_point(sync, timeline,
						     (uint32_t)(point >> 32),
						     (uint32_t) point);
}

static inline void
pie_iosurface_set_release_point(struct pie_iosurface_surface_v1 *sync,
				  struct pie_iosurface_timeline_v1 *timeline,
				  uint64_t point)
{
	pie_iosurface_surface_v1_set_release_point(sync, timeline,
						     (uint32_t)(point >> 32),
						     (uint32_t) point);
}

#ifdef __cplusplus
}
#endif

#endif
