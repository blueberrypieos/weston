/* SPDX-License-Identifier: BSD-2-Clause */
/* Copyright (c) 2026 The Blueberry Pie OS Authors */
#ifndef PIE_IOSURFACE_LAYOUT_H
#define PIE_IOSURFACE_LAYOUT_H

#include <stdbool.h>
#include <stdint.h>
#include <mach/mach.h>
#include <mach/mach_vm.h>
#include <IOSurface/IOSurfaceRef.h>
#include <IOSurface/IOSurfacePIE.h>

#define PIE_IOSURFACE_MAX_DIMENSION 8192
#define PIE_IOSURFACE_MAX_BYTES (256U * 1024 * 1024)
#define PIE_IOSURFACE_ROW_ALIGNMENT 256U
#define PIE_IOSURFACE_PAGE_ALIGNMENT 65536U
#define PIE_IOSURFACE_PLANE_ALIGNMENT 4096U
#define PIE_IOSURFACE_TILED_READ_AHEAD 64U
#define PIE_IOSURFACE_TILED_PAGE 4096U

static inline uint64_t
pie_iosurface_round_up(uint64_t size, uint64_t alignment)
{
	return (size + alignment - 1) & ~(alignment - 1);
}

static inline bool
pie_iosurface_at_mapping_start(IOSurfaceRef surface, size_t bytes)
{
	void *base = IOSurfaceGetBaseAddress(surface);
	mach_vm_address_t address = (uintptr_t)base;
	mach_vm_size_t size;
	vm_region_submap_info_data_64_t info;
	mach_msg_type_number_t count = VM_REGION_SUBMAP_INFO_COUNT_64;
	natural_t depth = 0;

	if (!base || mach_vm_region_recurse(mach_task_self(), &address, &size,
			&depth, (vm_region_recurse_info_t)&info, &count) != KERN_SUCCESS)
		return false;
	return address == (uintptr_t)base && size >= bytes;
}

static inline bool
pie_iosurface_layout_valid(IOSurfaceRef surface, size_t pixel_bytes)
{
	size_t width = IOSurfaceGetWidth(surface);
	size_t height = IOSurfaceGetHeight(surface);
	size_t pitch = IOSurfaceGetBytesPerRow(surface);
	size_t bytes = IOSurfaceGetAllocSize(surface);
	size_t planes = IOSurfaceGetPlaneCount(surface);
	uint64_t packed, max_pitch, max_bytes;
	void *base;

	if (!width || width > PIE_IOSURFACE_MAX_DIMENSION ||
	    !height || height > PIE_IOSURFACE_MAX_DIMENSION ||
	    !pixel_bytes || IOSurfaceGetBytesPerElement(surface) != pixel_bytes ||
	    IOSurfaceGetElementWidth(surface) != 1 ||
	    IOSurfaceGetElementHeight(surface) != 1 ||
	    pitch > INT32_MAX || pixel_bytes > pitch / width ||
	    pitch % pixel_bytes || pitch % 4 || bytes > PIE_IOSURFACE_MAX_BYTES)
		return false;

	packed = width * pixel_bytes;
	max_pitch = pie_iosurface_round_up(packed, PIE_IOSURFACE_ROW_ALIGNMENT);
	max_bytes = pie_iosurface_round_up(height * max_pitch, PIE_IOSURFACE_PAGE_ALIGNMENT);
	if (pitch > max_pitch || bytes > max_bytes ||
	    bytes < (uint64_t)pitch * (height - 1) + packed)
		return false;

	if (!planes)
		return pie_iosurface_at_mapping_start(surface, bytes);
	if (planes != 1 ||
	    IOSurfaceGetWidthOfPlane(surface, 0) != width ||
	    IOSurfaceGetHeightOfPlane(surface, 0) != height ||
	    IOSurfaceGetElementWidthOfPlane(surface, 0) != 1 ||
	    IOSurfaceGetElementHeightOfPlane(surface, 0) != 1 ||
	    IOSurfaceGetBytesPerElementOfPlane(surface, 0) != pixel_bytes ||
	    IOSurfaceGetBytesPerRowOfPlane(surface, 0) != pitch)
		return false;
	base = IOSurfaceGetBaseAddress(surface);
	return base && IOSurfaceGetBaseAddressOfPlane(surface, 0) == base;
}

/*
 * Check an IOSurface in a tiled layout. layout_bytes is the size of the
 * layout for the pitch of the surface, or 0 when the pitch is wrong.
 */
static inline bool
pie_iosurface_tiled_layout_valid(IOSurfaceRef surface, size_t pixel_bytes, uint64_t layout_bytes)
{
	size_t width = IOSurfaceGetWidth(surface);
	size_t height = IOSurfaceGetHeight(surface);
	size_t bytes = IOSurfaceGetAllocSize(surface);
	size_t planes = IOSurfaceGetPlaneCount(surface);
	void *base;

	if (!width || width > PIE_IOSURFACE_MAX_DIMENSION ||
	    !height || height > PIE_IOSURFACE_MAX_DIMENSION ||
	    !pixel_bytes || IOSurfaceGetBytesPerElement(surface) != pixel_bytes ||
	    IOSurfaceGetElementWidth(surface) != 1 ||
	    IOSurfaceGetElementHeight(surface) != 1 ||
	    !layout_bytes || layout_bytes > PIE_IOSURFACE_MAX_BYTES ||
	    bytes > PIE_IOSURFACE_MAX_BYTES ||
	    bytes < pie_iosurface_round_up(layout_bytes + PIE_IOSURFACE_TILED_READ_AHEAD,
					   PIE_IOSURFACE_TILED_PAGE))
		return false;

	if (!planes)
		return pie_iosurface_at_mapping_start(surface, bytes);
	if (planes != 1 ||
	    IOSurfaceGetWidthOfPlane(surface, 0) != width ||
	    IOSurfaceGetHeightOfPlane(surface, 0) != height ||
	    IOSurfaceGetElementWidthOfPlane(surface, 0) != 1 ||
	    IOSurfaceGetElementHeightOfPlane(surface, 0) != 1 ||
	    IOSurfaceGetBytesPerElementOfPlane(surface, 0) != pixel_bytes ||
	    IOSurfaceGetBytesPerRowOfPlane(surface, 0) != IOSurfaceGetBytesPerRow(surface))
		return false;
	base = IOSurfaceGetBaseAddress(surface);
	return base && IOSurfaceGetBaseAddressOfPlane(surface, 0) == base;
}

/* Return whether a format table entry has a luma component. */
static inline bool
pie_iosurface_format_is_ycbcr(const IOSurfacePIEFormat *format)
{
	unsigned int planes = format->planeCount ? format->planeCount : 1;

	for (unsigned int i = 0; i < planes; i++)
		for (unsigned int j = 0; j < format->planes[i].componentCount; j++)
			if (format->planes[i].components[j].name == kIOSurfaceComponentNameLuma)
				return true;
	return false;
}

/* Return the lowest pie_iosurface_manager_v1 version for a format table entry. */
static inline uint32_t
pie_iosurface_format_version(const IOSurfacePIEFormat *format)
{
	return format->planeCount || format->planes[0].elementWidth != 1 ||
	       format->planes[0].elementHeight != 1 ||
	       pie_iosurface_format_is_ycbcr(format) ? 2 : 1;
}

struct pie_iosurface_plane {
	uint64_t offset;
	uint32_t pitch;
};

/*
 * Check a linear YCbCr IOSurface against its format table entry. On success,
 * planes has the offset and pitch of each plane, and the result is the
 * number of planes. The result is 0 when the layout is not valid.
 */
static inline unsigned int
pie_iosurface_ycbcr_layout(IOSurfaceRef surface, const IOSurfacePIEFormat *format,
			   struct pie_iosurface_plane planes[kIOSurfacePIEMaxPlanes])
{
	size_t width = IOSurfaceGetWidth(surface);
	size_t height = IOSurfaceGetHeight(surface);
	size_t bytes = IOSurfaceGetAllocSize(surface);
	size_t count = IOSurfaceGetPlaneCount(surface);
	unsigned int wanted = format->planeCount ? format->planeCount : 1;
	uintptr_t base = (uintptr_t)IOSurfaceGetBaseAddress(surface);
	uint64_t ends[kIOSurfacePIEMaxPlanes], max_bytes = 0;

	if (!width || width > PIE_IOSURFACE_MAX_DIMENSION ||
	    !height || height > PIE_IOSURFACE_MAX_DIMENSION ||
	    wanted > kIOSurfacePIEMaxPlanes ||
	    (count != wanted && (count || format->planeCount)) ||
	    !base || bytes > PIE_IOSURFACE_MAX_BYTES)
		return 0;

	for (unsigned int i = 0; i < wanted; i++) {
		const IOSurfacePIEPlaneFormat *plane = &format->planes[i];
		size_t plane_width = count ? IOSurfaceGetWidthOfPlane(surface, i) : width;
		size_t plane_height = count ? IOSurfaceGetHeightOfPlane(surface, i) : height;
		size_t element = count ? IOSurfaceGetBytesPerElementOfPlane(surface, i) :
					 IOSurfaceGetBytesPerElement(surface);
		size_t element_width = count ? IOSurfaceGetElementWidthOfPlane(surface, i) :
					       IOSurfaceGetElementWidth(surface);
		size_t element_height = count ? IOSurfaceGetElementHeightOfPlane(surface, i) :
						IOSurfaceGetElementHeight(surface);
		size_t pitch = count ? IOSurfaceGetBytesPerRowOfPlane(surface, i) :
				       IOSurfaceGetBytesPerRow(surface);
		uintptr_t address = count ? (uintptr_t)IOSurfaceGetBaseAddressOfPlane(surface, i) : base;
		uint64_t packed, rows, max_pitch, offset;

		if (!plane->bytesPerElement || !plane->elementWidth || !plane->elementHeight ||
		    plane_width != ((width + (1U << plane->widthShift) - 1) >> plane->widthShift) ||
		    plane_height != ((height + (1U << plane->heightShift) - 1) >> plane->heightShift) ||
		    element != plane->bytesPerElement ||
		    element_width != plane->elementWidth ||
		    element_height != plane->elementHeight)
			return 0;

		packed = (plane_width + element_width - 1) / element_width * element;
		rows = (plane_height + element_height - 1) / element_height;
		max_pitch = pie_iosurface_round_up(packed, PIE_IOSURFACE_ROW_ALIGNMENT);
		if (pitch < packed || pitch > max_pitch || pitch > INT32_MAX || pitch % 4 ||
		    (!(element & (element - 1)) && pitch % element))
			return 0;

		if (address < base)
			return 0;
		offset = address - base;
		if (offset % PIE_IOSURFACE_PLANE_ALIGNMENT || (wanted == 1 && offset) ||
		    offset > bytes || rows * pitch > bytes - offset)
			return 0;
		ends[i] = offset + rows * pitch;
		for (unsigned int j = 0; j < i; j++)
			if (offset < ends[j] && planes[j].offset < ends[i])
				return 0;
		planes[i].offset = offset;
		planes[i].pitch = pitch;
		max_bytes += pie_iosurface_round_up(rows * max_pitch, PIE_IOSURFACE_PLANE_ALIGNMENT);
	}
	if (bytes > pie_iosurface_round_up(max_bytes, PIE_IOSURFACE_PAGE_ALIGNMENT) ||
	    (!count && !pie_iosurface_at_mapping_start(surface, bytes)))
		return 0;
	return wanted;
}

#endif
