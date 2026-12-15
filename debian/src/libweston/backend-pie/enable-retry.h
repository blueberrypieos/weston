/* SPDX-License-Identifier: BSD-2-Clause */
/* Copyright (c) 2026 The Blueberry Pie OS Authors */
#ifndef PIE_ENABLE_RETRY_H
#define PIE_ENABLE_RETRY_H

#include <stdbool.h>
#include <stdint.h>

#define PIE_ENABLE_RETRY_FIRST_MS 1000U
#define PIE_ENABLE_RETRY_DOUBLINGS 3U

struct pie_enable_retry {
	uint64_t since, deadline;
	unsigned tries;
	bool ready;
};

static inline bool
pie_enable_retry_active(const struct pie_enable_retry *r)
{
	return r->since != 0;
}

static inline bool
pie_enable_retry_start(struct pie_enable_retry *r, uint64_t now)
{
	if (r->since) return false;
	r->since = now ? now : 1;
	r->tries = 0;
	r->deadline = now + PIE_ENABLE_RETRY_FIRST_MS * 1000000ULL;
	return true;
}

static inline uint32_t
pie_enable_retry_delay(const struct pie_enable_retry *r)
{
	unsigned shift = r->tries < PIE_ENABLE_RETRY_DOUBLINGS ? r->tries : PIE_ENABLE_RETRY_DOUBLINGS;
	return PIE_ENABLE_RETRY_FIRST_MS << shift;
}

static inline uint32_t
pie_enable_retry_tried(struct pie_enable_retry *r)
{
	if (r->tries < UINT32_MAX) r->tries++;
	return pie_enable_retry_delay(r);
}

static inline uint64_t
pie_enable_retry_elapsed(const struct pie_enable_retry *r, uint64_t now)
{
	return r->since && now > r->since ? now - r->since : 0;
}

static inline uint64_t
pie_enable_retry_end(struct pie_enable_retry *r, uint64_t now)
{
	uint64_t elapsed = pie_enable_retry_elapsed(r, now);
	*r = (struct pie_enable_retry){0};
	return elapsed;
}

#endif
