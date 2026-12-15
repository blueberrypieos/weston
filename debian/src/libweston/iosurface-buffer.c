/* SPDX-License-Identifier: MIT
 * Copyright (c) 2026 The Blueberry Pie OS Authors
 *
 * Permission is hereby granted, free of charge, to any person obtaining
 * a copy of this software and associated documentation files (the
 * "Software"), to deal in the Software without restriction, including
 * without limitation the rights to use, copy, modify, merge, publish,
 * distribute, sublicense, and/or sell copies of the Software, and to
 * permit persons to whom the Software is furnished to do so, subject to
 * the following conditions:
 *
 * The above copyright notice and this permission notice (including the
 * next paragraph) shall be included in all copies or substantial
 * portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND,
 * EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF
 * MERCHANTABILITY, FITNESS FOR A PARTICULAR PURPOSE AND
 * NONINFRINGEMENT.  IN NO EVENT SHALL THE AUTHORS OR COPYRIGHT HOLDERS
 * BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER LIABILITY, WHETHER IN AN
 * ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM, OUT OF OR IN
 * CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
 * SOFTWARE.
 */

#include "config.h"

#include <assert.h>
#include <bsm/libbsm.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <mach/mach.h>
#include <servers/bootstrap.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/event.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

#include <IOSurface/IOSurfaceRef.h>
#include <IOSurface/IOSurfacePIE.h>
#include <IOSurface/IOSurfaceTimeline.h>

#include <libweston/libweston.h>
#include <libweston/weston-log.h>
#include "libweston-internal.h"
#include "pixel-formats.h"
#include "shared/helpers.h"
#include "shared/weston-drm-fourcc.h"
#include "shared/xalloc.h"
#include "iosurface-buffer.h"
#include "pie-iosurface-v1-server-protocol.h"

#define PIE_IOSURFACE_MSG_ID		0x77796e01
#define PIE_IOSURFACE_KIND_SURFACE	1
#define PIE_IOSURFACE_KIND_TIMELINE	2

struct pie_iosurface_reg_msg {
	mach_msg_header_t header;
	mach_msg_body_t body;
	mach_msg_port_descriptor_t port;
	uint32_t kind;
	uint32_t pad;
	uint64_t token;
};

struct pie_iosurface_reply_msg {
	mach_msg_header_t header;
	int32_t status;
};

#define MAX_REGISTRATIONS_PER_CLIENT	256
#define MAX_REGISTRATIONS		4096
#define REGISTRATION_TIMEOUT_MS		10000

#define REGISTRATION_EXPIRY_SLACK_MS	250

#define SERVICE_QUEUE_LIMIT		64

#define MAX_BUFFERS_PER_CLIENT		4096
#define MAX_BUFFERS			49152
#define MAX_TIMELINES_PER_CLIENT	1024
#define MAX_TIMELINES			49152

#define NOTIFY_QUEUE_LIMIT		MACH_PORT_QLIMIT_LARGE
#define MAX_NOTIFIES			768
#define MAX_NOTIFIES_PER_CLIENT		64

#define POLL_MIN_MS			5
#define POLL_MAX_MS			100
#define SWEEP_MS			100

#define LOG_INTERVAL_NS			(10 * 1000000000ull)

static_assert(MAX_NOTIFIES < NOTIFY_QUEUE_LIMIT,
	      "more armed notifications than the queue holds");

struct pie_iosurface_peer;

struct registration {
	struct wl_list link;
	struct pie_iosurface_peer *peer;
	uint64_t token;
	uint32_t kind;
	mach_port_t port;
	uint64_t expires;
};

struct pie_iosurface_peer {
	struct wl_list link;
	audit_token_t audit;
	unsigned int clients;
	unsigned int registrations;
};

struct pie_iosurface_client {
	struct wl_list link;
	struct wl_listener destroy;
	struct pie_iosurface_peer *peer;
	unsigned int buffers;
	bool disconnected;
	unsigned int timelines;
	unsigned int notifies;
};

struct armed_notify {
	struct wl_list link;
	uint64_t cookie;
	IOSurfaceTimelineID id;
	uint64_t point;
	struct pie_iosurface_client *owner;
	struct pie_timeline *timeline;
	uint64_t swept;
};

struct pie_iosurface {
	struct weston_compositor *compositor;

	struct pie_iosurface_format_modifier *pairs;
	unsigned int pair_count;
	struct weston_log_scope *log;
	unsigned int log_subscriptions;

	char service_name[128];
	mach_port_t service;
	mach_port_t notify_port;
	int kq;
	struct wl_event_source *source;
	struct wl_event_source *expiry_timer;
	struct wl_event_source *check_timer;
	struct wl_list registrations;
	unsigned int registration_count;
	struct wl_list peers;
	struct wl_list clients;
	unsigned int buffer_count;
	unsigned int timeline_count;

	struct wl_list timelines;
	struct wl_list notifies;
	unsigned int notify_count;
	uint64_t next_cookie;
	bool can_cancel;

	uint64_t poll_due, sweep_due;
	unsigned int poll_ms;
	bool force_query;
	uint64_t sweep;
	uint64_t gated_ready;

	uint64_t logged_at;
	unsigned int log_skipped;

	struct wl_global *global;

	struct pie_iosurface_renderer renderer;
	uint64_t gpu_completed;
	struct wl_list deferred_releases;
	unsigned int release_overtakes;
	struct wl_list holds;
	IOSurfaceTimelineID *blocked;
	unsigned int blocked_size;

	int test_hold_ms;
	struct wl_list test_holds;
	bool early_release;
};

struct deferred_release {
	struct wl_list link;
	struct pie_timeline *timeline;
	uint64_t point;
	uint64_t serial;
	bool retired;
};

struct pie_iosurface_hold {
	struct wl_list link;
	struct pie_timeline *timeline;
	uint64_t point;
};

struct test_hold {
	struct wl_list link;
	struct pie_iosurface_hold *hold;
	struct wl_event_source *timer;
};

struct pie_timeline {
	int refcount;
	IOSurfaceTimelineRef timeline;
	IOSurfaceTimelineID id;
	struct wl_list link;
	struct pie_iosurface_client *owner;
	uint64_t reached;
};

static struct pie_iosurface *the_ios;

static uint64_t
now_ns(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t) ts.tv_sec * 1000000000ull + (uint64_t) ts.tv_nsec;
}

static void __attribute__((format(printf, 2, 3)))
log_limited(struct pie_iosurface *ios, const char *fmt, ...)
{
	uint64_t now = now_ns();
	char msg[256];
	va_list ap;

	if (ios->logged_at && now - ios->logged_at < LOG_INTERVAL_NS) {
		ios->log_skipped++;
		return;
	}
	va_start(ap, fmt);
	vsnprintf(msg, sizeof msg, fmt, ap);
	va_end(ap);
	if (ios->log_skipped)
		weston_log("iosurface: %s (%u more such messages not logged)\n",
			   msg, ios->log_skipped);
	else
		weston_log("iosurface: %s\n", msg);
	ios->logged_at = now;
	ios->log_skipped = 0;
}

static bool
client_audit_token(struct wl_client *client, audit_token_t *out)
{
	socklen_t len = sizeof *out;

	return getsockopt(wl_client_get_fd(client), SOL_LOCAL, LOCAL_PEERTOKEN,
			  out, &len) == 0 && len == sizeof *out;
}

static bool
audit_equal(const audit_token_t *a, const audit_token_t *b)
{
	return memcmp(a, b, sizeof *a) == 0;
}

static pid_t
peer_pid(const struct pie_iosurface_peer *peer)
{
	return peer ? audit_token_to_pid(peer->audit) : -1;
}

static const char *
kind_name(uint32_t kind)
{
	return kind == PIE_IOSURFACE_KIND_SURFACE ? "IOSurface" : "timeline";
}

static struct pie_iosurface_peer *
peer_find(struct pie_iosurface *ios, const audit_token_t *audit)
{
	struct pie_iosurface_peer *peer;

	wl_list_for_each(peer, &ios->peers, link)
		if (audit_equal(&peer->audit, audit))
			return peer;
	return NULL;
}

static void client_destroyed(struct wl_listener *listener, void *data);

static struct pie_iosurface_client *
client_get(struct wl_client *client)
{
	struct wl_listener *l =
		wl_client_get_destroy_late_listener(client, client_destroyed);

	return l ? container_of(l, struct pie_iosurface_client, destroy) :
		   NULL;
}

static void
registration_destroy(struct pie_iosurface *ios, struct registration *reg)
{
	wl_list_remove(&reg->link);
	if (reg->port != MACH_PORT_NULL)
		mach_port_deallocate(mach_task_self(), reg->port);
	reg->peer->registrations--;
	free(reg);
	ios->registration_count--;
}

static unsigned int
drop_registrations(struct pie_iosurface *ios,
		   const struct pie_iosurface_peer *peer, uint64_t now)
{
	struct registration *reg, *tmp;
	unsigned int n = 0;

	wl_list_for_each_safe(reg, tmp, &ios->registrations, link) {
		if ((peer && reg->peer == peer) ||
		    (!peer && reg->expires <= now)) {
			registration_destroy(ios, reg);
			n++;
		}
	}
	return n;
}

static void
expiry_timer_update(struct pie_iosurface *ios)
{
	struct registration *oldest;
	uint64_t now, ms;

	if (wl_list_empty(&ios->registrations)) {
		wl_event_source_timer_update(ios->expiry_timer, 0);
		return;
	}
	oldest = wl_container_of(ios->registrations.next, oldest, link);
	now = now_ns();
	ms = oldest->expires > now ?
	     (oldest->expires - now + 999999) / 1000000 : 0;
	wl_event_source_timer_update(ios->expiry_timer,
				     (int) ms + REGISTRATION_EXPIRY_SLACK_MS);
}

static int
expiry_timer_handler(void *data)
{
	struct pie_iosurface *ios = data;
	unsigned int n;

	n = drop_registrations(ios, NULL, now_ns());
	if (n > 0)
		weston_log("iosurface: %u unclaimed registration%s expired; "
			   "%u left\n", n, n == 1 ? "" : "s",
			   ios->registration_count);
	expiry_timer_update(ios);
	return 0;
}

static mach_port_t
claim(struct pie_iosurface *ios, struct pie_iosurface_client *ic,
      uint64_t token, uint32_t kind)
{
	struct registration *reg;
	mach_port_t port;

	if (!ic || !ic->peer)
		return MACH_PORT_NULL;

	wl_list_for_each(reg, &ios->registrations, link) {
		if (reg->token != token || reg->kind != kind ||
		    reg->peer != ic->peer)
			continue;
		port = reg->port;
		reg->port = MACH_PORT_NULL;
		registration_destroy(ios, reg);
		weston_log_scope_printf(ios->log,
			"iosurface: pid %d claimed %s token %016" PRIx64
			" (%u registrations left)\n", peer_pid(ic->peer),
			kind_name(kind), token, ios->registration_count);
		expiry_timer_update(ios);
		return port;
	}
	weston_log_scope_printf(ios->log,
		"iosurface: pid %d: no %s registered under token %016" PRIx64
		" by it\n", peer_pid(ic->peer), kind_name(kind), token);
	return MACH_PORT_NULL;
}

static void
send_reply(mach_msg_header_t *request, int32_t status)
{
	struct pie_iosurface_reply_msg reply;
	kern_return_t kr;

	if (request->msgh_remote_port == MACH_PORT_NULL)
		return;

	memset(&reply, 0, sizeof reply);
	reply.header.msgh_bits =
		MACH_MSGH_BITS_REMOTE(request->msgh_bits);
	reply.header.msgh_size = sizeof reply;
	reply.header.msgh_remote_port = request->msgh_remote_port;
	reply.header.msgh_id = request->msgh_id + 100;
	reply.status = status;

	kr = mach_msg(&reply.header, MACH_SEND_MSG | MACH_SEND_TIMEOUT,
		      sizeof reply, 0, MACH_PORT_NULL, 0, MACH_PORT_NULL);
	if (kr != MACH_MSG_SUCCESS)
		mach_msg_destroy(&reply.header);

	request->msgh_remote_port = MACH_PORT_NULL;
	request->msgh_bits &= ~MACH_MSGH_BITS_REMOTE_MASK;
}

static void
refuse(mach_msg_header_t *msg, int32_t status)
{
	send_reply(msg, status);
	mach_msg_destroy(msg);
}

static bool
evict_for(struct pie_iosurface *ios, struct pie_iosurface_peer *asking)
{
	struct pie_iosurface_peer *peer, *most = NULL;
	struct registration *reg;

	wl_list_for_each(peer, &ios->peers, link)
		if (!most || peer->registrations > most->registrations)
			most = peer;
	if (!most || most == asking ||
	    most->registrations <= asking->registrations + 1)
		return false;

	wl_list_for_each(reg, &ios->registrations, link) {
		if (reg->peer != most)
			continue;
		weston_log_scope_printf(ios->log,
			"iosurface: table full: pid %d's oldest registration "
			"(of %u) dropped for pid %d\n", peer_pid(most),
			most->registrations, peer_pid(asking));
		registration_destroy(ios, reg);
		return true;
	}
	return false;
}

static void
handle_registration(struct pie_iosurface *ios,
		    struct pie_iosurface_reg_msg *msg,
		    const audit_token_t *audit)
{
	struct pie_iosurface_peer *peer;
	struct registration *reg;
	pid_t pid = audit_token_to_pid(*audit);

	if (msg->header.msgh_id != PIE_IOSURFACE_MSG_ID ||
	    !(msg->header.msgh_bits & MACH_MSGH_BITS_COMPLEX) ||
	    msg->header.msgh_size != sizeof *msg ||
	    msg->body.msgh_descriptor_count != 1 ||
	    msg->port.type != MACH_MSG_PORT_DESCRIPTOR ||
	    msg->port.disposition != MACH_MSG_TYPE_PORT_SEND ||
	    !MACH_PORT_VALID(msg->port.name) ||
	    (msg->kind != PIE_IOSURFACE_KIND_SURFACE &&
	     msg->kind != PIE_IOSURFACE_KIND_TIMELINE)) {
		weston_log_scope_printf(ios->log,
			"iosurface: pid %d sent a bad registration "
			"(id 0x%x, %u bytes)\n", pid, msg->header.msgh_id,
			msg->header.msgh_size);
		refuse(&msg->header, EINVAL);
		return;
	}

	peer = peer_find(ios, audit);
	if (!peer) {
		weston_log_scope_printf(ios->log,
			"iosurface: pid %d has no Wayland client bound to the "
			"manager: registration refused\n", pid);
		refuse(&msg->header, EPERM);
		return;
	}

	if (peer->registrations >= MAX_REGISTRATIONS_PER_CLIENT ||
	    (ios->registration_count >= MAX_REGISTRATIONS &&
	     !evict_for(ios, peer))) {
		weston_log_scope_printf(ios->log,
			"iosurface: pid %d: registration refused: %u of its "
			"own, %u in all\n", pid, peer->registrations,
			ios->registration_count);
		refuse(&msg->header, ENOSPC);
		return;
	}

	reg = xzalloc(sizeof *reg);
	reg->peer = peer;
	reg->token = msg->token;
	reg->kind = msg->kind;
	reg->port = msg->port.name;
	reg->expires = now_ns() + REGISTRATION_TIMEOUT_MS * 1000000ull;
	wl_list_insert(ios->registrations.prev, &reg->link);
	peer->registrations++;
	ios->registration_count++;
	if (ios->registration_count == 1)
		expiry_timer_update(ios);

	weston_log_scope_printf(ios->log,
		"iosurface: pid %d registered %s token %016" PRIx64
		" (%u of its own, %u in all)\n", pid, kind_name(reg->kind),
		reg->token, peer->registrations, ios->registration_count);

	send_reply(&msg->header, 0);
}

static void
receive_registrations(struct pie_iosurface *ios)
{

	for (unsigned int i = 0; i < SERVICE_QUEUE_LIMIT; i++) {
		union {
			struct {
				struct pie_iosurface_reg_msg msg;
				mach_msg_audit_trailer_t trailer;
			} reg;
			uint8_t bytes[1024];
		} buf;
		mach_msg_audit_trailer_t *trailer;
		kern_return_t kr;

		memset(&buf, 0, sizeof buf.reg);
		kr = mach_msg(&buf.reg.msg.header,
			      MACH_RCV_MSG | MACH_RCV_TIMEOUT |
			      MACH_RCV_TRAILER_TYPE(MACH_MSG_TRAILER_FORMAT_0) |
			      MACH_RCV_TRAILER_ELEMENTS(MACH_RCV_TRAILER_AUDIT),
			      0, sizeof buf, ios->service, 0, MACH_PORT_NULL);
		if (kr == MACH_RCV_TIMED_OUT)
			break;
		if (kr == MACH_RCV_TOO_LARGE)
			continue;
		if (kr != KERN_SUCCESS) {
			weston_log("iosurface: receive failed: %s\n",
				   mach_error_string(kr));
			break;
		}

		trailer = (mach_msg_audit_trailer_t *)
			((uint8_t *) &buf.reg.msg.header +
			 round_msg(buf.reg.msg.header.msgh_size));
		if (round_msg(buf.reg.msg.header.msgh_size) + sizeof *trailer >
		    sizeof buf ||
		    trailer->msgh_trailer_size < sizeof *trailer) {
			mach_msg_destroy(&buf.reg.msg.header);
			continue;
		}
		handle_registration(ios, &buf.reg.msg, &trailer->msgh_audit);
	}
}

static struct armed_notify *
notify_from_cookie(struct pie_iosurface *ios, uint64_t cookie)
{
	struct armed_notify *an;

	wl_list_for_each(an, &ios->notifies, link)
		if (an->cookie == cookie)
			return an;
	return NULL;
}

static void
notify_free(struct pie_iosurface *ios, struct armed_notify *an)
{
	wl_list_remove(&an->link);
	if (an->owner)
		an->owner->notifies--;
	ios->notify_count--;
	free(an);
}

static bool
notify_cancel(struct pie_iosurface *ios, struct armed_notify *an)
{
	Boolean cancelled = false;
	kern_return_t kr;

	if (!an->timeline)
		return false;
	if (ios->can_cancel) {
		kr = IOSurfaceTimelineCancelNotify(an->timeline->timeline,
						   ios->notify_port, an->cookie,
						   &cancelled);
		if (kr != KERN_SUCCESS)
			log_limited(ios, "IOSurfaceTimelineCancelNotify failed "
				    "(0x%x): kept until it comes", kr);
	}
	if (cancelled) {
		notify_free(ios, an);
		return true;
	}
	an->timeline = NULL;
	return false;
}

static void
notifies_cancelled(struct pie_iosurface *ios, const char *why,
		   unsigned int n, unsigned int sent)
{
	if (n == 0 && sent == 0)
		return;
	weston_log_scope_printf(ios->log,
		"iosurface: %s: %u notification%s cancelled, %u still to come; "
		"%u armed\n", why, n, n == 1 ? "" : "s", sent, ios->notify_count);
}

static void
notifies_passed(struct pie_iosurface *ios, const char *why, unsigned int n)
{
	if (n == 0)
		return;
	weston_log_scope_printf(ios->log,
		"iosurface: %s: %u notification%s passed to another import of "
		"the same timeline; %u armed\n", why, n, n == 1 ? "" : "s",
		ios->notify_count);
}

static void
notifies_collect(struct pie_iosurface *ios)
{
	struct armed_notify *an, *tmp;
	unsigned int n = 0, sent = 0;

	wl_list_for_each_safe(an, tmp, &ios->notifies, link) {
		if (!an->timeline || an->swept == ios->sweep)
			continue;
		if (notify_cancel(ios, an))
			n++;
		else
			sent++;
	}
	notifies_cancelled(ios, "no wait needs them", n, sent);
}

static bool
receive_notifications(struct pie_iosurface *ios)
{
	bool any = false;

	for (;;) {
		union {
			mach_msg_header_t header;
			uint8_t bytes[kIOSurfaceTimelineNotificationSize];
		} buf;
		IOSurfaceTimelineID id;
		uint64_t value, cookie;
		struct armed_notify *an;
		kern_return_t kr;

		kr = mach_msg(&buf.header, MACH_RCV_MSG | MACH_RCV_TIMEOUT, 0,
			      sizeof buf, ios->notify_port, 0, MACH_PORT_NULL);
		if (kr == MACH_RCV_TIMED_OUT)
			break;
		if (kr == MACH_RCV_TOO_LARGE)
			continue;
		if (kr != KERN_SUCCESS) {
			weston_log("iosurface: notification receive failed: %s\n",
				   mach_error_string(kr));
			break;
		}
		if (!IOSurfaceTimelineParseNotification(&buf.header,
							buf.header.msgh_size,
							&id, &value, &cookie)) {
			mach_msg_destroy(&buf.header);
			continue;
		}
		any = true;
		an = notify_from_cookie(ios, cookie);
		if (an)
			notify_free(ios, an);
		weston_log_scope_printf(ios->log,
			"iosurface: timeline %u reached %" PRIu64 " (%u armed)\n",
			id, value, ios->notify_count);
	}
	return any;
}

static bool
recheck_transactions(struct pie_iosurface *ios)
{
	struct weston_compositor *ec = ios->compositor;

	if (ec->latched) {
		weston_repaint_timer_arm(ec);
		return false;
	}
	weston_compositor_apply_transactions(ec);
	weston_repaint_timer_arm(ec);
	return true;
}

static int
mach_readable(int fd, uint32_t mask, void *data)
{
	struct pie_iosurface *ios = data;
	struct timespec zero = { 0, 0 };
	struct kevent kev[4];
	bool notified;

	receive_registrations(ios);
	notified = receive_notifications(ios);

	kevent(fd, NULL, 0, kev, ARRAY_LENGTH(kev), &zero);

	if (notified)
		recheck_transactions(ios);
	return 0;
}

static void
check_timer_update(struct pie_iosurface *ios)
{
	uint64_t next = ios->poll_due, now;

	if (!next || (ios->sweep_due && ios->sweep_due < next))
		next = ios->sweep_due;
	if (!next) {
		wl_event_source_timer_update(ios->check_timer, 0);
		return;
	}
	now = now_ns();
	wl_event_source_timer_update(ios->check_timer, next > now ?
		(int) ((next - now + 999999) / 1000000) : 1);
}

static void
check_later(struct pie_iosurface *ios, uint64_t *due, unsigned int ms)
{
	uint64_t when = now_ns() + (uint64_t) ms * 1000000ull;

	if (*due && *due <= when)
		return;
	*due = when;
	check_timer_update(ios);
}

static int
check_timer_handler(void *data)
{
	struct pie_iosurface *ios = data;
	uint64_t soon = now_ns() + 1000000, ready = ios->gated_ready;
	bool polled = ios->poll_due && ios->poll_due <= soon;
	bool swept = ios->sweep_due && ios->sweep_due <= soon;

	if (polled)
		ios->poll_due = 0;
	if (swept)
		ios->sweep_due = 0;
	if (polled || swept) {
		bool checked;

		if (swept)
			ios->sweep++;
		ios->force_query = swept;
		checked = recheck_transactions(ios);
		ios->force_query = false;
		if (swept && checked)
			notifies_collect(ios);
		else if (swept && !wl_list_empty(&ios->notifies))
			check_later(ios, &ios->sweep_due, SWEEP_MS);
	}
	if (polled) {

		ios->poll_ms = ios->gated_ready != ready ? POLL_MIN_MS :
			       MIN(ios->poll_ms * 2, POLL_MAX_MS);
		if (ios->poll_due)
			ios->poll_due = now_ns() +
					(uint64_t) ios->poll_ms * 1000000ull;
	}
	check_timer_update(ios);
	return 0;
}

WL_EXPORT void
pie_iosurface_check_later(void)
{
	if (the_ios)
		check_later(the_ios, &the_ios->poll_due, POLL_MIN_MS);
}

static void
port_set_qlimit(mach_port_t port, mach_port_msgcount_t limit)
{
	mach_port_limits_t limits = { .mpl_qlimit = limit };

	mach_port_set_attributes(mach_task_self(), port, MACH_PORT_LIMITS_INFO,
				 (mach_port_info_t) &limits,
				 MACH_PORT_LIMITS_INFO_COUNT);
}

static int
service_create(struct pie_iosurface *ios)
{
	struct wl_event_loop *loop;
	struct kevent kev[2];
	kern_return_t kr;
	uint32_t salt = arc4random();

	snprintf(ios->service_name, sizeof ios->service_name,
		 "com.blueberrypieos.weston.iosurface.%u.%d.%08x",
		 getuid(), getpid(), salt);

	kr = bootstrap_check_in(bootstrap_port, ios->service_name,
				&ios->service);
	if (kr != KERN_SUCCESS) {
		weston_log("iosurface: bootstrap_check_in(%s) failed: %s\n",
			   ios->service_name, bootstrap_strerror(kr));
		ios->service = MACH_PORT_NULL;
		return -1;
	}
	port_set_qlimit(ios->service, SERVICE_QUEUE_LIMIT);

	kr = mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE,
				&ios->notify_port);
	if (kr != KERN_SUCCESS) {
		ios->notify_port = MACH_PORT_NULL;
		return -1;
	}

	port_set_qlimit(ios->notify_port, NOTIFY_QUEUE_LIMIT);

	ios->kq = kqueue();
	if (ios->kq < 0)
		return -1;
	fcntl(ios->kq, F_SETFD, FD_CLOEXEC);
	EV_SET(&kev[0], ios->service, EVFILT_MACHPORT, EV_ADD, 0, 0, NULL);
	EV_SET(&kev[1], ios->notify_port, EVFILT_MACHPORT, EV_ADD, 0, 0, NULL);
	if (kevent(ios->kq, kev, 2, NULL, 0, NULL) < 0)
		return -1;

	loop = wl_display_get_event_loop(ios->compositor->wl_display);
	ios->source = wl_event_loop_add_fd(loop, ios->kq, WL_EVENT_READABLE,
					   mach_readable, ios);
	ios->expiry_timer = wl_event_loop_add_timer(loop, expiry_timer_handler,
						    ios);
	ios->check_timer = wl_event_loop_add_timer(loop, check_timer_handler,
						   ios);
	return ios->source && ios->expiry_timer && ios->check_timer ? 0 : -1;
}

static bool
format_supported(struct pie_iosurface *ios, uint32_t format)
{
	for (unsigned int i = 0; i < ios->pair_count; i++)
		if (ios->pairs[i].format == format)
			return true;
	return false;
}

static bool
pair_supported(struct pie_iosurface *ios, uint32_t format, uint64_t modifier)
{
	for (unsigned int i = 0; i < ios->pair_count; i++)
		if (ios->pairs[i].format == format &&
		    ios->pairs[i].modifier == modifier)
			return true;
	return false;
}

static const char *
modifier_name(uint64_t modifier, char *buf, size_t size)
{
	switch (modifier) {
	case DRM_FORMAT_MOD_LINEAR:
		return "LINEAR";
	case DRM_FORMAT_MOD_BROADCOM_UIF:
		return "BROADCOM_UIF";
	}
	snprintf(buf, size, "0x%016" PRIx64, modifier);
	return buf;
}

static uint32_t
drm_format_for_iosurface(struct pie_iosurface *ios, IOSurfaceRef surface)
{
	const struct pixel_format_info *info;
	OSType pf = IOSurfaceGetPixelFormat(surface);
	uint32_t format;

	if (IOSurfaceGetPlaneCount(surface) > 1)
		return 0;

	format = IOSurfacePIEGetDRMFormat(surface);
	if (format == 0 && !IOSurfacePIEFormatForPixelFormat(pf)) {

		if (format_supported(ios, pf))
			format = pf;
		else if (format_supported(ios, __builtin_bswap32(pf)))
			format = __builtin_bswap32(pf);
	}
	if (format == 0 || !format_supported(ios, format))
		return 0;

	info = pixel_format_get_info(format);
	if (!info || info->bpp == 0 ||
	    IOSurfaceGetElementWidth(surface) != 1 ||
	    IOSurfaceGetElementHeight(surface) != 1 ||
	    IOSurfaceGetBytesPerElement(surface) * 8 != (size_t) info->bpp)
		return 0;
	return format;
}

static bool
geometry_valid(IOSurfaceRef surface)
{
	size_t w = IOSurfaceGetWidth(surface), h = IOSurfaceGetHeight(surface);
	size_t bpe = IOSurfaceGetBytesPerElement(surface);
	size_t bpr = IOSurfaceGetBytesPerRow(surface);

	return w > 0 && h > 0 && w <= INT32_MAX && h <= INT32_MAX &&
	       bpe > 0 && bpr % bpe == 0 && bpr % 4 == 0 &&
	       bpr >= w * bpe && bpr <= UINT32_MAX &&
	       bpr * (h - 1) + w * bpe <= IOSurfaceGetAllocSize(surface);
}

static const char *
lookup_failure(kern_return_t kr)
{
	switch (kr) {
	case kIOReturnNoResources:
		return "Weston's IOSurface.kext connection holds as many as it may";
	case kIOReturnNoMemory:
		return "no memory";
	case kIOReturnNotOpen:
		return "no IOSurface.kext";
	default:
		return "an unexpected error";
	}
}

static void
buffer_destroy(struct wl_client *client, struct wl_resource *resource)
{
	wl_resource_destroy(resource);
}

static const struct wl_buffer_interface buffer_implementation = {
	.destroy = buffer_destroy,
};

void
pie_iosurface_buffer_unref(struct pie_iosurface_buffer *buffer)
{
	if (--buffer->refs)
		return;
	if (buffer->owner && !--buffer->owner->buffers && buffer->owner->disconnected)
		free(buffer->owner);
	if (the_ios)
		the_ios->buffer_count--;
	if (buffer->renderer_destroy)
		buffer->renderer_destroy(buffer);
	CFRelease((IOSurfaceRef) buffer->iosurface);
	free(buffer);
}

static void
buffer_resource_destroy(struct wl_resource *resource)
{
	struct pie_iosurface_buffer *buffer =
		wl_resource_get_user_data(resource);

	buffer->resource = NULL;
	pie_iosurface_buffer_unref(buffer);
}

WL_EXPORT struct pie_iosurface_buffer *
pie_iosurface_buffer_get(struct wl_resource *resource)
{
	if (!resource ||
	    !wl_resource_instance_of(resource, &wl_buffer_interface,
				     &buffer_implementation))
		return NULL;
	return wl_resource_get_user_data(resource);
}

WL_EXPORT struct pie_timeline *
pie_timeline_ref(struct pie_timeline *timeline)
{
	if (timeline)
		timeline->refcount++;
	return timeline;
}

static void timeline_notifies_release(struct pie_iosurface *ios,
				      struct pie_timeline *t);

WL_EXPORT void
pie_timeline_unref(struct pie_timeline *timeline)
{
	if (!timeline || --timeline->refcount > 0)
		return;

	if (the_ios)
		timeline_notifies_release(the_ios, timeline);
	wl_list_remove(&timeline->link);
	if (timeline->owner)
		timeline->owner->timelines--;
	if (the_ios)
		the_ios->timeline_count--;
	CFRelease(timeline->timeline);
	free(timeline);
}

WL_EXPORT void *
pie_timeline_get_timeline(struct pie_timeline *timeline)
{
	return (void *) timeline->timeline;
}

WL_EXPORT void
pie_timeline_signal(struct pie_timeline *timeline, uint64_t point)
{
	IOSurfaceTimelineSignal(timeline->timeline, point);
}

static struct armed_notify *
timeline_covered(struct pie_iosurface *ios, IOSurfaceTimelineID id,
		 uint64_t point)
{
	struct armed_notify *an, *lowest = NULL;

	wl_list_for_each(an, &ios->notifies, link)
		if (an->id == id && an->point <= point &&
		    (!lowest || an->point < lowest->point))
			lowest = an;
	return lowest;
}

static struct pie_timeline *
timeline_heir(struct pie_iosurface *ios, IOSurfaceTimelineID id,
	      const struct pie_timeline *t, bool live_only)
{
	struct pie_timeline *u, *heir = NULL;

	wl_list_for_each(u, &ios->timelines, link) {
		if (u == t || u->id != id)
			continue;
		if (u->owner)
			return u;
		if (!live_only && !heir)
			heir = u;
	}
	return heir;
}

static void
notify_hand_over(struct armed_notify *an, struct pie_timeline *heir)
{
	if (an->owner)
		an->owner->notifies--;
	an->owner = heir->owner;
	if (an->owner)
		an->owner->notifies++;
	an->timeline = heir;
}

static void
timeline_notifies_release(struct pie_iosurface *ios, struct pie_timeline *t)
{
	struct pie_timeline *heir = timeline_heir(ios, t->id, t, false);
	struct armed_notify *an, *tmp;
	unsigned int n = 0, sent = 0, passed = 0;
	char why[64];

	wl_list_for_each_safe(an, tmp, &ios->notifies, link) {
		if (an->timeline != t)
			continue;
		if (heir) {
			notify_hand_over(an, heir);
			passed++;
		} else if (notify_cancel(ios, an)) {
			n++;
		} else {
			sent++;
		}
	}
	snprintf(why, sizeof why, "timeline %u released", t->id);
	notifies_passed(ios, why, passed);
	notifies_cancelled(ios, why, n, sent);
}

static bool
timeline_reached(struct pie_iosurface *ios, struct pie_timeline *t,
		 uint64_t point)
{
	uint64_t value;

	if (t->reached >= point)
		return true;
	if (!ios->force_query && timeline_covered(ios, t->id, point))
		return false;
	value = IOSurfaceTimelineGetValue(t->timeline);
	if (value > t->reached)
		t->reached = value;
	return t->reached >= point;
}

static bool
timeline_arm(struct pie_iosurface *ios, struct pie_timeline *t,
	     uint64_t point)
{
	struct pie_iosurface_client *owner = t->owner;
	struct armed_notify *an;
	kern_return_t kr;

	an = timeline_covered(ios, t->id, point);
	if (an) {
		an->swept = ios->sweep;
		return true;
	}
	if (!owner)
		return false;
	if (owner->notifies >= MAX_NOTIFIES_PER_CLIENT ||
	    ios->notify_count >= MAX_NOTIFIES) {
		log_limited(ios, "%u notifications armed, %u for pid %d (at "
			    "most %u, %u a client): polling",
			    ios->notify_count, owner->notifies,
			    peer_pid(owner->peer), MAX_NOTIFIES,
			    MAX_NOTIFIES_PER_CLIENT);
		return false;
	}

	an = xzalloc(sizeof *an);
	an->cookie = ++ios->next_cookie;
	an->id = t->id;
	an->point = point;
	an->owner = owner;
	an->timeline = t;
	an->swept = ios->sweep;
	kr = IOSurfaceTimelineNotify(t->timeline, point, ios->notify_port,
				     an->cookie);
	if (kr != KERN_SUCCESS) {
		free(an);
		log_limited(ios, "IOSurfaceTimelineNotify failed (0x%x): "
			    "polling", kr);
		return false;
	}
	wl_list_insert(ios->notifies.prev, &an->link);
	ios->notify_count++;
	owner->notifies++;
	weston_log_scope_printf(ios->log,
		"iosurface: waiting for timeline %u to reach %" PRIu64
		" (at %" PRIu64 "; %u armed)\n", t->id, point, t->reached,
		ios->notify_count);
	return true;
}

static void
timeline_destroy(struct wl_client *client, struct wl_resource *resource)
{
	wl_resource_destroy(resource);
}

static const struct pie_iosurface_timeline_v1_interface timeline_implementation = {
	.destroy = timeline_destroy,
};

static void
timeline_resource_destroy(struct wl_resource *resource)
{
	pie_timeline_unref(wl_resource_get_user_data(resource));
}

static void
point_set(struct pie_timeline **timeline, uint64_t *point,
	  struct pie_timeline *new_timeline, uint64_t new_point)
{
	struct pie_timeline *old = *timeline;

	*timeline = pie_timeline_ref(new_timeline);
	*point = new_point;
	pie_timeline_unref(old);
}

static void
point_move(struct pie_timeline **dst, uint64_t *dst_point,
	   struct pie_timeline **src, uint64_t *src_point)
{
	pie_timeline_unref(*dst);
	*dst = *src;
	*dst_point = *src_point;
	*src = NULL;
	*src_point = 0;
}

static uint64_t
gpu_submitted(void)
{
	struct pie_iosurface *ios = the_ios;

	return ios && ios->renderer.gpu_submitted ?
	       ios->renderer.gpu_submitted(ios->renderer.data) : 0;
}

static void
release_signal(struct pie_iosurface *ios, struct pie_timeline *t,
	       uint64_t point)
{
	struct deferred_release *dr;

	wl_list_for_each(dr, &ios->deferred_releases, link) {
		if (dr->timeline->id != t->id || dr->point > point)
			continue;
		if (++ios->release_overtakes == 1 ||
		    !(ios->release_overtakes & (ios->release_overtakes - 1)))
			weston_log("iosurface: release point %" PRIu64 " of "
				   "timeline %u reached ahead of point "
				   "%" PRIu64 ", whose buffer GPU frame %" PRIu64
				   " may still read (%u so far)\n", point, t->id,
				   dr->point, dr->serial, ios->release_overtakes);
		break;
	}
	pie_timeline_signal(t, point);
}

static unsigned int
point_holds(struct pie_iosurface *ios, IOSurfaceTimelineID id,
	    uint64_t point)
{
	struct pie_iosurface_hold *h;
	unsigned int n = 0;

	if (ios->early_release)
		return 0;
	wl_list_for_each(h, &ios->holds, link)
		n += h->timeline->id == id && h->point <= point;
	return n;
}

static void
release_ready(struct pie_iosurface *ios)
{
	struct deferred_release *dr, *tmp;
	unsigned int blocked = 0;

	wl_list_for_each_safe(dr, tmp, &ios->deferred_releases, link) {
		IOSurfaceTimelineID id = dr->timeline->id;
		bool waits = false;

		for (unsigned int i = 0; i < blocked && !waits; i++)
			waits = ios->blocked[i] == id;
		if (waits)
			continue;
		if (!dr->retired || dr->serial > ios->gpu_completed ||
		    point_holds(ios, id, dr->point) > 0) {
			if (blocked == ios->blocked_size) {
				ios->blocked_size = ios->blocked_size ?
						    2 * ios->blocked_size : 8;
				ios->blocked = xrealloc(ios->blocked,
					ios->blocked_size * sizeof *ios->blocked);
			}
			ios->blocked[blocked++] = id;
			continue;
		}
		wl_list_remove(&dr->link);
		release_signal(ios, dr->timeline, dr->point);
		pie_timeline_unref(dr->timeline);
		free(dr);
	}
}

static struct deferred_release *
release_queue(struct pie_iosurface *ios, struct pie_timeline *timeline,
	      uint64_t point)
{
	struct deferred_release *dr = xzalloc(sizeof *dr);

	dr->timeline = pie_timeline_ref(timeline);
	dr->point = point;
	wl_list_insert(ios->deferred_releases.prev, &dr->link);
	return dr;
}

static void
point_release_after(struct pie_timeline **timeline, uint64_t *point,
		    uint64_t serial)
{
	struct pie_iosurface *ios = the_ios;
	struct deferred_release *dr;

	if (!*timeline)
		return;

	if (!ios) {
		pie_timeline_signal(*timeline, *point);
		point_set(timeline, point, NULL, 0);
		return;
	}

	wl_list_for_each(dr, &ios->deferred_releases, link)
		if (!dr->retired && dr->timeline == *timeline && dr->point == *point)
			goto retire;
	dr = release_queue(ios, *timeline, *point);

retire:
	dr->serial = serial;
	dr->retired = true;
	point_set(timeline, point, NULL, 0);
	release_ready(ios);
}

static struct pie_iosurface_hold *
hold_new(struct pie_iosurface *ios, struct pie_timeline *timeline,
	 uint64_t point)
{
	struct pie_iosurface_hold *h = xzalloc(sizeof *h);

	h->timeline = pie_timeline_ref(timeline);
	h->point = point;
	wl_list_insert(ios->holds.prev, &h->link);
	return h;
}

WL_EXPORT struct pie_iosurface_hold *
pie_iosurface_hold_shown(struct weston_surface *surface)
{
	struct pie_iosurface *ios = the_ios;

	if (!ios || ios->early_release || !surface->release_timeline)
		return NULL;
	return hold_new(ios, surface->release_timeline, surface->release_point);
}

WL_EXPORT struct pie_iosurface_hold *
pie_iosurface_hold_copy(struct pie_iosurface_hold *hold)
{
	if (!hold || !the_ios)
		return NULL;
	return hold_new(the_ios, hold->timeline, hold->point);
}

WL_EXPORT void
pie_iosurface_hold_drop(struct pie_iosurface_hold *hold)
{
	if (!hold)
		return;
	wl_list_remove(&hold->link);
	pie_timeline_unref(hold->timeline);
	free(hold);
	if (the_ios)
		release_ready(the_ios);
}

static int
test_hold_done(void *data)
{
	struct test_hold *th = data;

	wl_list_remove(&th->link);
	wl_event_source_remove(th->timer);
	pie_iosurface_hold_drop(th->hold);
	free(th);
	return 0;
}

static void
test_hold(struct pie_iosurface *ios, struct weston_surface *surface)
{
	struct wl_event_loop *loop =
		wl_display_get_event_loop(ios->compositor->wl_display);
	struct pie_iosurface_hold *hold = pie_iosurface_hold_shown(surface);
	struct test_hold *th;

	if (!hold)
		return;
	th = xzalloc(sizeof *th);
	th->hold = hold;
	th->timer = wl_event_loop_add_timer(loop, test_hold_done, th);
	if (!th->timer) {
		pie_iosurface_hold_drop(hold);
		free(th);
		return;
	}
	wl_list_insert(ios->test_holds.prev, &th->link);
	wl_event_source_timer_update(th->timer, ios->test_hold_ms);
}

static void
point_release_after_gpu(struct pie_timeline **timeline, uint64_t *point)
{
	point_release_after(timeline, point, gpu_submitted());
}

WL_EXPORT void
pie_iosurface_gpu_completed(uint64_t serial)
{
	struct pie_iosurface *ios = the_ios;

	if (!ios)
		return;
	ios->gpu_completed = serial;
	release_ready(ios);
}

WL_EXPORT void
pie_iosurface_renderer_destroyed(void)
{
	if (!the_ios)
		return;
	pie_iosurface_gpu_completed(UINT64_MAX);
	memset(&the_ios->renderer, 0, sizeof the_ios->renderer);
}

WL_EXPORT bool
pie_iosurface_log_enabled(void)
{
	return the_ios && weston_log_scope_is_enabled(the_ios->log);
}

WL_EXPORT unsigned int
pie_iosurface_log_subscriptions(void)
{
	return the_ios ? the_ios->log_subscriptions : 0;
}

static void
log_subscribed(struct weston_log_subscription *sub, void *data)
{
	struct pie_iosurface *ios = data;

	ios->log_subscriptions++;
}

WL_EXPORT void
pie_iosurface_log(const char *fmt, ...)
{
	va_list ap;

	if (!pie_iosurface_log_enabled())
		return;
	va_start(ap, fmt);
	weston_log_scope_vprintf(the_ios->log, fmt, ap);
	va_end(ap);
}

static void
sync_destroy(struct wl_client *client, struct wl_resource *resource)
{
	wl_resource_destroy(resource);
}

static void
sync_set_point(struct wl_resource *resource,
	       struct wl_resource *timeline_resource,
	       uint32_t hi, uint32_t lo, bool acquire)
{
	struct weston_surface *surface = wl_resource_get_user_data(resource);
	struct pie_timeline *timeline =
		wl_resource_get_user_data(timeline_resource);
	uint64_t point = ((uint64_t) hi << 32) | lo;

	if (!surface) {
		wl_resource_post_error(resource,
				       PIE_IOSURFACE_SURFACE_V1_ERROR_NO_SURFACE,
				       "the wl_surface was destroyed");
		return;
	}

	if (acquire)
		point_set(&surface->pending.acquire_timeline,
			  &surface->pending.acquire_point, timeline, point);
	else
		point_set(&surface->pending.release_timeline,
			  &surface->pending.release_point, timeline, point);
}

static void
sync_set_acquire_point(struct wl_client *client, struct wl_resource *resource,
		       struct wl_resource *timeline, uint32_t hi, uint32_t lo)
{
	sync_set_point(resource, timeline, hi, lo, true);
}

static void
sync_set_release_point(struct wl_client *client, struct wl_resource *resource,
		       struct wl_resource *timeline, uint32_t hi, uint32_t lo)
{
	sync_set_point(resource, timeline, hi, lo, false);
}

static const struct pie_iosurface_surface_v1_interface sync_implementation = {
	.destroy = sync_destroy,
	.set_acquire_point = sync_set_acquire_point,
	.set_release_point = sync_set_release_point,
};

static void
sync_resource_destroy(struct wl_resource *resource)
{
	struct weston_surface *surface = wl_resource_get_user_data(resource);

	if (!surface)
		return;

	surface->iosurface_sync_resource = NULL;

	point_set(&surface->pending.acquire_timeline,
		  &surface->pending.acquire_point, NULL, 0);
	point_release_after(&surface->pending.release_timeline,
			    &surface->pending.release_point, 0);
}

WL_EXPORT void
pie_iosurface_state_move(struct weston_surface_state *dst,
			   struct weston_surface_state *src)
{

	point_release_after(&dst->release_timeline, &dst->release_point, 0);
	point_move(&dst->acquire_timeline, &dst->acquire_point,
		   &src->acquire_timeline, &src->acquire_point);
	point_move(&dst->release_timeline, &dst->release_point,
		   &src->release_timeline, &src->release_point);
}

WL_EXPORT void
pie_iosurface_surface_apply(struct weston_surface *surface,
			      struct weston_surface_state *state)
{
	struct weston_buffer *shown = surface->buffer_ref.buffer;
	uint64_t submitted = gpu_submitted();
	uint64_t readers = submitted;

	surface->iosurface_commit_serial++;

	if (shown && shown->type == WESTON_BUFFER_IOSURFACE &&
	    shown->iosurface) {
		if (submitted != surface->iosurface_applied_gpu)
			shown->iosurface->gpu_serial = submitted;
		readers = shown->iosurface->gpu_serial;
	}
	surface->iosurface_applied_gpu = submitted;
	if (the_ios && the_ios->test_hold_ms > 0 && surface->release_timeline)
		test_hold(the_ios, surface);
	point_release_after(&surface->release_timeline,
			    &surface->release_point, readers);
	point_move(&surface->acquire_timeline, &surface->acquire_point,
		   &state->acquire_timeline, &state->acquire_point);
	point_move(&surface->release_timeline, &surface->release_point,
		   &state->release_timeline, &state->release_point);
}

WL_EXPORT void
pie_iosurface_state_fini(struct weston_surface_state *state)
{
	point_set(&state->acquire_timeline, &state->acquire_point, NULL, 0);
	point_release_after(&state->release_timeline, &state->release_point, 0);
}

static void feedback_orphan(struct weston_surface *surface);

WL_EXPORT void
pie_iosurface_surface_resource_destroyed(struct weston_surface *surface)
{

	if (surface->iosurface_sync_resource)
		wl_resource_set_user_data(surface->iosurface_sync_resource,
					  NULL);
	surface->iosurface_sync_resource = NULL;
	feedback_orphan(surface);
}

WL_EXPORT void
pie_iosurface_surface_fini(struct weston_surface *surface)
{
	pie_iosurface_surface_resource_destroyed(surface);
	point_set(&surface->acquire_timeline, &surface->acquire_point,
		  NULL, 0);
	point_release_after_gpu(&surface->release_timeline,
				&surface->release_point);
	if (surface->iosurface_feedback) {
		free(surface->iosurface_feedback->scanout_pairs);
		free(surface->iosurface_feedback);
		surface->iosurface_feedback = NULL;
	}
}

WL_EXPORT bool
pie_iosurface_validate_commit(struct weston_surface *surface)
{
	struct weston_surface_state *pending = &surface->pending;
	struct wl_resource *sync = surface->iosurface_sync_resource;
	struct weston_buffer *buffer = pending->buffer_ref.buffer;
	bool attaches = (pending->status & WESTON_SURFACE_DIRTY_BUFFER) && buffer;
	bool has_points = pending->acquire_timeline || pending->release_timeline;
	uint32_t error = 0;
	const char *msg = NULL;

	if (!sync)
		return true;

	if (has_points && !attaches) {
		error = PIE_IOSURFACE_SURFACE_V1_ERROR_NO_BUFFER;
		msg = "sync points set but no buffer attached";
	} else if (has_points && buffer->type != WESTON_BUFFER_IOSURFACE) {
		error = PIE_IOSURFACE_SURFACE_V1_ERROR_UNSUPPORTED_BUFFER;
		msg = "sync points set for a buffer that is not an IOSurface";
	} else if (attaches && buffer->type == WESTON_BUFFER_IOSURFACE &&
		   !pending->acquire_timeline) {
		error = PIE_IOSURFACE_SURFACE_V1_ERROR_NO_ACQUIRE_POINT;
		msg = "IOSurface buffer committed without an acquire point";
	} else if (attaches && buffer->type == WESTON_BUFFER_IOSURFACE &&
		   !pending->release_timeline) {
		error = PIE_IOSURFACE_SURFACE_V1_ERROR_NO_RELEASE_POINT;
		msg = "IOSurface buffer committed without a release point";
	} else if (pending->acquire_timeline &&
		   pending->acquire_timeline->id == pending->release_timeline->id &&
		   pending->release_point <= pending->acquire_point) {
		error = PIE_IOSURFACE_SURFACE_V1_ERROR_CONFLICTING_POINTS;
		msg = "release point is not after the acquire point";
	}

	if (!msg) {
		if (pending->release_timeline)
			release_queue(the_ios, pending->release_timeline,
				      pending->release_point);
		return true;
	}

	wl_resource_post_error(sync, error, "wl_surface@%" PRIu32 ": %s",
			       wl_resource_get_id(surface->resource), msg);
	return false;
}

WL_EXPORT bool
pie_iosurface_state_ready(struct weston_surface *surface,
			    struct weston_surface_state *state)
{
	struct pie_iosurface *ios = the_ios;
	struct pie_timeline *t = state->acquire_timeline;

	if (!t || !ios)
		return true;
	if (timeline_reached(ios, t, state->acquire_point)) {
		ios->gated_ready++;
		return true;
	}
	if (timeline_arm(ios, t, state->acquire_point))
		check_later(ios, &ios->sweep_due, SWEEP_MS);
	else
		check_later(ios, &ios->poll_due, ios->poll_ms);
	return false;
}

static void
manager_destroy(struct wl_client *client, struct wl_resource *resource)
{
	wl_resource_destroy(resource);
}

static void
manager_create_buffer(struct wl_client *client, struct wl_resource *resource,
		      uint32_t new_id, uint32_t token_hi, uint32_t token_lo)
{
	struct pie_iosurface *ios = wl_resource_get_user_data(resource);
	struct pie_iosurface_client *ic = client_get(client);
	uint64_t token = ((uint64_t) token_hi << 32) | token_lo;
	struct pie_iosurface_buffer *buffer;
	struct wl_resource *buffer_resource;
	IOSurfaceRef surface;
	mach_port_t port;
	uint32_t format;
	uint64_t modifier;
	kern_return_t kr;
	char why[256], name[24];

	port = claim(ios, ic, token, PIE_IOSURFACE_KIND_SURFACE);
	if (port == MACH_PORT_NULL) {
		wl_resource_post_error(resource,
				       PIE_IOSURFACE_MANAGER_V1_ERROR_INVALID_TOKEN,
				       "no IOSurface registered under token %016" PRIx64,
				       token);
		return;
	}
	if (ic->buffers >= MAX_BUFFERS_PER_CLIENT ||
	    ios->buffer_count >= MAX_BUFFERS) {
		mach_port_deallocate(mach_task_self(), port);
		log_limited(ios, "pid %d: IOSurface buffer refused: %u of its "
			    "own, %u in all (at most %u, %u a client)",
			    peer_pid(ic->peer), ic->buffers, ios->buffer_count,
			    MAX_BUFFERS, MAX_BUFFERS_PER_CLIENT);
		wl_client_post_no_memory(client);
		return;
	}

	kr = IOSurfacePIELookupFromMachPort(port, &surface);
	mach_port_deallocate(mach_task_self(), port);
	if (kr == kIOReturnNotFound) {
		wl_resource_post_error(resource,
				       PIE_IOSURFACE_MANAGER_V1_ERROR_INVALID_TOKEN,
				       "token %016" PRIx64 " is not an IOSurface",
				       token);
		return;
	}
	if (kr != KERN_SUCCESS) {
		log_limited(ios, "pid %d: IOSurface look-up failed (0x%x: %s): "
			    "no_memory", peer_pid(ic->peer), kr,
			    lookup_failure(kr));
		wl_client_post_no_memory(client);
		return;
	}

	format = drm_format_for_iosurface(ios, surface);
	modifier = IOSurfacePIEGetDRMModifier(surface);
	why[0] = '\0';
	if (!format || !geometry_valid(surface)) {
		OSType pf = IOSurfaceGetPixelFormat(surface);

		snprintf(why, sizeof why, "unsupported IOSurface pixel format "
			 "0x%08x ('%c%c%c%c') or layout (%zu bytes a row)",
			 (unsigned int) pf, (pf >> 24) & 0xff,
			 (pf >> 16) & 0xff, (pf >> 8) & 0xff, pf & 0xff,
			 IOSurfaceGetBytesPerRow(surface));
	} else if (!pair_supported(ios, format, modifier)) {
		snprintf(why, sizeof why, "IOSurface %u: %s in layout %s was "
			 "not advertised", IOSurfaceGetID(surface),
			 pixel_format_get_info(format)->drm_format_name,
			 modifier_name(modifier, name, sizeof name));
	}

	buffer = xzalloc(sizeof *buffer);
	buffer->iosurface = (void *) surface;
	buffer->width = (int32_t) IOSurfaceGetWidth(surface);
	buffer->height = (int32_t) IOSurfaceGetHeight(surface);
	buffer->format = format;
	buffer->stride = (uint32_t) IOSurfaceGetBytesPerRow(surface);
	buffer->modifier = modifier;
	buffer->scanout = IOSurfacePIEIsScanout(surface);
	if (!why[0] && modifier != DRM_FORMAT_MOD_LINEAR) {
		char reason[160] = "the renderer imports no such layout";

		if (!ios->renderer.import_buffer ||
		    !ios->renderer.import_buffer(ios->renderer.data, buffer,
						 reason, sizeof reason))
			snprintf(why, sizeof why, "IOSurface %u (%s, %s): %s",
				 IOSurfaceGetID(surface),
				 pixel_format_get_info(format)->drm_format_name,
				 modifier_name(modifier, name, sizeof name),
				 reason);
	}
	if (why[0]) {
		weston_log_scope_printf(ios->log, "iosurface: pid %d: "
			"unsupported_format: %s\n", peer_pid(ic->peer), why);
		if (buffer->renderer_destroy)
			buffer->renderer_destroy(buffer);
		free(buffer);
		CFRelease(surface);
		wl_resource_post_error(resource,
				       PIE_IOSURFACE_MANAGER_V1_ERROR_UNSUPPORTED_FORMAT,
				       "%s", why);
		return;
	}

	buffer_resource = wl_resource_create(client, &wl_buffer_interface, 1, new_id);
	if (!buffer_resource) {
		if (buffer->renderer_destroy)
			buffer->renderer_destroy(buffer);
		free(buffer);
		CFRelease(surface);
		wl_client_post_no_memory(client);
		return;
	}

	buffer->refs = 1;
	buffer->resource = buffer_resource;
	buffer->owner = ic;
	ic->buffers++;
	ios->buffer_count++;
	wl_resource_set_implementation(buffer_resource, &buffer_implementation,
				       buffer, buffer_resource_destroy);
	weston_log_scope_printf(ios->log, "iosurface: pid %d: wl_buffer@%u: "
		"IOSurface %u, %dx%d %s, %s, %u bytes a row%s\n",
		peer_pid(ic->peer), wl_resource_get_id(buffer_resource),
		IOSurfaceGetID(surface), buffer->width, buffer->height,
		pixel_format_get_info(format)->drm_format_name,
		modifier_name(modifier, name, sizeof name), buffer->stride,
		buffer->scanout ? ", scan-out" : "");
}

static void
manager_import_timeline(struct wl_client *client, struct wl_resource *resource,
			uint32_t new_id, uint32_t token_hi, uint32_t token_lo)
{
	struct pie_iosurface *ios = wl_resource_get_user_data(resource);
	struct pie_iosurface_client *ic = client_get(client);
	uint64_t token = ((uint64_t) token_hi << 32) | token_lo;
	struct pie_timeline *timeline;
	struct wl_resource *timeline_resource;
	IOSurfaceTimelineRef t;
	mach_port_t port;
	kern_return_t kr;

	port = claim(ios, ic, token, PIE_IOSURFACE_KIND_TIMELINE);
	if (port == MACH_PORT_NULL) {
		wl_resource_post_error(resource,
				       PIE_IOSURFACE_MANAGER_V1_ERROR_INVALID_TOKEN,
				       "no timeline registered under token %016" PRIx64,
				       token);
		return;
	}
	if (ic->timelines >= MAX_TIMELINES_PER_CLIENT ||
	    ios->timeline_count >= MAX_TIMELINES) {
		mach_port_deallocate(mach_task_self(), port);
		log_limited(ios, "pid %d: timeline refused: %u of its own, %u "
			    "in all (at most %u, %u a client)",
			    peer_pid(ic->peer), ic->timelines,
			    ios->timeline_count, MAX_TIMELINES,
			    MAX_TIMELINES_PER_CLIENT);
		wl_client_post_no_memory(client);
		return;
	}
	kr = IOSurfaceTimelineLookupFromMachPortWithError(port, &t);
	mach_port_deallocate(mach_task_self(), port);
	if (kr == kIOReturnBadArgument || kr == kIOReturnNotFound) {
		wl_resource_post_error(resource,
				       PIE_IOSURFACE_MANAGER_V1_ERROR_INVALID_TOKEN,
				       "token %016" PRIx64 " is not a timeline",
				       token);
		return;
	}
	if (kr != KERN_SUCCESS) {
		log_limited(ios, "pid %d: timeline look-up failed (0x%x: %s): "
			    "no_memory", peer_pid(ic->peer), kr,
			    lookup_failure(kr));
		wl_client_post_no_memory(client);
		return;
	}

	timeline_resource =
		wl_resource_create(client, &pie_iosurface_timeline_v1_interface,
				   wl_resource_get_version(resource), new_id);
	if (!timeline_resource) {
		CFRelease(t);
		wl_client_post_no_memory(client);
		return;
	}

	timeline = xzalloc(sizeof *timeline);
	timeline->refcount = 1;
	timeline->timeline = t;
	timeline->id = IOSurfaceTimelineGetID(t);
	timeline->owner = ic;
	ic->timelines++;
	ios->timeline_count++;
	wl_list_insert(&ios->timelines, &timeline->link);
	wl_resource_set_implementation(timeline_resource,
				       &timeline_implementation, timeline,
				       timeline_resource_destroy);
}

static void
feedback_send_tranche(struct wl_resource *resource,
		      const struct pie_iosurface_format_modifier *pairs,
		      unsigned int count, uint32_t flags)
{
	for (unsigned int i = 0; i < count; i++)
		pie_iosurface_feedback_v1_send_tranche_modifier(resource,
			pairs[i].format, (uint32_t) (pairs[i].modifier >> 32),
			(uint32_t) pairs[i].modifier);
	pie_iosurface_feedback_v1_send_tranche_flags(resource, flags);
	pie_iosurface_feedback_v1_send_tranche_done(resource);
}

static void
feedback_send_one(struct pie_iosurface_feedback *fb, struct wl_resource *resource)
{
	struct pie_iosurface *ios = the_ios;

	if (fb->scanout_count > 0)
		feedback_send_tranche(resource, fb->scanout_pairs,
				      fb->scanout_count,
				      PIE_IOSURFACE_FEEDBACK_V1_TRANCHE_FLAGS_SCANOUT);
	if (ios)
		feedback_send_tranche(resource, ios->pairs, ios->pair_count, 0);
	pie_iosurface_feedback_v1_send_done(resource);
}

static void
feedback_destroy(struct wl_client *client, struct wl_resource *resource)
{
	wl_resource_destroy(resource);
}

static const struct pie_iosurface_feedback_v1_interface feedback_implementation = {
	.destroy = feedback_destroy,
};

static void
feedback_resource_destroy(struct wl_resource *resource)
{

	wl_list_remove(wl_resource_get_link(resource));
}

static void
feedback_orphan(struct weston_surface *surface)
{
	struct pie_iosurface_feedback *fb = surface->iosurface_feedback;
	struct wl_resource *resource, *tmp;

	if (!fb)
		return;
	wl_resource_for_each_safe(resource, tmp, &fb->resources) {
		wl_list_remove(wl_resource_get_link(resource));
		wl_list_init(wl_resource_get_link(resource));
		wl_resource_set_user_data(resource, NULL);
	}
}

static void
manager_get_surface_feedback(struct wl_client *client,
			     struct wl_resource *resource, uint32_t new_id,
			     struct wl_resource *surface_resource)
{
	struct weston_surface *surface =
		wl_resource_get_user_data(surface_resource);
	struct pie_iosurface_feedback *fb = surface->iosurface_feedback;
	struct wl_resource *feedback;

	feedback = wl_resource_create(client,
				      &pie_iosurface_feedback_v1_interface,
				      wl_resource_get_version(resource), new_id);
	if (!feedback) {
		wl_client_post_no_memory(client);
		return;
	}
	if (!fb) {
		fb = xzalloc(sizeof *fb);
		wl_list_init(&fb->resources);
		surface->iosurface_feedback = fb;
	}
	wl_resource_set_implementation(feedback, &feedback_implementation,
				       surface, feedback_resource_destroy);
	wl_list_insert(&fb->resources, wl_resource_get_link(feedback));
	feedback_send_one(fb, feedback);
}

WL_EXPORT struct pie_iosurface_feedback *
pie_iosurface_feedback_get(struct weston_surface *surface)
{
	struct pie_iosurface_feedback *fb = surface->iosurface_feedback;

	return fb && !wl_list_empty(&fb->resources) ? fb : NULL;
}

WL_EXPORT bool
pie_iosurface_feedback_offered(const struct pie_iosurface_feedback *fb)
{
	return fb && fb->scanout_count > 0;
}

WL_EXPORT void
pie_iosurface_feedback_send(struct weston_surface *surface,
			      const struct pie_iosurface_format_modifier *pairs,
			      unsigned int count)
{
	struct pie_iosurface_feedback *fb = surface->iosurface_feedback;
	struct wl_resource *resource;
	unsigned int same = 0;

	if (!fb)
		return;
	while (count == fb->scanout_count && same < count &&
	       pairs[same].format == fb->scanout_pairs[same].format &&
	       pairs[same].modifier == fb->scanout_pairs[same].modifier)
		same++;
	if (count == fb->scanout_count && same == count)
		return;
	free(fb->scanout_pairs);
	fb->scanout_pairs = NULL;
	fb->scanout_count = 0;
	if (count > 0) {
		fb->scanout_pairs = xcalloc(count, sizeof *pairs);
		memcpy(fb->scanout_pairs, pairs, count * sizeof *pairs);
		fb->scanout_count = count;
	}
	wl_resource_for_each(resource, &fb->resources)
		feedback_send_one(fb, resource);
}

WL_EXPORT void
pie_iosurface_feedback_note(struct weston_surface *surface,
			      const char *fmt, ...)
{
	struct pie_iosurface *ios = the_ios;
	struct pie_iosurface_feedback *fb = surface->iosurface_feedback;
	struct pie_iosurface_client *ic;
	char note[sizeof fb->note];
	va_list ap;

	if (!ios || !fb)
		return;
	va_start(ap, fmt);
	vsnprintf(note, sizeof note, fmt, ap);
	va_end(ap);
	if (strcmp(note, fb->note) == 0)
		return;
	memcpy(fb->note, note, sizeof note);
	ic = surface->resource ?
	     client_get(wl_resource_get_client(surface->resource)) : NULL;
	weston_log_scope_printf(ios->log, "iosurface: feedback: pid %d "
		"wl_surface@%u: %s\n", ic ? peer_pid(ic->peer) : -1,
		surface->resource ? wl_resource_get_id(surface->resource) : 0,
		note);
}

WL_EXPORT bool
pie_iosurface_pair_advertised(uint32_t format, uint64_t modifier)
{
	return the_ios && pair_supported(the_ios, format, modifier);
}

static void
manager_get_surface(struct wl_client *client, struct wl_resource *resource,
		    uint32_t new_id, struct wl_resource *surface_resource)
{
	struct weston_surface *surface =
		wl_resource_get_user_data(surface_resource);
	struct wl_resource *sync;

	if (surface->iosurface_sync_resource) {
		wl_resource_post_error(resource,
				       PIE_IOSURFACE_MANAGER_V1_ERROR_SURFACE_EXISTS,
				       "wl_surface@%" PRIu32 " already has a sync object",
				       wl_resource_get_id(surface_resource));
		return;
	}

	sync = wl_resource_create(client, &pie_iosurface_surface_v1_interface,
				  wl_resource_get_version(resource), new_id);
	if (!sync) {
		wl_client_post_no_memory(client);
		return;
	}
	wl_resource_set_implementation(sync, &sync_implementation, surface,
				       sync_resource_destroy);
	surface->iosurface_sync_resource = sync;
}

static const struct pie_iosurface_manager_v1_interface manager_implementation = {
	.destroy = manager_destroy,
	.create_buffer = manager_create_buffer,
	.import_timeline = manager_import_timeline,
	.get_surface = manager_get_surface,
	.get_surface_feedback = manager_get_surface_feedback,
};

static void
client_disconnect(struct pie_iosurface_client *ic)
{
	ic->peer = NULL;
	ic->disconnected = true;
	if (!ic->buffers)
		free(ic);
}

static void
client_destroyed(struct wl_listener *listener, void *data)
{
	struct pie_iosurface_client *ic =
		container_of(listener, struct pie_iosurface_client, destroy);
	struct pie_iosurface *ios = the_ios;
	struct pie_iosurface_peer *peer = ic->peer;
	struct pie_timeline *t, *heir;
	struct armed_notify *an, *antmp;
	unsigned int n, sent = 0, passed = 0;
	char why[64];

	wl_list_remove(&ic->link);

	if (ios) {
		wl_list_for_each(t, &ios->timelines, link)
			if (t->owner == ic)
				t->owner = NULL;
		n = 0;
		wl_list_for_each_safe(an, antmp, &ios->notifies, link) {
			if (an->owner != ic)
				continue;
			heir = an->timeline ?
			       timeline_heir(ios, an->id, an->timeline, true) :
			       NULL;
			if (heir) {
				notify_hand_over(an, heir);
				passed++;
			} else if (notify_cancel(ios, an)) {
				n++;
			} else {
				an->owner = NULL;
				sent++;
			}
		}
		snprintf(why, sizeof why, "pid %d went away", peer_pid(peer));
		notifies_passed(ios, why, passed);
		notifies_cancelled(ios, why, n, sent);
		if (n > 0)
			check_later(ios, &ios->poll_due, POLL_MIN_MS);
	}
	if (ios && peer && --peer->clients == 0) {
		n = drop_registrations(ios, peer, 0);
		if (n > 0) {
			weston_log("iosurface: pid %d went away: %u unclaimed "
				   "registration%s dropped; %u left\n",
				   peer_pid(peer), n, n == 1 ? "" : "s",
				   ios->registration_count);
			expiry_timer_update(ios);
		}
		wl_list_remove(&peer->link);
		free(peer);
	}
	client_disconnect(ic);
}

static void
watch_client(struct pie_iosurface *ios, struct wl_client *client)
{
	struct pie_iosurface_client *ic;
	struct pie_iosurface_peer *peer;
	audit_token_t audit;

	if (client_get(client) || !client_audit_token(client, &audit))
		return;

	peer = peer_find(ios, &audit);
	if (!peer) {
		peer = xzalloc(sizeof *peer);
		peer->audit = audit;
		wl_list_insert(&ios->peers, &peer->link);
	}
	peer->clients++;

	ic = xzalloc(sizeof *ic);
	ic->peer = peer;
	wl_list_insert(&ios->clients, &ic->link);
	ic->destroy.notify = client_destroyed;
	wl_client_add_destroy_late_listener(client, &ic->destroy);
}

static void
bind_manager(struct wl_client *client, void *data, uint32_t version,
	     uint32_t new_id)
{
	struct pie_iosurface *ios = data;
	struct wl_resource *resource;

	resource = wl_resource_create(client,
				      &pie_iosurface_manager_v1_interface,
				      version, new_id);
	if (!resource) {
		wl_client_post_no_memory(client);
		return;
	}
	wl_resource_set_implementation(resource, &manager_implementation,
				       ios, NULL);

	watch_client(ios, client);

	pie_iosurface_manager_v1_send_rendezvous(resource, ios->service_name);
	for (unsigned int i = 0; i < ios->pair_count; i++) {
		const struct pie_iosurface_format_modifier *p = &ios->pairs[i];

		pie_iosurface_manager_v1_send_modifier(resource, p->format,
			(uint32_t) (p->modifier >> 32), (uint32_t) p->modifier);
	}
	pie_iosurface_manager_v1_send_done(resource);
}

static void
ios_free(struct pie_iosurface *ios)
{
	struct registration *reg, *tmp;
	struct pie_iosurface_peer *peer, *ptmp;
	struct pie_iosurface_client *ic, *ictmp;
	struct pie_timeline *t, *ttmp;
	struct armed_notify *an, *antmp;
	unsigned int n;

	wl_list_for_each_safe(reg, tmp, &ios->registrations, link)
		registration_destroy(ios, reg);

	wl_list_for_each_safe(ic, ictmp, &ios->clients, link) {
		ic->peer = NULL;
		wl_list_remove(&ic->link);
		wl_list_init(&ic->link);
	}
	wl_list_for_each_safe(peer, ptmp, &ios->peers, link)
		free(peer);
	wl_list_for_each_safe(t, ttmp, &ios->timelines, link) {
		t->owner = NULL;
		wl_list_init(&t->link);
	}

	n = 0;
	wl_list_for_each_safe(an, antmp, &ios->notifies, link) {
		Boolean cancelled = false;

		if (an->timeline && ios->can_cancel)
			IOSurfaceTimelineCancelNotify(an->timeline->timeline,
						      ios->notify_port,
						      an->cookie, &cancelled);
		n += cancelled;
		free(an);
	}
	if (n > 0)
		weston_log_scope_printf(ios->log, "iosurface: shutdown: %u "
			"notification%s cancelled\n", n, n == 1 ? "" : "s");
	if (ios->source)
		wl_event_source_remove(ios->source);
	if (ios->expiry_timer)
		wl_event_source_remove(ios->expiry_timer);
	if (ios->check_timer)
		wl_event_source_remove(ios->check_timer);
	if (ios->kq >= 0)
		close(ios->kq);
	if (ios->service != MACH_PORT_NULL)
		mach_port_mod_refs(mach_task_self(), ios->service,
				   MACH_PORT_RIGHT_RECEIVE, -1);
	if (ios->notify_port != MACH_PORT_NULL)
		mach_port_mod_refs(mach_task_self(), ios->notify_port,
				   MACH_PORT_RIGHT_RECEIVE, -1);
	if (ios->global)
		wl_global_destroy(ios->global);
	weston_log_scope_destroy(ios->log);
	free(ios->blocked);
	free(ios->pairs);
	free(ios);
}

void
pie_iosurface_shutdown(struct weston_compositor *compositor)
{
	struct pie_iosurface *ios = the_ios;
	struct deferred_release *dr;

	struct pie_iosurface_hold *h, *htmp;
	struct test_hold *th, *thtmp;

	if (!ios || ios->compositor != compositor)
		return;

	wl_list_for_each_safe(th, thtmp, &ios->test_holds, link) {
		wl_list_remove(&th->link);
		wl_event_source_remove(th->timer);
		pie_iosurface_hold_drop(th->hold);
		free(th);
	}
	wl_list_for_each_safe(h, htmp, &ios->holds, link) {
		wl_list_remove(&h->link);
		wl_list_init(&h->link);
	}
	wl_list_for_each(dr, &ios->deferred_releases, link)
		dr->retired = true;
	pie_iosurface_gpu_completed(UINT64_MAX);
	the_ios = NULL;
	ios_free(ios);
}

WL_EXPORT int
pie_iosurface_setup(struct weston_compositor *ec,
		      const struct pie_iosurface_format_modifier *pairs,
		      unsigned int count,
		      const struct pie_iosurface_renderer *renderer)
{
	struct pie_iosurface *ios;
	IOSurfaceTimelineRef probe;
	kern_return_t cancel_kr;
	const char *test_hold_ms, *early_release;
	unsigned int n;

	if (the_ios)
		return 0;

	probe = IOSurfaceTimelineCreate(0);
	if (!probe) {
		weston_log("iosurface: no IOSurface support (is IOSurface.kext "
			   "loaded?): pie_iosurface_v1 is off\n");
		return -1;
	}

	cancel_kr = IOSurfaceTimelineCancelAllNotifications(probe, NULL);
	CFRelease(probe);
	if (cancel_kr != KERN_SUCCESS)
		weston_log("iosurface: IOSurface.kext cannot cancel timeline "
			   "notifications (0x%x; an older one?): each armed is "
			   "kept until it comes\n", cancel_kr);

	ios = xzalloc(sizeof *ios);
	ios->compositor = ec;
	ios->can_cancel = cancel_kr == KERN_SUCCESS;
	ios->kq = -1;
	ios->pairs = xcalloc(count ? count : 1, sizeof *pairs);
	for (unsigned int i = 0; i < count; i++)
		ios->pairs[i] = pairs[i];
	ios->pair_count = count;
	if (renderer)
		ios->renderer = *renderer;
	ios->poll_ms = POLL_MIN_MS;
	wl_list_init(&ios->deferred_releases);
	wl_list_init(&ios->holds);
	wl_list_init(&ios->test_holds);
	test_hold_ms = getenv("WESTON_IOSURFACE_TEST_HOLD_MS");
	if (test_hold_ms && *test_hold_ms) {
		ios->test_hold_ms = atoi(test_hold_ms);
		if (ios->test_hold_ms < 0 || ios->test_hold_ms > 10000)
			ios->test_hold_ms = 0;
		weston_log("iosurface: WESTON_IOSURFACE_TEST_HOLD_MS=%d (a test): "
			   "each replaced buffer's release point held that long\n",
			   ios->test_hold_ms);
	}
	early_release = getenv("WESTON_IOSURFACE_EARLY_RELEASE");
	ios->early_release = early_release && strcmp(early_release, "1") == 0;
	if (ios->early_release)
		weston_log("iosurface: WESTON_IOSURFACE_EARLY_RELEASE=1 (a test): "
			   "displays hold no release point\n");
	wl_list_init(&ios->registrations);
	wl_list_init(&ios->peers);
	wl_list_init(&ios->clients);
	wl_list_init(&ios->timelines);
	wl_list_init(&ios->notifies);
	ios->log = weston_compositor_add_log_scope(ec, "iosurface",
		"pie_iosurface_v1: registrations, claims and acquire waits\n",
		log_subscribed, NULL, ios);

	if (service_create(ios) < 0)
		goto err;

	ios->global = wl_global_create(ec->wl_display,
				       &pie_iosurface_manager_v1_interface, 1,
				       ios, bind_manager);
	if (!ios->global)
		goto err;

	the_ios = ios;

	n = 0;
	for (unsigned int i = 0; i < ios->pair_count; i++)
		n += ios->pairs[i].modifier != DRM_FORMAT_MOD_LINEAR;
	weston_log("iosurface: accepting IOSurface buffers via %s "
		   "(%u formats and layouts, %u of them not LINEAR)\n",
		   ios->service_name, ios->pair_count, n);
	for (unsigned int i = 0; i < ios->pair_count; i++) {
		char name[24];

		weston_log_continue(STAMP_SPACE "%s %s\n",
			pixel_format_get_info(ios->pairs[i].format) ?
			pixel_format_get_info(ios->pairs[i].format)->drm_format_name :
			"?", modifier_name(ios->pairs[i].modifier, name,
					   sizeof name));
	}
	return 0;

err:
	ios_free(ios);
	return -1;
}
