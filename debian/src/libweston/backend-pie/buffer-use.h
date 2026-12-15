/* SPDX-License-Identifier: BSD-2-Clause */
/* Copyright (c) 2026 The Blueberry Pie OS Authors */
#ifndef PIE_BUFFER_USE_H
#define PIE_BUFFER_USE_H
#include <stdbool.h>
#include <stdint.h>

struct pie_buffer_use { uint64_t acknowledged; bool idle; };

static inline void
pie_buffer_use_begin(struct pie_buffer_use *use)
{
	use->acknowledged = UINT64_MAX;
	use->idle = false;
}

static inline void
pie_buffer_use_ack(struct pie_buffer_use *use, uint64_t now)
{
	use->acknowledged = now;
	use->idle = false;
}

static inline bool
pie_buffer_use_idle(struct pie_buffer_use *use, uint64_t timestamp)
{
	if (timestamp <= use->acknowledged) return false;
	use->idle = true;
	return true;
}
#endif
