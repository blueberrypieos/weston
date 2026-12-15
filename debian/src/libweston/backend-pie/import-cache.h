/* SPDX-License-Identifier: BSD-2-Clause */
/* Copyright (c) 2026 The Blueberry Pie OS Authors */
#ifndef PIE_IMPORT_CACHE_H
#define PIE_IMPORT_CACHE_H

#include <stdbool.h>
#include <stdint.h>
#include <pie/gpud_display.h>

static inline bool
pie_import_cache_unused(uint32_t handle, unsigned users, uint64_t session, uint64_t owner)
{
	return handle && !users && owner && session == owner;
}

static inline bool
pie_import_cache_wait(int result)
{
	return result == GPUD_DISPLAY_EBUSY;
}

static inline int
pie_import_cache_get(void *data, int (*attempt)(void *), unsigned (*trim)(void *, bool))
{
	int result = attempt(data);
	for (unsigned pass = 0; result == GPUD_DISPLAY_ENOSPC && pass < 2; pass++)
		if (trim(data, pass == 0))
			result = attempt(data);
	return result;
}

#endif
