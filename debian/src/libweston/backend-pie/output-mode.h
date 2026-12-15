/* SPDX-License-Identifier: BSD-2-Clause */
/* Copyright (c) 2026 The Blueberry Pie OS Authors */
#ifndef PIE_OUTPUT_MODE_H
#define PIE_OUTPUT_MODE_H

#include <stdbool.h>
#include <stdint.h>
#include <pie/gpud_display.h>

#define PIE_MODE_PREFERRED 8U
#define PIE_MODE_SMOOTH_HZ 50U

static inline bool
pie_mode_fits(const struct gpud_display_mode *mode, const struct gpud_display_plane *primary)
{
	if (!mode->hdisplay || !mode->vdisplay)
		return false;
	if (primary && primary->max_width && mode->hdisplay > primary->max_width)
		return false;
	return !primary || !primary->max_height || mode->vdisplay <= primary->max_height;
}

static inline bool
pie_mode_better(const struct gpud_display_mode *mode, const struct gpud_display_mode *best)
{
	bool preferred = mode->type & PIE_MODE_PREFERRED, best_preferred = best->type & PIE_MODE_PREFERRED;
	bool smooth = mode->vrefresh >= PIE_MODE_SMOOTH_HZ, best_smooth = best->vrefresh >= PIE_MODE_SMOOTH_HZ;
	uint64_t area = (uint64_t)mode->hdisplay * mode->vdisplay;
	uint64_t best_area = (uint64_t)best->hdisplay * best->vdisplay;
	if (preferred != best_preferred) return preferred;
	if (smooth != best_smooth) return smooth;
	if (area != best_area) return area > best_area;
	return mode->vrefresh > best->vrefresh;
}

static inline const struct gpud_display_mode *
pie_output_mode(const struct gpud_display_output *output, const struct gpud_display_plane *primary)
{
	const struct gpud_display_mode *best = NULL;
	unsigned count = output->mode_count < GPUD_DISPLAY_MAX_MODES ? output->mode_count : GPUD_DISPLAY_MAX_MODES;
	if (pie_mode_fits(&output->current_mode, primary))
		return &output->current_mode;
	for (unsigned i = 0; i < count; i++)
		if (pie_mode_fits(&output->modes[i], primary) && (!best || pie_mode_better(&output->modes[i], best)))
			best = &output->modes[i];
	return best;
}

#endif
