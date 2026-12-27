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

#ifndef WESTON_PIE_CONVERT_H
#define WESTON_PIE_CONVERT_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/*
 * Usage:
 *
 * pie_convert_target_format() returns DRM_FORMAT_XRGB8888 or
 * DRM_FORMAT_ARGB8888 for a DRM format that pie_convert() reads, and 0 for
 * any other format.
 *
 * pie_convert() converts the part of the rectangle that lies in the image.
 * The source and the target have the same size in pixels, and the rectangle
 * has the same position in both. It returns false and writes nothing when an
 * argument is not valid or a plane does not fit in its memory.
 *
 * Offsets and strides are in bytes and need no alignment. The size is the
 * number of readable or writable bytes from data. Planes are in the order of
 * the DRM format. A sub-sampled plane has its size rounded up. The matrix and
 * the range are for YCbCr formats and have no effect on the others.
 *
 * The source memory can change during the call. Only the colours depend on
 * its contents.
 */

enum pie_convert_matrix {
	PIE_CONVERT_BT601,
	PIE_CONVERT_BT709,
	PIE_CONVERT_BT2020,
};

enum pie_convert_range {
	PIE_CONVERT_LIMITED,
	PIE_CONVERT_FULL,
};

struct pie_convert_source {
	const void *data;
	size_t size;
	uint32_t format;
	int32_t width, height;
	uint32_t offsets[3];
	uint32_t strides[3];
	enum pie_convert_matrix matrix;
	enum pie_convert_range range;
};

struct pie_convert_target {
	void *data;
	size_t size;
	uint32_t stride;
};

uint32_t
pie_convert_target_format(uint32_t format);

bool
pie_convert(const struct pie_convert_source *source,
	    const struct pie_convert_target *target,
	    int32_t x, int32_t y, int32_t width, int32_t height);

#endif /* WESTON_PIE_CONVERT_H */
