/* SPDX-License-Identifier: BSD-2-Clause */
/* Copyright (c) 2026 The Blueberry Pie OS Authors */
#ifndef PIE_COPY_DISPLAY_H
#define PIE_COPY_DISPLAY_H

#include <stdbool.h>
#include <stdint.h>
#include <pie/gpud_display.h>

static inline bool
pie_display_capabilities_supported(uint64_t capabilities)
{
	uint64_t required = GPUD_DISPLAY_CAP_AVAILABLE | GPUD_DISPLAY_CAP_SURFACES |
		GPUD_DISPLAY_CAP_PLANES | GPUD_DISPLAY_CAP_TIMELINES;
	return (capabilities & required) == required &&
		(capabilities & (GPUD_DISPLAY_CAP_ATOMIC | GPUD_DISPLAY_CAP_COPY));
}

static inline bool
pie_display_is_copy(uint64_t capabilities, uint32_t flags)
{
	return (capabilities & GPUD_DISPLAY_CAP_COPY) || (flags & GPUD_DISPLAY_PRESENT_COPY);
}

static inline bool
pie_display_scanout_supported(uint64_t capabilities)
{
	return (capabilities & GPUD_DISPLAY_CAP_ATOMIC) && !(capabilities & GPUD_DISPLAY_CAP_COPY);
}

static inline bool
pie_display_direct_supported(uint64_t capabilities)
{
	return pie_display_scanout_supported(capabilities) ||
		(pie_display_capabilities_supported(capabilities) && (capabilities & GPUD_DISPLAY_CAP_COPY));
}

static inline bool
pie_copy_direct_fits(const struct gpud_display_atomic_plane *s, uint32_t width, uint32_t height)
{
	return width && height && !s->src_x && !s->src_y && !s->dst_x && !s->dst_y &&
		s->src_w == width && s->src_h == height && s->dst_w == width && s->dst_h == height &&
		s->alpha == 65535;
}

static inline bool
pie_slot_scanout(uint64_t capabilities, uint32_t plane_flags)
{
	return !(capabilities & GPUD_DISPLAY_CAP_COPY) && !(plane_flags & GPUD_DISPLAY_PLANE_CPU_READ);
}

static inline bool
pie_slot_cached(uint32_t plane_flags)
{
	return plane_flags & GPUD_DISPLAY_PLANE_CPU_READ;
}

static inline uint64_t
pie_copy_repaint_delay(uint64_t submitted, uint64_t now, uint32_t refresh_mhz)
{
	uint64_t refresh = refresh_mhz ? refresh_mhz : 60000;
	uint64_t interval = (1000000000000ULL + refresh - 1) / refresh;
	uint64_t elapsed = now >= submitted ? now - submitted : 0;
	return elapsed >= interval ? 0 : interval - elapsed;
}

#endif
