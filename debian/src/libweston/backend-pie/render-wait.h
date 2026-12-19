/* SPDX-License-Identifier: BSD-2-Clause */
/* Copyright (c) 2026 The Blueberry Pie OS Authors */
#ifndef PIE_RENDER_WAIT_H
#define PIE_RENDER_WAIT_H

#include <stdbool.h>
#include <stdint.h>

#define PIE_RENDER_WAIT_NS 1000000000ULL
#define PIE_RENDER_WAIT_FAILURES 3U
#define PIE_RENDER_STUCK_NS 2000000000ULL
#define PIE_VULKAN_ENABLE_TRIES 3U
#define PIE_RENDER_POLL_MAX_MS 8U

struct pie_render_wait {
	uint64_t cookie, since;
	unsigned timeouts, polls;
	bool waiting;
};

enum pie_render_step { PIE_RENDER_SEND, PIE_RENDER_POLL, PIE_RENDER_TIMEOUT, PIE_RENDER_FAILED };

static inline enum pie_render_step
pie_render_wait_step(struct pie_render_wait *w, uint64_t cookie, bool pending, uint64_t now)
{
	if (pending) {
		w->waiting = false;
		w->timeouts = 0;
		return PIE_RENDER_SEND;
	}
	if (!w->waiting || w->cookie != cookie) {
		w->waiting = true;
		w->cookie = cookie;
		w->since = now;
		w->polls = 0;
		return PIE_RENDER_POLL;
	}
	if (now - w->since < PIE_RENDER_WAIT_NS)
		return PIE_RENDER_POLL;
	w->waiting = false;
	if (w->timeouts < UINT32_MAX)
		w->timeouts++;
	return w->timeouts >= PIE_RENDER_WAIT_FAILURES ? PIE_RENDER_FAILED : PIE_RENDER_TIMEOUT;
}

static inline unsigned
pie_render_poll_ms(struct pie_render_wait *w)
{
	unsigned ms = w->polls < 3 ? 1U << w->polls : PIE_RENDER_POLL_MAX_MS;

	if (w->polls < 3)
		w->polls++;
	return ms;
}

static inline bool
pie_render_stuck(uint64_t *since, bool rendering, uint64_t now)
{
	if (!rendering) {
		*since = 0;
		return false;
	}
	if (!*since) {
		*since = now ? now : 1;
		return false;
	}
	return now - *since >= PIE_RENDER_STUCK_NS;
}

#endif
