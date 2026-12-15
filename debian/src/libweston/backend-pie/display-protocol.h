/* SPDX-License-Identifier: BSD-2-Clause */
/* Copyright (c) 2026 The Blueberry Pie OS Authors */
#ifndef PIE_DISPLAY_PROTOCOL_H
#define PIE_DISPLAY_PROTOCOL_H
#include <stdbool.h>
#include <stddef.h>
#include <string.h>
#include <pie/gpud_display.h>
#include "output-mode.h"

_Static_assert(sizeof(struct gpud_display_request) == 752, "display request ABI");
_Static_assert(sizeof(struct gpud_display_reply) == 112, "display reply ABI");
_Static_assert(sizeof(struct gpud_display_event) == 104, "display event ABI");
_Static_assert(sizeof(struct gpud_display_stats_reply) == 232, "display statistics reply ABI");

static inline void
pie_display_request_init(struct gpud_display_request *r, uint32_t opcode)
{
	memset(r, 0, sizeof(*r));
	r->version = GPUD_DISPLAY_VERSION;
	r->opcode = opcode;
	r->body.msgh_descriptor_count = GPUD_DISPLAY_PORTS;
	for (unsigned i = 0; i < GPUD_DISPLAY_PORTS; i++) {
		r->ports[i].type = MACH_MSG_PORT_DESCRIPTOR;
		r->ports[i].disposition = MACH_MSG_TYPE_COPY_SEND;
	}
}

static inline size_t
pie_display_reply_size(uint32_t opcode, uint32_t result)
{
	if (result && !(opcode == GPUD_DISPLAY_GET_OUTPUT && result == GPUD_DISPLAY_ENOSPC))
		return sizeof(struct gpud_display_reply);
	switch (opcode) {
	case GPUD_DISPLAY_GET_RESOURCES: return sizeof(struct gpud_display_resources_reply);
	case GPUD_DISPLAY_GET_OUTPUT: return sizeof(struct gpud_display_output_reply);
	case GPUD_DISPLAY_BUFFER_IMPORT: return sizeof(struct gpud_display_buffer_reply);
	case GPUD_DISPLAY_GET_STATS: return sizeof(struct gpud_display_stats_reply);
	case GPUD_DISPLAY_GET_VBLANK: return sizeof(struct gpud_display_vblank_reply);
	default: return sizeof(struct gpud_display_reply);
	}
}

static inline bool
pie_display_format_supported(const struct gpud_display_plane *p, uint32_t fourcc, uint64_t modifier)
{
	for (unsigned i = 0; i < p->format_count && i < GPUD_DISPLAY_MAX_FORMATS; i++)
		if (p->formats[i].fourcc == fourcc && p->formats[i].modifier == modifier)
			return true;
	return false;
}

static inline bool
pie_display_plane_supports(const struct gpud_display_plane *p, uint32_t output,
	uint32_t fourcc, uint64_t modifier, const struct gpud_display_atomic_plane *s)
{
	bool possible = false;
	if (!p->id || (p->flags & GPUD_DISPLAY_PLANE_RESERVED) || p->type == GPUD_DISPLAY_PLANE_HUD ||
	    !s->src_w || !s->src_h || !s->dst_w || !s->dst_h || s->alpha > 65535 ||
	    !pie_display_format_supported(p, fourcc, modifier))
		return false;
	for (unsigned i = 0; i < p->output_count && i < GPUD_DISPLAY_MAX_OUTPUTS; i++)
		possible |= p->possible_outputs[i] == output;
	if (!possible || (p->max_width && s->src_w > p->max_width) ||
	    (p->max_height && s->src_h > p->max_height)) return false;
	if (s->alpha < p->min_alpha || s->alpha > p->max_alpha ||
	    (s->alpha != 65535 && !(p->flags & GPUD_DISPLAY_PLANE_CAN_ALPHA))) return false;
	if ((s->src_w != s->dst_w || s->src_h != s->dst_h) && !(p->flags & GPUD_DISPLAY_PLANE_CAN_SCALE))
		return false;
	uint64_t x = ((uint64_t)s->dst_w << 16) / s->src_w;
	uint64_t y = ((uint64_t)s->dst_h << 16) / s->src_h;
	if (x < p->min_scale || y < p->min_scale || x > p->max_scale || y > p->max_scale) return false;
	return true;
}

#define PIE_DISPLAY_RESOURCE_PLANES (GPUD_DISPLAY_MAX_OUTPUTS * GPUD_DISPLAY_MAX_PLANES)

static inline bool
pie_display_primary_fits(const struct gpud_display_plane *plane,
			 const struct gpud_display_output *output)
{
	const struct gpud_display_mode *m = pie_output_mode(output, plane);
	if (!m) return false;
	struct gpud_display_atomic_plane state = {
		.alpha = 65535, .src_w = m->hdisplay, .src_h = m->vdisplay,
		.dst_w = m->hdisplay, .dst_h = m->vdisplay,
	};
	return plane->type == GPUD_DISPLAY_PLANE_PRIMARY &&
		pie_display_plane_supports(plane, output->id, GPUD_DISPLAY_FOURCC_XRGB8888,
					   GPUD_DISPLAY_MOD_LINEAR, &state);
}

static inline bool
pie_display_match_primary(const struct gpud_display_plane *planes, unsigned count,
	const struct gpud_display_output *outputs, unsigned output, int *owner, bool *seen)
{
	for (unsigned i = 0; i < count; i++) {
		if (owner[i] < 0 && pie_display_primary_fits(&planes[i], &outputs[output])) {
			owner[i] = output;
			return true;
		}
	}
	for (unsigned i = 0; i < count; i++) {
		if (seen[i] || owner[i] < 0 || !pie_display_primary_fits(&planes[i], &outputs[output]))
			continue;
		seen[i] = true;
		if (pie_display_match_primary(planes, count, outputs, owner[i], owner, seen)) {
			owner[i] = output;
			return true;
		}
	}
	return false;
}

static inline void
pie_display_assign_primaries(const struct gpud_display_plane *planes, unsigned count,
	const struct gpud_display_output *outputs, unsigned output_count,
	const uint32_t *preferred, uint32_t *assigned)
{
	int owner[PIE_DISPLAY_RESOURCE_PLANES];
	for (unsigned i = 0; i < output_count && i < GPUD_DISPLAY_MAX_OUTPUTS; i++) assigned[i] = 0;
	if (count > PIE_DISPLAY_RESOURCE_PLANES || output_count > GPUD_DISPLAY_MAX_OUTPUTS) return;
	for (unsigned i = 0; i < count; i++) owner[i] = -1;
	for (unsigned i = 0; i < output_count; i++) {
		if (!preferred[i] || outputs[i].connection != 1) continue;
		for (unsigned j = 0; j < count; j++) {
			if (owner[j] < 0 && planes[j].id == preferred[i] &&
			    pie_display_primary_fits(&planes[j], &outputs[i])) {
				owner[j] = i;
				assigned[i] = planes[j].id;
				break;
			}
		}
	}
	for (unsigned i = 0; i < output_count; i++) {
		bool seen[PIE_DISPLAY_RESOURCE_PLANES] = {0};
		if (!assigned[i] && outputs[i].connection == 1)
			pie_display_match_primary(planes, count, outputs, i, owner, seen);
	}
	for (unsigned i = 0; i < count; i++)
		if (owner[i] >= 0) assigned[owner[i]] = planes[i].id;
}

static inline bool
pie_display_atomic_encode(struct gpud_display_request *r, uint32_t output,
	const struct gpud_display_mode *mode, uint32_t flags, uint64_t cookie,
	const struct gpud_display_atomic_plane *planes, const mach_port_t *acquires,
	unsigned count, mach_port_t release, uint64_t release_value)
{
	pie_display_request_init(r, GPUD_DISPLAY_ATOMIC);
	if (count > GPUD_DISPLAY_MAX_PLANES || (!!release != !!release_value)) return false;
	r->flags = flags;
	r->data.atomic.output_id = output;
	r->data.atomic.enabled = 1;
	r->data.atomic.mode = *mode;
	r->data.atomic.plane_count = count;
	r->data.atomic.cookie = cookie;
	r->data.atomic.release_value = release_value;
	r->ports[GPUD_DISPLAY_RELEASE_PORT].name = release;
	for (unsigned i = 0; i < count; i++) {
		if (!!planes[i].acquire_value != !!acquires[i]) return false;
		r->data.atomic.planes[i] = planes[i];
		r->ports[GPUD_DISPLAY_ACQUIRE_PORT + i].name = acquires[i];
	}
	return true;
}
#endif
