/* SPDX-License-Identifier: BSD-2-Clause */
/* Copyright (c) 2026 The Blueberry Pie OS Authors */
#ifndef PIE_SCANOUT_OFFER_H
#define PIE_SCANOUT_OFFER_H

#include <stdbool.h>
#include <stdint.h>

#include "display-protocol.h"
#include "iosurface-buffer.h"

#define PIE_OFFER_DELAY_NS 2000000000ULL
#define PIE_WITHDRAW_DELAY_NS 500000000ULL

static inline bool
pie_scanout_pair(const struct gpud_display_plane *plane, unsigned index,
	const struct pie_iosurface_format_modifier *advertised, unsigned count)
{
	for (unsigned i = 0; i < count; i++)
		if (advertised[i].format == plane->formats[index].fourcc &&
		    advertised[i].modifier == plane->formats[index].modifier)
			return true;
	return false;
}

static inline bool
pie_pairs_tiled(const struct pie_iosurface_format_modifier *pairs, unsigned count)
{
	for (unsigned i = 0; i < count; i++)
		if (pairs[i].modifier != GPUD_DISPLAY_MOD_LINEAR) return true;
	return false;
}

/*
 * List the pairs of a plane that clients can use, tiled pairs first.
 * pairs holds GPUD_DISPLAY_MAX_FORMATS entries. Returns the number listed.
 */
static inline unsigned
pie_scanout_pairs(const struct gpud_display_plane *plane,
	const struct pie_iosurface_format_modifier *advertised, unsigned count,
	struct pie_iosurface_format_modifier *pairs)
{
	unsigned n = 0;
	for (int linear = 0; linear < 2; linear++)
		for (unsigned i = 0; i < plane->format_count && i < GPUD_DISPLAY_MAX_FORMATS; i++)
			if ((plane->formats[i].modifier == GPUD_DISPLAY_MOD_LINEAR) == linear &&
			    pie_scanout_pair(plane, i, advertised, count))
				pairs[n++] = (struct pie_iosurface_format_modifier){
					plane->formats[i].fourcc, plane->formats[i].modifier };
	return n;
}

static inline bool
pie_pairs_equal(const struct pie_iosurface_format_modifier *a, unsigned a_count,
	const struct pie_iosurface_format_modifier *b, unsigned b_count)
{
	if (a_count != b_count) return false;
	for (unsigned i = 0; i < a_count; i++)
		if (a[i].format != b[i].format || a[i].modifier != b[i].modifier) return false;
	return true;
}

/* Find a layout in which clients can bring a format to a plane. */
static inline bool
pie_scanout_modifier(const struct gpud_display_plane *plane, uint32_t fourcc,
	const struct pie_iosurface_format_modifier *advertised, unsigned count,
	uint64_t *modifier)
{
	struct pie_iosurface_format_modifier pairs[GPUD_DISPLAY_MAX_FORMATS];
	unsigned n = pie_scanout_pairs(plane, advertised, count, pairs);
	for (unsigned i = 0; i < n; i++)
		if (pairs[i].format == fourcc) {
			*modifier = pairs[i].modifier;
			return true;
		}
	return false;
}

/*
 * Judge one repaint. Returns true when the offer must change to eligible:
 * after 2 s for an offer and 0.5 s for a withdrawal, or at once.
 */
static inline bool
pie_offer_due(int *pending, uint64_t *since, bool eligible, bool offered,
	bool at_once, uint64_t now)
{
	if (eligible == offered) {
		*pending = 0;
		return false;
	}
	if (*pending != (eligible ? 1 : -1)) {
		*pending = eligible ? 1 : -1;
		*since = now;
	}
	return at_once || now - *since >= (eligible ? PIE_OFFER_DELAY_NS : PIE_WITHDRAW_DELAY_NS);
}

#endif
