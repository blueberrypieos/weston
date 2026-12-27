/* SPDX-License-Identifier: BSD-2-Clause */
/* Copyright (c) 2026 The Blueberry Pie OS Authors */
#ifndef PIE_BUFFER_LAYOUT_H
#define PIE_BUFFER_LAYOUT_H

#include <stdbool.h>
#include <stdint.h>
#include <pie/gpud_display.h>
#include <libweston/colorimetry.h>
#include "iosurface-buffer.h"

/* Return whether a buffer needs GPUD_DISPLAY_CAP_LAYOUTS. The modifier counts
 * when the display reads this buffer and not a later one. */
static inline bool
pie_layout_extended(const struct pie_iosurface_buffer *buffer, bool own_modifier)
{
	return buffer->ycbcr || buffer->plane_count > 1 ||
	       (own_modifier && buffer->modifier != GPUD_DISPLAY_MOD_LINEAR);
}

static inline void
pie_layout_fill(struct gpud_display_buffer_layout *layout, const struct pie_iosurface_buffer *buffer)
{
	layout->plane_count = buffer->plane_count;
	layout->modifier = buffer->modifier;
	for (unsigned int i = 0; i < buffer->plane_count; i++) {
		layout->offsets[i] = buffer->offsets[i];
		layout->pitches[i] = buffer->pitches[i];
	}
}

static inline uint32_t
pie_colour_flags(enum weston_color_matrix_coef matrix, enum weston_color_quant_range range)
{
	return (matrix == WESTON_COLOR_MATRIX_COEF_BT601 ? GPUD_DISPLAY_STATE_MATRIX_BT601 :
		matrix == WESTON_COLOR_MATRIX_COEF_BT2020 ? GPUD_DISPLAY_STATE_MATRIX_BT2020 :
		GPUD_DISPLAY_STATE_MATRIX_BT709) |
	       (range == WESTON_COLOR_QUANT_RANGE_FULL ? GPUD_DISPLAY_STATE_RANGE_FULL : 0);
}

#endif
