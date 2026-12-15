/* SPDX-License-Identifier: BSD-2-Clause */
/* Copyright (c) 2026 The Blueberry Pie OS Authors */
#ifndef PIE_DISPLAY_EVENTS_H
#define PIE_DISPLAY_EVENTS_H

#include <stdbool.h>
#include <stdint.h>
#include <wayland-server-core.h>
#include <pie/gpud_display.h>

static inline bool
pie_display_hotplug_changed(uint64_t enumerated, uint64_t notified)
{
	return notified > enumerated;
}

static inline void
pie_display_check_events(struct wl_event_source *source, bool *registered)
{
	if (!source || *registered)
		return;
	*registered = true;
	wl_event_source_check(source);
}

static inline bool
pie_display_revoked_queued(const struct gpud_display_event *queue, unsigned capacity,
	unsigned first, unsigned count, uint64_t session, bool *restored)
{
	for (unsigned i = 0; i < count && i < capacity; i++) {
		const struct gpud_display_event *e = &queue[(first + i) % capacity];
		if (e->kind == GPUD_DISPLAY_REVOKED && e->session_id == session) {
			*restored = !e->result;
			return true;
		}
	}
	return false;
}

#endif
