/*
*    This file provide a module to deal with deep sleep.
*    Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
*    SPDX-License-Identifier: BSD-3-Clause-Clear
*/

#include <stdlib.h>
#include <stdint.h>
#include <poll.h>
#include <errno.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <stdatomic.h>
#include <time.h>
#include <unistd.h>
#include <pm_client_lib.h>
#include <pcm_client_lib.h>
#include <wayland-server.h>
#include <libweston/zalloc.h>
#include <libweston/libweston.h>
#include <libweston/plugin-registry.h>
#include "shared/helpers.h"
#include "sdm-input-control-api.h"

#ifndef EOK
#define EOK 0
#endif

#ifndef E_NOK
#define E_NOK -1
#endif

#define PM_DISPLAY_CLIENT_NAME "pm-client-weston"
#define EPOLL_TIMEOUT 10000 /* ms */

/*
 * Fetch the input-control vtable published by the sdm backend via the plugin
 * registry. Returns NULL if the backend did not register it.
 */
static const struct sdm_input_control_api *
get_input_control_api(struct weston_compositor *compositor)
{
	return weston_plugin_api_get(compositor, SDM_INPUT_CONTROL_API_NAME,
				     sizeof(struct sdm_input_control_api));
}

enum {
	EVENT_SUSPEND = 1,
	EVENT_RESUME  = 2,
	EVENT_MAX,
};

struct snservice_notifier {
	struct wl_event_source *snservice_source;
	struct wl_listener compositor_destroy_listener;
	struct weston_compositor *compositor;
	int epfd;
	int pm_ev_fd;
	int pm_fini_fd;
	atomic_bool armed;
	/*
	 * Generation tagging to distinguish the completion of the current
	 * request from a late completion of a previous (e.g. timed-out)
	 * request.
	 *
	 * req_gen is bumped by the requester before it posts a request.
	 * pending packs {gen<<32 | event_type} for the request currently
	 * in flight; the requester fills it before writing pm_ev_fd and the
	 * handler reads it so the completion is tagged with the gen of the
	 * request it actually processed (not merely the latest req_gen).
	 * done_gen is set by the handler to that gen. The waiter only
	 * accepts a completion whose done_gen matches its own generation,
	 * so a late completion of a previous request cannot satisfy this
	 * wait. Requests are serialized by the PM client, so a single
	 * pending slot is sufficient.
	 */
	atomic_uint req_gen;
	atomic_uint done_gen;
	atomic_ullong pending;
	struct pm_ops_s ops;
	pm_client_t pm_handle;
};

#define PENDING_PACK(gen, ev) (((uint64_t)(gen) << 32) | (uint32_t)(ev))
#define PENDING_GEN(p)        ((unsigned)((p) >> 32))
#define PENDING_EVENT(p)      ((uint32_t)((p) & 0xffffffffULL))

struct snservice_notifier snservice_notifier;

static inline void notifier_arm(struct snservice_notifier *n) {
	atomic_store_explicit(&n->armed, true, memory_order_release);
}

static inline void notifier_disarm(struct snservice_notifier *n) {
	atomic_store_explicit(&n->armed, false, memory_order_release);
}

static inline void notifier_signal(struct snservice_notifier *n) {
	if (atomic_load_explicit(&n->armed, memory_order_acquire)) {
		uint64_t done = 1;
		eventfd_write(n->pm_fini_fd, done);
	}
}

static int drain_eventfd(int efd) {
	while (1) {
		uint64_t v;
		int r = eventfd_read(efd, &v);
		if (r < 0) {
			if (errno == EAGAIN)
				break;
			else
				return -1;
		}
	}

	return 0;
}

/* Monotonic ms clock for computing the remaining epoll timeout. */
static int64_t now_ms(void) {
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

/*
 * Post a suspend/resume/impose event to the weston event loop and wait
 * synchronously for it to complete.
 *
 * Ordering matters: we arm and drain any stale completion BEFORE posting the
 * event, so a completion signalled from the weston thread can never be lost
 * (the arm-before-post ordering). Each request is tagged with a generation id;
 * the waiter only accepts a completion whose done_gen matches its own
 * generation, so a late completion of a previous (timed-out) request cannot
 * satisfy this wait.
 */
static int weston_post_sn_event(struct snservice_notifier *notifier, uint64_t event)
{
	struct epoll_event events[1];

	/* Claim a generation for this request before posting it. */
	unsigned my_gen = atomic_fetch_add_explicit(&notifier->req_gen, 1,
			memory_order_acq_rel) + 1;

	/* Publish the {gen, event} this request carries so the handler can
	 * tag its completion with THIS request's gen (requests are serialized,
	 * so a single pending slot is enough). Must be visible before the
	 * handler runs, i.e. before pm_ev_fd is written. */
	atomic_store_explicit(&notifier->pending,
			PENDING_PACK(my_gen, event), memory_order_release);

	/* Arm and clear any stale completion left by a prior request BEFORE
	 * posting, so the handler's signal for this request cannot be missed. */
	notifier_arm(notifier);
	if (drain_eventfd(notifier->pm_fini_fd) < 0)
		weston_log("Warning: failed to drain pm_fini_fd\n");

	/* The payload only needs to wake the event loop; the actual
	 * event type + gen are carried in the pending slot above. */
	uint64_t trigger = 1;
	write(notifier->pm_ev_fd, &trigger, sizeof(uint64_t));

	int64_t deadline = now_ms() + EPOLL_TIMEOUT;
	int ret = E_NOK;

	for (;;) {
		int64_t remain = deadline - now_ms();
		if (remain < 0)
			remain = 0;

		int n = epoll_wait(notifier->epfd, events, 1, (int)remain);
		if (n < 0) {
			if (errno == EINTR)
				continue;
			weston_log("epoll_wait failed, errno=%d\n", errno);
			break;
		}
		if (n == 0) { /* timeout */
			weston_log("waiting for event done timed out, gen=%u\n", my_gen);
			break;
		}

		/* Drain the counter; a signal was delivered. */
		if (drain_eventfd(notifier->pm_fini_fd) < 0)
			weston_log("Warning: failed to drain pm_fini_fd\n");

		/* Only accept the completion that belongs to this request. A
		 * stale completion from a previous (timed-out) request carries
		 * an older generation and is ignored; keep waiting for ours. */
		if (atomic_load_explicit(&notifier->done_gen,
				memory_order_acquire) == my_gen) {
			ret = EOK;
			break;
		}

		weston_log("ignoring stale completion, waiting gen=%u\n", my_gen);
		if (deadline - now_ms() <= 0) {
			weston_log("waiting for event done timed out, gen=%u\n", my_gen);
			break;
		}
	}

	notifier_disarm(notifier);

	/* Final drain so a completion landing in the disarm window does not
	 * linger and spuriously wake the next request's epoll. */
	if (drain_eventfd(notifier->pm_fini_fd) < 0)
		weston_log("Warning: failed to drain pm_fini_fd\n");

	return ret;
}

static int
weston_compositor_ds_suspend(void *data, enum PM_MODE mode)
{
	struct snservice_notifier *notifier = (struct snservice_notifier *)data;
	uint64_t u = EVENT_SUSPEND;
	int ret = EOK;

	if (!notifier) {
		weston_log("SN Suspend: notifier null \n");
		return E_NOK;
	}

	weston_log("SN Suspend: Trigger suspend event \n");
	ret = weston_post_sn_event(notifier, u);

	return ret;
}

static int
weston_compositor_ds_resume(void *data, enum PM_MODE mode)
{
	struct snservice_notifier *notifier = (struct snservice_notifier *)data;
	uint64_t u = EVENT_RESUME;
	int ret = EOK;

	if (!notifier) {
		weston_log("SN Resume: notifier null \n");
		return E_NOK;
	}

	weston_log("SN Resume: Trigger resume event \n");
	ret = weston_post_sn_event(notifier, u);

	return ret;
}

static int
weston_compositor_lpm_impose(void *data, int level)
{
	struct snservice_notifier *notifier = (struct snservice_notifier *)data;
	uint64_t u = EVENT_MAX;
	int32_t ret = EOK;

	if (!notifier) {
		weston_log("LPM Impose: notifier null \n");
		return E_NOK;
	}

	switch (level)
	{
		case VPP_VLVL_OFF:
			u = EVENT_SUSPEND;
			break;
		case VPP_VLVL_SVS:
		case VPP_VLVL_SVS_L1:
		case VPP_VLVL_NOM:
		case VPP_VLVL_TUR:
		case VPP_VLVL_TUR_L1:
			u = EVENT_RESUME;
			break;
		default:
			weston_log("LPM Impose: Unknown impose level %d\n", level);
			ret = E_NOK;
			break;
	}
	/* Do not post an event if the impose level was unrecognized. */
	if (ret != EOK)
		return ret;

	weston_log("LPM Impose: Trigger impose event with level %d\n", level);
	ret = weston_post_sn_event(notifier, u);

	return ret;
}

static int
snservice_ds_handler(int fd, uint32_t mask, void* data)
{
	struct snservice_notifier *notifier = data;
	const struct sdm_input_control_api *input_ctl =
		get_input_control_api(notifier->compositor);
	uint64_t drain;

	/* Clear the trigger counter on pm_ev_fd (payload itself is unused;
	 * the real request is carried in the pending slot). */
	read(fd, &drain, sizeof(uint64_t));

	uint64_t pending = atomic_load_explicit(&notifier->pending,
			memory_order_acquire);
	unsigned gen = PENDING_GEN(pending);
	uint32_t event_type = PENDING_EVENT(pending);

	switch (event_type)
	{
		case EVENT_SUSPEND:
			if (input_ctl)
				input_ctl->suspend_input(notifier->compositor);
			weston_compositor_sleep(notifier->compositor);
			weston_log("PM Suspend: weston sleep \n");
			break;
		case EVENT_RESUME:
			if (input_ctl)
				input_ctl->resume_input(notifier->compositor);
			weston_compositor_wake(notifier->compositor);
			weston_log("PM Resume: weston wakeup \n");
			break;
		default:
			weston_log("PM: Unknown pm event type %u\n", event_type);
			break;
	}

	/*
	 * Tag the completion with the gen of the request we actually
	 * processed (read from the pending slot), then signal. The waiter
	 * matches done_gen against its own generation, so a late completion
	 * of an already-timed-out request carries an older gen and cannot
	 * wrongly satisfy the next wait.
	 */
	atomic_store_explicit(&notifier->done_gen, gen, memory_order_release);
	notifier_signal(notifier);

	return 0;
}

static int
weston_compositor_enable_ds_event(struct snservice_notifier *notifier)
{
	struct wl_event_loop *loop;

	notifier->epfd = epoll_create1(EPOLL_CLOEXEC);
	if (notifier->epfd < 0)
		return E_NOK;

	notifier->pm_ev_fd = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
	if (notifier->pm_ev_fd < 0) {
		goto err_clean_epfd;
	}
	else {
		notifier->pm_fini_fd = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
		if (notifier->pm_fini_fd < 0) {
			close(notifier->pm_ev_fd);
			notifier->pm_ev_fd = -1;
			goto err_clean_epfd;
		}
	}

	atomic_init(&notifier->armed, false);
	atomic_init(&notifier->req_gen, 0);
	atomic_init(&notifier->done_gen, 0);
	atomic_init(&notifier->pending, 0ULL);

	struct epoll_event ev = {
		.events = EPOLLIN,
		.data.fd = notifier->pm_fini_fd,
	};
	if (epoll_ctl(notifier->epfd, EPOLL_CTL_ADD, notifier->pm_fini_fd, &ev)) {
		weston_log("SN: failed to add epoll fd, errno = %d\n", errno);
		goto err_clean_event_fds;
	}

	loop = wl_display_get_event_loop(notifier->compositor->wl_display);
	if (!loop) {
		weston_log("SN: no loop get \n");
		goto err_clean_event_fds;
	}

	notifier->snservice_source =
			wl_event_loop_add_fd(loop, notifier->pm_ev_fd,
					WL_EVENT_READABLE, snservice_ds_handler, notifier);

	return EOK;

err_clean_event_fds:
	close(notifier->pm_ev_fd);
	notifier->pm_ev_fd = -1;
	close(notifier->pm_fini_fd);
	notifier->pm_fini_fd = -1;
err_clean_epfd:
	close(notifier->epfd);
	notifier->epfd = -1;

	return E_NOK;
}

static void
weston_compositor_disable_ds_event(struct snservice_notifier *notifier)
{
	if (notifier->snservice_source) {
		wl_event_source_remove(notifier->snservice_source);
		notifier->snservice_source = NULL;
	}

	if (notifier->epfd >= 0) {
		close(notifier->epfd);
		notifier->epfd = -1;
	}

	if (notifier->pm_ev_fd >= 0) {
		close(notifier->pm_ev_fd);
		notifier->pm_ev_fd = -1;
	}

	if (notifier->pm_fini_fd >= 0) {
		close(notifier->pm_fini_fd);
		notifier->pm_fini_fd = -1;
	}
}

static void
weston_compositor_destroy_snservice_listener(struct wl_listener *listener, void *data)
{
	struct snservice_notifier *notifier;

	notifier = container_of(listener, struct snservice_notifier, compositor_destroy_listener);

	if (notifier->pm_handle)
		pm_deregister(notifier->pm_handle);

	weston_compositor_disable_ds_event(notifier);
	wl_list_remove(&notifier->compositor_destroy_listener.link);
}

WL_EXPORT int
wet_module_init(struct weston_compositor *compositor, int *argc, char *argv[])
{
	int32_t ret = EOK;

	if (!compositor)
		return E_NOK;

	if (!weston_compositor_add_destroy_listener_once(compositor,
			&snservice_notifier.compositor_destroy_listener,
			weston_compositor_destroy_snservice_listener)) {
		weston_log("SN: weston_compositor_add_destroy_listener_once fail \n");
		goto err_out;
	}

	snservice_notifier.compositor = compositor;
	snservice_notifier.ops.pm_enter = weston_compositor_ds_suspend;
	snservice_notifier.ops.pm_exit = weston_compositor_ds_resume;
	snservice_notifier.ops.impose = weston_compositor_lpm_impose;

	ret = weston_compositor_enable_ds_event(&snservice_notifier);
	if (ret) {
		weston_log("SN: weston_compositor_enable_ds_event fail \n");
		goto err_event;
	}

	ret = pm_register((char *)PM_DISPLAY_CLIENT_NAME,
			&snservice_notifier.ops,
			(void*)&snservice_notifier,
			&snservice_notifier.pm_handle);
	if (ret) {
		weston_log("SN: pm_register fail, ret %d\n", ret);
		goto err_register;
	}

	weston_log("SN: register snserivce ops for client %s\n", PM_DISPLAY_CLIENT_NAME);

	return ret;

err_register:
	weston_compositor_disable_ds_event(&snservice_notifier);
err_event:
	wl_list_remove(&snservice_notifier.compositor_destroy_listener.link);
err_out:
	return E_NOK;
}
