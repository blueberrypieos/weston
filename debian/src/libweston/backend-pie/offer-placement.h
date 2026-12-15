/* SPDX-License-Identifier: BSD-2-Clause */
/* Copyright (c) 2026 The Blueberry Pie OS Authors */
#ifndef PIE_OFFER_PLACEMENT_H
#define PIE_OFFER_PLACEMENT_H

#include <stdbool.h>
#include <stdint.h>

#define PIE_OFFER_GRACE_NS 1000000000ULL
#define PIE_OFFER_HOLD_NS 2000000000ULL
#define PIE_OFFER_HOLD_SHIFT_MAX 5U

static inline bool
pie_offer_held(uint64_t hold_until, uint64_t now)
{
	return now < hold_until;
}

/*
 * Judge one repaint of a surface that was offered scan-out and attached a
 * scan-out buffer. Returns the hold in nanoseconds when the offer must be
 * withdrawn, or 0.
 */
static inline uint64_t
pie_offer_judge(uint64_t *since, uint64_t *hold_until, unsigned *holds,
	bool placed, bool refused, uint64_t now)
{
	if (placed) {
		*since = 0;
		*holds = 0;
		return 0;
	}
	if (!*since) *since = now ? now : 1;
	if (!refused && now - *since < PIE_OFFER_GRACE_NS) return 0;
	unsigned shift = *holds < PIE_OFFER_HOLD_SHIFT_MAX ? *holds : PIE_OFFER_HOLD_SHIFT_MAX;
	uint64_t hold = PIE_OFFER_HOLD_NS << shift;
	*hold_until = now > UINT64_MAX - hold ? UINT64_MAX : now + hold;
	if (*holds < PIE_OFFER_HOLD_SHIFT_MAX) (*holds)++;
	*since = 0;
	return hold;
}

#endif
