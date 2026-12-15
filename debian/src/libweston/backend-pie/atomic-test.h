/* SPDX-License-Identifier: BSD-2-Clause */
/* Copyright (c) 2026 The Blueberry Pie OS Authors */
#ifndef PIE_ATOMIC_TEST_H
#define PIE_ATOMIC_TEST_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <pie/gpud_display.h>

struct pie_atomic_plane_config {
	struct gpud_display_atomic_plane state;
	struct gpud_display_buffer_layout layout;
};
struct pie_atomic_config {
	uint64_t session, generation;
	uint32_t output, flags, count, reserved;
	struct gpud_display_mode mode;
	uint32_t pad;
	struct pie_atomic_plane_config planes[GPUD_DISPLAY_MAX_PLANES];
};
struct pie_atomic_tested {
	struct pie_atomic_config config;
	bool valid;
};

_Static_assert(sizeof(struct pie_atomic_plane_config) == 128, "atomic plane configuration layout");
_Static_assert(offsetof(struct pie_atomic_config, planes) == 104, "atomic configuration layout");

static inline bool
pie_atomic_config_init(struct pie_atomic_config *c, uint64_t session, uint64_t generation,
	const struct gpud_display_request *r, const struct gpud_display_buffer_layout *layouts)
{
	const struct gpud_display_atomic *a = &r->data.atomic;
	memset(c, 0, sizeof(*c));
	if (a->plane_count > GPUD_DISPLAY_MAX_PLANES) return false;
	c->session = session;
	c->generation = generation;
	c->output = a->output_id;
	c->flags = r->flags & ~GPUD_DISPLAY_TEST_ONLY;
	c->count = a->plane_count;
	memcpy(&c->mode, &a->mode, sizeof(c->mode));
	for (unsigned i = 0; i < a->plane_count; i++) {
		memcpy(&c->planes[i].state, &a->planes[i], sizeof(c->planes[i].state));
		c->planes[i].state.buffer = 0;
		c->planes[i].state.acquire_value = !!a->planes[i].acquire_value;
		memcpy(&c->planes[i].layout, &layouts[i], sizeof(c->planes[i].layout));
	}
	return true;
}

static inline bool
pie_atomic_tested_match(const struct pie_atomic_tested *tested, const struct pie_atomic_config *c)
{
	return tested->valid && !memcmp(&tested->config, c, sizeof(*c));
}

static inline void
pie_atomic_tested_store(struct pie_atomic_tested *tested, const struct pie_atomic_config *c)
{
	memcpy(&tested->config, c, sizeof(*c));
	tested->valid = true;
}

static inline void
pie_atomic_tested_forget(struct pie_atomic_tested *tested)
{
	tested->valid = false;
}

#endif
