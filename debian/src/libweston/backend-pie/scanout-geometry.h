/* SPDX-License-Identifier: BSD-2-Clause */
/* Copyright (c) 2026 The Blueberry Pie OS Authors */

#ifndef PIE_SCANOUT_GEOMETRY_H
#define PIE_SCANOUT_GEOMETRY_H

#include <stdbool.h>
#include <stdint.h>

struct pie_scanout_rect {
	uint32_t x, y, width, height;
};

static inline bool
pie_scanout_fit(uint32_t source_width, uint32_t source_height,
		uint32_t output_width, uint32_t output_height,
		struct pie_scanout_rect *rect)
{
	uint64_t w = output_width, h;
	if (!source_width || !source_height || !output_width || !output_height)
		return false;
	h = w * source_height / source_width;
	if (h > output_height) {
		h = output_height;
		w = h * source_width / source_height;
	}
	if (!w || !h)
		return false;
	*rect = (struct pie_scanout_rect) {
		.x = (output_width - w) / 2,
		.y = (output_height - h) / 2,
		.width = w,
		.height = h,
	};
	return true;
}

#endif
