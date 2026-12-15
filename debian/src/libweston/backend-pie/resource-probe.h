/* SPDX-License-Identifier: BSD-2-Clause */
/* Copyright (c) 2026 The Blueberry Pie OS Authors */
#ifndef PIE_RESOURCE_PROBE_H
#define PIE_RESOURCE_PROBE_H

#include <stdbool.h>
#include <stdint.h>

struct pie_resource_probe { uint64_t pending; };

static inline bool
pie_resource_probe_seed(bool modeset, bool retiring, bool pending)
{
	return modeset && retiring && !pending;
}

static inline bool
pie_resource_probe_request(struct pie_resource_probe *probe, uint64_t current, uint64_t notified)
{
	if (notified <= current || notified <= probe->pending)
		return false;
	probe->pending = notified;
	return true;
}

static inline bool
pie_resource_probe_complete(struct pie_resource_probe *probe, uint64_t generation)
{
	if (probe->pending > generation)
		return true;
	probe->pending = 0;
	return false;
}

#endif
