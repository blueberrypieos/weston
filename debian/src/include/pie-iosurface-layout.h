/* SPDX-License-Identifier: BSD-2-Clause */
/* Copyright (c) 2026 The Blueberry Pie OS Authors */
#ifndef PIE_IOSURFACE_LAYOUT_H
#define PIE_IOSURFACE_LAYOUT_H

#include <stdbool.h>
#include <stdint.h>
#include <mach/mach.h>
#include <mach/mach_vm.h>
#include <IOSurface/IOSurfaceRef.h>

#define PIE_IOSURFACE_MAX_DIMENSION 8192
#define PIE_IOSURFACE_MAX_BYTES (256U * 1024 * 1024)
#define PIE_IOSURFACE_ROW_ALIGNMENT 256U
#define PIE_IOSURFACE_PAGE_ALIGNMENT 65536U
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

#endif
