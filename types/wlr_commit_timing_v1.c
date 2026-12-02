#include <assert.h>
#include <errno.h>
#include <inttypes.h>
#include <stdlib.h>
#include <sys/timerfd.h>
#include <time.h>
#include <unistd.h>
#include <wlr/types/wlr_commit_timing_v1.h>
#include <wlr/types/wlr_compositor.h>
#include <wlr/types/wlr_output.h>
#include <wlr/util/addon.h>
#include <wlr/util/log.h>
#include "commit-timing-v1-protocol.h"
#include "types/wlr_commit_timing_v1.h"
#include "util/time.h"

#define TIMING_MANAGER_VERSION 1

// A commit held with wlr_surface_lock_pending() until its release time.
struct commit_timing_held {
	uint32_t seq;
	int64_t target;
	int64_t release;
	struct wl_list link; // commit_timing_surface.held
};

// Per-surface state, created by the first get_timer for the surface and kept
// until the surface is destroyed, so that held commits outlive their timer.
struct commit_timing_surface {
	struct wlr_addon addon;
	struct wlr_surface *surface;
	struct wlr_commit_timer_v1 *timer; // NULL while the surface has no timer

	bool has_timestamp;
	int64_t timestamp;

	// Held commits in commit order. Release times never decrease along the
	// list, so the head is always released first.
	struct wl_list held; // commit_timing_held.link
	int timerfd; // armed at the head's release time
	struct wl_event_source *timer_source;
	// Set while handle_timerfd() releases commits, which runs compositor code
	// that may destroy the surface.
	bool *destroyed;

	struct wlr_output *output;
	struct wl_listener output_destroy;
	struct wl_listener client_commit;
};

static void surface_state_arm_timer(struct commit_timing_surface *state) {
	struct itimerspec spec = {0};
	if (!wl_list_empty(&state->held)) {
		struct commit_timing_held *head =
			wl_container_of(state->held.next, head, link);
		// A zero it_value disarms the timer, and every held release time is
		// later than the time it was held at.
		assert(head->release > 0);
		timespec_from_nsec(&spec.it_value, head->release);
	}
	if (timerfd_settime(state->timerfd, TFD_TIMER_ABSTIME, &spec, NULL) != 0) {
		wlr_log_errno(WLR_ERROR, "Failed to arm commit timing timer");
	}
}

static int handle_timerfd(int fd, uint32_t mask, void *data) {
	struct commit_timing_surface *state = data;

	uint64_t expirations;
	if (read(fd, &expirations, sizeof(expirations)) < 0 && errno != EAGAIN) {
		wlr_log_errno(WLR_ERROR, "Failed to read commit timing timer");
	}

	bool destroyed = false;
	state->destroyed = &destroyed;
	int64_t now = get_current_time_nsec();
	while (!wl_list_empty(&state->held)) {
		struct commit_timing_held *head =
			wl_container_of(state->held.next, head, link);
		if (head->release > now) {
			break;
		}
		uint32_t seq = head->seq;
		wlr_log(WLR_DEBUG, "Commit timing: surface %p released target %"
			PRId64 " release %" PRId64 " now %" PRId64,
			(void *)state->surface, head->target, head->release, now);
		wl_list_remove(&head->link);
		free(head);
		// Applies the commit if nothing else holds it, which emits the
		// surface's commit event.
		wlr_surface_unlock_cached(state->surface, seq);
		if (destroyed) {
			return 0;
		}
	}
	state->destroyed = NULL;

	surface_state_arm_timer(state);
	return 0;
}

static void surface_state_handle_client_commit(struct wl_listener *listener,
		void *data) {
	struct commit_timing_surface *state =
		wl_container_of(listener, state, client_commit);
	if (!state->has_timestamp) {
		return;
	}
	int64_t target = state->timestamp;
	state->has_timestamp = false;

	// An estimate of compositor latency cannot bound how soon a backend
	// might present this commit. Keep it cached until the target itself.
	int64_t release = target;
	bool has_held = !wl_list_empty(&state->held);
	if (has_held) {
		struct commit_timing_held *last =
			wl_container_of(state->held.prev, last, link);
		if (release < last->release) {
			release = last->release;
		}
	}
	int64_t now = get_current_time_nsec();
	bool hold = commit_timing_should_hold(release, now, has_held);
	wlr_log(WLR_DEBUG, "Commit timing: surface %p output %s target %" PRId64
		" release %" PRId64 " now %" PRId64 "%s", (void *)state->surface,
		state->output != NULL ? state->output->name : "(none)",
		target, release, now, hold ? " held" : "");
	if (!hold) {
		return;
	}

	struct commit_timing_held *held = calloc(1, sizeof(*held));
	if (held == NULL) {
		wl_resource_post_no_memory(state->surface->resource);
		return;
	}
	held->target = target;
	held->release = release;
	held->seq = wlr_surface_lock_pending(state->surface);
	wl_list_insert(state->held.prev, &held->link);
	if (!has_held) {
		surface_state_arm_timer(state);
	}
}

static void surface_state_set_output(struct commit_timing_surface *state,
		struct wlr_output *output) {
	if (state->output == output) {
		return;
	}
	if (state->output != NULL) {
		wl_list_remove(&state->output_destroy.link);
	}
	state->output = output;
	if (output != NULL) {
		wl_signal_add(&output->events.destroy, &state->output_destroy);
	}
}

static void surface_state_handle_output_destroy(struct wl_listener *listener,
		void *data) {
	struct commit_timing_surface *state =
		wl_container_of(listener, state, output_destroy);
	surface_state_set_output(state, NULL);
}

static void surface_addon_destroy(struct wlr_addon *addon) {
	struct commit_timing_surface *state = wl_container_of(addon, state, addon);

	if (state->destroyed != NULL) {
		*state->destroyed = true;
	}

	// This runs from wlr_addon_set_finish() in
	// surface_handle_resource_destroy(), which frees every cached state
	// afterwards whatever its locks. The held commits are discarded with
	// them; unlocking here instead would apply them while the surface is
	// being destroyed when fence deferral is disabled.
	struct commit_timing_held *held, *tmp;
	wl_list_for_each_safe(held, tmp, &state->held, link) {
		wl_list_remove(&held->link);
		free(held);
	}
	wl_event_source_remove(state->timer_source);
	close(state->timerfd);

	surface_state_set_output(state, NULL);
	wl_list_remove(&state->client_commit.link);
	if (state->timer != NULL) {
		state->timer->surface = NULL;
		state->timer->state = NULL;
	}
	wlr_addon_finish(&state->addon);
	free(state);
}

static const struct wlr_addon_interface surface_addon_impl = {
	.name = "wp_commit_timing_v1_surface",
	.destroy = surface_addon_destroy,
};

static struct commit_timing_surface *surface_state_try_from_surface(
		struct wlr_surface *surface) {
	struct wlr_addon *addon =
		wlr_addon_find(&surface->addons, NULL, &surface_addon_impl);
	if (addon == NULL) {
		return NULL;
	}
	struct commit_timing_surface *state = wl_container_of(addon, state, addon);
	return state;
}

static struct commit_timing_surface *surface_state_create(
		struct wlr_surface *surface, struct wl_event_loop *loop) {
	struct commit_timing_surface *state = calloc(1, sizeof(*state));
	if (state == NULL) {
		return NULL;
	}

	state->timerfd = timerfd_create(CLOCK_MONOTONIC, TFD_NONBLOCK | TFD_CLOEXEC);
	if (state->timerfd < 0) {
		wlr_log_errno(WLR_ERROR, "Failed to create commit timing timer");
		free(state);
		return NULL;
	}
	state->timer_source = wl_event_loop_add_fd(loop, state->timerfd,
		WL_EVENT_READABLE, handle_timerfd, state);
	if (state->timer_source == NULL) {
		close(state->timerfd);
		free(state);
		return NULL;
	}

	state->surface = surface;
	wl_list_init(&state->held);
	state->output_destroy.notify = surface_state_handle_output_destroy;
	state->client_commit.notify = surface_state_handle_client_commit;
	wl_signal_add(&surface->events.client_commit, &state->client_commit);
	wlr_addon_init(&state->addon, &surface->addons, NULL, &surface_addon_impl);
	return state;
}

static const struct wp_commit_timer_v1_interface timer_impl;

static struct wlr_commit_timer_v1 *timer_from_resource(
		struct wl_resource *resource) {
	assert(wl_resource_instance_of(resource, &wp_commit_timer_v1_interface,
		&timer_impl));
	return wl_resource_get_user_data(resource);
}

static void timer_handle_set_timestamp(struct wl_client *client,
		struct wl_resource *resource, uint32_t tv_sec_hi, uint32_t tv_sec_lo,
		uint32_t tv_nsec) {
	struct wlr_commit_timer_v1 *timer = timer_from_resource(resource);
	struct commit_timing_surface *state = timer->state;
	if (state == NULL) {
		wl_resource_post_error(resource,
			WP_COMMIT_TIMER_V1_ERROR_SURFACE_DESTROYED,
			"the surface of this timer has been destroyed");
		return;
	}
	if (state->has_timestamp) {
		wl_resource_post_error(resource,
			WP_COMMIT_TIMER_V1_ERROR_TIMESTAMP_EXISTS,
			"the surface already has a timestamp");
		return;
	}
	if (tv_nsec >= NSEC_PER_SEC) {
		wl_resource_post_error(resource,
			WP_COMMIT_TIMER_V1_ERROR_INVALID_TIMESTAMP,
			"tv_nsec out of range");
		return;
	}

	uint64_t tv_sec = (uint64_t)tv_sec_hi << 32 | tv_sec_lo;
	// The protocol seconds field extends beyond the kernel timer's signed
	// nanosecond range. Saturate without shortening representable targets.
	if (tv_sec > (uint64_t)(INT64_MAX - tv_nsec) / NSEC_PER_SEC) {
		state->timestamp = INT64_MAX;
	} else {
		state->timestamp = (int64_t)tv_sec * NSEC_PER_SEC + tv_nsec;
	}
	state->has_timestamp = true;
}

static void timer_handle_destroy(struct wl_client *client,
		struct wl_resource *resource) {
	wl_resource_destroy(resource);
}

static const struct wp_commit_timer_v1_interface timer_impl = {
	.destroy = timer_handle_destroy,
	.set_timestamp = timer_handle_set_timestamp,
};

static void timer_handle_resource_destroy(struct wl_resource *resource) {
	struct wlr_commit_timer_v1 *timer = timer_from_resource(resource);
	wl_signal_emit_mutable(&timer->events.destroy, NULL);
	assert(wl_list_empty(&timer->events.destroy.listener_list));

	// Held commits and a pending timestamp stay with the surface.
	if (timer->state != NULL) {
		timer->state->timer = NULL;
	}
	free(timer);
}

static const struct wp_commit_timing_manager_v1_interface manager_impl;

static struct wlr_commit_timing_manager_v1 *manager_from_resource(
		struct wl_resource *resource) {
	assert(wl_resource_instance_of(resource,
		&wp_commit_timing_manager_v1_interface, &manager_impl));
	return wl_resource_get_user_data(resource);
}

static void manager_handle_get_timer(struct wl_client *client,
		struct wl_resource *resource, uint32_t id,
		struct wl_resource *surface_resource) {
	struct wlr_commit_timing_manager_v1 *manager =
		manager_from_resource(resource);
	struct wlr_surface *surface = wlr_surface_from_resource(surface_resource);

	struct commit_timing_surface *state = surface_state_try_from_surface(surface);
	if (state != NULL && state->timer != NULL) {
		wl_resource_post_error(resource,
			WP_COMMIT_TIMING_MANAGER_V1_ERROR_COMMIT_TIMER_EXISTS,
			"the surface already has a commit timer");
		return;
	}
	if (state == NULL) {
		struct wl_event_loop *loop =
			wl_display_get_event_loop(wl_client_get_display(client));
		state = surface_state_create(surface, loop);
		if (state == NULL) {
			wl_client_post_no_memory(client);
			return;
		}
	}

	struct wlr_commit_timer_v1 *timer = calloc(1, sizeof(*timer));
	if (timer == NULL) {
		wl_client_post_no_memory(client);
		return;
	}
	timer->resource = wl_resource_create(client, &wp_commit_timer_v1_interface,
		wl_resource_get_version(resource), id);
	if (timer->resource == NULL) {
		free(timer);
		wl_client_post_no_memory(client);
		return;
	}
	wl_resource_set_implementation(timer->resource, &timer_impl, timer,
		timer_handle_resource_destroy);
	wl_signal_init(&timer->events.destroy);
	timer->surface = surface;
	timer->state = state;
	state->timer = timer;

	struct wlr_commit_timing_manager_v1_new_timer_event event = {
		.timer = timer,
	};
	wl_signal_emit_mutable(&manager->events.new_timer, &event);
}

static void manager_handle_destroy(struct wl_client *client,
		struct wl_resource *resource) {
	wl_resource_destroy(resource);
}

static const struct wp_commit_timing_manager_v1_interface manager_impl = {
	.destroy = manager_handle_destroy,
	.get_timer = manager_handle_get_timer,
};

static void manager_bind(struct wl_client *client, void *data,
		uint32_t version, uint32_t id) {
	struct wlr_commit_timing_manager_v1 *manager = data;
	struct wl_resource *resource = wl_resource_create(client,
		&wp_commit_timing_manager_v1_interface, version, id);
	if (resource == NULL) {
		wl_client_post_no_memory(client);
		return;
	}
	wl_resource_set_implementation(resource, &manager_impl, manager, NULL);
}

static void manager_handle_display_destroy(struct wl_listener *listener,
		void *data) {
	struct wlr_commit_timing_manager_v1 *manager =
		wl_container_of(listener, manager, display_destroy);
	wl_signal_emit_mutable(&manager->events.destroy, NULL);

	assert(wl_list_empty(&manager->events.new_timer.listener_list));
	assert(wl_list_empty(&manager->events.destroy.listener_list));

	wl_list_remove(&manager->display_destroy.link);
	wl_global_destroy(manager->global);
	free(manager);
}

struct wlr_commit_timing_manager_v1 *wlr_commit_timing_manager_v1_create(
		struct wl_display *display, uint32_t version) {
	assert(version <= TIMING_MANAGER_VERSION);

	struct wlr_commit_timing_manager_v1 *manager = calloc(1, sizeof(*manager));
	if (manager == NULL) {
		return NULL;
	}

	manager->global = wl_global_create(display,
		&wp_commit_timing_manager_v1_interface, version, manager, manager_bind);
	if (manager->global == NULL) {
		free(manager);
		return NULL;
	}

	wl_signal_init(&manager->events.new_timer);
	wl_signal_init(&manager->events.destroy);

	manager->display_destroy.notify = manager_handle_display_destroy;
	wl_display_add_destroy_listener(display, &manager->display_destroy);

	return manager;
}

void wlr_commit_timer_v1_set_output(struct wlr_commit_timer_v1 *timer,
		struct wlr_output *output) {
	if (timer->state == NULL) {
		return;
	}
	surface_state_set_output(timer->state, output);
}

static int64_t surface_held_release(struct wlr_surface *surface, bool tail) {
	struct commit_timing_surface *state = surface_state_try_from_surface(surface);
	if (state == NULL || wl_list_empty(&state->held)) {
		return -1;
	}
	struct commit_timing_held *held = wl_container_of(
		tail ? state->held.prev : state->held.next, held, link);
	return held->release;
}

int64_t commit_timing_surface_head_release(struct wlr_surface *surface) {
	return surface_held_release(surface, false);
}

int64_t commit_timing_surface_tail_release(struct wlr_surface *surface) {
	return surface_held_release(surface, true);
}

struct wlr_output *commit_timing_surface_output(struct wlr_surface *surface) {
	struct commit_timing_surface *state = surface_state_try_from_surface(surface);
	return state != NULL ? state->output : NULL;
}
