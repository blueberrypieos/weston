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

#include "config.h"

#include <string.h>

#ifdef __ARM_NEON
#include <arm_neon.h>
#endif

#include <drm_fourcc.h>

#include "pie-convert.h"
#include "shared/helpers.h"

#define PACKED_BLOCK 240
#define PACKED_BUFFER (PACKED_BLOCK + 16)

enum coefficient {
	Y_OFFSET,
	Y_SCALE,
	CR_TO_R,
	CB_TO_G,
	CR_TO_G,
	CB_TO_B,
};

typedef void (*row_func)(uint8_t *target, const uint8_t *const planes[3],
			 size_t x, size_t end, const int16_t *k);

typedef size_t (*neon_func)(uint8_t *target, const uint8_t *const planes[3],
			    size_t x, size_t end, const int16_t *k);

struct plane_layout {
	uint8_t bytes;
	uint8_t width;
	uint8_t x_shift;
	uint8_t y_shift;
};

struct format {
	uint32_t format;
	uint32_t target;
	bool ten_bit;
	row_func row;
	neon_func neon;
	struct plane_layout planes[3];
};

static const int16_t limited_range[3][8] = {
	[PIE_CONVERT_BT601] = { 2048, 19077, 13075, -3209, -6660, 16525 },
	[PIE_CONVERT_BT709] = { 2048, 19077, 14686, -1747, -4366, 17305 },
	[PIE_CONVERT_BT2020] = { 2048, 19077, 13752, -1535, -5328, 17545 },
};

static const int16_t full_range_8[3][8] = {
	[PIE_CONVERT_BT601] = { 0, 16384, 11485, -2819, -5850, 14516 },
	[PIE_CONVERT_BT709] = { 0, 16384, 12901, -1535, -3835, 15201 },
	[PIE_CONVERT_BT2020] = { 0, 16384, 12080, -1348, -4681, 15412 },
};

static const int16_t full_range_10[3][8] = {
	[PIE_CONVERT_BT601] = { 0, 16336, 11452, -2811, -5833, 14474 },
	[PIE_CONVERT_BT709] = { 0, 16336, 12863, -1530, -3824, 15156 },
	[PIE_CONVERT_BT2020] = { 0, 16336, 12044, -1344, -4667, 15367 },
};

static inline uint32_t
load16(const uint8_t *p)
{
	uint16_t v;

	memcpy(&v, p, sizeof v);
	return v;
}

static inline uint32_t
load32(const uint8_t *p)
{
	uint32_t v;

	memcpy(&v, p, sizeof v);
	return v;
}

static inline void
store_pixel(uint8_t *target, size_t x, uint32_t a, uint32_t r, uint32_t g,
	    uint32_t b)
{
	uint32_t v = a << 24 | r << 16 | g << 8 | b;

	memcpy(target + x * 4, &v, sizeof v);
}

static inline int32_t
scale(int32_t v, int32_t k)
{
	return (v * k + 0x4000) >> 15;
}

static inline uint32_t
narrow(int32_t v)
{
	v = (v + 32) >> 6;
	return v < 0 ? 0 : v > 255 ? 255 : v;
}

static inline int32_t
luma8(uint32_t v)
{
	return v << 7;
}

static inline int32_t
chroma8(uint32_t v)
{
	return (int32_t)(v << 8) - 0x8000;
}

static inline int32_t
luma10(uint32_t v)
{
	return v >> 1 & 0x7fe0;
}

static inline int32_t
chroma10(uint32_t v)
{
	return (int32_t)(v & 0xffc0) - 0x8000;
}

static inline void
store_ycbcr(uint8_t *target, size_t x, int32_t y, int32_t cb, int32_t cr,
	    const int16_t *k)
{
	y = scale(y - k[Y_OFFSET], k[Y_SCALE]);
	store_pixel(target, x, 0xff,
		    narrow(y + scale(cr, k[CR_TO_R])),
		    narrow(y + scale(cb, k[CB_TO_G]) + scale(cr, k[CR_TO_G])),
		    narrow(y + scale(cb, k[CB_TO_B])));
}

static void
row_nv12(uint8_t *target, const uint8_t *const planes[3], size_t x,
	 size_t end, const int16_t *k)
{
	for (; x < end; x++) {
		const uint8_t *c = planes[1] + (x & ~(size_t)1);

		store_ycbcr(target, x, luma8(planes[0][x]), chroma8(c[0]),
			    chroma8(c[1]), k);
	}
}

static void
row_yuv420(uint8_t *target, const uint8_t *const planes[3], size_t x,
	   size_t end, const int16_t *k)
{
	for (; x < end; x++)
		store_ycbcr(target, x, luma8(planes[0][x]),
			    chroma8(planes[1][x / 2]),
			    chroma8(planes[2][x / 2]), k);
}

static void
row_yuyv(uint8_t *target, const uint8_t *const planes[3], size_t x,
	 size_t end, const int16_t *k)
{
	for (; x < end; x++) {
		const uint8_t *p = planes[0] + x / 2 * 4;

		store_ycbcr(target, x, luma8(p[x % 2 * 2]), chroma8(p[1]),
			    chroma8(p[3]), k);
	}
}

static void
row_uyvy(uint8_t *target, const uint8_t *const planes[3], size_t x,
	 size_t end, const int16_t *k)
{
	for (; x < end; x++) {
		const uint8_t *p = planes[0] + x / 2 * 4;

		store_ycbcr(target, x, luma8(p[x % 2 * 2 + 1]), chroma8(p[0]),
			    chroma8(p[2]), k);
	}
}

static void
row_p010(uint8_t *target, const uint8_t *const planes[3], size_t x,
	 size_t end, const int16_t *k)
{
	for (; x < end; x++) {
		const uint8_t *c = planes[1] + x / 2 * 4;

		store_ycbcr(target, x, luma10(load16(planes[0] + x * 2)),
			    chroma10(load16(c)), chroma10(load16(c + 2)), k);
	}
}

typedef const uint8_t *(*unpack_func)(uint16_t *buffer, const uint8_t *row,
				      size_t first, size_t count);

static void
unpack_nv15_elements(uint16_t *out, const uint8_t *in, size_t elements)
{
	for (; elements; elements--, in += 5, out += 4) {
		uint64_t v = load32(in) | (uint64_t)in[4] << 32;

		for (int i = 0; i < 4; i++)
			out[i] = (v >> (10 * i) & 0x3ff) << 6;
	}
}

static void
unpack_p030_elements(uint16_t *out, const uint8_t *in, size_t elements)
{
	for (; elements; elements--, in += 4, out += 3) {
		uint32_t v = load32(in);

		for (int i = 0; i < 3; i++)
			out[i] = (v >> (10 * i) & 0x3ff) << 6;
	}
}

static const uint8_t *
unpack_nv15(uint16_t *buffer, const uint8_t *row, size_t first, size_t count)
{
	size_t skip = first % 4;

	unpack_nv15_elements(buffer, row + first / 4 * 5,
			     (skip + count + 3) / 4);
	return (const uint8_t *)(buffer + skip);
}

static const uint8_t *
unpack_p030(uint16_t *buffer, const uint8_t *row, size_t first, size_t count)
{
	size_t skip = first % 3;

	unpack_p030_elements(buffer, row + first / 3 * 4,
			     (skip + count + 2) / 3);
	return (const uint8_t *)(buffer + skip);
}

static inline void
row_packed(uint8_t *target, const uint8_t *const planes[3], size_t x,
	   size_t end, const int16_t *k, unpack_func unpack, neon_func neon)
{
	uint16_t luma[PACKED_BUFFER], chroma[PACKED_BUFFER];

	while (x < end) {
		size_t base = x & ~(size_t)1;
		size_t count = MIN(end - base, PACKED_BLOCK);
		const uint8_t *const unpacked[3] = {
			unpack(luma, planes[0], base, count),
			unpack(chroma, planes[1], base, (count + 1) & ~(size_t)1),
		};
		uint8_t *out = target + base * 4;

		x -= base;
		if (neon && x == 0)
			x = neon(out, unpacked, x, count, k);
		row_p010(out, unpacked, x, count, k);
		x = base + count;
	}
}

static void
row_nv15(uint8_t *target, const uint8_t *const planes[3], size_t x,
	 size_t end, const int16_t *k)
{
	row_packed(target, planes, x, end, k, unpack_nv15, NULL);
}

static void
row_p030(uint8_t *target, const uint8_t *const planes[3], size_t x,
	 size_t end, const int16_t *k)
{
	row_packed(target, planes, x, end, k, unpack_p030, NULL);
}

static inline void
store_2101010(uint8_t *target, size_t x, uint32_t v, bool swap, bool alpha)
{
	uint32_t low = scale(v & 0x3ff, 8168);
	uint32_t high = scale(v >> 20 & 0x3ff, 8168);

	store_pixel(target, x, alpha ? (v >> 30) * 85 : 0xff,
		    swap ? low : high, scale(v >> 10 & 0x3ff, 8168),
		    swap ? high : low);
}

static inline uint32_t
half_to_unorm8(uint32_t v)
{
	uint32_t exponent = v >> 10 & 0x1f;
	uint32_t mantissa = v & 0x3ff;

	if (v > 0x7c00)
		return 0;
	if (v >= 0x3c00)
		return 255;
	if (exponent)
		mantissa |= 0x400;
	else
		exponent = 1;
	return (mantissa * 255 + (1U << (24 - exponent))) >> (25 - exponent);
}

static inline void
store_half(uint8_t *target, size_t x, const uint8_t *p, bool alpha)
{
	store_pixel(target, x, alpha ? half_to_unorm8(load16(p + 6)) : 0xff,
		    half_to_unorm8(load16(p)), half_to_unorm8(load16(p + 2)),
		    half_to_unorm8(load16(p + 4)));
}

#ifdef __ARM_NEON

static inline void
neon_store(uint8_t *target, int16x8_t r0, int16x8_t r1, int16x8_t g0,
	   int16x8_t g1, int16x8_t b0, int16x8_t b1)
{
	uint8x16x4_t pixels = {{
		vqrshrun_high_n_s16(vqrshrun_n_s16(b0, 6), b1, 6),
		vqrshrun_high_n_s16(vqrshrun_n_s16(g0, 6), g1, 6),
		vqrshrun_high_n_s16(vqrshrun_n_s16(r0, 6), r1, 6),
		vdupq_n_u8(0xff),
	}};

	vst4q_u8(target, pixels);
}

static inline void
neon_ycbcr(uint8_t *target, uint16x8_t luma0, uint16x8_t luma1,
	   uint16x8_t chroma_b, uint16x8_t chroma_r, int16x8_t k)
{
	int16x8_t offset = vdupq_laneq_s16(k, Y_OFFSET);
	int16x8_t y0 = vqrdmulhq_laneq_s16(vsubq_s16(vreinterpretq_s16_u16(luma0),
						     offset), k, Y_SCALE);
	int16x8_t y1 = vqrdmulhq_laneq_s16(vsubq_s16(vreinterpretq_s16_u16(luma1),
						     offset), k, Y_SCALE);
	uint16x8_t sign = vdupq_n_u16(0x8000);
	int16x8_t cb = vreinterpretq_s16_u16(veorq_u16(chroma_b, sign));
	int16x8_t cr = vreinterpretq_s16_u16(veorq_u16(chroma_r, sign));
	int16x8_t r = vqrdmulhq_laneq_s16(cr, k, CR_TO_R);
	int16x8_t g = vaddq_s16(vqrdmulhq_laneq_s16(cb, k, CB_TO_G),
				vqrdmulhq_laneq_s16(cr, k, CR_TO_G));
	int16x8_t b = vqrdmulhq_laneq_s16(cb, k, CB_TO_B);

	neon_store(target,
		   vqaddq_s16(y0, vzip1q_s16(r, r)),
		   vqaddq_s16(y1, vzip2q_s16(r, r)),
		   vqaddq_s16(y0, vzip1q_s16(g, g)),
		   vqaddq_s16(y1, vzip2q_s16(g, g)),
		   vqaddq_s16(y0, vzip1q_s16(b, b)),
		   vqaddq_s16(y1, vzip2q_s16(b, b)));
}

static inline void
neon_ycbcr8(uint8_t *target, uint8x16_t luma, uint8x16_t chroma, int16x8_t k)
{
	uint16x8_t c = vreinterpretq_u16_u8(chroma);

	neon_ycbcr(target, vshll_n_u8(vget_low_u8(luma), 7),
		   vshll_high_n_u8(luma, 7), vshlq_n_u16(c, 8),
		   vandq_u16(c, vdupq_n_u16(0xff00)), k);
}

static size_t
neon_nv12(uint8_t *target, const uint8_t *const planes[3], size_t x,
	  size_t end, const int16_t *k)
{
	int16x8_t kv = vld1q_s16(k);

	for (; end - x >= 16; x += 16)
		neon_ycbcr8(target + x * 4, vld1q_u8(planes[0] + x),
			    vld1q_u8(planes[1] + x), kv);
	return x;
}

static size_t
neon_yuv420(uint8_t *target, const uint8_t *const planes[3], size_t x,
	    size_t end, const int16_t *k)
{
	int16x8_t kv = vld1q_s16(k);

	for (; end - x >= 16; x += 16) {
		uint8x16_t y = vld1q_u8(planes[0] + x);

		neon_ycbcr(target + x * 4, vshll_n_u8(vget_low_u8(y), 7),
			   vshll_high_n_u8(y, 7),
			   vshll_n_u8(vld1_u8(planes[1] + x / 2), 8),
			   vshll_n_u8(vld1_u8(planes[2] + x / 2), 8), kv);
	}
	return x;
}

static size_t
neon_yuyv(uint8_t *target, const uint8_t *const planes[3], size_t x,
	  size_t end, const int16_t *k)
{
	int16x8_t kv = vld1q_s16(k);

	for (; end - x >= 16; x += 16) {
		uint8x16x2_t p = vld2q_u8(planes[0] + x * 2);

		neon_ycbcr8(target + x * 4, p.val[0], p.val[1], kv);
	}
	return x;
}

static size_t
neon_uyvy(uint8_t *target, const uint8_t *const planes[3], size_t x,
	  size_t end, const int16_t *k)
{
	int16x8_t kv = vld1q_s16(k);

	for (; end - x >= 16; x += 16) {
		uint8x16x2_t p = vld2q_u8(planes[0] + x * 2);

		neon_ycbcr8(target + x * 4, p.val[1], p.val[0], kv);
	}
	return x;
}

static inline uint16x8_t
neon_load16(const uint8_t *p)
{
	return vreinterpretq_u16_u8(vld1q_u8(p));
}

static size_t
neon_p010(uint8_t *target, const uint8_t *const planes[3], size_t x,
	  size_t end, const int16_t *k)
{
	int16x8_t kv = vld1q_s16(k);
	uint16x8_t luma_mask = vdupq_n_u16(0x7fe0);
	uint16x8_t chroma_mask = vdupq_n_u16(0xffc0);

	for (; end - x >= 16; x += 16) {
		uint16x8_t y0 = neon_load16(planes[0] + x * 2);
		uint16x8_t y1 = neon_load16(planes[0] + x * 2 + 16);
		uint16x8_t c0 = neon_load16(planes[1] + x * 2);
		uint16x8_t c1 = neon_load16(planes[1] + x * 2 + 16);

		neon_ycbcr(target + x * 4,
			   vandq_u16(vshrq_n_u16(y0, 1), luma_mask),
			   vandq_u16(vshrq_n_u16(y1, 1), luma_mask),
			   vandq_u16(vuzp1q_u16(c0, c1), chroma_mask),
			   vandq_u16(vuzp2q_u16(c0, c1), chroma_mask), kv);
	}
	return x;
}

static const uint8_t *
neon_unpack_nv15(uint16_t *buffer, const uint8_t *row, size_t first,
		 size_t count)
{
	static const uint8_t bytes[16] = {
		0, 1, 1, 2, 2, 3, 3, 4, 5, 6, 6, 7, 7, 8, 8, 9,
	};
	static const int16_t shifts[8] = { 6, 4, 2, 0, 6, 4, 2, 0 };
	uint8x16_t index = vld1q_u8(bytes);
	int16x8_t shift = vld1q_s16(shifts);
	uint16x8_t mask = vdupq_n_u16(0xffc0);
	size_t skip = first % 4;
	size_t elements = (skip + count + 3) / 4;
	const uint8_t *in = row + first / 4 * 5;
	uint16_t *out = buffer;

	for (; elements >= 4; elements -= 2, in += 10, out += 8) {
		uint8x16_t v = vqtbl1q_u8(vld1q_u8(in), index);

		vst1q_u16(out, vandq_u16(vshlq_u16(vreinterpretq_u16_u8(v),
						   shift), mask));
	}
	unpack_nv15_elements(out, in, elements);
	return (const uint8_t *)(buffer + skip);
}

static const uint8_t *
neon_unpack_p030(uint16_t *buffer, const uint8_t *row, size_t first,
		 size_t count)
{
	static const uint8_t bytes[32] = {
		0, 1, 1, 2, 2, 3, 4, 5, 5, 6, 6, 7, 8, 9, 9, 10,
		10, 11, 12, 13, 13, 14, 14, 15,
	};
	static const int16_t shifts[16] = {
		6, 4, 2, 6, 4, 2, 6, 4, 2, 6, 4, 2,
	};
	uint8x16_t index0 = vld1q_u8(bytes);
	uint8x8_t index1 = vld1_u8(bytes + 16);
	int16x8_t shift0 = vld1q_s16(shifts);
	int16x4_t shift1 = vld1_s16(shifts + 8);
	uint16x8_t mask = vdupq_n_u16(0xffc0);
	size_t skip = first % 3;
	size_t elements = (skip + count + 2) / 3;
	const uint8_t *in = row + first / 3 * 4;
	uint16_t *out = buffer;

	for (; elements >= 4; elements -= 4, in += 16, out += 12) {
		uint8x16_t v = vld1q_u8(in);
		uint16x8_t v0 = vreinterpretq_u16_u8(vqtbl1q_u8(v, index0));
		uint16x4_t v1 = vreinterpret_u16_u8(vqtbl1_u8(v, index1));

		vst1q_u16(out, vandq_u16(vshlq_u16(v0, shift0), mask));
		vst1_u16(out + 8, vand_u16(vshl_u16(v1, shift1),
					   vget_low_u16(mask)));
	}
	unpack_p030_elements(out, in, elements);
	return (const uint8_t *)(buffer + skip);
}

static size_t
neon_nv15(uint8_t *target, const uint8_t *const planes[3], size_t x,
	  size_t end, const int16_t *k)
{
	row_packed(target, planes, x, end, k, neon_unpack_nv15, neon_p010);
	return end;
}

static size_t
neon_p030(uint8_t *target, const uint8_t *const planes[3], size_t x,
	  size_t end, const int16_t *k)
{
	row_packed(target, planes, x, end, k, neon_unpack_p030, neon_p010);
	return end;
}

static inline uint8x16_t
neon_unorm10(uint16x8_t v0, uint16x8_t v1)
{
	int16x8_t mask = vdupq_n_s16(0x3ff);
	int16x8_t s0 = vandq_s16(vreinterpretq_s16_u16(v0), mask);
	int16x8_t s1 = vandq_s16(vreinterpretq_s16_u16(v1), mask);

	return vuzp1q_u8(vreinterpretq_u8_s16(vqrdmulhq_n_s16(s0, 8168)),
			 vreinterpretq_u8_s16(vqrdmulhq_n_s16(s1, 8168)));
}

static inline size_t
neon_2101010(uint8_t *target, const uint8_t *row, size_t x, size_t end,
	     bool swap, bool alpha)
{
	for (; end - x >= 16; x += 16) {
		const uint8_t *in = row + x * 4;
		uint16x8_t v0 = neon_load16(in);
		uint16x8_t v1 = neon_load16(in + 16);
		uint16x8_t v2 = neon_load16(in + 32);
		uint16x8_t v3 = neon_load16(in + 48);
		uint16x8_t low0 = vuzp1q_u16(v0, v1);
		uint16x8_t low1 = vuzp1q_u16(v2, v3);
		uint16x8_t high0 = vuzp2q_u16(v0, v1);
		uint16x8_t high1 = vuzp2q_u16(v2, v3);
		uint8x16x4_t pixels;

		pixels.val[swap ? 2 : 0] = neon_unorm10(low0, low1);
		pixels.val[1] = neon_unorm10(
			vsliq_n_u16(vshrq_n_u16(low0, 10), high0, 6),
			vsliq_n_u16(vshrq_n_u16(low1, 10), high1, 6));
		pixels.val[swap ? 0 : 2] = neon_unorm10(vshrq_n_u16(high0, 4),
							vshrq_n_u16(high1, 4));
		if (alpha)
			pixels.val[3] = vmulq_u8(
				vuzp1q_u8(vreinterpretq_u8_u16(vshrq_n_u16(high0, 14)),
					  vreinterpretq_u8_u16(vshrq_n_u16(high1, 14))),
				vdupq_n_u8(85));
		else
			pixels.val[3] = vdupq_n_u8(0xff);
		vst4q_u8(target + x * 4, pixels);
	}
	return x;
}

static inline uint16x8_t
neon_half2(const uint8_t *p, float32x4_t scale)
{
	float16x8_t v = vreinterpretq_f16_u8(vld1q_u8(p));
	uint32x4_t v0 = vcvtaq_u32_f32(vmulq_f32(vcvt_f32_f16(vget_low_f16(v)),
						 scale));
	uint32x4_t v1 = vcvtaq_u32_f32(vmulq_f32(vcvt_high_f32_f16(v), scale));

	return vqmovn_high_u32(vqmovn_u32(v0), v1);
}

static inline size_t
neon_half(uint8_t *target, const uint8_t *row, size_t x, size_t end,
	  bool alpha)
{
	static const uint8_t bytes[16] = {
		2, 1, 0, 3, 6, 5, 4, 7, 10, 9, 8, 11, 14, 13, 12, 15,
	};
	uint8x16_t index = vld1q_u8(bytes);
	uint8x16_t opaque = vreinterpretq_u8_u32(vdupq_n_u32(0xff000000));
	float32x4_t scale = vdupq_n_f32(255.0f);

	for (; end - x >= 4; x += 4) {
		const uint8_t *in = row + x * 8;
		uint8x16_t v = vqmovn_high_u16(vqmovn_u16(neon_half2(in, scale)),
					       neon_half2(in + 16, scale));

		v = vqtbl1q_u8(v, index);
		if (!alpha)
			v = vorrq_u8(v, opaque);
		vst1q_u8(target + x * 4, v);
	}
	return x;
}

#define NEON(func) func
#define NEON_ROW(name, call) \
static size_t \
neon_##name(uint8_t *target, const uint8_t *const planes[3], size_t x, \
	    size_t end, const int16_t *k) \
{ \
	return call; \
}

#else

#define NEON(func) NULL
#define NEON_ROW(name, call)

#endif

#define RGB_ROW(name, store, neon_call) \
static void \
row_##name(uint8_t *target, const uint8_t *const planes[3], size_t x, \
	   size_t end, const int16_t *k) \
{ \
	for (; x < end; x++) \
		store; \
} \
NEON_ROW(name, neon_call)

RGB_ROW(xrgb2101010,
	store_2101010(target, x, load32(planes[0] + x * 4), false, false),
	neon_2101010(target, planes[0], x, end, false, false))
RGB_ROW(argb2101010,
	store_2101010(target, x, load32(planes[0] + x * 4), false, true),
	neon_2101010(target, planes[0], x, end, false, true))
RGB_ROW(xbgr2101010,
	store_2101010(target, x, load32(planes[0] + x * 4), true, false),
	neon_2101010(target, planes[0], x, end, true, false))
RGB_ROW(abgr2101010,
	store_2101010(target, x, load32(planes[0] + x * 4), true, true),
	neon_2101010(target, planes[0], x, end, true, true))
RGB_ROW(xbgr16161616f,
	store_half(target, x, planes[0] + x * 8, false),
	neon_half(target, planes[0], x, end, false))
RGB_ROW(abgr16161616f,
	store_half(target, x, planes[0] + x * 8, true),
	neon_half(target, planes[0], x, end, true))

#define X8 DRM_FORMAT_XRGB8888
#define A8 DRM_FORMAT_ARGB8888

static const struct format formats[] = {
	{ DRM_FORMAT_NV12, X8, false, row_nv12, NEON(neon_nv12),
	  { { 1, 1, 0, 0 }, { 2, 1, 1, 1 } } },
	{ DRM_FORMAT_NV16, X8, false, row_nv12, NEON(neon_nv12),
	  { { 1, 1, 0, 0 }, { 2, 1, 1, 0 } } },
	{ DRM_FORMAT_YUV420, X8, false, row_yuv420, NEON(neon_yuv420),
	  { { 1, 1, 0, 0 }, { 1, 1, 1, 1 }, { 1, 1, 1, 1 } } },
	{ DRM_FORMAT_YUYV, X8, false, row_yuyv, NEON(neon_yuyv),
	  { { 4, 2, 0, 0 } } },
	{ DRM_FORMAT_UYVY, X8, false, row_uyvy, NEON(neon_uyvy),
	  { { 4, 2, 0, 0 } } },
	{ DRM_FORMAT_P010, X8, true, row_p010, NEON(neon_p010),
	  { { 2, 1, 0, 0 }, { 4, 1, 1, 1 } } },
	{ DRM_FORMAT_NV15, X8, true, row_nv15, NEON(neon_nv15),
	  { { 5, 4, 0, 0 }, { 5, 2, 1, 1 } } },
	{ DRM_FORMAT_NV20, X8, true, row_nv15, NEON(neon_nv15),
	  { { 5, 4, 0, 0 }, { 5, 2, 1, 0 } } },
	{ DRM_FORMAT_P030, X8, true, row_p030, NEON(neon_p030),
	  { { 4, 3, 0, 0 }, { 8, 3, 1, 1 } } },
	{ DRM_FORMAT_XRGB2101010, X8, false, row_xrgb2101010,
	  NEON(neon_xrgb2101010), { { 4, 1, 0, 0 } } },
	{ DRM_FORMAT_ARGB2101010, A8, false, row_argb2101010,
	  NEON(neon_argb2101010), { { 4, 1, 0, 0 } } },
	{ DRM_FORMAT_XBGR2101010, X8, false, row_xbgr2101010,
	  NEON(neon_xbgr2101010), { { 4, 1, 0, 0 } } },
	{ DRM_FORMAT_ABGR2101010, A8, false, row_abgr2101010,
	  NEON(neon_abgr2101010), { { 4, 1, 0, 0 } } },
	{ DRM_FORMAT_XBGR16161616F, X8, false, row_xbgr16161616f,
	  NEON(neon_xbgr16161616f), { { 8, 1, 0, 0 } } },
	{ DRM_FORMAT_ABGR16161616F, A8, false, row_abgr16161616f,
	  NEON(neon_abgr16161616f), { { 8, 1, 0, 0 } } },
};

static const struct format *
find_format(uint32_t format)
{
	for (size_t i = 0; i < ARRAY_LENGTH(formats); i++)
		if (formats[i].format == format)
			return &formats[i];
	return NULL;
}

static bool
plane_fits(uint64_t size, uint64_t offset, uint64_t stride, uint64_t row,
	   uint64_t rows)
{
	return stride >= row && offset + (rows - 1) * stride + row <= size;
}

static uint64_t
divide_up(uint64_t value, uint64_t divisor)
{
	return (value + divisor - 1) / divisor;
}

static bool
convert(const struct pie_convert_source *source,
	const struct pie_convert_target *target,
	int32_t x, int32_t y, int32_t width, int32_t height, bool use_neon)
{
	const struct format *format = find_format(source->format);
	const int16_t *k;
	int64_t x_end = MIN((int64_t)x + width, source->width);
	int64_t y_end = MIN((int64_t)y + height, source->height);

	if (!format || !source->data || !target->data ||
	    source->width <= 0 || source->height <= 0 ||
	    width < 0 || height < 0 ||
	    (unsigned int)source->matrix > PIE_CONVERT_BT2020 ||
	    (unsigned int)source->range > PIE_CONVERT_FULL)
		return false;
	if (!plane_fits(target->size, 0, target->stride,
			(uint64_t)source->width * 4, source->height))
		return false;
	for (int i = 0; i < 3; i++) {
		const struct plane_layout *plane = &format->planes[i];
		uint64_t columns, rows;

		if (!plane->bytes)
			break;
		columns = divide_up(source->width, 1U << plane->x_shift);
		rows = divide_up(source->height, 1U << plane->y_shift);
		if (!plane_fits(source->size, source->offsets[i],
				source->strides[i],
				divide_up(columns, plane->width) * plane->bytes,
				rows))
			return false;
	}

	if (source->range == PIE_CONVERT_LIMITED)
		k = limited_range[source->matrix];
	else if (format->ten_bit)
		k = full_range_10[source->matrix];
	else
		k = full_range_8[source->matrix];

	x = MAX(x, 0);
	y = MAX(y, 0);
	if (x >= x_end)
		return true;
	for (; y < y_end; y++) {
		const uint8_t *planes[3] = { NULL };
		uint8_t *out = (uint8_t *)target->data +
			       (size_t)y * target->stride;
		size_t start = x;

		for (int i = 0; i < 3 && format->planes[i].bytes; i++)
			planes[i] = (const uint8_t *)source->data +
				    source->offsets[i] +
				    (size_t)(y >> format->planes[i].y_shift) *
				    source->strides[i];
		if (use_neon && format->neon) {
			if (start % 2) {
				format->row(out, planes, start, start + 1, k);
				start++;
			}
			start = format->neon(out, planes, start, x_end, k);
		}
		format->row(out, planes, start, x_end, k);
	}
	return true;
}

uint32_t
pie_convert_target_format(uint32_t format)
{
	const struct format *found = find_format(format);

	return found ? found->target : 0;
}

bool
pie_convert(const struct pie_convert_source *source,
	    const struct pie_convert_target *target,
	    int32_t x, int32_t y, int32_t width, int32_t height)
{
	return convert(source, target, x, y, width, height, true);
}
