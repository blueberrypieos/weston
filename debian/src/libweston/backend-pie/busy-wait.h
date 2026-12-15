/* SPDX-License-Identifier: BSD-2-Clause */
/* Copyright (c) 2026 The Blueberry Pie OS Authors */
#ifndef PIE_BUSY_WAIT_H
#define PIE_BUSY_WAIT_H

#include <stdbool.h>
#include <stdint.h>

#define PIE_BUSY_WAIT_MS 50U

struct pie_busy_wait { uint64_t until; bool waiting, held; };

static inline uint32_t
pie_busy_wait_start(struct pie_busy_wait *w, uint64_t now)
{
	w->waiting = true;
	w->until = now + PIE_BUSY_WAIT_MS * 1000000ULL;
	return PIE_BUSY_WAIT_MS;
}

static inline bool
pie_busy_wait_event(struct pie_busy_wait *w)
{
	bool was = w->waiting;
	w->waiting = false;
	return was;
}

static inline bool
pie_busy_wait_ready(struct pie_busy_wait *w, uint64_t now)
{
	if (w->waiting && now < w->until) return false;
	w->waiting = false;
	return true;
}

static inline bool
pie_busy_wait_holds(struct pie_busy_wait *w, uint64_t now)
{
	if (pie_busy_wait_ready(w, now)) return false;
	w->held = true;
	return true;
}

static inline bool
pie_busy_wait_release(struct pie_busy_wait *w, uint64_t now)
{
	if (!w->held || !pie_busy_wait_ready(w, now)) return false;
	w->held = false;
	return true;
}

static inline uint64_t
pie_busy_wait_next_ms(struct pie_busy_wait *w, uint64_t now, uint64_t next)
{
	if (w->waiting && w->until <= now) w->waiting = false;
	if (!w->waiting) return next;
	uint64_t left = (w->until - now + 999999) / 1000000;
	return left < next ? left : next;
}

static inline void
pie_busy_wait_clear(struct pie_busy_wait *w)
{
	*w = (struct pie_busy_wait){0};
}

#endif
