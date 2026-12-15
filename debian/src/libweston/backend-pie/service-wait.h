/* SPDX-License-Identifier: BSD-2-Clause */
/* Copyright (c) 2026 The Blueberry Pie OS Authors */
#ifndef PIE_SERVICE_WAIT_H
#define PIE_SERVICE_WAIT_H

#include <stdbool.h>
#include <stdint.h>

#define PIE_SERVICE_WAIT_NS 10000000000ULL
#define PIE_SERVICE_POLL_NS 250000000L

enum pie_service_step { PIE_SERVICE_RETRY, PIE_SERVICE_ANNOUNCE, PIE_SERVICE_GIVE_UP };

struct pie_service_wait { uint64_t deadline; bool announced; };

static inline struct pie_service_wait
pie_service_wait_start(uint64_t now, uint64_t limit)
{
	return (struct pie_service_wait){ .deadline = now + limit };
}

static inline enum pie_service_step
pie_service_wait_step(struct pie_service_wait *wait, uint64_t now)
{
	if (now >= wait->deadline)
		return PIE_SERVICE_GIVE_UP;
	if (wait->announced)
		return PIE_SERVICE_RETRY;
	wait->announced = true;
	return PIE_SERVICE_ANNOUNCE;
}

static inline bool
pie_rpc_loses_session(int result, bool owned, bool release)
{
	return result < 0 && owned && !release;
}

#endif
