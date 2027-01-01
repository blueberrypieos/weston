/* SPDX-License-Identifier: BSD-2-Clause */
/* Copyright (c) 2026 The Blueberry Pie OS Authors */
#include "config.h"
#include <CoreFoundation/CoreFoundation.h>
#include <IOSurface/IOSurface.h>
#include <IOSurface/IOSurfacePIE.h>
#include <IOSurface/IOSurfaceTimeline.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <libudev.h>
#include <mach/mach.h>
#include <mach/mach_time.h>
#include <servers/bootstrap.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/event.h>
#include <sys/sysctl.h>
#include <time.h>
#include <unistd.h>
#include <libweston/backend-pie.h>
#include <libweston/desktop.h>
#include <libweston/pie-input.h>
#include <libweston/weston-log.h>
#include "backend.h"
#include "color.h"
#include "iosurface-buffer.h"
#include "launcher-util.h"
#include "libinput-seat.h"
#include "libweston-internal.h"
#include "pixel-formats.h"
#include "pixman-renderer.h"
#include "renderer-vulkan/vulkan-renderer.h"
#include "presentation-time-server-protocol.h"
#include "shared/helpers.h"
#undef NSEC_PER_SEC
#include "shared/timespec-util.h"
#include "shared/weston-drm-fourcc.h"
#include "scanout-geometry.h"
#include "display-protocol.h"
#include "display-events.h"
#include "frame-queue.h"
#include "import-cache.h"
#include "offer-placement.h"
#include "scanout-offer.h"
#include "copy-display.h"
#include "resource-probe.h"
#include "buffer-use.h"
#include <pie/gpud_client_death.h>
#include "atomic-test.h"
#include "buffer-layout.h"
#include "service-wait.h"
#include "enable-retry.h"
#include "busy-wait.h"
#include "render-wait.h"
#include "output-mode.h"

#define PIE_RPC_TIMEOUT 1000
#define PIE_RETRY_MS 1000
#define PIE_DEVICE_LOST_WAIT_NS 2000000000ULL
#define PIE_RESOURCE_PLANES (GPUD_DISPLAY_MAX_OUTPUTS * GPUD_DISPLAY_MAX_PLANES)
#define PIE_QUEUED_EVENTS 128

struct pie_backend;
struct pie_import {
	struct wl_list link;
	struct pie_backend *backend;
	struct weston_buffer *buffer;
	struct wl_listener destroy;
	IOSurfaceRef surface;
	struct gpud_display_buffer_layout layout;
	uint64_t session;
	struct pie_buffer_use use;
	uint32_t handle, users;
	bool destroyed, refused;
};
struct pie_slot {
	IOSurfaceRef surface;
	weston_renderbuffer_t renderbuffer;
	struct pie_import *import;
};
struct pie_layer {
	struct pie_import *import;
	struct weston_buffer_reference buffer;
	struct pie_iosurface_hold *hold;
	struct weston_paint_node *pnode;
	struct gpud_display_atomic_plane state;
	mach_port_t acquire;
	uint64_t session;
};
struct pie_frame {
	struct wl_list link;
	struct pie_layer layers[GPUD_DISPLAY_MAX_PLANES];
	unsigned count;
	int slot;
	bool direct, submitted, tested;
	uint64_t cookie, epoch;
	uint32_t output_id;
	char connector[sizeof(((struct gpud_display_output *)0)->name)];
	IOSurfaceTimelineRef release;
	mach_port_t release_port;
	uint64_t render_point;
};
struct pie_head {
	struct weston_head base;
	struct gpud_display_output info;
	struct gpud_display_plane primary;
	IOSurfaceRef reserve[2];
	struct pie_enable_retry enable;
	bool scanout, disable_pending, replacing, inherited_scanout, renderer_failed;
	uint64_t disable_cookie;
};
struct pie_mode { struct weston_mode base; struct gpud_display_mode timing; };
struct pie_output {
	struct weston_output base;
	struct wl_list link;
	struct pie_backend *backend;
	struct pie_mode modes[GPUD_DISPLAY_MAX_MODES + 1], *mode;
	unsigned mode_count;
	struct pie_head *head;
	struct weston_plane scanout_plane;
	struct pie_slot slots[2];
	struct pie_frame_queue frames;
	struct pie_atomic_tested tested;
	enum pie_frame_path path;
	struct wl_event_source *start_idle, *busy_timer, *render_timer;
	uint64_t submitted_at, slots_rendering_since;
	struct pie_busy_wait busy;
	struct pie_render_wait render;
	bool active, renderer_ready, full_damage, scanout_blocked, retry_repaint, modeset, reprobe_compose;
};
struct pie_backend {
	struct weston_backend base;
	struct weston_compositor *compositor;
	struct wl_list outputs, imports, retired;
	struct pie_head *heads[GPUD_DISPLAY_MAX_OUTPUTS];
	struct gpud_display_plane planes[PIE_RESOURCE_PLANES];
	unsigned count, plane_count;
	uint64_t generation, session, epoch, request_id, cookie, capabilities;
	struct pie_resource_probe probe;
	uint32_t recovery;
	mach_port_t server, session_port, events;
	int kq;
	struct wl_event_source *source, *retry, *enable_timer;
	struct weston_log_scope *log;
	struct udev *udev;
	struct udev_input input;
	struct wl_listener session_listener;
	struct gpud_display_event queued[PIE_QUEUED_EVENTS];
	unsigned first_event, event_count;
	const char *lost;
	bool owned, dead, input_ready, shutting_down, needs_probe, event_check_registered;
	bool tiled_only;
};
union pie_reply {
	struct gpud_display_reply base;
	struct gpud_display_resources_reply resources;
	struct gpud_display_output_reply output;
	struct gpud_display_buffer_reply buffer;
};
static int pie_enumerate(struct pie_backend *b);
static int pie_connect(struct pie_backend *b);
static int pie_release(struct pie_backend *b, const char *reason);
static void pie_lost(struct pie_backend *b, bool restored);
static void pie_session_lost(struct pie_backend *b);
static void pie_import_destroy(struct pie_import *import);
static int pie_import_release_handle(struct pie_import *import);
static void pie_collect(struct pie_backend *b);
static void pie_pending_failed(struct pie_output *o, uint32_t result);
static int pie_rpc(struct pie_backend *b, struct gpud_display_request *req, union pie_reply *reply);

static bool
pie_vulkan(const struct pie_backend *b)
{
	return b->compositor->renderer->type == WESTON_RENDERER_VULKAN;
}

static uint64_t
pie_now(void)
{
	static mach_timebase_info_data_t timebase;
	if (!timebase.denom && (mach_timebase_info(&timebase) != KERN_SUCCESS || !timebase.denom)) {
		weston_log("pie: cannot read the display clock timebase\n");
		_exit(EXIT_FAILURE);
	}
	uint64_t ticks = mach_absolute_time();
	return ticks / timebase.denom * timebase.numer + ticks % timebase.denom * timebase.numer / timebase.denom;
}

static void
pie_session_drop(struct pie_backend *b)
{
	if (MACH_PORT_VALID(b->session_port)) {
		client_watch_dead(b->session_port, MACH_PORT_NULL);
		mach_port_deallocate(mach_task_self(), b->session_port);
	}
	b->session_port = MACH_PORT_NULL;
	b->session = 0;
	b->owned = false;
}

static bool
pie_queue_event(struct pie_backend *b, const mach_msg_header_t *header)
{
	const struct gpud_display_event *e = (const void *)header;
	if (header->msgh_id != GPUD_DISPLAY_EVENT_ID || header->msgh_size != sizeof(*e) ||
	    (header->msgh_bits & MACH_MSGH_BITS_COMPLEX) || e->version != GPUD_DISPLAY_VERSION)
		return false;
	if (b->event_count == PIE_QUEUED_EVENTS) {
		if (!b->lost) b->lost = "display event queue overflowed";
		b->dead = true;
		return false;
	}
	b->queued[(b->first_event + b->event_count++) % PIE_QUEUED_EVENTS] = *e;
	return true;
}

static void
pie_schedule_probe(struct pie_backend *b)
{
	b->needs_probe = true;
	weston_backend_set_deferred(&b->base);
	wl_event_source_timer_update(b->retry, 1);
}

static kern_return_t
pie_send_request(const struct gpud_display_request *request)
{
	struct gpud_display_request message = *request;
	mach_msg_header_t *h = &message.header;
	kern_return_t kr = mach_msg(h, MACH_SEND_MSG | MACH_SEND_TIMEOUT,
		sizeof(message), 0, MACH_PORT_NULL, PIE_RPC_TIMEOUT, MACH_PORT_NULL);

	if (kr && MACH_MSGH_BITS_LOCAL(h->msgh_bits) == MACH_MSG_TYPE_PORT_SEND_ONCE) {
		if (MACH_PORT_VALID(h->msgh_local_port))
			mach_port_deallocate(mach_task_self(), h->msgh_local_port);
		h->msgh_local_port = MACH_PORT_NULL;
		mach_msg_destroy(h);
	}
	return kr;
}

static int
pie_rpc_send(struct pie_backend *b, struct gpud_display_request *req,
	     union pie_reply *reply, bool *sent)
{
	struct { union pie_reply reply; mach_msg_max_trailer_t trailer; } message;
	mach_port_t response = MACH_PORT_NULL, set = MACH_PORT_NULL;
	kern_return_t kr;
	int ret = -EIO;
	bool global = req->opcode == GPUD_DISPLAY_HELLO || req->opcode == GPUD_DISPLAY_ACQUIRE ||
		req->opcode == GPUD_DISPLAY_GET_RESOURCES || req->opcode == GPUD_DISPLAY_GET_OUTPUT;
	if (sent) *sent = false;
	if (b->dead || (!global && !b->owned)) return -ECONNRESET;
	if (mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE, &response)) goto out;
	if (mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_PORT_SET, &set)) goto out;
	if (mach_port_move_member(mach_task_self(), response, set) ||
	    mach_port_move_member(mach_task_self(), b->events, set)) goto out;
	req->header = (mach_msg_header_t){
		.msgh_bits = MACH_MSGH_BITS_COMPLEX | MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND, MACH_MSG_TYPE_MAKE_SEND_ONCE),
		.msgh_size = sizeof(*req), .msgh_remote_port = global ? b->server : b->session_port,
		.msgh_local_port = response, .msgh_id = GPUD_DISPLAY_REQUEST_ID,
	};
	req->version = GPUD_DISPLAY_VERSION;
	req->request_id = ++b->request_id;
	req->generation = b->generation;
	req->body.msgh_descriptor_count = GPUD_DISPLAY_PORTS;
	for (unsigned i = 0; i < GPUD_DISPLAY_PORTS; i++) {
		req->ports[i].type = MACH_MSG_PORT_DESCRIPTOR;
		req->ports[i].disposition = MACH_MSG_TYPE_COPY_SEND;
	}
	kr = pie_send_request(req);
	if (kr) {
		if (kr == MACH_SEND_INVALID_DEST) b->dead = true;
		goto out;
	}
	if (sent) *sent = true;
	uint64_t deadline = pie_now() + PIE_RPC_TIMEOUT * 1000000ULL;
	for (;;) {
		uint64_t now = pie_now();
		if (now >= deadline) goto out;
		memset(&message, 0, sizeof(message));
		kr = mach_msg(&message.reply.base.header, CLIENT_DEATH_RECEIVE, 0, sizeof(message),
			set, (mach_msg_timeout_t)((deadline - now + 999999) / 1000000), MACH_PORT_NULL);
		mach_msg_header_t *h = &message.reply.base.header;
		if (kr) {
			if ((kr & ~MACH_MSG_MASK) == MACH_RCV_BODY_ERROR) mach_msg_destroy(h);
			goto out;
		}
		if (h->msgh_local_port == b->events) {
			int death = client_death_notice(h, sizeof(message), b->session_port);
			if (death == 1 && req->opcode != GPUD_DISPLAY_RELEASE) b->dead = true;
			if (!death) pie_queue_event(b, h);
			mach_msg_destroy(h);
			if (death < 0 || b->dead) goto out;
			continue;
		}
		struct gpud_display_reply *r = &message.reply.base;
		bool valid = h->msgh_id == GPUD_DISPLAY_REPLY_ID && h->msgh_size >= sizeof(*r) &&
			(h->msgh_bits & MACH_MSGH_BITS_COMPLEX) && r->body.msgh_descriptor_count == 1 &&
			r->session.type == MACH_MSG_PORT_DESCRIPTOR && r->version == GPUD_DISPLAY_VERSION &&
			r->opcode == req->opcode && r->request_id == req->request_id &&
			h->msgh_size == pie_display_reply_size(r->opcode, r->result);
		if (valid && !r->result && req->opcode == GPUD_DISPLAY_ACQUIRE) {
			valid = MACH_PORT_VALID(r->session.name) && r->session.disposition == MACH_MSG_TYPE_PORT_SEND && r->session_id;
			if (valid) {
				b->session_port = r->session.name;
				b->session = r->session_id;
				b->epoch++;
				b->owned = true;
				r->session.name = MACH_PORT_NULL;
				if (client_watch_dead(b->session_port, b->events)) { b->dead = true; valid = false; }
			}
		} else if (r->session.name) valid = false;
		if (valid) { *reply = message.reply; ret = r->result; }
		mach_msg_destroy(h);
		break;
	}
out:
	if (set) {
		mach_port_move_member(mach_task_self(), b->events, MACH_PORT_NULL);
		mach_port_mod_refs(mach_task_self(), set, MACH_PORT_RIGHT_PORT_SET, -1);
	}
	if (response) mach_port_mod_refs(mach_task_self(), response, MACH_PORT_RIGHT_RECEIVE, -1);
	if (pie_rpc_loses_session(ret, b->owned, req->opcode == GPUD_DISPLAY_RELEASE)) {
		if (!b->lost) b->lost = b->dead ? "display session died" : "display IPC failed";
		b->dead = true;
		weston_backend_set_deferred(&b->base);
	}
	if (b->event_count || b->dead) pie_display_check_events(b->source, &b->event_check_registered);
	if (ret == GPUD_DISPLAY_ESTALE) {
		weston_log("pie: stale resources opcode=%u generation=%" PRIu64 "\n", req->opcode, b->generation);
		pie_schedule_probe(b);
	}
	return ret;
}

static int
pie_rpc(struct pie_backend *b, struct gpud_display_request *req, union pie_reply *reply)
{
	return pie_rpc_send(b, req, reply, NULL);
}

static void
pie_import_free(struct pie_import *import)
{
	pie_import_release_handle(import);
	wl_list_remove(&import->link);
	CFRelease(import->surface);
	free(import);
}

static int
pie_import_release_handle(struct pie_import *import)
{
	struct pie_backend *b = import->backend;
	int ret = 0;
	if (import->handle && b->owned && !b->dead && import->session == b->epoch) {
		struct gpud_display_request r;
		union pie_reply reply;
		pie_display_request_init(&r, GPUD_DISPLAY_BUFFER_RELEASE);
		r.data.buffer.handle = import->handle;
		ret = pie_rpc(b, &r, &reply);
		if (ret == GPUD_DISPLAY_ENOENT) ret = 0;
		if (ret) weston_log("pie: BUFFER_RELEASE result=%d\n", ret);
	}
	if (!ret) {
		import->handle = 0;
		import->session = 0;
	}
	return ret;
}

static void
pie_import_destroy(struct pie_import *import)
{
	if (import->buffer) {
		wl_list_remove(&import->destroy.link);
		import->buffer = NULL;
	}
	import->destroyed = true;
	if (!import->users) pie_import_free(import);
}

static void
pie_buffer_destroyed(struct wl_listener *listener, void *data)
{
	struct pie_import *import = container_of(listener, struct pie_import, destroy);
	pie_import_destroy(import);
}

static struct pie_import *
pie_import_create(struct pie_backend *b, IOSurfaceRef surface, uint32_t fourcc, struct weston_buffer *buffer)
{
	struct pie_import *import;
	if (buffer) wl_list_for_each(import, &b->imports, link)
		if (import->buffer == buffer) return import;
	import = calloc(1, sizeof(*import));
	if (!import) return NULL;
	import->backend = b;
	import->surface = (IOSurfaceRef)CFRetain(surface);
	import->layout = (struct gpud_display_buffer_layout){
		.width = IOSurfaceGetWidth(surface), .height = IOSurfaceGetHeight(surface),
		.fourcc = fourcc, .plane_count = 1, .modifier = GPUD_DISPLAY_MOD_LINEAR,
		.pitches = { IOSurfaceGetBytesPerRow(surface) },
	};
	if (buffer && buffer->type == WESTON_BUFFER_IOSURFACE)
		pie_layout_fill(&import->layout, buffer->iosurface);
	import->buffer = buffer;
	import->use.idle = true;
	if (buffer) {
		import->destroy.notify = pie_buffer_destroyed;
		wl_signal_add(&buffer->destroy_signal, &import->destroy);
	}
	wl_list_insert(&b->imports, &import->link);
	return import;
}

struct pie_import_call {
	struct pie_import *import;
	struct gpud_display_request *request;
	union pie_reply *reply;
};

static int
pie_import_attempt(void *data)
{
	struct pie_import_call *call = data;
	return pie_rpc(call->import->backend, call->request, call->reply);
}

static unsigned
pie_import_trim(void *data, bool composition_only)
{
	struct pie_import_call *call = data;
	struct pie_backend *b = call->import->backend;
	struct pie_import *import;
	unsigned released = 0;
	pie_collect(b);
	wl_list_for_each(import, &b->imports, link) {
		if (import == call->import || (composition_only && import->buffer) ||
		    !pie_import_cache_unused(import->handle, import->users, import->session, b->epoch)) continue;
		if (!pie_import_release_handle(import)) released++;
	}
	if (released) weston_log_scope_printf(b->log, "pie: released %u unused %simports after ENOSPC\n",
		released, composition_only ? "composition " : "");
	return released;
}

static int
pie_import_get(struct pie_import *import)
{
	struct pie_backend *b = import->backend;
	struct gpud_display_request r;
	union pie_reply reply;
	if (import->handle && import->session == b->epoch) return 0;
	if (import->refused) return GPUD_DISPLAY_EINVAL;
	if (!b->owned) return -ECONNRESET;
	pie_display_request_init(&r, GPUD_DISPLAY_BUFFER_IMPORT);
	r.data.layout = import->layout;
	r.ports[GPUD_DISPLAY_SURFACE_PORT].name = IOSurfaceCreateMachPort(import->surface);
	if (!MACH_PORT_VALID(r.ports[GPUD_DISPLAY_SURFACE_PORT].name)) return -ENOMEM;
	struct pie_import_call call = { .import = import, .request = &r, .reply = &reply };
	int ret = pie_import_cache_get(&call, pie_import_attempt, pie_import_trim);
	mach_port_deallocate(mach_task_self(), r.ports[GPUD_DISPLAY_SURFACE_PORT].name);
	if (ret == GPUD_DISPLAY_EINVAL && import->buffer) {
		import->refused = true;
		weston_log_scope_printf(b->log, "pie: display service refused a %ux%u buffer of format %#x\n",
			import->layout.width, import->layout.height, import->layout.fourcc);
	}
	if (ret) return ret;
	if (!reply.buffer.handle) return -EPROTO;
	import->handle = reply.buffer.handle;
	import->session = b->epoch;
	import->use.idle = true;
	return 0;
}

static struct pie_frame *
pie_frame_create(struct pie_output *output, int slot)
{
	struct pie_frame *f = calloc(1, sizeof(*f));
	if (!f) return NULL;
	wl_list_init(&f->link);
	f->slot = slot;
	f->cookie = ++output->backend->cookie;
	f->epoch = output->backend->epoch;
	f->output_id = output->head->info.id;
	memcpy(f->connector, output->head->info.name, sizeof(f->connector));
	f->release = IOSurfaceTimelineCreate(0);
	if (f->release) f->release_port = IOSurfaceTimelineCreateMachPort(f->release);
	if (!MACH_PORT_VALID(f->release_port)) {
		if (f->release) CFRelease(f->release);
		free(f);
		return NULL;
	}
	return f;
}

static void
pie_layer_drop(struct pie_layer *l)
{
	struct pie_import *import = l->import;
	if (l->acquire) mach_port_deallocate(mach_task_self(), l->acquire);
	if (import && !--import->users && import->destroyed) pie_import_free(import);
	l->import = NULL;
	l->acquire = MACH_PORT_NULL;
	weston_buffer_reference(&l->buffer, NULL, BUFFER_WILL_NOT_BE_ACCESSED);
	pie_iosurface_hold_drop(l->hold);
	l->hold = NULL;
}

static void
pie_frame_destroy(struct pie_frame *frame)
{
	if (!frame) return;
	wl_list_remove(&frame->link);
	for (unsigned i = 0; i < frame->count; i++) pie_layer_drop(&frame->layers[i]);
	mach_port_deallocate(mach_task_self(), frame->release_port);
	CFRelease(frame->release);
	free(frame);
}

static bool
pie_frame_released(struct pie_frame *f)
{
	kern_return_t kr = IOSurfaceTimelineWait(f->release, 1, 0, 0);
	return kr == KERN_SUCCESS || kr == kIOReturnAborted;
}

static bool
pie_frame_failed(struct pie_backend *b, struct pie_frame *f)
{
	if (IOSurfaceTimelineWait(f->release, 1, 0, 0) == kIOReturnAborted)
		return true;
	if (!f->render_point) return false;
	IOSurfaceTimelineRef timeline = b->compositor->renderer->vulkan->render_timeline(b->compositor);
	return timeline && IOSurfaceTimelineWait(timeline, f->render_point, 0, 0) == kIOReturnAborted;
}

static void
pie_retire(struct pie_backend *b, struct pie_frame *frame)
{
	if (!frame) return;
	if (!frame->submitted || pie_frame_released(frame))
		pie_frame_destroy(frame);
	else
		wl_list_insert(b->retired.prev, &frame->link);
}

static void
pie_collect(struct pie_backend *b)
{
	struct pie_frame *f, *next;
	struct pie_output *o;
	wl_list_for_each(o, &b->outputs, link) {
		f = o->frames.pending;
		if (f && f->submitted && pie_frame_failed(b, f))
			pie_pending_failed(o, GPUD_DISPLAY_ECANCELED);
		f = o->frames.current;
		if (f && IOSurfaceTimelineWait(f->release, 1, 0, 0) == kIOReturnAborted) {
			o->frames.current = NULL;
			pie_frame_destroy(f);
			o->full_damage = o->retry_repaint = true;
		}
	}
	wl_list_for_each_safe(f, next, &b->retired, link) {
		if (pie_frame_released(f)) {
			pie_frame_destroy(f);
			continue;
		}
		bool any = false;
		for (unsigned i = 0; i < f->count; i++) {
			struct pie_layer *l = &f->layers[i];
			if (l->import && l->import->use.idle && l->session == l->import->session)
				pie_layer_drop(l);
			any |= l->import != NULL;
		}
		if (!any) pie_frame_destroy(f);
	}
}

static bool
pie_import_retiring(struct pie_output *o, struct pie_import *import, bool *elsewhere)
{
	struct pie_frame *f;
	bool retiring = false;
	wl_list_for_each(f, &o->backend->retired, link) {
		for (unsigned i = 0; i < f->count; i++) {
			if (f->layers[i].import != import) continue;
			retiring = true;
			if (elsewhere && (f->epoch != o->backend->epoch ||
			    f->output_id != o->head->info.id ||
			    strcmp(f->connector, o->head->info.name)))
				*elsewhere = true;
		}
	}
	return retiring;
}

static void
pie_reset_frames(struct pie_backend *b, bool restored)
{
	struct pie_output *o;
	for (unsigned i = 0; i < b->count; i++) {
		b->heads[i]->disable_cookie = 0;
		b->heads[i]->inherited_scanout = false;
	}
	wl_list_for_each(o, &b->outputs, link) {
		pie_frame_destroy(o->frames.proposed);
		o->frames.proposed = NULL;
		if (restored) {
			pie_frame_destroy(o->frames.current);
			pie_frame_destroy(o->frames.pending);
		} else {
			pie_retire(b, o->frames.current);
			pie_retire(b, o->frames.pending);
		}
		o->frames.current = o->frames.pending = NULL;
		o->modeset = o->full_damage = o->retry_repaint = true;
		weston_presentation_feedback_discard_list(&o->base.feedback_list);
		if (o->base.enabled && !o->base.idle_repaint_source)
			weston_output_schedule_repaint_reset(&o->base);
	}
	pie_collect(b);
	struct pie_import *import;
	wl_list_for_each(import, &b->imports, link) {
		import->handle = 0;
		import->session = 0;
		import->use.idle = true;
	}
	if (restored) {
		struct pie_frame *f, *next;
		wl_list_for_each_safe(f, next, &b->retired, link)
			if (f->epoch == b->epoch)
				pie_frame_destroy(f);
	}
}

static void
pie_replaced(struct pie_backend *b, const struct pie_head *head)
{
	struct pie_frame *f, *next;
	wl_list_for_each_safe(f, next, &b->retired, link) {
		if (f->epoch != b->epoch && f->output_id == head->info.id &&
		    f->connector[0] && !strcmp(f->connector, head->info.name))
			pie_frame_destroy(f);
	}
}

static void
pie_try_disable(struct pie_backend *b, struct pie_head *head)
{
	struct gpud_display_request r;
	union pie_reply reply;

	if (!head->disable_pending || head->disable_cookie || !b->owned ||
	    b->dead || b->shutting_down || b->needs_probe)
		return;
	pie_display_request_init(&r, GPUD_DISPLAY_ATOMIC);
	r.flags = GPUD_DISPLAY_ALLOW_MODESET;
	r.data.atomic.output_id = head->info.id;
	r.data.atomic.cookie = ++b->cookie;
	int ret = pie_rpc(b, &r, &reply);
	if (!ret)
		head->disable_cookie = r.data.atomic.cookie;
	else if (ret != GPUD_DISPLAY_EBUSY && ret != GPUD_DISPLAY_ESTALE &&
		 ret != GPUD_DISPLAY_ENOSPC && ret != GPUD_DISPLAY_ENOMEM) {
		head->disable_pending = false;
		weston_log("pie: disable %s result=%d, waiting for retirement\n", head->info.name, ret);
	}
}

static void
pie_lost(struct pie_backend *b, bool restored)
{
	weston_backend_set_deferred(&b->base);
	pie_session_drop(b);
	b->event_count = 0;
	client_drain_notifications(b->events);
	b->lost = NULL;
	b->probe = (struct pie_resource_probe){0};
	pie_reset_frames(b, restored);
	b->dead = false;
	b->needs_probe = true;
	if (b->retry) wl_event_source_timer_update(b->retry, PIE_RETRY_MS);
}

static int
pie_release(struct pie_backend *b, const char *reason)
{
	if (!b->owned) return 0;
	weston_log("pie: releasing display session=%" PRIu64 " reason=%s\n", b->session, reason);
	struct gpud_display_request r;
	union pie_reply reply;
	pie_display_request_init(&r, GPUD_DISPLAY_RELEASE);
	int ret = pie_rpc(b, &r, &reply);
	if (!ret && reply.base.recovery_result) ret = reply.base.recovery_result;
	pie_session_drop(b);
	pie_reset_frames(b, !ret);
	if (ret) weston_log("pie: console recovery result=%d\n", ret);
	return ret;
}

static int
pie_acquire(struct pie_backend *b)
{
	if (b->owned) return 0;
	struct gpud_display_request r;
	union pie_reply reply;
	pie_display_request_init(&r, GPUD_DISPLAY_ACQUIRE);
	r.ports[GPUD_DISPLAY_EVENT_PORT].name = b->events;
	if (b->recovery == GPUD_DISPLAY_RECOVERY_NONE) r.flags = GPUD_DISPLAY_ALLOW_UNRECOVERED;
	int ret = pie_rpc(b, &r, &reply);
	if (ret) return ret;
	if (reply.base.generation != b->generation) {
		weston_log("pie: display acquired session=%" PRIu64 " generation=%" PRIu64
			" -> %" PRIu64 "\n", b->session, b->generation, reply.base.generation);
		pie_resource_probe_request(&b->probe, b->generation, reply.base.generation);
		pie_schedule_probe(b);
		return 0;
	}
	weston_log("pie: display acquired session=%" PRIu64 "\n", b->session);
	return 0;
}

static void
pie_start_busy_wait(struct pie_output *o)
{
	int delay = pie_busy_wait_start(&o->busy, pie_now());
	wl_event_source_timer_update(o->busy_timer, delay);
}

static void
pie_pending_failed(struct pie_output *o, uint32_t result)
{
	struct pie_backend *b = o->backend;
	weston_log("pie: atomic discarded output=%s result=%u\n", o->base.name, result);
	pie_atomic_tested_forget(&o->tested);
	if (result == GPUD_DISPLAY_ESTALE) {
		b->needs_probe = true;
		weston_backend_set_deferred(&b->base);
	}
	pie_retire(b, o->frames.pending);
	o->frames.pending = NULL;
	o->full_damage = o->retry_repaint = true;
	weston_presentation_feedback_discard_list(&o->base.feedback_list);
	if (o->base.repaint_status == REPAINT_AWAITING_COMPLETION)
		weston_output_repaint_failed(&o->base);
	if (result == GPUD_DISPLAY_EBUSY || result == GPUD_DISPLAY_ENOSPC ||
	    result == GPUD_DISPLAY_ENOMEM)
		pie_start_busy_wait(o);
	else
		wl_event_source_timer_update(b->retry, 1);
}

static void
pie_handle_event(struct pie_backend *b, const struct gpud_display_event *e)
{
	struct pie_output *o;
	if (!b->owned || e->session_id != b->session) return;
	if (e->kind == GPUD_DISPLAY_REVOKED) {
		weston_log("pie: display revoked reason=%u result=%u; retrying acquisition\n", e->reason, e->result);
		pie_lost(b, !e->result);
		return;
	}
	if (e->kind == GPUD_DISPLAY_HOTPLUG) {
		bool changed = pie_resource_probe_request(&b->probe, b->generation, e->generation);
		weston_log_scope_printf(b->log, "pie: hotplug generation=%" PRIu64
			" enumerated=%" PRIu64 " action=%s\n", e->generation, b->generation,
			changed ? "probe" : "ignore");
		if (!changed) return;
		pie_schedule_probe(b);
		return;
	}
	if (e->kind == GPUD_DISPLAY_BUFFER_IDLE) {
		struct pie_import *import;
		wl_list_for_each(import, &b->imports, link)
			if (import->session == b->epoch && import->handle == e->buffer)
				pie_buffer_use_idle(&import->use, e->timestamp_ns);
		pie_collect(b);
		wl_event_source_timer_update(b->retry, 1);
		return;
	}
	for (unsigned i = 0; i < b->count; i++) {
		struct pie_head *head = b->heads[i];
		if (!head->disable_cookie || e->cookie != head->disable_cookie ||
		    e->output_id != head->info.id)
			continue;
		if (e->kind == GPUD_DISPLAY_PRESENTED) {
			head->disable_pending = false;
			pie_replaced(b, head);
			pie_collect(b);
		} else if (e->kind != GPUD_DISPLAY_DISCARDED) {
			continue;
		}
		head->disable_cookie = 0;
		return;
	}
	wl_list_for_each(o, &b->outputs, link) {
		if (o->active && e->output_id == o->head->info.id &&
		    (e->kind == GPUD_DISPLAY_PRESENTED || e->kind == GPUD_DISPLAY_DISCARDED) &&
		    pie_busy_wait_event(&o->busy))
			wl_event_source_timer_update(o->busy_timer, 1);
		if (!o->active || e->output_id != o->head->info.id || !o->frames.pending ||
		    e->cookie != o->frames.pending->cookie) continue;
		if (e->kind == GPUD_DISPLAY_DISCARDED) {
			pie_pending_failed(o, e->result);
			continue;
		}
		if (e->kind != GPUD_DISPLAY_PRESENTED) continue;
		if (pie_frame_failed(b, o->frames.pending)) {
			pie_pending_failed(o, GPUD_DISPLAY_ECANCELED);
			continue;
		}
		struct timespec stamp;
		uint64_t now = pie_now();
		weston_compositor_read_presentation_clock(b->compositor, &stamp);
		timespec_add_nsec(&stamp, &stamp, (int64_t)e->timestamp_ns - (int64_t)now);
		bool copy = pie_display_is_copy(b->capabilities, e->flags);
		uint32_t flags = 0;
		if (!copy)
			flags = WP_PRESENTATION_FEEDBACK_KIND_VSYNC | WP_PRESENTATION_FEEDBACK_KIND_HW_CLOCK |
				WP_PRESENTATION_FEEDBACK_KIND_HW_COMPLETION;
		if (!o->frames.current || o->frames.current->direct != o->frames.pending->direct || o->frames.current->count != o->frames.pending->count)
			weston_log_scope_printf(b->log, "pie: %s: %s planes=%u\n", o->base.name,
				copy ? (o->frames.pending->direct ? "copied direct" : "copied composited") :
				o->frames.pending->direct ? "direct" : "composited", o->frames.pending->count);
		pie_retire(b, pie_frame_present(&o->frames));
		o->modeset = false;
		o->base.msc = e->sequence;
		o->base.presentation_refresh_valid = true;
		o->base.presentation_refresh_nsec = copy || e->refresh_ns > UINT32_MAX ? 0 : e->refresh_ns;
		if (o->base.repaint_status == REPAINT_AWAITING_COMPLETION)
			weston_output_finish_frame(&o->base, &stamp, flags);
		if (copy && !e->refresh_ns && o->base.repaint_status == REPAINT_SCHEDULED) {
			uint64_t delay = pie_copy_repaint_delay(o->submitted_at, pie_now(), o->mode->base.refresh);
			weston_compositor_read_presentation_clock(b->compositor, &o->base.next_repaint);
			timespec_add_nsec(&o->base.next_repaint, &o->base.next_repaint, delay);
			weston_repaint_timer_arm(b->compositor);
		}
		pie_collect(b);
		pie_replaced(b, o->head);
	}
}

static void
pie_exit_for_login(struct pie_backend *b, const char *reason)
{
	if (b->shutting_down) return;
	b->shutting_down = true;
	weston_log("pie: %s; Weston exits with status %d for a new login session\n", reason, EXIT_FAILURE);
	weston_pie_set_gpu_exit_handler(NULL);
	weston_compositor_exit_with_code(b->compositor, EXIT_FAILURE);
}

static bool
pie_wait_session_death(struct pie_backend *b, uint64_t wait_ns)
{
	mach_port_type_t type;
	if (!MACH_PORT_VALID(b->session_port) ||
	    mach_port_type(mach_task_self(), b->session_port, &type) != KERN_SUCCESS)
		return false;
	bool dead = type & MACH_PORT_TYPE_DEAD_NAME;
	uint64_t deadline = pie_now() + wait_ns;
	for (unsigned count = 0; count < PIE_QUEUED_EVENTS; count++) {
		if (b->event_count == PIE_QUEUED_EVENTS) return false;
		mach_msg_timeout_t timeout = 0;
		if (!dead) {
			uint64_t now = pie_now();
			if (now >= deadline) return false;
			timeout = (mach_msg_timeout_t)((deadline - now + 999999) / 1000000);
		}
		struct { struct gpud_display_event event; mach_msg_max_trailer_t trailer; } message = {0};
		mach_msg_header_t *h = &message.event.header;
		kern_return_t kr = mach_msg(h, CLIENT_DEATH_RECEIVE, 0, sizeof(message),
			b->events, timeout, MACH_PORT_NULL);
		if (kr) {
			if ((kr & ~MACH_MSG_MASK) == MACH_RCV_BODY_ERROR) mach_msg_destroy(h);
			return dead && kr == MACH_RCV_TIMED_OUT;
		}
		int death = client_death_notice(h, sizeof(message), b->session_port);
		if (death == 1) {
			dead = true;
			b->dead = true;
		}
		if (!death) pie_queue_event(b, h);
		mach_msg_destroy(h);
		if (death < 0) return false;
	}
	return false;
}

static bool
pie_exit_if_service_stopped(struct pie_backend *b, bool *restored, uint64_t wait_ns)
{
	bool dead = pie_vulkan(b) && pie_wait_session_death(b, wait_ns);
	bool revoked = pie_display_revoked_queued(b->queued, PIE_QUEUED_EVENTS, b->first_event,
		b->event_count, b->session, restored);
	if (revoked || !dead) return false;
	if (!b->shutting_down) weston_pie_gpu_exit("the display service stopped");
	pie_exit_for_login(b, "the display service stopped and the Vulkan renderer lost its GPU session");
	return true;
}

static bool
pie_device_lost(struct weston_backend *backend)
{
	bool restored = false;
	if (!backend || backend->backend_type != WESTON_BACKEND_PIE) return false;
	struct pie_backend *b = container_of(backend, struct pie_backend, base);
	if (!b->owned) return false;
	bool stopped = pie_exit_if_service_stopped(b, &restored, PIE_DEVICE_LOST_WAIT_NS);
	if (b->event_count || b->dead) pie_display_check_events(b->source, &b->event_check_registered);
	return stopped;
}

static void
pie_session_lost(struct pie_backend *b)
{
	bool restored = false;
	const char *reason = b->lost ? b->lost : "display session died";
	if (!b->owned) {
		b->dead = false;
		b->lost = NULL;
		b->needs_probe = true;
		weston_backend_set_deferred(&b->base);
		return;
	}
	weston_log("pie: %s; waiting for the display service\n", reason);
	pie_exit_if_service_stopped(b, &restored, 0);
	pie_lost(b, restored);
}

static int
pie_events(int fd, uint32_t mask, void *data)
{
	struct pie_backend *b = data;
	struct kevent ready;
	struct timespec zero = { 0 };
	(void)fd; (void)mask;
	kevent(b->kq, NULL, 0, &ready, 1, &zero);
	while (b->event_count) {
		struct gpud_display_event e = b->queued[b->first_event];
		b->first_event = (b->first_event + 1) % PIE_QUEUED_EVENTS;
		b->event_count--;
		pie_handle_event(b, &e);
	}
	for (unsigned count = 0; count < PIE_QUEUED_EVENTS; count++) {
		struct { struct gpud_display_event event; mach_msg_max_trailer_t trailer; } message = {0};
		mach_msg_header_t *h = &message.event.header;
		kern_return_t kr = mach_msg(h, CLIENT_DEATH_RECEIVE, 0, sizeof(message), b->events, 0, MACH_PORT_NULL);
		if (kr) {
			if ((kr & ~MACH_MSG_MASK) == MACH_RCV_BODY_ERROR) mach_msg_destroy(h);
			break;
		}
		int death = client_death_notice(h, sizeof(message), b->session_port);
		if (death == 1) b->dead = true;
		if (!death && h->msgh_size == sizeof(message.event) && h->msgh_id == GPUD_DISPLAY_EVENT_ID &&
		    !(h->msgh_bits & MACH_MSGH_BITS_COMPLEX) && message.event.version == GPUD_DISPLAY_VERSION)
			pie_handle_event(b, &message.event);
		mach_msg_destroy(h);
	}
	if (b->dead) pie_session_lost(b);
	return b->event_count != 0;
}

static void
pie_retry_output(struct pie_output *o)
{
	uint64_t now = pie_now();
	if (!o->active || !pie_busy_wait_ready(&o->busy, now)) return;
	if (pie_busy_wait_release(&o->busy, now) && !o->frames.pending &&
	    o->base.repaint_status == REPAINT_AWAITING_COMPLETION)
		weston_output_finish_frame(&o->base, NULL, WP_PRESENTATION_FEEDBACK_INVALID);
	if (o->retry_repaint) {
		o->retry_repaint = false;
		weston_output_damage(&o->base);
	}
}

static int
pie_busy_retry(void *data)
{
	struct pie_output *o = data;
	struct pie_backend *b = o->backend;
	if (!o->active || b->shutting_down) return 0;
	uint64_t delay = pie_busy_wait_next_ms(&o->busy, pie_now(), PIE_BUSY_WAIT_MS);
	if (o->busy.waiting)
		wl_event_source_timer_update(o->busy_timer, (int)delay);
	else if (b->compositor->session_active && b->owned && !b->dead &&
		 !b->needs_probe && !b->base.deferred)
		pie_retry_output(o);
	return 0;
}

static int
pie_retry(void *data)
{
	struct pie_backend *b = data;
	struct pie_output *o;
	if (b->shutting_down) return 0;
	wl_event_source_timer_update(b->retry, PIE_RETRY_MS);
	pie_collect(b);
	if (!b->compositor->session_active) return 0;
	wl_list_for_each(o, &b->outputs, link)
		if (o->frames.pending && o->frames.pending->submitted && pie_now() - o->submitted_at > 2000000000ULL) {
			weston_log("pie: completion timeout output=%s\n", o->base.name);
			o->modeset = true;
			pie_pending_failed(o, GPUD_DISPLAY_ETIMEDOUT);
			b->needs_probe = true;
			weston_backend_set_deferred(&b->base);
		}
	if (b->dead) pie_session_lost(b);
	if (b->shutting_down) return 0;
	if (b->needs_probe) {
		if (!b->owned && pie_connect(b)) return 0;
		if (pie_enumerate(b) || b->needs_probe) return 0;
	}
	int acquired = pie_acquire(b);
	if (acquired == GPUD_DISPLAY_EACCES)
		pie_exit_for_login(b, "the display service refused the display to this session");
	if (acquired || b->needs_probe) return 0;
	for (unsigned i = 0; i < b->count; i++)
		pie_try_disable(b, b->heads[i]);
	if (b->dead || b->needs_probe) return 0;
	if (b->base.deferred) weston_backend_clear_deferred(&b->base, b->compositor);
	wl_list_for_each(o, &b->outputs, link)
		pie_retry_output(o);
	return 0;
}

static bool
pie_plane_available(struct pie_output *output, uint32_t plane)
{
	struct pie_output *other;
	wl_list_for_each(other, &output->backend->outputs, link) {
		if (other == output || !other->active) continue;
		if (other->head->primary.id == plane) return false;
		struct pie_frame *frames[] = { other->frames.current, other->frames.pending, other->frames.proposed };
		for (unsigned i = 0; i < ARRAY_LENGTH(frames); i++)
			if (frames[i]) for (unsigned j = 0; j < frames[i]->count; j++)
				if (frames[i]->layers[j].state.plane_id == plane) return false;
	}
	return true;
}

static bool
pie_node_state(struct pie_output *o, struct weston_paint_node *node,
	const struct gpud_display_plane *plane, bool require_scanout, struct gpud_display_atomic_plane *state)
{
	struct weston_buffer *buffer = node->surface->buffer_ref.buffer;
	if (!buffer || buffer->type != WESTON_BUFFER_IOSURFACE || !buffer->iosurface) return false;
	struct pie_iosurface_buffer *ib = buffer->iosurface;
	if (!ib->iosurface || (require_scanout && !ib->scanout && !(o->backend->capabilities & GPUD_DISPLAY_CAP_COPY)) || !node->simple_transform ||
	    node->transform != WL_OUTPUT_TRANSFORM_NORMAL || node->censored || node->draw_solid ||
	    !node->surf_xform_valid || !node->surf_xform.identity_pipeline ||
	    node->buffer_source_x != 0 || node->buffer_source_y != 0 ||
	    node->buffer_source_width != ib->width || node->buffer_source_height != ib->height ||
	    ib->width <= 0 || ib->height <= 0 || node->output_dest.width <= 0 || node->output_dest.height <= 0 ||
	    (pie_layout_extended(ib, require_scanout) && !(o->backend->capabilities & GPUD_DISPLAY_CAP_LAYOUTS)))
		return false;
	*state = (struct gpud_display_atomic_plane){
		.plane_id = plane->id, .flags = GPUD_DISPLAY_STATE_DIRECT,
		.alpha = node->alpha * 65535.0f, .src_w = ib->width, .src_h = ib->height,
		.dst_x = node->output_dest.x, .dst_y = node->output_dest.y,
		.dst_w = node->output_dest.width, .dst_h = node->output_dest.height,
	};
	if (ib->ycbcr) {
		struct weston_color_representation color = pie_iosurface_color_representation(node->surface, buffer);
		state->flags |= pie_colour_flags(color.matrix_coefficients, color.quant_range);
	}
	if (state->dst_x < 0 || state->dst_y < 0 ||
	    (uint64_t)state->dst_x + state->dst_w > (unsigned)o->mode->base.width ||
	    (uint64_t)state->dst_y + state->dst_h > (unsigned)o->mode->base.height) return false;
	uint64_t modifier = ib->modifier;
	if (!require_scanout) {
		unsigned count;
		const struct pie_iosurface_format_modifier *advertised = pie_iosurface_advertised_pairs(&count);
		if (!pie_scanout_modifier(plane, ib->format, advertised, count, &modifier)) return false;
	}
	return pie_display_plane_supports(plane, o->head->info.id, ib->format, modifier, state);
}

static struct weston_paint_node *
pie_scanout_candidate(struct pie_output *output, bool require_scanout)
{
	struct pie_backend *b = output->backend;
	struct weston_paint_node *node, *candidate = NULL;
	bool below = false, copy = b->capabilities & GPUD_DISPLAY_CAP_COPY;
	if (!pie_display_direct_supported(b->capabilities) ||
	    b->compositor->iosurface_scanout == WESTON_IOSURFACE_SCANOUT_NEVER || output->scanout_blocked ||
	    output->base.disable_planes || output->base.transform != WL_OUTPUT_TRANSFORM_NORMAL) return NULL;
	wl_list_for_each(node, &output->base.paint_node_z_order_list, z_order_link) {
		if (!pixman_region32_not_empty(&node->visible) || node->is_fully_transparent) continue;
		if (below) {
			if (!node->draw_solid || node->solid.r || node->solid.g || node->solid.b || node->solid.a != 1.0f) return NULL;
			continue;
		}
		if (!weston_surface_is_desktop_surface(node->surface) ||
		    !weston_desktop_surface_get_fullscreen(weston_surface_get_desktop_surface(node->surface)) ||
		    !node->is_fully_opaque || node->alpha != 1.0f) return NULL;
		struct gpud_display_atomic_plane state;
		if (!pie_node_state(output, node, &output->head->primary, require_scanout, &state)) return NULL;
		struct pie_scanout_rect rect;
		if (!pie_scanout_fit(state.src_w, state.src_h, output->mode->base.width, output->mode->base.height, &rect) ||
		    state.dst_x != (int32_t)rect.x || state.dst_y != (int32_t)rect.y ||
		    state.dst_w != rect.width || state.dst_h != rect.height) return NULL;
		if (copy && !pie_copy_direct_fits(&state, output->mode->base.width, output->mode->base.height)) return NULL;
		candidate = node;
		below = true;
	}
	return candidate;
}

static const struct gpud_display_plane *
pie_feedback_plane(struct pie_output *o, struct weston_paint_node *node, struct weston_paint_node *primary)
{
	struct pie_backend *b = o->backend;
	if (!pie_display_scanout_supported(b->capabilities)) return NULL;
	if (node == primary) return &o->head->primary;
	if (b->compositor->iosurface_scanout == WESTON_IOSURFACE_SCANOUT_NEVER || o->scanout_blocked ||
	    o->base.disable_planes || o->base.transform != WL_OUTPUT_TRANSFORM_NORMAL) return NULL;
	struct weston_paint_node *n;
	uint32_t top_z = UINT32_MAX;
	wl_list_for_each(n, &o->base.paint_node_z_order_list, z_order_link) {
		if (!pixman_region32_not_empty(&n->visible) || n->is_fully_transparent) continue;
		const struct gpud_display_plane *best = NULL;
		struct gpud_display_atomic_plane state;
		for (unsigned i = 0; i < b->plane_count; i++) {
			const struct gpud_display_plane *p = &b->planes[i];
			if (p->type == GPUD_DISPLAY_PLANE_OVERLAY && p->zpos > o->head->primary.zpos && p->zpos < top_z &&
			    (!best || p->zpos > best->zpos) && pie_plane_available(o, p->id) && pie_node_state(o, n, p, false, &state)) best = p;
		}
		if (!best) return NULL;
		if (n == node) return best;
		top_z = best->zpos;
	}
	return NULL;
}

static unsigned
pie_offer_pairs(struct pie_backend *b, const struct gpud_display_plane *plane,
	struct pie_iosurface_format_modifier *pairs)
{
	const struct pie_iosurface_format_modifier *advertised;
	unsigned count, n, plain = 0;
	advertised = pie_iosurface_advertised_pairs(&count);
	n = pie_scanout_pairs(plane, advertised, count, pairs);
	if (b->capabilities & GPUD_DISPLAY_CAP_LAYOUTS) return n;
	for (unsigned i = 0; i < n; i++)
		if (pairs[i].modifier == GPUD_DISPLAY_MOD_LINEAR &&
		    pixel_format_get_info(pairs[i].format)->color_model != COLOR_MODEL_YUV)
			pairs[plain++] = pairs[i];
	return plain;
}

static void
pie_feedback(struct pie_output *output, struct weston_paint_node *candidate)
{
	struct weston_paint_node *pnode;
	struct pie_iosurface_feedback *fb;
	struct pie_iosurface_format_modifier pairs[GPUD_DISPLAY_MAX_FORMATS];
	uint64_t now = pie_now(), free_bytes, largest, bytes;
	bool good, pool;
	unsigned int n;

	wl_list_for_each(pnode, &output->base.paint_node_z_order_list, z_order_link) {
		struct weston_surface *surface = pnode->surface;
		fb = pie_iosurface_feedback_get(surface);
		if (!fb || surface->output != &output->base)
			continue;
		const struct gpud_display_plane *plane = pie_feedback_plane(output, pnode, candidate);
		bool held = pie_offer_held(fb->backoff_until, now);
		good = plane && !held && !fb->latched && !output->backend->tiled_only &&
			!(output->backend->capabilities & GPUD_DISPLAY_CAP_COPY);
		if (good && output->backend->compositor->iosurface_scanout == WESTON_IOSURFACE_SCANOUT_AUTO) {
			bytes = IOSurfaceGetAllocSize((IOSurfaceRef)surface->buffer_ref.buffer->iosurface->iosurface);
			pool = IOSurfacePIEGetDisplayMemory(&free_bytes, &largest);
			if (!pie_iosurface_feedback_offered(fb) && pool &&
			    (bytes > largest || bytes > free_bytes / 3))
				good = false;
		}
		n = good ? pie_offer_pairs(output->backend, plane, pairs) : 0;
		good = n > 0;
		if (!pie_offer_due(&fb->pending, &fb->pending_since, good,
				   pie_iosurface_feedback_offered(fb) &&
				   (!good || pie_pairs_equal(pairs, n, fb->scanout_pairs, fb->scanout_count)),
				   fb->latched || held, now))
			continue;
		pie_iosurface_feedback_send(surface, pairs, n);
		pie_iosurface_feedback_note(surface, "%s on %s", n ? "scanout offered" : "composition required", output->base.name);
		weston_log_scope_printf(output->backend->log, "pie: %s: wl_surface@%u %s%.16s\n", output->base.name,
			surface->resource ? wl_resource_get_id(surface->resource) : 0,
			n ? "scan-out offered on " : "scan-out withdrawn", n ? plane->name : "");
		fb->pending = 0;
	}
}

static bool
pie_frame_add(struct pie_output *o, struct pie_frame *f, struct pie_import *import,
	const struct gpud_display_atomic_plane *state, struct weston_paint_node *node)
{
	if (f->count == GPUD_DISPLAY_MAX_PLANES) return false;
	int ret = pie_import_get(import);
	if (ret) {
		if (f->direct && pie_import_cache_wait(ret)) {
			o->path = pie_frame_choose(&o->frames, true, true);
			pie_start_busy_wait(o);
		} else if (f->direct && ret == GPUD_DISPLAY_ENOSPC) {
			o->path = PIE_FRAME_COMPOSE;
		}
		return false;
	}
	struct pie_layer *l = &f->layers[f->count++];
	l->import = import;
	l->session = import->session;
	import->users++;
	l->state = *state;
	l->state.buffer = import->handle;
	l->pnode = node;
	if (node) {
		weston_buffer_reference(&l->buffer, node->surface->buffer_ref.buffer, BUFFER_MAY_BE_ACCESSED);
		l->hold = pie_iosurface_hold_shown(node->surface);
		if (node->surface->release_timeline && !l->hold) goto failed;
		if (node->surface->acquire_timeline && node->surface->acquire_point) {
			l->acquire = IOSurfaceTimelineCreateMachPort(pie_timeline_get_timeline(node->surface->acquire_timeline));
			if (!MACH_PORT_VALID(l->acquire)) goto failed;
			l->state.acquire_value = node->surface->acquire_point;
		}
	}
	return true;
failed:
	if (l->acquire) mach_port_deallocate(mach_task_self(), l->acquire);
	import->users--;
	weston_buffer_reference(&l->buffer, NULL, BUFFER_WILL_NOT_BE_ACCESSED);
	pie_iosurface_hold_drop(l->hold);
	memset(l, 0, sizeof(*l));
	f->count--;
	return false;
}

static bool
pie_frame_add_node(struct pie_output *o, struct pie_frame *f, struct weston_paint_node *node,
	const struct gpud_display_plane *plane)
{
	struct gpud_display_atomic_plane state;
	if (!pie_node_state(o, node, plane, true, &state)) return false;
	struct weston_buffer *buffer = node->surface->buffer_ref.buffer;
	struct pie_import *import = pie_import_create(o->backend, buffer->iosurface->iosurface,
		buffer->iosurface->format, buffer);
	if (!import) return false;
	bool elsewhere = false;
	bool retiring = pie_import_retiring(o, import, &elsewhere);
	if (f->direct && pie_frame_choose(&o->frames, true, retiring) == PIE_FRAME_WAIT) {
		o->reprobe_compose = pie_resource_probe_seed(o->modeset, retiring, o->frames.pending != NULL);
		o->path = (o->reprobe_compose || (elsewhere && !o->frames.pending)) ?
			PIE_FRAME_COMPOSE : PIE_FRAME_WAIT;
		return false;
	}
	return !retiring && pie_frame_add(o, f, import, &state, node);
}

static bool
pie_frame_encode(struct pie_output *o, struct pie_frame *f, struct gpud_display_request *r, bool test)
{
	struct gpud_display_atomic_plane states[GPUD_DISPLAY_MAX_PLANES] = {0};
	mach_port_t acquires[GPUD_DISPLAY_MAX_PLANES] = {0};
	for (unsigned i = 0; i < f->count; i++) {
		states[i] = f->layers[i].state;
		acquires[i] = f->layers[i].acquire;
	}
	return pie_display_atomic_encode(r, o->head->info.id, &o->mode->timing,
		(test ? GPUD_DISPLAY_TEST_ONLY : 0) | (o->modeset ? GPUD_DISPLAY_ALLOW_MODESET : 0),
		f->cookie, states, acquires, f->count, f->release_port, 1);
}

static int
pie_frame_test(struct pie_output *o, struct pie_frame *f)
{
	struct gpud_display_request r;
	struct gpud_display_buffer_layout layouts[GPUD_DISPLAY_MAX_PLANES];
	struct pie_atomic_config config;
	union pie_reply reply;
	if (!pie_frame_encode(o, f, &r, true)) return GPUD_DISPLAY_EINVAL;
	for (unsigned i = 0; i < f->count; i++) layouts[i] = f->layers[i].import->layout;
	bool known = pie_atomic_config_init(&config, o->backend->epoch, o->backend->generation, &r, layouts);
	if (known && pie_atomic_tested_match(&o->tested, &config)) {
		f->tested = true;
		return 0;
	}
	int ret = pie_rpc(o->backend, &r, &reply);
	if (!ret) f->tested = true;
	if (!ret && known) pie_atomic_tested_store(&o->tested, &config);
	else pie_atomic_tested_forget(&o->tested);
	return ret;
}

static int
pie_replace_retired_slot(struct pie_output *output);

static void
pie_vulkan_failed(struct pie_backend *b, const char *what, const char *name)
{
	weston_log("Vulkan renderer failed: %s on %s; Weston exits with status %d\n",
		what, name, VULKAN_RENDERER_EXIT_FAILED);
	weston_compositor_exit_with_code(b->compositor, VULKAN_RENDERER_EXIT_FAILED);
}

static bool
pie_slot_rendering(struct pie_output *o, const struct pie_slot *slot)
{
	struct weston_compositor *compositor = o->backend->compositor;
	if (!pie_vulkan(o->backend) || !slot->renderbuffer) return false;
	const struct vulkan_renderer_interface *vulkan = compositor->renderer->vulkan;
	uint64_t point = vulkan->render_point(slot->renderbuffer);
	IOSurfaceTimelineRef timeline = vulkan->render_timeline(compositor);
	if (!point) return false;
	if (!timeline) return true;
	kern_return_t kr = IOSurfaceTimelineWait(timeline, point, 0, 0);
	if (kr == kIOReturnAborted) {
		o->full_damage = true;
		return false;
	}
	return kr != KERN_SUCCESS;
}

static struct pie_frame *
pie_composed_frame(struct pie_output *o)
{
	pie_collect(o->backend);
	int slot = -EBUSY;
	bool rendering = false;
	for (unsigned i = 0; i < ARRAY_LENGTH(o->slots); i++) {
		if (!o->slots[i].import) {
			slot = -EINVAL;
			continue;
		}
		if (o->slots[i].import->users) continue;
		if (pie_slot_rendering(o, &o->slots[i])) {
			rendering = true;
			continue;
		}
		slot = i;
		break;
	}
	if (pie_render_stuck(&o->slots_rendering_since, slot == -EBUSY && rendering, pie_now()))
		pie_vulkan_failed(o->backend, "the GPU did not finish a repaint within 2 s", o->base.name);
	if (slot == -EBUSY && o->modeset)
		slot = pie_replace_retired_slot(o);
	if (slot == -EBUSY) o->path = PIE_FRAME_WAIT;
	if (slot < 0) return NULL;
	struct pie_frame *f = pie_frame_create(o, slot);
	struct gpud_display_atomic_plane s = {
		.plane_id = o->head->primary.id, .alpha = 65535,
		.src_w = o->mode->base.width, .src_h = o->mode->base.height, .dst_w = o->mode->base.width, .dst_h = o->mode->base.height,
	};
	if (f && !pie_frame_add(o, f, o->slots[slot].import, &s, NULL)) {
		pie_frame_destroy(f);
		f = NULL;
	}
	return f;
}

static void
pie_prepare_repaint(struct weston_output *base)
{
	struct pie_output *o = container_of(base, struct pie_output, base);
	if (pie_frame_choose(&o->frames, false, false) != PIE_FRAME_WAIT &&
	    !pie_busy_wait_holds(&o->busy, pie_now())) return;
	base->will_repaint = false;
	base->repaint_needed = true;
	base->repaint_status = REPAINT_AWAITING_COMPLETION;
}

static void
pie_offer_check(struct pie_output *o, struct weston_paint_node *node, struct weston_paint_node *offer_candidate, bool placed)
{
	struct pie_backend *b = o->backend;
	struct weston_surface *surface = node->surface;
	struct pie_iosurface_feedback *fb = pie_iosurface_feedback_get(surface);
	struct weston_buffer *buffer = surface->buffer_ref.buffer;
	if (!fb) return;
	if (placed) {
		pie_offer_judge(&fb->judged_at, &fb->backoff_until, &fb->backoffs, true, false, 0);
		return;
	}
	if (!pie_iosurface_feedback_offered(fb) || surface->output != &o->base || !b->owned || b->base.deferred ||
	    o->reprobe_compose || !pixman_region32_not_empty(&node->visible) ||
	    !buffer || buffer->type != WESTON_BUFFER_IOSURFACE || !buffer->iosurface || !buffer->iosurface->scanout ||
	    !pie_feedback_plane(o, node, offer_candidate)) {
		fb->judged_at = 0;
		return;
	}
	struct pie_import *import;
	bool refused = false;
	wl_list_for_each(import, &b->imports, link)
		if (import->buffer == buffer) refused = import->refused;
	uint64_t hold = pie_offer_judge(&fb->judged_at, &fb->backoff_until, &fb->backoffs, placed, refused, pie_now());
	if (hold)
		weston_log_scope_printf(b->log, "pie: %s: wl_surface@%u composited with scan-out buffers%s; offer held %llu ms\n",
			o->base.name, surface->resource ? wl_resource_get_id(surface->resource) : 0,
			refused ? " the display service refused" : "", (unsigned long long)(hold / 1000000));
}

static void
pie_assign_planes(struct weston_output *base)
{
	struct pie_output *o = container_of(base, struct pie_output, base);
	struct pie_backend *b = o->backend;
	struct weston_paint_node *node, *candidate, *offer_candidate;
	struct pie_frame *f = NULL;
	o->path = pie_frame_choose(&o->frames, false, false);
	if (o->path == PIE_FRAME_WAIT) return;
	pie_collect(b);
	o->reprobe_compose = false;
	pie_frame_destroy(o->frames.proposed);
	o->frames.proposed = NULL;
	offer_candidate = pie_scanout_candidate(o, false);
	pie_feedback(o, offer_candidate);
	candidate = pie_scanout_candidate(o, true);
	if (b->owned && !b->base.deferred && !o->frames.pending && candidate) {
		f = pie_frame_create(o, -1);
		if (f) {
			f->direct = true;
			bool added = pie_frame_add_node(o, f, candidate, &o->head->primary);
			int ret = added ? pie_frame_test(o, f) : 0;
			if (!added || ret) {
				if (ret == GPUD_DISPLAY_EBUSY) {
					o->path = pie_frame_choose(&o->frames, true, true);
					pie_start_busy_wait(o);
				}
				if (ret) weston_log_scope_printf(b->log, "pie: %s: direct test result=%d\n", base->name, ret);
				pie_frame_destroy(f);
				f = NULL;
			}
		}
	}
	if (f) o->path = pie_frame_choose(&o->frames, true, false);
	if (!f && !o->reprobe_compose && pie_display_scanout_supported(b->capabilities) && o->path == PIE_FRAME_COMPOSE && b->owned && !b->base.deferred && !o->frames.pending && !o->scanout_blocked && !base->disable_planes &&
	    base->transform == WL_OUTPUT_TRANSFORM_NORMAL && b->compositor->iosurface_scanout != WESTON_IOSURFACE_SCANOUT_NEVER) {
		f = pie_composed_frame(o);
		uint32_t top_z = UINT32_MAX;
		if (f) wl_list_for_each(node, &base->paint_node_z_order_list, z_order_link) {
			if (!pixman_region32_not_empty(&node->visible) || node->is_fully_transparent) continue;
			const struct gpud_display_plane *best = NULL;
			struct gpud_display_atomic_plane state;
			for (unsigned i = 0; i < b->plane_count; i++) {
				const struct gpud_display_plane *p = &b->planes[i];
				if (p->type == GPUD_DISPLAY_PLANE_OVERLAY && p->zpos > o->head->primary.zpos && p->zpos < top_z &&
				    (!best || p->zpos > best->zpos) && pie_plane_available(o, p->id) && pie_node_state(o, node, p, true, &state)) best = p;
			}
			if (!best || !pie_frame_add_node(o, f, node, best)) break;
			top_z = best->zpos;
			if (f->count == GPUD_DISPLAY_MAX_PLANES) break;
		}
		if (f && (f->count == 1 || pie_frame_test(o, f))) {
			pie_frame_destroy(f);
			f = NULL;
		}
	}
	o->frames.proposed = f;
	wl_list_for_each(node, &base->paint_node_z_order_list, z_order_link) {
		struct weston_buffer *buffer = node->surface->buffer_ref.buffer;
		bool scanout = false;
		node->surface->keep_buffer = buffer && buffer->type == WESTON_BUFFER_IOSURFACE;
		node->need_hole = false;
		if (f) for (unsigned i = 0; i < f->count; i++) scanout |= f->layers[i].pnode == node;
		weston_paint_node_move_to_plane(node, scanout ? &o->scanout_plane : &base->primary_plane);
		node->psf_flags = scanout && !(b->capabilities & GPUD_DISPLAY_CAP_COPY) ? WP_PRESENTATION_FEEDBACK_KIND_ZERO_COPY : 0;
		pie_offer_check(o, node, offer_candidate, scanout);
	}
}

static bool
pie_frame_render_done(struct pie_output *o, struct pie_frame *f)
{
	struct weston_compositor *compositor = o->backend->compositor;
	const struct vulkan_renderer_interface *vulkan = compositor->renderer->vulkan;
	struct pie_layer *l = &f->layers[0];
	uint64_t point = vulkan->render_point(o->slots[f->slot].renderbuffer);
	IOSurfaceTimelineRef timeline = vulkan->render_timeline(compositor);
	if (!point || !timeline || l->acquire || l->import != o->slots[f->slot].import) return false;
	l->acquire = IOSurfaceTimelineCreateMachPort(timeline);
	if (!MACH_PORT_VALID(l->acquire)) {
		l->acquire = MACH_PORT_NULL;
		return false;
	}
	l->state.acquire_value = point;
	f->render_point = point;
	return true;
}

static int
pie_repaint(struct weston_output *base)
{
	struct pie_output *o = container_of(base, struct pie_output, base);
	struct pie_backend *b = o->backend;
	struct pie_frame *f = o->frames.proposed;
	pixman_region32_t damage;
	o->frames.proposed = NULL;
	if (o->path == PIE_FRAME_WAIT) goto held;
	if (!b->owned || b->base.deferred || o->frames.pending) goto failed;
	if (!f) f = pie_composed_frame(o);
	if (!f) {
		if (o->path == PIE_FRAME_WAIT) goto held;
		pie_start_busy_wait(o);
		goto failed;
	}
	pixman_region32_init(&damage);
	weston_output_flush_damage_for_plane(base, &o->scanout_plane, &damage);
	weston_output_flush_damage_for_primary_plane(base, &damage);
	if (!f->direct) {
		if (o->full_damage || (o->frames.current && (o->frames.current->direct || o->frames.current->count != f->count)))
			pixman_region32_union(&damage, &damage, &base->region);
		bool vulkan = pie_vulkan(b);
		if (!vulkan && IOSurfaceLock(o->slots[f->slot].surface, 0, NULL) != KERN_SUCCESS) {
			pixman_region32_fini(&damage);
			goto failed;
		}
		b->compositor->renderer->repaint_output(base, &damage, o->slots[f->slot].renderbuffer);
		if (vulkan ? base->will_repaint && !pie_frame_render_done(o, f) :
		    IOSurfaceUnlock(o->slots[f->slot].surface, 0, NULL) != KERN_SUCCESS) {
			pixman_region32_fini(&damage);
			goto failed;
		}
	}
	pixman_region32_fini(&damage);
	if (!base->will_repaint) {
		o->full_damage = true;
		goto held;
	}
	if (!pie_frame_submit(&o->frames, f)) goto failed;
	base->repaint_msec_hint = f->direct ? b->compositor->repaint_msec_planes : 0;
	o->full_damage = false;
	o->retry_repaint = o->reprobe_compose;
	return 0;
held:
	pie_frame_destroy(f);
	base->will_repaint = false;
	o->retry_repaint = true;
	if (!o->busy.waiting) pie_start_busy_wait(o);
	o->busy.held = true;
	weston_log_scope_printf(b->log, "pie: %s: waiting to repaint\n", base->name);
	return 0;
failed:
	pie_frame_destroy(f);
	o->full_damage = o->retry_repaint = true;
	if (!o->busy.waiting) wl_event_source_timer_update(b->retry, 1);
	return -1;
}

static kern_return_t
pie_render_pending(struct pie_backend *b, uint64_t point)
{
	IOSurfaceTimelineRef timeline = b->compositor->renderer->vulkan->render_timeline(b->compositor);
	return timeline ? IOSurfaceTimelineWait(timeline, point, kIOSurfaceTimelineWaitPending, 0) :
			  kIOReturnNotOpen;
}

static void
pie_output_send(struct pie_backend *b, struct pie_output *o)
{
	struct gpud_display_request r;
	union pie_reply reply;
	struct pie_frame *f = o->frames.pending;
	if (!f || f->submitted) return;
	if (f->render_point) {
		kern_return_t kr = pie_render_pending(b, f->render_point);
		if (kr == kIOReturnAborted) {
			o->render.waiting = false;
			pie_pending_failed(o, GPUD_DISPLAY_ECANCELED);
			return;
		}
		switch (pie_render_wait_step(&o->render, f->cookie, kr == KERN_SUCCESS, pie_now())) {
		case PIE_RENDER_POLL:
			wl_event_source_timer_update(o->render_timer, pie_render_poll_ms(&o->render));
			return;
		case PIE_RENDER_FAILED:
		case PIE_RENDER_TIMEOUT:
			weston_log("pie: %s: repaint %" PRIu64 " was not submitted to the GPU within 1 s\n",
				o->base.name, f->render_point);
			if (o->render.timeouts >= PIE_RENDER_WAIT_FAILURES)
				pie_vulkan_failed(b, "repaints were not submitted to the GPU three times in a row",
					o->base.name);
			pie_pending_failed(o, GPUD_DISPLAY_ETIMEDOUT);
			return;
		case PIE_RENDER_SEND:
			break;
		}
	}
	struct pie_buffer_use previous[GPUD_DISPLAY_MAX_PLANES];
	int ret = f->tested ? 0 : pie_frame_test(o, f);
	if (!ret && !pie_frame_encode(o, f, &r, false)) ret = GPUD_DISPLAY_EINVAL;
	if (!ret) {
		o->submitted_at = pie_now();
		for (unsigned i = 0; i < f->count; i++) previous[i] = f->layers[i].import->use;
		for (unsigned i = 0; i < f->count; i++) pie_buffer_use_begin(&f->layers[i].import->use);
		ret = pie_rpc_send(b, &r, &reply, &f->submitted);
		if (!f->submitted || ret > 0) {
			for (unsigned i = 0; i < f->count; i++)
				f->layers[i].import->use = previous[i];
			f->submitted = false;
		}
	}
	if (!ret) {
		uint64_t acknowledged = pie_now();
		for (unsigned i = 0; i < f->count; i++) pie_buffer_use_ack(&f->layers[i].import->use, acknowledged);
	} else if (ret < 0) {
		pie_atomic_tested_forget(&o->tested);
		weston_backend_set_deferred(&b->base);
		b->needs_probe = true;
		wl_event_source_timer_update(b->retry, 1);
	} else {
		o->scanout_blocked |= ret != GPUD_DISPLAY_EBUSY && ret != GPUD_DISPLAY_ESTALE && (f->direct || f->count > 1);
		pie_pending_failed(o, ret);
	}
}

static int
pie_render_retry(void *data)
{
	struct pie_output *o = data;
	if (o->active && !o->backend->shutting_down) pie_output_send(o->backend, o);
	return 0;
}

static void
pie_repaint_flush(struct weston_backend *backend)
{
	struct pie_backend *b = container_of(backend, struct pie_backend, base);
	struct pie_output *o;
	wl_list_for_each(o, &b->outputs, link)
		pie_output_send(b, o);
}

static void
pie_repaint_cancel(struct weston_backend *backend)
{
	struct pie_backend *b = container_of(backend, struct pie_backend, base);
	struct pie_output *o;
	bool cancelled = false;
	wl_list_for_each(o, &b->outputs, link)
		if (o->frames.pending && !o->frames.pending->submitted) {
			pie_frame_destroy(o->frames.pending);
			o->frames.pending = NULL;
			o->full_damage = o->retry_repaint = true;
			cancelled = true;
		}
	if (cancelled) wl_event_source_timer_update(b->retry, 1);
}

static void
pie_start_idle(void *data)
{
	struct pie_output *o = data;
	o->start_idle = NULL;
	if (!o->frames.pending && o->base.repaint_status == REPAINT_AWAITING_COMPLETION)
		weston_output_finish_frame(&o->base, NULL, WP_PRESENTATION_FEEDBACK_INVALID);
}

static int
pie_start_repaint(struct weston_output *base)
{
	struct pie_output *o = container_of(base, struct pie_output, base);
	if (pie_frame_choose(&o->frames, false, false) == PIE_FRAME_WAIT) return 0;
	if (pie_busy_wait_holds(&o->busy, pie_now())) return 0;
	if (!o->start_idle) o->start_idle = wl_event_loop_add_idle(
		wl_display_get_event_loop(base->compositor->wl_display), pie_start_idle, o);
	return o->start_idle ? 0 : -1;
}

static IOSurfaceRef
pie_slot_surface(struct pie_backend *b, struct pie_head *head, int width, int height)
{
	uint32_t plane_flags = head->primary.flags;
	bool vulkan = pie_vulkan(b);
	int64_t stride = (width * 4 + 63) & ~63;
	const void *keys[] = { kIOSurfaceWidth, kIOSurfaceHeight, kIOSurfaceBytesPerRow,
		kIOSurfaceBytesPerElement, kIOSurfacePixelFormat, kIOSurfaceCacheMode, kIOSurfaceAllocSize,
		kIOSurfacePIEScanout };
	int64_t numbers[] = { width, height, stride, 4, kIOSurfacePIEPixelFormatXRGB8888,
		!vulkan && pie_slot_cached(plane_flags) ? kIOSurfaceCopybackCache : kIOSurfaceDefaultCache, 0 };
	unsigned int count = ARRAY_LENGTH(numbers) - 1;
	const void *values[ARRAY_LENGTH(keys)];
	CFDictionaryRef properties;
	IOSurfaceRef surface;
	unsigned int i;

	if (vulkan) {
		uint64_t size = b->compositor->renderer->vulkan->iosurface_alloc_size(b->compositor,
			DRM_FORMAT_XRGB8888, width, height, (uint32_t)stride);
		head->renderer_failed = !size || size > INT64_MAX;
		if (head->renderer_failed) return NULL;
		numbers[count++] = MAX((int64_t)size, stride * height);
	}
	for (i = 0; i < count; i++) {
		values[i] = CFNumberCreate(NULL, kCFNumberSInt64Type, &numbers[i]);
		if (!values[i]) {
			while (i)
				CFRelease(values[--i]);
			return NULL;
		}
	}
	keys[i] = kIOSurfacePIEScanout;
	values[i] = pie_slot_scanout(b->capabilities, plane_flags) ? kCFBooleanTrue : kCFBooleanFalse;
	properties = CFDictionaryCreate(NULL, keys, values, count + 1,
		&kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
	for (i = 0; i < count; i++)
		CFRelease(values[i]);
	if (!properties)
		return NULL;
	surface = IOSurfaceCreate(properties);
	CFRelease(properties);
	return surface;
}

static void
pie_head_drop_reserve(struct pie_head *head)
{
	for (unsigned i = 0; i < ARRAY_LENGTH(head->reserve); i++)
		if (head->reserve[i]) {
			CFRelease(head->reserve[i]);
			head->reserve[i] = NULL;
		}
}

static bool
pie_head_reserve(struct pie_backend *b, struct pie_head *head)
{
	int width = head->info.current_mode.hdisplay, height = head->info.current_mode.vdisplay;
	pie_head_drop_reserve(head);
	for (unsigned i = 0; i < ARRAY_LENGTH(head->reserve); i++) {
		head->reserve[i] = pie_slot_surface(b, head, width, height);
		if (!head->reserve[i]) {
			pie_head_drop_reserve(head);
			return false;
		}
	}
	return true;
}

static IOSurfaceRef
pie_head_take_reserve(struct pie_head *head, int width, int height)
{
	for (unsigned i = 0; i < ARRAY_LENGTH(head->reserve); i++) {
		IOSurfaceRef surface = head->reserve[i];
		if (!surface) continue;
		head->reserve[i] = NULL;
		if ((int)IOSurfaceGetWidth(surface) == width && (int)IOSurfaceGetHeight(surface) == height)
			return surface;
		CFRelease(surface);
	}
	return NULL;
}

static void
pie_head_destroy(struct pie_head *head)
{
	pie_head_drop_reserve(head);
	weston_head_release(&head->base);
	free(head);
}

static int
pie_slot_create(struct pie_output *output, struct pie_slot *slot)
{
	uint32_t plane_flags = output->head->primary.flags;
	int width = output->mode->base.width, height = output->mode->base.height;
	void *address;

	slot->surface = pie_head_take_reserve(output->head, width, height);
	if (!slot->surface)
		slot->surface = pie_slot_surface(output->backend, output->head, width, height);
	if (!slot->surface)
		return -1;
	if (IOSurfaceLock(slot->surface, 0, NULL) != KERN_SUCCESS)
		return -1;
	address = IOSurfaceGetBaseAddress(slot->surface);
	if (!address) {
		IOSurfaceUnlock(slot->surface, 0, NULL);
		return -1;
	}
	memset(address, 0, IOSurfaceGetAllocSize(slot->surface));
	if (IOSurfaceUnlock(slot->surface, 0, NULL) != KERN_SUCCESS)
		return -1;
	struct weston_renderer *renderer = output->backend->compositor->renderer;
	if (pie_vulkan(output->backend)) {
		slot->renderbuffer = renderer->vulkan->create_renderbuffer_iosurface(&output->base,
			(void *)slot->surface, NULL, NULL);
	} else {
		if (pie_slot_cached(plane_flags))
			weston_log_scope_printf(output->backend->log, "pie: %s: cached composite buffer %dx%d\n",
				output->base.name, output->mode->base.width, output->mode->base.height);
		slot->renderbuffer = renderer->create_renderbuffer(
			&output->base, pixel_format_get_info(DRM_FORMAT_XRGB8888),
			address, IOSurfaceGetBytesPerRow(slot->surface), NULL, NULL);
	}
	if (!slot->renderbuffer) return -EIO;
	slot->import = pie_import_create(output->backend, slot->surface, DRM_FORMAT_XRGB8888, NULL);
	return slot->import ? 0 : -1;
}

static void
pie_slot_destroy(struct pie_output *output, struct pie_slot *slot)
{
	if (slot->import) pie_import_destroy(slot->import);
	if (slot->renderbuffer)
		output->backend->compositor->renderer->destroy_renderbuffer(slot->renderbuffer);
	if (slot->surface) CFRelease(slot->surface);
	*slot = (struct pie_slot){0};
}

static int
pie_replace_retired_slot(struct pie_output *output)
{
	for (unsigned i = 0; i < ARRAY_LENGTH(output->slots); i++) {
		struct pie_slot *slot = &output->slots[i];
		struct pie_slot replacement = {0};
		if (!slot->import || !pie_import_retiring(output, slot->import, NULL))
			continue;
		if (pie_slot_create(output, &replacement)) {
			pie_slot_destroy(output, &replacement);
			return -ENOMEM;
		}
		pie_slot_destroy(output, slot);
		*slot = replacement;
		output->full_damage = true;
		return i;
	}
	return -EBUSY;
}

static void
pie_slots_destroy(struct pie_output *output)
{
	for (unsigned i = 0; i < ARRAY_LENGTH(output->slots); i++)
		pie_slot_destroy(output, &output->slots[i]);
	if (output->renderer_ready && pie_vulkan(output->backend))
		output->backend->compositor->renderer->vulkan->output_destroy(&output->base);
	else if (output->renderer_ready)
		output->backend->compositor->renderer->pixman->output_destroy(&output->base);
	output->renderer_ready = false;
}

static void
pie_mode_init(struct pie_mode *m, const struct gpud_display_mode *timing)
{
	m->timing = *timing;
	m->base.width = timing->hdisplay;
	m->base.height = timing->vdisplay;
	uint64_t refresh = timing->vrefresh * 1000ULL;
	if (timing->clock && timing->htotal && timing->vtotal) {
		refresh = (uint64_t)timing->clock * 1000000ULL / timing->htotal / timing->vtotal;
		if (timing->flags & (1U << 4)) refresh *= 2;
		if (timing->flags & (1U << 5)) refresh /= 2;
		if (timing->vscan > 1) refresh /= timing->vscan;
	}
	m->base.refresh = refresh ? refresh : 60000;
}

static int
pie_attach_head(struct weston_output *base, struct weston_head *head)
{
	struct pie_output *o = container_of(base, struct pie_output, base);
	if (head->backend != &o->backend->base || !wl_list_empty(&base->head_list)) return -1;
	o->head = container_of(head, struct pie_head, base);
	o->mode = &o->modes[0];
	o->mode_count = 1;
	pie_mode_init(o->mode, &o->head->info.current_mode);
	o->mode->base.flags = WL_OUTPUT_MODE_CURRENT | WL_OUTPUT_MODE_PREFERRED;
	wl_list_insert(base->mode_list.prev, &o->mode->base.link);
	for (unsigned i = 0; i < o->head->info.mode_count; i++) {
		const struct gpud_display_mode *t = &o->head->info.modes[i];
		if (!memcmp(t, &o->mode->timing, sizeof(*t)) || !t->hdisplay || !t->vdisplay) continue;
		struct pie_mode *m = &o->modes[o->mode_count++];
		pie_mode_init(m, t);
		wl_list_insert(base->mode_list.prev, &m->base.link);
	}
	base->current_mode = base->native_mode = &o->mode->base;
	base->start_repaint_loop = pie_start_repaint;
	base->prepare_repaint = pie_prepare_repaint;
	base->assign_planes = pie_assign_planes;
	base->repaint = pie_repaint;
	return 0;
}

static int
pie_enable_timer_arm(struct pie_backend *b)
{
	uint64_t next = UINT64_MAX;
	for (unsigned i = 0; i < b->count; i++) {
		struct pie_enable_retry *retry = &b->heads[i]->enable;
		if (pie_enable_retry_active(retry) && retry->deadline < next)
			next = retry->deadline;
	}
	if (next == UINT64_MAX) return 0;
	uint64_t now = pie_now();
	int delay = next > now ? (int)((next - now + 999999) / 1000000) : 1;
	return wl_event_source_timer_update(b->enable_timer, delay);
}

static void
pie_cancel_busy_wait(struct pie_output *o)
{
	if (o->busy_timer) wl_event_source_timer_update(o->busy_timer, 0);
	if (o->busy.held && !o->frames.pending &&
	    o->base.repaint_status == REPAINT_AWAITING_COMPLETION)
		weston_output_schedule_repaint_reset(&o->base);
	pie_busy_wait_clear(&o->busy);
}

static int
pie_output_enable(struct weston_output *base)
{
	struct pie_output *output = container_of(base, struct pie_output, base);
	struct pie_backend *b = output->backend;
	struct pixman_renderer_output_options options = {
		.format = pixel_format_get_info(DRM_FORMAT_XRGB8888),
	};
	const char *failed = "the renderer could not be set up";
	int ret;
	bool recoverable = false, renderer_failed = false;
	pie_cancel_busy_wait(output);
	base->enable_retry = false;
	if (!output->head)
		return -1;
	struct pie_enable_retry *retry = &output->head->enable;
	if (pie_enable_retry_active(retry) && !retry->ready) {
		base->enable_retry = true;
		return -1;
	}
	retry->ready = false;
	options.use_shadow = !pie_slot_cached(output->head->primary.flags);
	options.fb_size.width = output->mode->base.width;
	options.fb_size.height = output->mode->base.height;
	if (pie_vulkan(b)) {
		const struct vulkan_renderer_surfaceless_options vulkan_options = {
			.fb_size = options.fb_size,
			.area = { 0, 0, options.fb_size.width, options.fb_size.height },
		};
		ret = b->compositor->renderer->vulkan->output_surfaceless_create(base, &vulkan_options);
	} else {
		ret = b->compositor->renderer->pixman->output_create(base, &options);
	}
	if (ret < 0) {
		recoverable = ret == -ENOMEM;
		renderer_failed = pie_vulkan(b);
		goto fail;
	}
	output->renderer_ready = true;
	failed = "its two output buffers could not be allocated";
	ret = pie_slot_create(output, &output->slots[0]);
	if (!ret) ret = pie_slot_create(output, &output->slots[1]);
	if (ret < 0) {
		recoverable = true;
		renderer_failed = ret == -EIO && pie_vulkan(b);
		if (output->head->renderer_failed)
			failed = "the Vulkan renderer gave no size for its output buffers";
		goto fail;
	}
	output->active = true;
	output->modeset = output->full_damage = true;
	ret = pie_acquire(b);
	failed = "the display could not be acquired";
	if (ret > 0 && ret != GPUD_DISPLAY_EBUSY && ret != GPUD_DISPLAY_ESTALE) {
		recoverable = ret == GPUD_DISPLAY_ENOMEM || ret == GPUD_DISPLAY_ENOSPC;
		goto fail;
	}
	output->head->disable_pending = false;
	output->head->inherited_scanout = false;
	if (ret || b->needs_probe) {
		weston_backend_set_deferred(&b->base);
	} else if (b->base.deferred)
		weston_backend_clear_deferred(&b->base, b->compositor);
	weston_log("pie: output %s, %dx%d at %d mHz, primary plane %u\n", base->name,
		output->mode->base.width, output->mode->base.height, output->mode->base.refresh, output->head->primary.id);
	if (pie_enable_retry_active(retry)) {
		unsigned tries = retry->tries;
		uint64_t elapsed = pie_enable_retry_end(retry, pie_now());
		weston_log("pie: output %s enabled after %u retries in %" PRIu64 " ms\n",
			base->name, tries, elapsed / 1000000U);
	}
	return 0;
fail:
	output->active = false;
	pie_slots_destroy(output);
	pie_head_drop_reserve(output->head);
	if (renderer_failed && (!recoverable || retry->tries >= PIE_VULKAN_ENABLE_TRIES)) {
		pie_enable_retry_end(retry, pie_now());
		pie_vulkan_failed(b, "the output buffers could not be imported", base->name);
		return -1;
	}
	if (!recoverable || base->enabled || b->shutting_down) {
		pie_enable_retry_end(retry, pie_now());
		return -1;
	}
	if (pie_enable_retry_start(retry, pie_now())) {
		weston_log("pie: output %s %dx%d at %d mHz not enabled: %s; retrying after 1, 2 and 4 s, then every 8 s\n",
			base->name, output->mode->base.width, output->mode->base.height, output->mode->base.refresh, failed);
		if (pie_enable_timer_arm(b) < 0) {
			pie_enable_retry_end(retry, pie_now());
			weston_log("pie: cannot arm the output retry timer\n");
			return -1;
		}
	}
	base->enable_retry = true;
	return -1;
}

static bool
pie_any_active(struct pie_backend *b)
{
	struct pie_output *output;
	wl_list_for_each(output, &b->outputs, link)
		if (output->active) return true;
	return false;
}

static int
pie_enable_retry_tick(void *data)
{
	struct pie_backend *b = data;
	for (unsigned i = 0; i < b->count; i++) {
		struct pie_head *head = b->heads[i];
		struct pie_enable_retry *retry = &head->enable;
		if (!pie_enable_retry_active(retry)) continue;
		if (b->shutting_down || !weston_head_is_connected(&head->base) ||
		    weston_head_is_enabled(&head->base)) {
			pie_head_drop_reserve(head);
			pie_enable_retry_end(retry, pie_now());
			continue;
		}
		if (pie_now() < retry->deadline) continue;
		retry->ready = pie_head_reserve(b, head);
		retry->deadline = pie_now() + pie_enable_retry_tried(retry) * 1000000ULL;
		weston_log_scope_printf(b->log, "pie: %s retry %u: two %ux%u output buffers %s\n", head->info.name,
			retry->tries, (unsigned)head->info.current_mode.hdisplay, (unsigned)head->info.current_mode.vdisplay,
			retry->ready ? "reserved; enabling" : "do not fit");
		if (head->renderer_failed && retry->tries >= PIE_VULKAN_ENABLE_TRIES && !pie_any_active(b)) {
			pie_enable_retry_end(retry, pie_now());
			pie_vulkan_failed(b, "the output buffers could not be created", head->base.name);
			continue;
		}
		if (retry->ready) weston_head_set_device_changed(&head->base);
	}
	if (pie_enable_timer_arm(b) < 0) {
		weston_log("pie: cannot rearm the output retry timer\n");
		weston_compositor_exit_with_code(b->compositor, EXIT_FAILURE);
	}
	return 0;
}

static int
pie_output_deactivate(struct weston_output *base, bool disable)
{
	struct pie_output *output = container_of(base, struct pie_output, base);
	struct pie_backend *b = output->backend;
	pie_cancel_busy_wait(output);
	struct pie_frame_queue frames = pie_frame_take(&output->frames);
	if (disable && output->active && !output->head->replacing && b->owned && !b->shutting_down) {
		output->head->disable_pending = true;
		pie_try_disable(b, output->head);
	}
	if (output->start_idle) { wl_event_source_remove(output->start_idle); output->start_idle = NULL; }
	pie_frame_destroy(frames.proposed);
	pie_retire(b, frames.current);
	pie_retire(b, frames.pending);
	weston_presentation_feedback_discard_list(&base->feedback_list);
	output->active = false;
	output->modeset = output->full_damage = output->retry_repaint = true;
	pie_slots_destroy(output);
	return 0;
}

static int
pie_output_disable(struct weston_output *base)
{
	return pie_output_deactivate(base, true);
}

static int
pie_switch_mode(struct weston_output *base, struct weston_mode *requested)
{
	struct pie_output *o = container_of(base, struct pie_output, base);
	struct pie_mode *mode = NULL, *old = o->mode;
	for (unsigned i = 0; i < o->mode_count; i++)
		if (o->modes[i].base.width == requested->width && o->modes[i].base.height == requested->height &&
		    (!requested->refresh || o->modes[i].base.refresh == requested->refresh)) { mode = &o->modes[i]; break; }
	if (!mode || o->frames.pending) return -1;
	if (mode == old) return 0;
	if (pie_output_deactivate(base, false)) return -1;
	o->mode = mode;
	base->current_mode = &mode->base;
	if (pie_output_enable(base)) {
		o->mode = old;
		base->current_mode = &old->base;
		pie_output_enable(base);
		return -1;
	}
	old->base.flags &= ~WL_OUTPUT_MODE_CURRENT;
	mode->base.flags |= WL_OUTPUT_MODE_CURRENT;
	o->modeset = o->full_damage = o->retry_repaint = true;
	wl_event_source_timer_update(o->backend->retry, 1);
	return 0;
}

static void
pie_output_destroy(struct weston_output *base)
{
	struct pie_output *output = container_of(base, struct pie_output, base);
	pie_output_disable(base);
	wl_event_source_remove(output->busy_timer);
	wl_event_source_remove(output->render_timer);
	weston_plane_release(&output->scanout_plane);
	weston_output_release(base);
	wl_list_remove(&output->link);
	free(output);
}

static struct weston_output *
pie_output_create(struct weston_backend *backend, const char *name)
{
	struct pie_backend *b = container_of(backend, struct pie_backend, base);
	struct pie_output *output = calloc(1, sizeof(*output));
	if (!output)
		return NULL;
	output->backend = b;
	output->busy_timer = wl_event_loop_add_timer(
		wl_display_get_event_loop(b->compositor->wl_display), pie_busy_retry, output);
	output->render_timer = wl_event_loop_add_timer(
		wl_display_get_event_loop(b->compositor->wl_display), pie_render_retry, output);
	if (!output->busy_timer || !output->render_timer) {
		if (output->busy_timer) wl_event_source_remove(output->busy_timer);
		if (output->render_timer) wl_event_source_remove(output->render_timer);
		free(output);
		return NULL;
	}
	weston_output_init(&output->base, b->compositor, name);
	wl_list_init(&output->base.feedback_list);
	weston_plane_init(&output->scanout_plane, b->compositor);
	output->base.destroy = pie_output_destroy;
	output->base.enable = pie_output_enable;
	output->base.disable = pie_output_disable;
	output->base.attach_head = pie_attach_head;
	output->base.switch_mode = pie_switch_mode;
	output->base.fb_alpha_encoding = WESTON_OUTPUT_FB_ALPHA_PREMULT;
	wl_list_insert(b->outputs.prev, &output->link);
	weston_compositor_add_pending_output(&output->base, b->compositor);
	return &output->base;
}

static void
pie_session_changed(struct wl_listener *listener, void *data)
{
	struct pie_backend *b = container_of(listener, struct pie_backend, session_listener);
	if (b->compositor->session_active) {
		if (b->input_ready && !b->compositor->disable_input)
			udev_input_enable(&b->input);
		wl_event_source_timer_update(b->retry, 1);
	} else {
		weston_backend_set_deferred(&b->base);
		if (b->input_ready && !b->compositor->disable_input)
			udev_input_disable(&b->input);
		struct pie_output *output;
		wl_list_for_each(output, &b->outputs, link) output->retry_repaint = true;
	}
}

struct pie_resources {
	struct gpud_display_output outputs[GPUD_DISPLAY_MAX_OUTPUTS];
	struct gpud_display_plane planes[PIE_RESOURCE_PLANES];
	unsigned count, plane_count;
	uint64_t generation;
};

static int
pie_read_resources(struct pie_backend *b, struct pie_resources *resources)
{
	uint32_t ids[GPUD_DISPLAY_MAX_OUTPUTS] = {0};
	unsigned total = 0;
	uint64_t previous = b->generation;
	struct gpud_display_request r;
	union pie_reply reply;
	int result = -1;
	for (unsigned attempt = 0; attempt < 4; attempt++) {
		b->generation = 0;
		resources->plane_count = resources->count = 0;
		unsigned first = 0;
		int ret;
		for (;;) {
			pie_display_request_init(&r, GPUD_DISPLAY_GET_RESOURCES);
			r.data.resources.first = first;
			r.data.resources.count = GPUD_DISPLAY_MAX_PLANES;
			ret = pie_rpc(b, &r, &reply);
			if (ret) break;
			const struct gpud_display_resources_reply *page = &reply.resources;
			if (!first) {
				b->generation = page->reply.generation;
				resources->count = page->output_count;
				total = page->plane_count;
				memcpy(ids, page->outputs, sizeof(ids));
			}
			if (!b->generation || page->reply.generation != b->generation || resources->count > GPUD_DISPLAY_MAX_OUTPUTS ||
			    page->output_count != resources->count || total > PIE_RESOURCE_PLANES || page->plane_count != total ||
			    page->first != first || first > total || page->count > GPUD_DISPLAY_MAX_PLANES || page->count > total - first ||
			    page->next != first + page->count || page->next > total || (!page->count && first < total) ||
			    memcmp(ids, page->outputs, sizeof(ids))) goto out;
			for (unsigned j = 0; j < page->count; j++) {
				if (!page->planes[j].id || page->planes[j].output_count > GPUD_DISPLAY_MAX_OUTPUTS ||
				    page->planes[j].format_count > GPUD_DISPLAY_MAX_FORMATS) goto out;
				for (unsigned k = 0; k < resources->plane_count; k++)
					if (resources->planes[k].id == page->planes[j].id) goto out;
				resources->planes[resources->plane_count++] = page->planes[j];
			}
			first = page->next;
			if (first == total) break;
		}
		if (ret == GPUD_DISPLAY_ESTALE) continue;
		if (ret) goto out;
		for (unsigned i = 0; i < resources->count; i++) {
			pie_display_request_init(&r, GPUD_DISPLAY_GET_OUTPUT);
			r.data.output.id = ids[i];
			ret = pie_rpc(b, &r, &reply);
			if (ret) break;
			if (reply.base.generation != b->generation || reply.output.output.id != ids[i] ||
			    reply.output.output.mode_count > GPUD_DISPLAY_MAX_MODES ||
			    reply.output.output.edid_length > GPUD_DISPLAY_MAX_EDID) goto out;
			resources->outputs[i] = reply.output.output;
		}
		if (ret == GPUD_DISPLAY_ESTALE) continue;
		if (ret) goto out;
		resources->generation = b->generation;
		result = 0;
		break;
	}
out:
	b->generation = previous;
	return result;
}

static bool
pie_head_matches(struct pie_head *head, const struct gpud_display_output *info,
		 const struct gpud_display_plane *primary, bool scanout)
{
	struct weston_output *base = weston_head_get_output(&head->base);
	const struct gpud_display_mode *mode = &head->info.current_mode;

	if (base) {
		struct pie_output *output = container_of(base, struct pie_output, base);
		mode = &output->mode->timing;
	}
	return head->info.connection == info->connection &&
		!strcmp(head->info.name, info->name) &&
		head->info.edid_length == info->edid_length &&
		!memcmp(head->info.edid, info->edid, info->edid_length) &&
		head->info.mode_count == info->mode_count &&
		!memcmp(head->info.modes, info->modes, info->mode_count * sizeof(*mode)) &&
		head->primary.id == primary->id && head->scanout == scanout &&
		pie_slot_cached(head->primary.flags) == pie_slot_cached(primary->flags) &&
		!memcmp(mode, &info->current_mode, offsetof(struct gpud_display_mode, type));
}

static int
pie_enumerate(struct pie_backend *b)
{
	struct pie_resources *resources = calloc(1, sizeof(*resources));
	struct pie_head *heads[GPUD_DISPLAY_MAX_OUTPUTS] = {0};
	const struct gpud_display_plane empty = {0};
	const struct gpud_display_plane *primary[GPUD_DISPLAY_MAX_OUTPUTS];
	uint32_t preferred[GPUD_DISPLAY_MAX_OUTPUTS] = {0}, primaries[GPUD_DISPLAY_MAX_OUTPUTS];
	unsigned old[GPUD_DISPLAY_MAX_OUTPUTS];
	bool keep[GPUD_DISPLAY_MAX_OUTPUTS] = {0};

	if (!resources) return -1;
	if (pie_read_resources(b, resources)) goto failed;
	for (unsigned i = 0; i < resources->count; i++) {
		uint32_t id = resources->outputs[i].id;
		for (unsigned j = 0; j < i; j++)
			if (resources->outputs[j].id == id) goto failed;
		old[i] = b->count;
		for (unsigned j = 0; j < b->count; j++) {
			if (b->heads[j]->info.id != id) continue;
			old[i] = j;
			preferred[i] = b->heads[j]->primary.id;
			break;
		}
	}
	pie_display_assign_primaries(resources->planes, resources->plane_count,
				     resources->outputs, resources->count, preferred, primaries);
	for (unsigned i = 0; i < resources->count; i++) {
		struct gpud_display_output *info = &resources->outputs[i];
		primary[i] = &empty;
		for (unsigned j = 0; j < resources->plane_count; j++)
			if (resources->planes[j].id == primaries[i]) primary[i] = &resources->planes[j];
		const struct gpud_display_mode *mode = pie_output_mode(info, primaries[i] ? primary[i] : NULL);
		info->current_mode = mode ? *mode : (struct gpud_display_mode){0};
		info->name[sizeof(info->name) - 1] = 0;
		bool scanout = pie_slot_scanout(b->capabilities, primary[i]->flags);
		if (old[i] < b->count && pie_head_matches(b->heads[old[i]], info, primary[i], scanout)) {
			keep[old[i]] = true;
			heads[i] = b->heads[old[i]];
			continue;
		}
		struct pie_head *head = calloc(1, sizeof(*head));
		if (!head) goto failed;
		heads[i] = head;
		head->scanout = scanout;
		weston_head_init(&head->base, info->name);
		head->base.backend = &b->base;
		weston_head_set_monitor_strings(&head->base, "PIE", info->name, NULL);
		weston_head_set_supported_eotf_mask(&head->base, WESTON_EOTF_MODE_SDR);
		weston_head_set_supported_colorimetry_mask(&head->base, WESTON_COLORIMETRY_MODE_DEFAULT);
		weston_head_set_connection_status(&head->base, info->connection == 1 && primaries[i] && mode);
	}
	b->needs_probe = true;
	for (unsigned i = 0; i < b->count; i++) {
		if (keep[i]) continue;
		struct pie_head *head = b->heads[i];
		struct weston_output *output = weston_head_get_output(&head->base);
		struct pie_head *replacement = NULL;
		for (unsigned j = 0; j < resources->count; j++)
			if (old[j] == i && !strcmp(head->info.name, resources->outputs[j].name))
				replacement = heads[j];
		head->replacing = replacement && weston_head_is_connected(&replacement->base);
		if (head->replacing && b->owned)
			replacement->inherited_scanout = head->inherited_scanout ||
				head->disable_pending ||
				(output && container_of(output, struct pie_output, base)->active);
		if (output) weston_output_destroy(output);
		if (replacement && !head->replacing)
			replacement->disable_pending = head->disable_pending || head->inherited_scanout;
		pie_head_destroy(head);
	}
	b->count = resources->count;
	b->plane_count = resources->plane_count;
	b->generation = resources->generation;
	memcpy(b->planes, resources->planes, b->plane_count * sizeof(*b->planes));
	memcpy(b->heads, heads, sizeof(heads));
	for (unsigned i = 0; i < b->count; i++) {
		heads[i]->info = resources->outputs[i];
		heads[i]->primary = *primary[i];
		if (!heads[i]->base.compositor)
			weston_compositor_add_head(b->compositor, &heads[i]->base);
	}
	struct pie_output *output;
	struct pie_import *import;
	wl_list_for_each(output, &b->outputs, link) {
		output->scanout_blocked = false;
		pie_atomic_tested_forget(&output->tested);
	}
	wl_list_for_each(import, &b->imports, link)
		import->refused = false;
	b->needs_probe = pie_resource_probe_complete(&b->probe, b->generation);
	if (b->needs_probe) pie_schedule_probe(b);
	weston_log_scope_printf(b->log, "pie: resources generation=%" PRIu64 " outputs=%u session=%" PRIu64 "\n",
		b->generation, b->count, b->session);
	free(resources);
	return 0;
failed:
	for (unsigned i = 0; i < GPUD_DISPLAY_MAX_OUTPUTS; i++)
		if (heads[i] && !heads[i]->base.compositor) pie_head_destroy(heads[i]);
	free(resources);
	return -1;
}

static int
pie_connect(struct pie_backend *b)
{
	struct gpud_display_request r;
	union pie_reply reply;
	mach_port_t server;
	if (bootstrap_look_up(bootstrap_port, GPUD_DISPLAY_SERVICE, &server)) return -1;
	if (MACH_PORT_VALID(b->server)) mach_port_deallocate(mach_task_self(), b->server);
	b->server = server;
	b->dead = false;
	pie_display_request_init(&r, GPUD_DISPLAY_HELLO);
	if (pie_rpc(b, &r, &reply) || !pie_display_capabilities_supported(reply.base.capabilities))
		return -1;
	b->capabilities = reply.base.capabilities;
	b->recovery = reply.base.recovery;
	return 0;
}

static int
pie_start(struct pie_backend *b)
{
	struct pie_service_wait wait = pie_service_wait_start(pie_now(), PIE_SERVICE_WAIT_NS);
	for (;;) {
		bool connected = !pie_connect(b);
		if (connected && !pie_enumerate(b)) return 0;
		enum pie_service_step step = pie_service_wait_step(&wait, pie_now());
		if (step == PIE_SERVICE_GIVE_UP) {
			weston_log(connected ? "pie: display resources unavailable\n" :
				"pie: display protocol 1 needs planes, surfaces, timelines and atomic or copy presentation\n");
			return -1;
		}
		if (step == PIE_SERVICE_ANNOUNCE)
			weston_log("pie: waiting up to %llu s for the display service\n",
				(unsigned long long)(PIE_SERVICE_WAIT_NS / 1000000000ULL));
		struct timespec delay = { 0, PIE_SERVICE_POLL_NS };
		nanosleep(&delay, NULL);
	}
}

static void
pie_shutdown(struct weston_backend *backend)
{
	struct pie_backend *b = container_of(backend, struct pie_backend, base);
	b->shutting_down = true;
	if (pie_release(b, "backend shutdown")) {
		weston_log("pie: recovery unconfirmed; retaining display holds until process exit\n");
		_exit(EXIT_FAILURE);
	}
	pie_collect(b);
	if (!wl_list_empty(&b->retired)) {
		weston_log("pie: old session retirement unconfirmed; retaining display holds until process exit\n");
		_exit(EXIT_FAILURE);
	}
}

static void
pie_destroy(struct weston_backend *backend)
{
	struct pie_backend *b = container_of(backend, struct pie_backend, base);
	pie_shutdown(backend);
	if (b->source) wl_event_source_remove(b->source);
	if (b->retry) wl_event_source_remove(b->retry);
	if (b->enable_timer) wl_event_source_remove(b->enable_timer);
	if (b->input_ready) udev_input_destroy(&b->input);
	if (b->session_listener.link.next) wl_list_remove(&b->session_listener.link);
	if (b->compositor->launcher) {
		weston_launcher_destroy(b->compositor->launcher);
		b->compositor->launcher = NULL;
	}
	if (b->udev) udev_unref(b->udev);
	for (unsigned i = 0; i < b->count; i++) pie_head_destroy(b->heads[i]);
	struct pie_import *import, *next;
	wl_list_for_each_safe(import, next, &b->imports, link) pie_import_destroy(import);
	if (b->kq >= 0) close(b->kq);
	if (MACH_PORT_VALID(b->events)) {
		client_drain_notifications(b->events);
		mach_port_mod_refs(mach_task_self(), b->events, MACH_PORT_RIGHT_RECEIVE, -1);
		mach_port_deallocate(mach_task_self(), b->events);
	}
	if (MACH_PORT_VALID(b->server)) mach_port_deallocate(mach_task_self(), b->server);
	if (b->log) weston_log_scope_destroy(b->log);
	wl_list_remove(&b->base.link);
	free(b);
}

static enum weston_renderer_type
pie_choose_renderer(struct pie_backend *b)
{
	static const char *const boards[] = { "Raspberry Pi 5" };
	char model[128] = "";
	size_t size = sizeof(model) - 1;
	const char *reason = "the default of this board";
	bool connected = false, vulkan = false;
	if (sysctlbyname("hw.model", model, &size, NULL, 0)) model[0] = '\0';
	for (unsigned i = 0; i < b->count; i++)
		connected |= weston_head_is_connected(&b->heads[i]->base);
	if (b->capabilities & GPUD_DISPLAY_CAP_COPY) reason = "the display copies frames";
	else if (!connected) reason = "no display is connected";
	else for (unsigned i = 0; i < sizeof(boards) / sizeof(boards[0]); i++)
		vulkan |= !strncmp(model, boards[i], strlen(boards[i]));
	weston_log("pie: renderer auto: %s, %s\n", vulkan ? "vulkan" : "pixman", reason);
	return vulkan ? WESTON_RENDERER_VULKAN : WESTON_RENDERER_PIXMAN;
}

static int
pie_init_renderer(struct pie_backend *b, struct weston_pie_backend_config *config)
{
	bool automatic = config->renderer == WESTON_RENDERER_AUTO;
	enum weston_renderer_type renderer = automatic ? pie_choose_renderer(b) : config->renderer;
	if (renderer == WESTON_RENDERER_VULKAN && (b->capabilities & GPUD_DISPLAY_CAP_COPY)) {
		weston_log("pie: the display copies frames; using pixman\n");
		renderer = WESTON_RENDERER_PIXMAN;
	}
	if (renderer == WESTON_RENDERER_VULKAN && !(config->vulkan_start && config->vulkan_start()) && automatic) {
		weston_log("pie: renderer auto: pixman, a Vulkan failure cannot be recorded\n");
		renderer = WESTON_RENDERER_PIXMAN;
	}
	if (renderer == WESTON_RENDERER_VULKAN) {
		const struct pixel_format_info *format = pixel_format_get_info(DRM_FORMAT_XRGB8888);
		const struct vulkan_renderer_display_options options = {
			.formats = &format,
			.formats_count = 1,
		};
		if (weston_compositor_init_renderer(b->compositor, WESTON_RENDERER_VULKAN, &options.base) == 0)
			return 0;
		config->vulkan_failed = true;
		weston_log("pie: the Vulkan renderer did not start; using pixman\n");
	}
	return weston_compositor_init_renderer(b->compositor, WESTON_RENDERER_PIXMAN, NULL);
}

static void
pie_init_buffers(struct pie_backend *b)
{
	enum weston_iosurface_buffers wanted = b->compositor->iosurface_buffers;
	unsigned count;
	const struct pie_iosurface_format_modifier *pairs = pie_iosurface_advertised_pairs(&count);
	bool tiled = pie_pairs_tiled(pairs, count);
	b->tiled_only = tiled && wanted == WESTON_IOSURFACE_BUFFERS_TILED;
	weston_log("pie: client buffers: %s%s\n", b->tiled_only ? "tiled" : tiled ? "auto" : "linear",
		tiled || wanted == WESTON_IOSURFACE_BUFFERS_LINEAR ? "" :
		", since the renderer reads no tiled buffers");
}

WL_EXPORT int
weston_backend_init(struct weston_compositor *compositor, struct weston_backend_config *config)
{
	struct wl_event_loop *loop = wl_display_get_event_loop(compositor->wl_display);
	struct kevent event;
	mach_port_limits_t limits = { .mpl_qlimit = 64 };
	if (!config || config->struct_version != WESTON_PIE_BACKEND_CONFIG_VERSION ||
	    config->struct_size != sizeof(struct weston_pie_backend_config) || compositor->primary_backend) return -1;
	struct pie_backend *b = calloc(1, sizeof(*b));
	if (!b) return -1;
	b->compositor = compositor;
	b->kq = -1;
	b->base.backend_type = WESTON_BACKEND_PIE;
	b->base.supported_presentation_clocks = 1U << CLOCK_MONOTONIC;
	b->base.create_output = pie_output_create;
	b->base.shutdown = pie_shutdown;
	b->base.destroy = pie_destroy;
	b->base.repaint_flush = pie_repaint_flush;
	b->base.repaint_cancel = pie_repaint_cancel;
	wl_list_init(&b->outputs);
	wl_list_init(&b->imports);
	wl_list_init(&b->retired);
	wl_list_insert(&compositor->backend_list, &b->base.link);
	b->log = weston_compositor_add_log_scope(compositor, "pie", "PIE display and scanout transitions\n", NULL, NULL, NULL);
	if (mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE, &b->events) ||
	    mach_port_insert_right(mach_task_self(), b->events, b->events, MACH_MSG_TYPE_MAKE_SEND)) goto fail;
	if (mach_port_set_attributes(mach_task_self(), b->events, MACH_PORT_LIMITS_INFO,
		(mach_port_info_t)&limits, MACH_PORT_LIMITS_INFO_COUNT)) goto fail;
	b->kq = kqueue();
	if (b->kq < 0 || fcntl(b->kq, F_SETFD, FD_CLOEXEC) < 0) goto fail;
	EV_SET(&event, b->events, EVFILT_MACHPORT, EV_ADD | EV_ENABLE, 0, 0, NULL);
	if (kevent(b->kq, &event, 1, NULL, 0, NULL) < 0) goto fail;
	b->source = wl_event_loop_add_fd(loop, b->kq, WL_EVENT_READABLE, pie_events, b);
	b->retry = wl_event_loop_add_timer(loop, pie_retry, b);
	b->enable_timer = wl_event_loop_add_timer(loop, pie_enable_retry_tick, b);
	if (!b->source || !b->retry || !b->enable_timer || !b->log) goto fail;
	struct weston_pie_backend_config *pie_config = (struct weston_pie_backend_config *)config;
	if (pie_start(b) < 0 || pie_init_renderer(b, pie_config) < 0) goto fail;
	if (pie_vulkan(b)) compositor->renderer->handle_device_lost = pie_device_lost;
	pie_init_buffers(b);
	b->udev = udev_new();
	if (!b->udev) goto fail;
	compositor->launcher = weston_launcher_connect(compositor, "seat0", false);
	if (!compositor->launcher) goto fail;
	b->session_listener.notify = pie_session_changed;
	wl_signal_add(&compositor->session_signal, &b->session_listener);
	if (udev_input_init(&b->input, compositor, b->udev, "seat0", NULL) < 0) goto fail;
	b->input_ready = true;
	if (!compositor->disable_input) {
		struct udev_seat *seat;
		if (wl_list_empty(&compositor->seat_list))
			seat = udev_seat_get_named(&b->input, "default");
		else
			seat = wl_container_of(compositor->seat_list.next, seat, base.link);
		if (!seat || weston_pie_input_start(&seat->base) < 0)
			goto fail;
	}
	wl_event_source_timer_update(b->retry, b->needs_probe ? 1 : PIE_RETRY_MS);
	weston_log("pie: connected to display protocol %u, %u outputs\n", GPUD_DISPLAY_VERSION, b->count);
	return 0;
fail:
	pie_destroy(&b->base);
	return -1;
}
