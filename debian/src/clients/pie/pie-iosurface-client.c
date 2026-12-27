/* SPDX-License-Identifier: MIT */
/* Copyright (c) 2026 The Blueberry Pie OS Authors */
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <mach/mach.h>
#include <mach/mig.h>
#include <servers/bootstrap.h>
#include <IOSurface/IOSurfaceRef.h>
#include <IOSurface/IOSurfacePIE.h>
#include <IOSurface/IOSurfaceTimeline.h>

#include "pie-iosurface-client.h"
#include "pie-iosurface-layout.h"

#define DRM_FORMAT_MOD_LINEAR	0ull

#define PIE_IOSURFACE_MSG_ID		0x77796e01
#define PIE_IOSURFACE_TIMEOUT_MS	2000

struct reg_msg {
	mach_msg_header_t header;
	mach_msg_body_t body;
	mach_msg_port_descriptor_t port;
	uint32_t kind;
	uint32_t pad;
	uint64_t token;
};

struct reply_msg {
	mach_msg_header_t header;
	int32_t status;
};

struct pair {
	uint32_t format;
	uint64_t modifier;
};

struct pie_iosurface {
	struct wl_display *display;
	struct wl_event_queue *queue;
	struct pie_iosurface_manager_v1 *manager;
	uint32_t version;
	bool failed;
	char *service_name;
	mach_port_t service;
	uint32_t *formats;
	size_t format_count;
	struct pair *pairs;
	size_t pair_count;
	bool done;
};

static void
add_pair(struct pie_iosurface *wi, uint32_t format, uint64_t modifier)
{
	struct pair *pairs;
	uint32_t *formats;

	pairs = realloc(wi->pairs, (wi->pair_count + 1) * sizeof *pairs);
	if (!pairs)
		return;
	pairs[wi->pair_count++] = (struct pair) { format, modifier };
	wi->pairs = pairs;
	if (modifier != DRM_FORMAT_MOD_LINEAR)
		return;
	formats = realloc(wi->formats, (wi->format_count + 1) * sizeof *formats);
	if (!formats)
		return;
	formats[wi->format_count++] = format;
	wi->formats = formats;
}

static void
handle_rendezvous(void *data, struct pie_iosurface_manager_v1 *manager,
		  const char *service_name)
{
	struct pie_iosurface *wi = data;

	free(wi->service_name);
	wi->service_name = strdup(service_name);
}

static void
handle_format(void *data, struct pie_iosurface_manager_v1 *manager,
	      uint32_t format)
{
}

static void
handle_modifier(void *data, struct pie_iosurface_manager_v1 *manager,
		uint32_t format, uint32_t modifier_hi, uint32_t modifier_lo)
{
	add_pair(data, format, (uint64_t) modifier_hi << 32 | modifier_lo);
}

static void
handle_done(void *data, struct pie_iosurface_manager_v1 *manager)
{
	struct pie_iosurface *wi = data;

	wi->done = true;
}

static const struct pie_iosurface_manager_v1_listener manager_listener = {
	.rendezvous = handle_rendezvous,
	.format = handle_format,
	.done = handle_done,
	.modifier = handle_modifier,
};

struct pie_iosurface *
pie_iosurface_bind(struct wl_display *display, struct wl_registry *registry,
		     uint32_t name, uint32_t version)
{
	struct pie_iosurface *wi = calloc(1, sizeof *wi);
	struct wl_registry *wrapper;

	if (!wi)
		return NULL;
	wi->display = display;
	wi->queue = wl_display_create_queue(display);

	wrapper = wl_proxy_create_wrapper(registry);
	wl_proxy_set_queue((struct wl_proxy *) wrapper, wi->queue);
	wi->version = version < 2 ? version : 2;
	wi->manager = wl_registry_bind(wrapper, name,
				       &pie_iosurface_manager_v1_interface,
				       wi->version);
	wl_proxy_wrapper_destroy(wrapper);
	pie_iosurface_manager_v1_add_listener(wi->manager, &manager_listener, wi);

	return wi;
}

bool
pie_iosurface_ready(struct pie_iosurface *wi)
{
	kern_return_t kr;

	if (wi->service != MACH_PORT_NULL)
		return true;
	if (wi->failed)
		return false;

	for (int i = 0; i < 3 && !wi->done; i++)
		if (wl_display_roundtrip_queue(wi->display, wi->queue) < 0)
			break;

	wl_proxy_set_queue((struct wl_proxy *) wi->manager, NULL);

	if (!wi->done || !wi->service_name) {
		fprintf(stderr, "pie-iosurface: no rendezvous from the compositor\n");
		wi->failed = true;
		return false;
	}

	kr = bootstrap_look_up(bootstrap_port, wi->service_name, &wi->service);
	if (kr != KERN_SUCCESS) {
		fprintf(stderr, "pie-iosurface: cannot reach %s: %s\n",
			wi->service_name, bootstrap_strerror(kr));
		wi->service = MACH_PORT_NULL;
		wi->failed = true;
		return false;
	}
	return true;
}

const char *
pie_iosurface_get_service_name(struct pie_iosurface *wi)
{
	return pie_iosurface_ready(wi) ? wi->service_name : NULL;
}

struct pie_iosurface_manager_v1 *
pie_iosurface_get_manager(struct pie_iosurface *wi)
{
	return wi->manager;
}

uint32_t
pie_iosurface_get_version(struct pie_iosurface *wi)
{
	return wi->version;
}

void
pie_iosurface_destroy(struct pie_iosurface *wi)
{
	if (!wi)
		return;
	if (wi->service != MACH_PORT_NULL)
		mach_port_deallocate(mach_task_self(), wi->service);
	if (wi->manager)
		pie_iosurface_manager_v1_destroy(wi->manager);
	if (wi->queue)
		wl_event_queue_destroy(wi->queue);
	free(wi->service_name);
	free(wi->formats);
	free(wi->pairs);
	free(wi);
}

bool
pie_iosurface_supports_format(struct pie_iosurface *wi, uint32_t format)
{
	if (!pie_iosurface_ready(wi))
		return false;
	for (size_t i = 0; i < wi->format_count; i++)
		if (wi->formats[i] == format)
			return true;
	return false;
}

const uint32_t *
pie_iosurface_get_formats(struct pie_iosurface *wi, size_t *count)
{
	*count = pie_iosurface_ready(wi) ? wi->format_count : 0;
	return wi->formats;
}

bool
pie_iosurface_supports_modifier(struct pie_iosurface *wi, uint32_t format,
				  uint64_t modifier)
{
	if (!pie_iosurface_ready(wi))
		return false;
	for (size_t i = 0; i < wi->pair_count; i++)
		if (wi->pairs[i].format == format &&
		    wi->pairs[i].modifier == modifier)
			return true;
	return false;
}

size_t
pie_iosurface_get_modifiers(struct pie_iosurface *wi, uint32_t format,
			      uint64_t *modifiers, size_t max)
{
	size_t n = 0;

	if (!pie_iosurface_ready(wi))
		return 0;
	for (size_t i = 0; i < wi->pair_count; i++) {
		if (wi->pairs[i].format != format)
			continue;
		if (n < max)
			modifiers[n] = wi->pairs[i].modifier;
		n++;
	}
	return n;
}

int
pie_iosurface_register_port(struct pie_iosurface *wi, uint32_t kind,
			      mach_port_t port, uint64_t *token)
{
	union {
		struct reg_msg msg;
		struct {
			struct reply_msg reply;
			mach_msg_trailer_t trailer;
		} rcv;
	} buf;
	mach_port_t reply_port;
	kern_return_t kr;

	if (port == MACH_PORT_NULL || !pie_iosurface_ready(wi))
		return EIO;

	reply_port = mig_get_reply_port();
	arc4random_buf(token, sizeof *token);

	memset(&buf, 0, sizeof buf);
	buf.msg.header.msgh_bits =
		MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND,
			       MACH_MSG_TYPE_MAKE_SEND_ONCE) |
		MACH_MSGH_BITS_COMPLEX;
	buf.msg.header.msgh_size = sizeof buf.msg;
	buf.msg.header.msgh_remote_port = wi->service;
	buf.msg.header.msgh_local_port = reply_port;
	buf.msg.header.msgh_id = PIE_IOSURFACE_MSG_ID;
	buf.msg.body.msgh_descriptor_count = 1;
	buf.msg.port.name = port;
	buf.msg.port.disposition = MACH_MSG_TYPE_COPY_SEND;
	buf.msg.port.type = MACH_MSG_PORT_DESCRIPTOR;
	buf.msg.kind = kind;
	buf.msg.token = *token;

	kr = mach_msg(&buf.msg.header,
		      MACH_SEND_MSG | MACH_RCV_MSG |
		      MACH_SEND_TIMEOUT | MACH_RCV_TIMEOUT,
		      sizeof buf.msg, sizeof buf.rcv, reply_port,
		      PIE_IOSURFACE_TIMEOUT_MS, MACH_PORT_NULL);
	mig_dealloc_reply_port(reply_port);
	if (kr != KERN_SUCCESS) {
		mach_msg_return_t base = kr & ~MACH_MSG_MASK;

		fprintf(stderr, "pie-iosurface: registration failed: %s\n",
			mach_error_string(kr));
		if (base == MACH_RCV_BODY_ERROR) {
			mach_msg_destroy(&buf.rcv.reply.header);
		} else if (base >= MACH_SEND_IN_PROGRESS && base < MACH_RCV_IN_PROGRESS &&
			   MACH_MSGH_BITS_LOCAL(buf.msg.header.msgh_bits) ==
			   MACH_MSG_TYPE_PORT_SEND_ONCE) {
			if (MACH_PORT_VALID(buf.msg.header.msgh_local_port))
				mach_port_deallocate(mach_task_self(),
						     buf.msg.header.msgh_local_port);
			buf.msg.header.msgh_local_port = MACH_PORT_NULL;
			mach_msg_destroy(&buf.msg.header);
		}
		return EIO;
	}
	if ((buf.rcv.reply.header.msgh_bits & MACH_MSGH_BITS_COMPLEX) ||
	    buf.rcv.reply.header.msgh_remote_port != MACH_PORT_NULL ||
	    buf.rcv.reply.header.msgh_size != sizeof buf.rcv.reply ||
	    buf.rcv.reply.header.msgh_id != PIE_IOSURFACE_MSG_ID + 100) {
		mach_msg_destroy(&buf.rcv.reply.header);
		return EIO;
	}
	return buf.rcv.reply.status;
}

static uint32_t
buffer_format(struct pie_iosurface *wi, IOSurfaceRef surface)
{
	uint32_t format = IOSurfacePIEGetDRMFormat(surface);
	OSType pf = IOSurfaceGetPixelFormat(surface);

	if (format || IOSurfacePIEFormatForPixelFormat(pf))
		return format;
	for (size_t i = 0; i < wi->pair_count; i++)
		if (wi->pairs[i].format == pf)
			return pf;
	return __builtin_bswap32(pf);
}

static bool
buffer_valid(struct pie_iosurface *wi, IOSurfaceRef surface, bool ycbcr)
{
	struct pie_iosurface_plane planes[kIOSurfacePIEMaxPlanes];
	const IOSurfacePIEFormat *info;
	uint64_t modifier = IOSurfacePIEGetDRMModifier(surface);
	uint32_t format;
	bool valid = false;

	if (!pie_iosurface_ready(wi))
		return false;
	format = buffer_format(wi, surface);
	info = IOSurfacePIEFormatForDRMFormat(format);
	if (format && info && pie_iosurface_supports_modifier(wi, format, modifier)) {
		if (pie_iosurface_format_version(info) == 1)
			valid = !ycbcr && pie_iosurface_layout_valid(surface, info->planes[0].bytesPerElement);
		else if (wi->version >= 2 && IOSurfacePIEFormatForPixelFormat(IOSurfaceGetPixelFormat(surface)))
			valid = pie_iosurface_ycbcr_layout(surface, info, planes) > 0;
	}
	if (!valid)
		fprintf(stderr, "pie-iosurface: unsupported IOSurface %u format "
			"0x%08x or layout 0x%016llx\n", IOSurfaceGetID(surface),
			format, (unsigned long long) modifier);
	return valid;
}

static bool
register_surface(struct pie_iosurface *wi, IOSurfaceRef surface, uint64_t *token)
{
	mach_port_t port = IOSurfaceCreateMachPort(surface);
	int status;

	if (port == MACH_PORT_NULL)
		return false;
	status = pie_iosurface_register_port(wi, PIE_IOSURFACE_KIND_SURFACE, port, token);
	mach_port_deallocate(mach_task_self(), port);
	if (status != 0)
		fprintf(stderr, "pie-iosurface: IOSurface registration refused: %s\n",
			strerror(status));
	return status == 0;
}

struct wl_buffer *
pie_iosurface_create_buffer(struct pie_iosurface *wi, IOSurfaceRef surface)
{
	return buffer_valid(wi, surface, false) ?
	       pie_iosurface_create_buffer_unchecked(wi, surface) : NULL;
}

struct wl_buffer *
pie_iosurface_create_buffer_unchecked(struct pie_iosurface *wi,
					IOSurfaceRef surface)
{
	uint64_t token;

	if (!register_surface(wi, surface, &token))
		return NULL;
	return pie_iosurface_manager_v1_create_buffer(wi->manager,
							(uint32_t)(token >> 32),
							(uint32_t) token);
}

struct wl_buffer *
pie_iosurface_create_ycbcr_buffer(struct pie_iosurface *wi, IOSurfaceRef surface,
				    uint32_t matrix, uint32_t range,
				    uint32_t chroma_location)
{
	uint64_t token;

	if (!buffer_valid(wi, surface, true) || !register_surface(wi, surface, &token))
		return NULL;
	return pie_iosurface_manager_v1_create_ycbcr_buffer(wi->manager,
							      (uint32_t)(token >> 32),
							      (uint32_t) token, matrix,
							      range, chroma_location);
}

struct pie_iosurface_timeline_v1 *
pie_iosurface_import_timeline_port(struct pie_iosurface *wi,
				     mach_port_t timeline_port)
{
	uint64_t token;
	int status;

	status = pie_iosurface_register_port(wi, PIE_IOSURFACE_KIND_TIMELINE,
					       timeline_port, &token);
	if (status != 0) {
		fprintf(stderr, "pie-iosurface: timeline registration refused: %s\n",
			strerror(status));
		return NULL;
	}

	return pie_iosurface_manager_v1_import_timeline(wi->manager,
							  (uint32_t)(token >> 32),
							  (uint32_t) token);
}

struct pie_iosurface_timeline_v1 *
pie_iosurface_import_timeline(struct pie_iosurface *wi,
				IOSurfaceTimelineRef timeline)
{
	mach_port_t port = IOSurfaceTimelineCreateMachPort(timeline);
	struct pie_iosurface_timeline_v1 *t;

	if (port == MACH_PORT_NULL)
		return NULL;
	t = pie_iosurface_import_timeline_port(wi, port);
	mach_port_deallocate(mach_task_self(), port);
	return t;
}

struct tranche {
	uint32_t flags;
	size_t first, count;
};

struct pie_iosurface_feedback {
	struct pie_iosurface_feedback_v1 *feedback;
	void (*changed)(void *data, struct pie_iosurface_feedback *fb);
	void *data;
	bool ready;

	struct pair *pairs, *next_pairs;
	size_t pair_count, next_pair_count;
	struct tranche *tranches, *next_tranches;
	size_t tranche_count, next_tranche_count;
	uint32_t next_flags;
	size_t next_first;
};

static void
feedback_tranche_modifier(void *data, struct pie_iosurface_feedback_v1 *f,
			  uint32_t format, uint32_t modifier_hi,
			  uint32_t modifier_lo)
{
	struct pie_iosurface_feedback *fb = data;
	struct pair *pairs;

	pairs = realloc(fb->next_pairs, (fb->next_pair_count + 1) * sizeof *pairs);
	if (!pairs)
		return;
	pairs[fb->next_pair_count++] = (struct pair) {
		format, (uint64_t) modifier_hi << 32 | modifier_lo };
	fb->next_pairs = pairs;
}

static void
feedback_tranche_flags(void *data, struct pie_iosurface_feedback_v1 *f,
		       uint32_t flags)
{
	((struct pie_iosurface_feedback *) data)->next_flags = flags;
}

static void
feedback_tranche_done(void *data, struct pie_iosurface_feedback_v1 *f)
{
	struct pie_iosurface_feedback *fb = data;
	struct tranche *tranches;

	tranches = realloc(fb->next_tranches,
			   (fb->next_tranche_count + 1) * sizeof *tranches);
	if (tranches) {
		tranches[fb->next_tranche_count++] = (struct tranche) {
			fb->next_flags, fb->next_first,
			fb->next_pair_count - fb->next_first };
		fb->next_tranches = tranches;
	}
	fb->next_flags = 0;
	fb->next_first = fb->next_pair_count;
}

static void
feedback_done(void *data, struct pie_iosurface_feedback_v1 *f)
{
	struct pie_iosurface_feedback *fb = data;

	free(fb->pairs);
	free(fb->tranches);
	fb->pairs = fb->next_pairs;
	fb->pair_count = fb->next_pair_count;
	fb->tranches = fb->next_tranches;
	fb->tranche_count = fb->next_tranche_count;
	fb->next_pairs = NULL;
	fb->next_tranches = NULL;
	fb->next_pair_count = fb->next_tranche_count = 0;
	fb->next_first = 0;
	fb->next_flags = 0;
	fb->ready = true;
	if (fb->changed)
		fb->changed(fb->data, fb);
}

static const struct pie_iosurface_feedback_v1_listener feedback_listener = {
	.tranche_modifier = feedback_tranche_modifier,
	.tranche_flags = feedback_tranche_flags,
	.tranche_done = feedback_tranche_done,
	.done = feedback_done,
};

struct pie_iosurface_feedback *
pie_iosurface_get_feedback(struct pie_iosurface *wi,
			     struct wl_surface *surface,
			     void (*changed)(void *data,
					     struct pie_iosurface_feedback *fb),
			     void *data)
{
	struct pie_iosurface_feedback *fb;

	if (!pie_iosurface_ready(wi) ||
	    wi->version < PIE_IOSURFACE_MANAGER_V1_GET_SURFACE_FEEDBACK_SINCE_VERSION)
		return NULL;
	fb = calloc(1, sizeof *fb);
	if (!fb)
		return NULL;
	fb->changed = changed;
	fb->data = data;
	fb->feedback = pie_iosurface_manager_v1_get_surface_feedback(wi->manager,
								      surface);
	pie_iosurface_feedback_v1_add_listener(fb->feedback, &feedback_listener, fb);
	return fb;
}

void
pie_iosurface_feedback_destroy(struct pie_iosurface_feedback *fb)
{
	if (!fb)
		return;
	pie_iosurface_feedback_v1_destroy(fb->feedback);
	free(fb->pairs);
	free(fb->next_pairs);
	free(fb->tranches);
	free(fb->next_tranches);
	free(fb);
}

bool
pie_iosurface_feedback_ready(struct pie_iosurface_feedback *fb)
{
	return fb && fb->ready;
}

size_t
pie_iosurface_feedback_tranche_count(struct pie_iosurface_feedback *fb)
{
	return fb ? fb->tranche_count : 0;
}

size_t
pie_iosurface_feedback_tranche(struct pie_iosurface_feedback *fb, size_t i,
				 uint32_t *flags, uint32_t *formats,
				 uint64_t *modifiers, size_t max)
{
	const struct tranche *t;

	if (!fb || i >= fb->tranche_count)
		return 0;
	t = &fb->tranches[i];
	if (flags)
		*flags = t->flags;
	for (size_t k = 0; k < t->count && k < max; k++) {
		if (formats)
			formats[k] = fb->pairs[t->first + k].format;
		if (modifiers)
			modifiers[k] = fb->pairs[t->first + k].modifier;
	}
	return t->count;
}

bool
pie_iosurface_feedback_scanout(struct pie_iosurface_feedback *fb,
				 uint32_t format)
{
	if (!fb)
		return false;
	for (size_t i = 0; i < fb->tranche_count; i++) {
		const struct tranche *t = &fb->tranches[i];

		for (size_t k = 0; k < t->count; k++)
			if (fb->pairs[t->first + k].format == format)
				return (t->flags & PIE_IOSURFACE_TRANCHE_SCANOUT) &&
				       fb->pairs[t->first + k].modifier == DRM_FORMAT_MOD_LINEAR;
	}
	return false;
}
